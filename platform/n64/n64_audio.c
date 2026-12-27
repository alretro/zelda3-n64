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
  int16_t gauss_buf[20];  // 4 overlap + 16 decoded 15-bit S-DSP samples for Gaussian path
  uint32_t pitch_ctr;     // 12-bit fractional pitch accumulator (matches snes/dsp.c)
  uint8_t blk_pos;        // 0..16; 16 = need next block
  bool use_gauss;         // low-pitch voices (< 8 kHz): exact SNES 4-point Gaussian at 32 kHz
  bool ended;
} BrrVoice;

// Exact hardware SNES S-DSP 4-point Gaussian interpolation table (from snes/dsp.c).
static const int16_t kSnesGauss[512] = {
  0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
  0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x002, 0x002, 0x002, 0x002, 0x002,
  0x002, 0x002, 0x003, 0x003, 0x003, 0x003, 0x003, 0x004, 0x004, 0x004, 0x004, 0x004, 0x005, 0x005, 0x005, 0x005,
  0x006, 0x006, 0x006, 0x006, 0x007, 0x007, 0x007, 0x008, 0x008, 0x008, 0x009, 0x009, 0x009, 0x00a, 0x00a, 0x00a,
  0x00b, 0x00b, 0x00b, 0x00c, 0x00c, 0x00d, 0x00d, 0x00e, 0x00e, 0x00f, 0x00f, 0x00f, 0x010, 0x010, 0x011, 0x011,
  0x012, 0x013, 0x013, 0x014, 0x014, 0x015, 0x015, 0x016, 0x017, 0x017, 0x018, 0x018, 0x019, 0x01a, 0x01b, 0x01b,
  0x01c, 0x01d, 0x01d, 0x01e, 0x01f, 0x020, 0x020, 0x021, 0x022, 0x023, 0x024, 0x024, 0x025, 0x026, 0x027, 0x028,
  0x029, 0x02a, 0x02b, 0x02c, 0x02d, 0x02e, 0x02f, 0x030, 0x031, 0x032, 0x033, 0x034, 0x035, 0x036, 0x037, 0x038,
  0x03a, 0x03b, 0x03c, 0x03d, 0x03e, 0x040, 0x041, 0x042, 0x043, 0x045, 0x046, 0x047, 0x049, 0x04a, 0x04c, 0x04d,
  0x04e, 0x050, 0x051, 0x053, 0x054, 0x056, 0x057, 0x059, 0x05a, 0x05c, 0x05e, 0x05f, 0x061, 0x063, 0x064, 0x066,
  0x068, 0x06a, 0x06b, 0x06d, 0x06f, 0x071, 0x073, 0x075, 0x076, 0x078, 0x07a, 0x07c, 0x07e, 0x080, 0x082, 0x084,
  0x086, 0x089, 0x08b, 0x08d, 0x08f, 0x091, 0x093, 0x096, 0x098, 0x09a, 0x09c, 0x09f, 0x0a1, 0x0a3, 0x0a6, 0x0a8,
  0x0ab, 0x0ad, 0x0af, 0x0b2, 0x0b4, 0x0b7, 0x0ba, 0x0bc, 0x0bf, 0x0c1, 0x0c4, 0x0c7, 0x0c9, 0x0cc, 0x0cf, 0x0d2,
  0x0d4, 0x0d7, 0x0da, 0x0dd, 0x0e0, 0x0e3, 0x0e6, 0x0e9, 0x0ec, 0x0ef, 0x0f2, 0x0f5, 0x0f8, 0x0fb, 0x0fe, 0x101,
  0x104, 0x107, 0x10b, 0x10e, 0x111, 0x114, 0x118, 0x11b, 0x11e, 0x122, 0x125, 0x129, 0x12c, 0x130, 0x133, 0x137,
  0x13a, 0x13e, 0x141, 0x145, 0x148, 0x14c, 0x150, 0x153, 0x157, 0x15b, 0x15f, 0x162, 0x166, 0x16a, 0x16e, 0x172,
  0x176, 0x17a, 0x17d, 0x181, 0x185, 0x189, 0x18d, 0x191, 0x195, 0x19a, 0x19e, 0x1a2, 0x1a6, 0x1aa, 0x1ae, 0x1b2,
  0x1b7, 0x1bb, 0x1bf, 0x1c3, 0x1c8, 0x1cc, 0x1d0, 0x1d5, 0x1d9, 0x1dd, 0x1e2, 0x1e6, 0x1eb, 0x1ef, 0x1f3, 0x1f8,
  0x1fc, 0x201, 0x205, 0x20a, 0x20f, 0x213, 0x218, 0x21c, 0x221, 0x226, 0x22a, 0x22f, 0x233, 0x238, 0x23d, 0x241,
  0x246, 0x24b, 0x250, 0x254, 0x259, 0x25e, 0x263, 0x267, 0x26c, 0x271, 0x276, 0x27b, 0x280, 0x284, 0x289, 0x28e,
  0x293, 0x298, 0x29d, 0x2a2, 0x2a6, 0x2ab, 0x2b0, 0x2b5, 0x2ba, 0x2bf, 0x2c4, 0x2c9, 0x2ce, 0x2d3, 0x2d8, 0x2dc,
  0x2e1, 0x2e6, 0x2eb, 0x2f0, 0x2f5, 0x2fa, 0x2ff, 0x304, 0x309, 0x30e, 0x313, 0x318, 0x31d, 0x322, 0x326, 0x32b,
  0x330, 0x335, 0x33a, 0x33f, 0x344, 0x349, 0x34e, 0x353, 0x357, 0x35c, 0x361, 0x366, 0x36b, 0x370, 0x374, 0x379,
  0x37e, 0x383, 0x388, 0x38c, 0x391, 0x396, 0x39b, 0x39f, 0x3a4, 0x3a9, 0x3ad, 0x3b2, 0x3b7, 0x3bb, 0x3c0, 0x3c5,
  0x3c9, 0x3ce, 0x3d2, 0x3d7, 0x3dc, 0x3e0, 0x3e5, 0x3e9, 0x3ee, 0x3f2, 0x3f7, 0x3fb, 0x3ff, 0x404, 0x408, 0x40d,
  0x411, 0x415, 0x41a, 0x41e, 0x422, 0x426, 0x42b, 0x42f, 0x433, 0x437, 0x43c, 0x440, 0x444, 0x448, 0x44c, 0x450,
  0x454, 0x458, 0x45c, 0x460, 0x464, 0x468, 0x46c, 0x470, 0x474, 0x478, 0x47c, 0x480, 0x484, 0x488, 0x48b, 0x48f,
  0x493, 0x497, 0x49a, 0x49e, 0x4a2, 0x4a5, 0x4a9, 0x4ad, 0x4b0, 0x4b4, 0x4b7, 0x4bb, 0x4be, 0x4c2, 0x4c5, 0x4c8,
  0x4cc, 0x4cf, 0x4d3, 0x4d6, 0x4d9, 0x4dc, 0x4e0, 0x4e3, 0x4e6, 0x4e9, 0x4ec, 0x4ef, 0x4f3, 0x4f6, 0x4f9, 0x4fc,
  0x4ff, 0x502, 0x505, 0x508, 0x50b, 0x50e, 0x511, 0x514, 0x517, 0x519, 0x51c, 0x51f, 0x522, 0x525, 0x527, 0x52a,
  0x52d, 0x52f, 0x532, 0x535, 0x537, 0x53a, 0x53c, 0x53f, 0x541, 0x544, 0x546, 0x549, 0x54b, 0x54e, 0x550, 0x552,
  0x555, 0x557, 0x559, 0x55c, 0x55e, 0x560, 0x562, 0x564, 0x567, 0x569, 0x56b, 0x56d, 0x56f, 0x571, 0x573, 0x575
};

static BrrVoice s_voices[8];
static waveform_t s_noise_wave;
static int16_t s_noise_lfsr = -0x4000;
static int s_noise_counter = 0;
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
      if (v->use_gauss) {
        v->gauss_buf[0] = v->gauss_buf[16];
        v->gauss_buf[1] = v->gauss_buf[17];
        v->gauss_buf[2] = v->gauss_buf[18];
        v->gauss_buf[3] = v->gauss_buf[19];
        memset(&v->gauss_buf[4], 0, 16 * sizeof(int16_t));
      }
      v->blk_pos = 0;
      return;
    }
    uint16_t ptr = (uint16_t)(dsp->dirPage + 4 * v->srcn);
    v->adr = (uint16_t)(aram[(ptr + 2) & 0xffff] | (aram[(ptr + 3) & 0xffff] << 8));
  }

  if (v->use_gauss) {
    v->gauss_buf[0] = v->gauss_buf[16];
    v->gauss_buf[1] = v->gauss_buf[17];
    v->gauss_buf[2] = v->gauss_buf[18];
    v->gauss_buf[3] = v->gauss_buf[19];
  }

  uint16_t adr = v->adr;
  uint8_t header = aram[adr];
  adr = (uint16_t)(adr + 1);
  v->prev_flags = header & 3;

  int shift = header >> 4;
  int filter = (header & 0xc) >> 2;
  int old = v->old;
  int older = v->older;
  const uint8_t *src_b = &aram[adr];
  adr = (uint16_t)(adr + 8);
  int16_t *dst_p = v->use_gauss ? &v->gauss_buf[4] : v->blk_pcm;
  bool shift_out = !v->use_gauss;

  // Fast 2-nibbles-per-byte BRR decode with shift & filter hoisted out of the inner loop.
  #define BRR_DECODE_STEP(raw_nib, filt_expr) do { \
    int s = (raw_nib); \
    if (s > 7) s -= 16; \
    s = (shift <= 0xc) ? ((s << shift) >> 1) : ((s >> 3) << 12); \
    filt_expr; \
    if (s < -0x8000) s = -0x8000; \
    else if (s > 0x7fff) s = 0x7fff; \
    s = ((int16_t)((s & 0x7fff) << 1)) >> 1; \
    older = old; \
    old = s; \
    *dst_p++ = shift_out ? (int16_t)(s << 1) : (int16_t)s; \
  } while (0)

  switch (filter) {
    case 0:
      for (int b = 0; b < 8; b++) {
        uint8_t cb = src_b[b];
        BRR_DECODE_STEP(cb >> 4, (void)0);
        BRR_DECODE_STEP(cb & 0xf, (void)0);
      }
      break;
    case 1:
      for (int b = 0; b < 8; b++) {
        uint8_t cb = src_b[b];
        BRR_DECODE_STEP(cb >> 4, s += old + (-old >> 4));
        BRR_DECODE_STEP(cb & 0xf, s += old + (-old >> 4));
      }
      break;
    case 2:
      for (int b = 0; b < 8; b++) {
        uint8_t cb = src_b[b];
        BRR_DECODE_STEP(cb >> 4, s += 2 * old + ((3 * -old) >> 5) - older + (older >> 4));
        BRR_DECODE_STEP(cb & 0xf, s += 2 * old + ((3 * -old) >> 5) - older + (older >> 4));
      }
      break;
    default:
      for (int b = 0; b < 8; b++) {
        uint8_t cb = src_b[b];
        BRR_DECODE_STEP(cb >> 4, s += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4));
        BRR_DECODE_STEP(cb & 0xf, s += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4));
      }
      break;
  }
  #undef BRR_DECODE_STEP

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
  if (v->use_gauss) {
    uint32_t pitch = dsp->channel[v->ch].pitch;
    uint32_t pc = v->pitch_ctr;
    for (int i = 0; i < wlen; i++) {
      pc += pitch;
      while (pc >= 0x10000u) {
        pc -= 0x10000u;
        DecodeNextBrrBlock(v, dsp);
        if (v->ended) {
          memset(&dst[i], 0, (size_t)(wlen - i) * sizeof(int16_t));
          v->pitch_ctr = pc;
          data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
          return;
        }
      }
      int idx = (int)(pc >> 12);
      int off = (int)((pc >> 4) & 0xffu);
      int32_t s = (kSnesGauss[0xff - off] * v->gauss_buf[idx]) >> 11;
      s += (kSnesGauss[0x1ff - off] * v->gauss_buf[idx + 1]) >> 11;
      s += (kSnesGauss[0x100 + off] * v->gauss_buf[idx + 2]) >> 11;
      s += (kSnesGauss[off] * v->gauss_buf[idx + 3]) >> 11;
      if (s < -0x4000) s = -0x4000;
      else if (s > 0x3fff) s = 0x3fff;
      dst[i] = (int16_t)(s << 1);
    }
    v->pitch_ctr = pc;
    data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
    return;
  }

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
  // Exact SNES 4-point Gaussian path for low-pitch noise BRR samples (< 4 kHz: Dark World
  // Death Mountain wind srcn=1, Thunder srcn=20), keeping all tonal music on the RSP.
  v->use_gauss = (dsp->channel[ch].pitch < 512) && (srcn == 1 || srcn == 20);
  if (v->use_gauss) {
    memset(v->gauss_buf, 0, sizeof(v->gauss_buf));
    v->pitch_ctr = 0;
    DecodeNextBrrBlock(v, dsp);
  }

  mixer_ch_play(ch, &v->wave);
  s_ch_active[ch] = true;
  s_ch_noise[ch] = false;
}

// Hardware-exact 32 kHz SNES S-DSP sample-and-hold 15-bit LFSR noise generator.
// Matches snes/dsp.c without low-frequency linear-interpolation distortion/warbling.
static void NoiseWaveformRead(void *ctx, samplebuffer_t *sbuf, int wpos, int wlen, bool seeking) {
  (void)ctx;
  (void)wpos;
  (void)seeking;
  int16_t *dst = (int16_t *)CachedAddr(samplebuffer_append(sbuf, wlen));
  SpcPlayer *p = g_zenv.player;
  uint16_t rate = (p && p->dsp) ? p->dsp->noiseRate : 0;
  if (rate == 0) {
    memset(dst, 0, (size_t)wlen * sizeof(int16_t));
    data_cache_hit_writeback(dst, (size_t)wlen * sizeof(int16_t));
    return;
  }

  int16_t ns = s_noise_lfsr;
  int ctr = s_noise_counter;
  int16_t sample = (int16_t)(ns << 1);
  for (int i = 0; i < wlen; i++) {
    if (ctr <= 0) {
      ctr = (int)rate;
      int bit = (ns & 1) ^ ((ns >> 1) & 1);
      ns = ((ns >> 1) & 0x3fff) | (bit << 14);
      ns = ((int16_t)((ns & 0x7fff) << 1)) >> 1;
      sample = (int16_t)(ns << 1);
    }
    dst[i] = sample;
    ctr--;
  }
  s_noise_lfsr = ns;
  s_noise_counter = ctr;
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
      if (c->useNoise || s_voices[ch].use_gauss) {
        freq = (float)kN64AudioFreq;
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
  s_noise_lfsr = -0x4000;
  s_noise_counter = 0;
  memset(&s_noise_wave, 0, sizeof(s_noise_wave));
  s_noise_wave.name = "noise";
  s_noise_wave.bits = 16;
  s_noise_wave.channels = 1;
  s_noise_wave.frequency = (float)kN64AudioFreq;
  s_noise_wave.len = WAVEFORM_UNKNOWN_LEN;
  s_noise_wave.loop_len = 0;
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
