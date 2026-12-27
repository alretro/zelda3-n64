#include "n64_audio.h"

#include <math.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/audio.h"
#include "src/zelda_rtl.h"
#include "src/spc_player.h"
#include "snes/dsp.h"

// Native SNES S-DSP output rate: 32 kHz stereo, mixed on the N64 RSP via libdragon mixer.
// Each of the 8 voices decodes BRR blocks on-the-fly directly from SPC ARAM so the
// 2-tap IIR filter state (old, older) carries across loop boundaries identically to SNES
// hardware (critical for self-modulating BRR samples like srcn=0 in the save-select SFX
// and srcn=5).
enum {
  kN64AudioFreq = 32000,
  kN64AudioBuffers = 4,
  kNoisePcmLen = 16384,
};

typedef struct BrrVoice {
  waveform_t wave;
  int ch;
  uint16_t adr;
  uint8_t srcn;
  uint8_t prev_flags;
  int16_t old;
  int16_t older;
  int16_t blk_pcm[16];
  uint8_t blk_pos;   // 0..16; 16 = need next block
  bool ended;
} BrrVoice;

static BrrVoice s_voices[8];
static int16_t s_noise_pcm[kNoisePcmLen];
static waveform_t s_noise_wave;
static bool s_ch_active[8];
static bool s_ch_noise[8];
static int s_samples_since_pop;

// Audio runs synchronously on the main loop, so APU locks are no-ops.
void ZeldaApuLock(void) {}
void ZeldaApuUnlock(void) {}

static void DecodeNextBrrBlock(BrrVoice *v, Dsp *dsp) {
  const uint8_t *aram = dsp->apu_ram;

  // Handle end/loop flags from the previous block (matches snes/dsp.c dsp_decodeBrr).
  if (v->prev_flags == 1 || v->prev_flags == 3) {
    if (v->prev_flags == 1) {
      v->ended = true;
      dsp->channel[v->ch].adsrState = 4;
      dsp->channel[v->ch].gain = 0;
      memset(v->blk_pcm, 0, sizeof(v->blk_pcm));
      v->blk_pos = 0;
      return;
    }
    uint16_t ptr = (uint16_t)(dsp->dirPage + 4 * v->srcn);
    v->adr = (uint16_t)(aram[(ptr + 2) & 0xffff] | (aram[(ptr + 3) & 0xffff] << 8));
  }

  uint16_t adr = v->adr;
  uint8_t header = aram[adr];
  adr = (uint16_t)(adr + 1);
  v->prev_flags = header & 3;

  int shift = header >> 4;
  int filter = (header & 0xc) >> 2;
  int old = v->old;
  int older = v->older;
  uint8_t cur_byte = 0;

  for (int i = 0; i < 16; i++) {
    int s;
    if (i & 1) {
      s = cur_byte & 0xf;
    } else {
      cur_byte = aram[adr];
      adr = (uint16_t)(adr + 1);
      s = cur_byte >> 4;
    }
    if (s > 7)
      s -= 16;
    if (shift <= 0xc)
      s = (s << shift) >> 1;
    else
      s = (s >> 3) << 12;

    switch (filter) {
      case 1: s += old + (-old >> 4); break;
      case 2: s += 2 * old + ((3 * -old) >> 5) - older + (older >> 4); break;
      case 3: s += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4); break;
    }
    if (s < -0x8000) s = -0x8000;
    else if (s > 0x7fff) s = 0x7fff;
    s = ((int16_t)((s & 0x7fff) << 1)) >> 1;
    older = old;
    old = s;
    // Scale 15-bit S-DSP sample (-16384..+16383) to full 16-bit PCM (-32768..+32766).
    v->blk_pcm[i] = (int16_t)(s << 1);
  }

  v->adr = adr;
  v->old = (int16_t)old;
  v->older = (int16_t)older;
  v->blk_pos = 0;
}

static void BrrVoiceRead(void *ctx, samplebuffer_t *sbuf, int wpos, int wlen, bool seeking) {
  (void)wpos;
  (void)seeking;
  BrrVoice *v = (BrrVoice *)ctx;
  SpcPlayer *p = g_zenv.player;
  int16_t *dst = (int16_t *)CachedAddr(samplebuffer_append(sbuf, wlen));

  if (!p || !p->dsp || v->ended) {
    memset(dst, 0, (size_t)wlen * sizeof(int16_t));
    data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
    return;
  }

  Dsp *dsp = p->dsp;
  int out = 0;
  while (out < wlen) {
    if (v->blk_pos >= 16) {
      DecodeNextBrrBlock(v, dsp);
      if (v->ended) {
        memset(&dst[out], 0, (size_t)(wlen - out) * sizeof(int16_t));
        break;
      }
    }
    int avail = 16 - v->blk_pos;
    int take = wlen - out;
    if (take > avail)
      take = avail;
    memcpy(&dst[out], &v->blk_pcm[v->blk_pos], (size_t)take * sizeof(int16_t));
    v->blk_pos = (uint8_t)(v->blk_pos + take);
    out += take;
  }

  data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
}

static void StartBrrVoice(int ch, Dsp *dsp, uint8_t srcn) {
  BrrVoice *v = &s_voices[ch];
  const uint8_t *aram = dsp->apu_ram;
  uint16_t ptr = (uint16_t)(dsp->dirPage + 4 * srcn);

  v->ch = ch;
  v->srcn = srcn;
  v->adr = (uint16_t)(aram[ptr] | (aram[(ptr + 1) & 0xffff] << 8));
  v->prev_flags = 0;
  v->old = 0;
  v->older = 0;
  v->blk_pos = 16;
  v->ended = false;

  mixer_ch_play(ch, &v->wave);
  s_ch_active[ch] = true;
  s_ch_noise[ch] = false;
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
          if (c->gain > 0x7ff) c->gain = 0x7ff;
          break;
        case 3:
          c->gain += (c->gain < 0x600) ? 32 : 8;
          if (c->gain > 0x7ff) c->gain = 0x7ff;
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
        StartBrrVoice(ch, dsp, c->srcn);
      }
    } else if (s_ch_active[ch] && s_ch_noise[ch] != c->useNoise) {
      if (c->useNoise) {
        mixer_ch_play(ch, &s_noise_wave);
        s_ch_noise[ch] = true;
      } else {
        StartBrrVoice(ch, dsp, c->srcn);
      }
    }

    StepChannelEnvelope64(c);

    if (s_ch_active[ch] &&
        ((c->adsrState == 4 && c->gain == 0) ||
         (!s_ch_noise[ch] && s_voices[ch].ended) ||
         !mixer_ch_playing(ch))) {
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
      if (c->useNoise && dsp->noiseRate == 0)
        env = 0.0f;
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

  for (int ch = 0; ch < 8; ch++) {
    BrrVoice *v = &s_voices[ch];
    memset(v, 0, sizeof(*v));
    v->ch = ch;
    v->blk_pos = 16;
    v->wave.name = "brr";
    v->wave.bits = 16;
    v->wave.channels = 1;
    v->wave.frequency = (float)kN64AudioFreq;
    v->wave.len = WAVEFORM_UNKNOWN_LEN;
    v->wave.loop_len = 0;
    v->wave.read = BrrVoiceRead;
    v->wave.ctx = v;
  }

  audio_init(kN64AudioFreq, kN64AudioBuffers);
  rspq_init();
  mixer_init(8);
  mixer_set_vol(0.90f);
  for (int ch = 0; ch < 8; ch++) {
    mixer_ch_set_limits(ch, 16, 128000.0f, 0);
  }
  s_samples_since_pop = 534;  // pop immediately on first tick
  mixer_add_event(64, OnSpcTick, NULL);
}

void N64Audio_Update(void) {
  while (audio_can_write()) {
    int len = audio_get_buffer_length();
    short *buf = audio_write_begin();
    mixer_poll(buf, len);
    audio_write_end();
  }
}
