#include "n64_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/audio.h"
#include "src/zelda_rtl.h"
#include "src/spc_player.h"
#include "snes/dsp.h"

// Native SNES S-DSP output rate: 32 kHz stereo, mixed on the N64 RSP via libdragon mixer.
enum {
  kN64AudioFreq = 32000,
  kN64AudioBuffers = 4,
  kMaxBrrSamples = 128,
  kMaxBrrBlocks = 4096,
  kNoisePcmLen = 16384,
};

typedef struct BrrSample {
  waveform_t wave;
  int16_t *pcm;
  int len;
  int loop_len;
  uint16_t start_adr;
  uint16_t loop_adr;
  uint32_t gen;
} BrrSample;

static BrrSample s_brr_cache[kMaxBrrSamples];
static int16_t s_noise_pcm[kNoisePcmLen];
static waveform_t s_noise_wave;
static uint32_t s_last_upload_gen;
static bool s_ch_active[8];
static bool s_ch_noise[8];
static int s_samples_since_pop;

// Audio runs synchronously on the main loop, so APU locks are no-ops.
void ZeldaApuLock(void) {}
void ZeldaApuUnlock(void) {}

static void BrrWaveformRead(void *ctx, samplebuffer_t *sbuf, int wpos, int wlen, bool seeking) {
  (void)seeking;
  BrrSample *s = (BrrSample *)ctx;
  int16_t *dst = (int16_t *)CachedAddr(samplebuffer_append(sbuf, wlen));
  if (wpos >= s->len || !s->pcm) {
    memset(dst, 0, (size_t)wlen * sizeof(int16_t));
    data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
    return;
  }
  int avail = s->len - wpos;
  int to_copy = (wlen < avail) ? wlen : avail;
  memcpy(dst, &s->pcm[wpos], (size_t)to_copy * sizeof(int16_t));
  if (to_copy < wlen) {
    if (s->loop_len > 0) {
      int loop_start = s->len - s->loop_len;
      int pos = loop_start;
      for (int i = to_copy; i < wlen; i++) {
        dst[i] = s->pcm[pos++];
        if (pos >= s->len)
          pos = loop_start;
      }
    } else {
      memset(&dst[to_copy], 0, (size_t)(wlen - to_copy) * sizeof(int16_t));
    }
  }
  data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
}

static void NoiseWaveformRead(void *ctx, samplebuffer_t *sbuf, int wpos, int wlen, bool seeking) {
  (void)ctx;
  (void)seeking;
  int16_t *dst = (int16_t *)CachedAddr(samplebuffer_append(sbuf, wlen));
  int pos = wpos % kNoisePcmLen;
  if (pos < 0)
    pos += kNoisePcmLen;
  int rem = wlen;
  int off = 0;
  while (rem > 0) {
    int chunk = kNoisePcmLen - pos;
    if (chunk > rem)
      chunk = rem;
    memcpy(&dst[off], &s_noise_pcm[pos], (size_t)chunk * sizeof(int16_t));
    off += chunk;
    rem -= chunk;
    pos = 0;
  }
  data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
}

static void FlushBrrCache(void) {
  for (int ch = 0; ch < 8; ch++) {
    mixer_ch_stop(ch);
    s_ch_active[ch] = false;
    s_ch_noise[ch] = false;
  }
  for (int i = 0; i < kMaxBrrSamples; i++) {
    if (s_brr_cache[i].pcm) {
      free(s_brr_cache[i].pcm);
      s_brr_cache[i].pcm = NULL;
    }
    s_brr_cache[i].len = 0;
    s_brr_cache[i].gen = 0;
  }
}

static BrrSample *GetOrDecodeBrr(Dsp *dsp, uint8_t srcn, uint32_t gen) {
  if (srcn >= kMaxBrrSamples)
    return NULL;
  const uint8_t *aram = dsp->apu_ram;
  uint16_t ptr = (uint16_t)(dsp->dirPage + 4 * srcn);
  uint16_t start_adr = aram[ptr] | (aram[(ptr + 1) & 0xffff] << 8);
  uint16_t loop_adr = aram[(ptr + 2) & 0xffff] | (aram[(ptr + 3) & 0xffff] << 8);

  BrrSample *s = &s_brr_cache[srcn];
  if (s->pcm && s->gen == gen && s->start_adr == start_adr && s->loop_adr == loop_adr)
    return s;

  if (s->pcm) {
    free(s->pcm);
    s->pcm = NULL;
  }

  // Pass 1: count BRR blocks and locate loop block.
  uint16_t adr = start_adr;
  int num_blocks = 0;
  int loop_block = -1;
  uint8_t last_header = 0;
  while (num_blocks < kMaxBrrBlocks) {
    if (adr == loop_adr && loop_block < 0)
      loop_block = num_blocks;
    uint8_t header = aram[adr];
    last_header = header;
    adr = (uint16_t)(adr + 9);
    num_blocks++;
    if (header & 1)
      break;
  }

  int len = num_blocks * 16;
  if (len <= 0)
    return NULL;

  int16_t *pcm = (int16_t *)malloc((size_t)len * sizeof(int16_t));
  if (!pcm)
    return NULL;

  // Pass 2: decode SNES BRR blocks into 16-bit signed PCM.
  adr = start_adr;
  int old = 0, older = 0;
  int16_t *out = pcm;
  for (int blk = 0; blk < num_blocks; blk++) {
    uint8_t header = aram[adr++];
    int shift = header >> 4;
    int filter = (header & 0xc) >> 2;
    uint8_t cur_byte = 0;
    for (int i = 0; i < 16; i++) {
      int v;
      if (i & 1) {
        v = cur_byte & 0xf;
      } else {
        cur_byte = aram[adr++];
        v = cur_byte >> 4;
      }
      if (v > 7)
        v -= 16;
      if (shift <= 0xc)
        v = (v << shift) >> 1;
      else
        v = (v >> 3) << 12;

      switch (filter) {
        case 1: v += old + (-old >> 4); break;
        case 2: v += 2 * old + ((3 * -old) >> 5) - older + (older >> 4); break;
        case 3: v += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4); break;
      }
      if (v < -0x8000) v = -0x8000;
      else if (v > 0x7fff) v = 0x7fff;
      v = ((int16_t)((v & 0x7fff) << 1)) >> 1;
      older = old;
      old = v;
      // Scale 15-bit S-DSP sample (-16384..+16383) to full 16-bit PCM (-32768..+32766).
      *out++ = (int16_t)(v << 1);
    }
  }

  int loop_len = 0;
  if ((last_header & 3) == 3) {
    if (loop_block >= 0 && loop_block < num_blocks)
      loop_len = (num_blocks - loop_block) * 16;
    else
      loop_len = len;
  }

  s->pcm = pcm;
  s->len = len;
  s->loop_len = loop_len;
  s->start_adr = start_adr;
  s->loop_adr = loop_adr;
  s->gen = gen;

  memset(&s->wave, 0, sizeof(s->wave));
  s->wave.name = "brr";
  s->wave.bits = 16;
  s->wave.channels = 1;
  s->wave.frequency = (float)kN64AudioFreq;
  s->wave.len = len;
  s->wave.loop_len = loop_len;
  s->wave.read = BrrWaveformRead;
  s->wave.ctx = s;
  return s;
}

static void StepChannelGainOnce(DspChannel *c) {
  switch (c->adsrState) {
    case 0: {  // attack
      uint16_t rate = c->adsrRates[0];
      c->gain += (rate == 1) ? 1024 : 32;
      if (c->gain >= 0x7e0)
        c->adsrState = 1;
      if (c->gain > 0x7ff)
        c->gain = 0x7ff;
      break;
    }
    case 1: {  // decay
      c->gain -= ((c->gain - 1) >> 8) + 1;
      if (c->gain < c->sustainLevel)
        c->adsrState = 2;
      break;
    }
    case 2: {  // sustain
      c->gain -= ((c->gain - 1) >> 8) + 1;
      break;
    }
    case 3: {  // gain
      switch (c->gainMode) {
        case 0:
          c->gain -= 32;
          if (c->gain > 0x7ff) c->gain = 0;
          break;
        case 1:
          c->gain -= ((c->gain - 1) >> 8) + 1;
          break;
        case 2:
          c->gain += 32;
          if (c->gain > 0x7ff) c->gain = 0;
          break;
        case 3:
          c->gain += (c->gain < 0x600) ? 32 : 8;
          if (c->gain > 0x7ff) c->gain = 0;
          break;
      }
      break;
    }
    case 4: {  // release
      c->gain -= 8;
      if (c->gain > 0x7ff)
        c->gain = 0;
      break;
    }
  }
}

static void StepChannelEnvelope64(DspChannel *c) {
  if (c->adsrState == 4) {
    if (c->gain <= 512)
      c->gain = 0;
    else
      c->gain -= 512;
    return;
  }
  if (c->useGain && c->directGain) {
    c->gain = c->gainValue;
    return;
  }
  int rem = 64;
  while (rem > 0) {
    if (c->adsrState == 4) {
      int dec = rem * 8;
      c->gain = (c->gain <= dec) ? 0 : (uint16_t)(c->gain - dec);
      return;
    }
    uint16_t rate = c->adsrRates[c->adsrState];
    if (rate == 0)
      return;
    int need = (int)rate - (int)c->rateCounter;
    if (need <= 0)
      need = 1;
    if (rem < need) {
      c->rateCounter += (uint16_t)rem;
      return;
    }
    rem -= need;
    c->rateCounter = 0;
    StepChannelGainOnce(c);
  }
}

static int OnSpcTick(void *ctx) {
  (void)ctx;
  SpcPlayer *p = g_zenv.player;
  if (!p || !p->dsp)
    return 64;
  Dsp *dsp = p->dsp;

  s_samples_since_pop += 64;
  if (s_samples_since_pop >= 534) {
    s_samples_since_pop -= 534;
    ZeldaPopApuStatePublic();
    ZeldaDiscardUnusedAudioFrames();
  }

  if (p->upload_gen != s_last_upload_gen) {
    FlushBrrCache();
    s_last_upload_gen = p->upload_gen;
  }

  SpcPlayer_Step64(p);

  uint8_t kon = dsp->keyOnPending;
  dsp->keyOnPending = 0;

  if (dsp->reset) {
    for (int ch = 0; ch < 8; ch++) {
      dsp->channel[ch].adsrState = 4;
      dsp->channel[ch].gain = 0;
      if (s_ch_active[ch]) {
        mixer_ch_stop(ch);
        s_ch_active[ch] = false;
      }
    }
    return 64;
  }

  float mvolL = dsp->mute ? 0.0f : fabsf((float)dsp->masterVolumeL) * (1.0f / 128.0f);
  float mvolR = dsp->mute ? 0.0f : fabsf((float)dsp->masterVolumeR) * (1.0f / 128.0f);

  for (int ch = 0; ch < 8; ch++) {
    DspChannel *c = &dsp->channel[ch];

    if (kon & (1u << ch)) {
      c->rateCounter = 0;
      if (c->useNoise) {
        mixer_ch_play(ch, &s_noise_wave);
        s_ch_noise[ch] = true;
        s_ch_active[ch] = true;
      } else {
        BrrSample *samp = GetOrDecodeBrr(dsp, c->srcn, p->upload_gen);
        if (samp && samp->len > 0) {
          mixer_ch_play(ch, &samp->wave);
          s_ch_active[ch] = true;
        } else {
          mixer_ch_stop(ch);
          s_ch_active[ch] = false;
        }
        s_ch_noise[ch] = false;
      }
    } else if (s_ch_active[ch] && s_ch_noise[ch] != c->useNoise) {
      if (c->useNoise) {
        mixer_ch_play(ch, &s_noise_wave);
        s_ch_noise[ch] = true;
      } else {
        BrrSample *samp = GetOrDecodeBrr(dsp, c->srcn, p->upload_gen);
        if (samp && samp->len > 0) {
          mixer_ch_play(ch, &samp->wave);
        } else {
          mixer_ch_stop(ch);
          s_ch_active[ch] = false;
        }
        s_ch_noise[ch] = false;
      }
    }

    StepChannelEnvelope64(c);

    if (s_ch_active[ch] && ((c->adsrState == 4 && c->gain == 0) || !mixer_ch_playing(ch))) {
      mixer_ch_stop(ch);
      s_ch_active[ch] = false;
      c->gain = 0;
      dsp->ram[(ch << 4) | 8] = 0;
      dsp->ram[(ch << 4) | 9] = 0;
      continue;
    }

    dsp->ram[(ch << 4) | 8] = (uint8_t)(c->gain >> 4);

    if (s_ch_active[ch]) {
      float freq;
      if (c->useNoise) {
        freq = dsp->noiseRate ? ((float)kN64AudioFreq / (float)dsp->noiseRate) : 1.0f;
      } else {
        freq = (float)c->pitch * ((float)kN64AudioFreq / 4096.0f);
      }
      if (freq < 1.0f) freq = 1.0f;
      else if (freq > 128000.0f) freq = 128000.0f;
      mixer_ch_set_freq(ch, freq);

      float env = (float)c->gain * (1.0f / 2048.0f);
      float vl = fabsf((float)c->volumeL) * (1.0f / 128.0f) * env * mvolL;
      float vr = fabsf((float)c->volumeR) * (1.0f / 128.0f) * env * mvolR;
      if (vl > 1.0f) vl = 1.0f;
      if (vr > 1.0f) vr = 1.0f;
      mixer_ch_set_vol(ch, vl, vr);
    }
  }

  return 64;
}

void N64Audio_Init(void) {
  // Generate 15-bit SNES LFSR noise table once.
  int16_t ns = -0x4000;
  for (int i = 0; i < kNoisePcmLen; i++) {
    int bit = (ns & 1) ^ ((ns >> 1) & 1);
    ns = ((ns >> 1) & 0x3fff) | (bit << 14);
    ns = ((int16_t)((ns & 0x7fff) << 1)) >> 1;
    s_noise_pcm[i] = (int16_t)(ns << 1);
  }
  memset(&s_noise_wave, 0, sizeof(s_noise_wave));
  s_noise_wave.name = "noise";
  s_noise_wave.bits = 16;
  s_noise_wave.channels = 1;
  s_noise_wave.frequency = (float)kN64AudioFreq;
  s_noise_wave.len = kNoisePcmLen;
  s_noise_wave.loop_len = kNoisePcmLen;
  s_noise_wave.read = NoiseWaveformRead;

  audio_init(kN64AudioFreq, kN64AudioBuffers);
  rspq_init();
  mixer_init(8);
  for (int ch = 0; ch < 8; ch++) {
    mixer_ch_set_limits(ch, 16, 128000.0f, 0);
  }
  s_last_upload_gen = g_zenv.player ? g_zenv.player->upload_gen : 0;
  s_samples_since_pop = 534;  // pop immediately on first tick
  mixer_add_event(64, OnSpcTick, NULL);
}

void N64Audio_Update(void) {
  while (audio_can_write()) {
    short *buf = audio_write_begin();
    mixer_poll(buf, audio_get_buffer_length());
    audio_write_end();
  }
}
