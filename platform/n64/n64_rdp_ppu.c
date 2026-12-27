#include "n64_rdp_ppu.h"
#include "n64_map3d.h"
#include "n64_options.h"
#include "n64_c_items.h"

#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"

enum {
  kScreenW = 320,     // Full N64 1:1 framebuffer width (256px SNES centered at +32)
  kBaseX = 32,        // Left edge of centered 256px SNES screen
  kBankTiles = 64,
  kBankWidth = 128,   // 16 tiles * 8 px
  kBankHeight = 32,   // 4 tiles * 8 px
  kBankStride = 64,   // 128 px * 4 bpp / 8
  kBankBytes = 2048,  // fits in lower half of TMEM alongside 2 KB TLUT
  kNum4bppBanks = 32, // 2048 4bpp tiles = 64 KB VRAM
  kNum2bppBanks = 16, // 1024 2bpp tiles = 16 KB VRAM window for BG3
  kMaxBands = 32,
  kMaxTileDraws = 1536,
};

// Active horizontal visible span inside the 320x224 framebuffer for this frame.
static int s_vis_x0 = kBaseX;
static int s_vis_x1 = kBaseX + 256;

static inline int MapWinEdgeX(int e) {
  if (e <= 0) return s_vis_x0;
  if (e >= 256) return s_vis_x1;
  return kBaseX + e;
}

static const uint8_t kSpriteSizes[8][2] = {
  {8, 16}, {8, 32}, {8, 64}, {16, 32},
  {16, 64}, {32, 64}, {16, 32}, {16, 32},
};

// Planar byte -> 8 big-endian CI4 nibbles (bit 7 -> high nibble of byte 0).
static uint32_t s_plane_to_nibble[256];

// Decoded CI4 tile atlases (64-byte aligned for DMA/cache efficiency).
static uint8_t s_atlas_4bpp[kNum4bppBanks][kBankBytes] __attribute__((aligned(64)));
static uint8_t s_atlas_2bpp[kNum2bppBanks][kBankBytes] __attribute__((aligned(64)));

// Shadow copies of SNES VRAM to detect changed tiles without touching core src/.
static uint16_t s_vram_shadow_4bpp[0x8000] __attribute__((aligned(8)));
static uint16_t s_vram_shadow_2bpp[0x2000] __attribute__((aligned(8)));
static uint16_t s_bg3_tile_adr_cached = 0xFFFF;

// Per-frame checked tile masks (1 bit per tile) so only drawn tiles are checked against shadow VRAM.
static uint64_t s_bank4_checked_tiles[kNum4bppBanks];
static uint64_t s_bank2_checked_tiles[kNum2bppBanks];

// Per-tile "decoded at least once" masks so tiles whose VRAM is all-0x0000 or all-0xFFFF
// never falsely match an uninitialized shadow buffer.
static uint64_t s_bank4_decoded_once[kNum4bppBanks];
static uint64_t s_bank2_decoded_once[kNum2bppBanks];

// Per-tile non-empty, 100%-opaque, and solid-color bitmasks (1 bit per tile in each 64-tile bank).
static uint64_t s_bank4_nonempty[kNum4bppBanks];
static uint64_t s_bank4_opaque[kNum4bppBanks];
static uint64_t s_bank4_solid[kNum4bppBanks];
static uint64_t s_bank2_nonempty[kNum2bppBanks];


// 256-entry RGBA5551 TLUTs (16-byte aligned, triple-buffered across async RDP frames).
// Separate constant + halo buffers for dark dungeon lantern avoid intra-frame RDP races.
enum { kTlutSlots = 3 };
static uint16_t s_tlut_4bpp[kTlutSlots][256] __attribute__((aligned(16)));
static uint16_t s_tlut_4bpp_math[kTlutSlots][256] __attribute__((aligned(16)));
static uint16_t s_tlut_2bpp[kTlutSlots][128] __attribute__((aligned(16)));
static uint16_t s_tlut_lantern_out[256] __attribute__((aligned(16)));
static uint16_t s_tlut_lantern_halo[kTlutSlots][256] __attribute__((aligned(16)));
static int s_tlut_slot;
static int s_tlut_base_slot;
static int s_tlut_base_brightness = -1;
static uint16_t s_cgram_shadow[256];
static uint8_t s_bright_lut[16][32];
static int s_math_tlut_kind = 3;
static int s_loaded_tlut_kind;  // 0=none, 1=4bpp, 2=2bpp, 3=4bpp_math, 4=lantern_out, 5=lantern_halo

typedef struct SpriteCache {
  int16_t sx_base;
  int16_t sy_base;
  uint16_t oam1;
  uint8_t size;
  uint8_t pal;
  uint8_t oam_idx;  // 0..127 (lower index = in front on SNES, regardless of priority)
} SpriteCache;

static SpriteCache s_oam_prio[4][128];
static uint8_t s_oam_prio_cnt[4];

// SNES composites sprites by OAM index FIRST (lowest index wins per pixel), and only then
// compares the winning pixel's priority against BG layers. ALTTP relies on this (e.g. Link
// vs. Zelda/stunned enemies on a different floor priority). When a lower-index sprite with a
// LOWER priority overlaps a higher-index sprite, a Z-buffer pre-pass records the frontmost
// OAM index per pixel so later per-priority sprite draws reject pixels owned by a nearer sprite.
static bool s_sprite_zmode;
static surface_t s_sprite_zbuf;
static bool s_sprite_zbuf_alloc;
enum { kSpriteZBase = 0x100, kSpriteZStep = 64 };

// Per-scanline color/layer window state (captured without splitting BG bands).
typedef struct ScanlineWin {
  uint8_t w1l, w1r, w2l, w2r;
  uint8_t cw_flags;       // (windowsel >> 20) & 0xf  (Window 5: Color Window)
  uint8_t bg1_win_flags;  // windowsel & 0xf          (BG1 window flags)
  uint8_t bg2_win_flags;  // (windowsel >> 4) & 0xf   (BG2 window flags for indoor iris)
  uint8_t screenWindowed0;// ppu->screenWindowed[0]   (TMW)
  uint8_t screenWindowed1;// ppu->screenWindowed[1]   (TSW, e.g. Swamp Palace water flood)
  uint8_t clipMode;
  uint8_t preventMathMode;
} ScanlineWin;

static ScanlineWin s_scan_win[224];
static uint16_t s_scan_hscroll[224][2];  // Per-scanline BG1/BG2 hScroll for wavy HDMA effects.

// O(N) bank-binning buffers for BG tile draws.
typedef struct TileDraw {
  int16_t sx;
  int16_t sy;
  uint8_t local_t;
  uint8_t pal;
  uint8_t flip;  // bit0=hflip, bit1=vflip, bit7=solid horizontal run (dsdx=dtdy=0)
  uint8_t run;   // width in 8px tiles (1 for normal tiles, >=1 for solid runs)
} TileDraw;

static TileDraw s_draws[kMaxTileDraws];
static uint16_t s_draw_next[kMaxTileDraws];
static uint16_t s_bank_head[kNum4bppBanks];

// Scanline band snapshot (coalesces contiguous lines with identical PPU state).
typedef struct PpuBand {
  uint16_t y0, y1;  // [y0, y1)
  uint8_t mode;
  uint8_t brightness;
  bool forcedBlank;
  uint8_t screenEnabled[2];
  bool addSubscreen;
  bool subtractColor;
  bool halfColor;
  uint8_t mathEnabled;
  uint8_t preventMathMode;
  uint8_t fixedColorR, fixedColorG, fixedColorB;
  uint8_t mosaicSize;
  uint8_t mosaicEnabled;
  bool has_hscroll_wave[2];
  BgLayer bgLayer[3];
} PpuBand;

typedef struct BandCollector {
  PpuBand bands[kMaxBands];
  int count;
  bool saw_mode7;
} BandCollector;

static bool BandStateMatches(PpuBand *b, const Ppu *ppu) {
  if (b->forcedBlank != ppu->forcedBlank ||
      b->mode != ppu->mode ||
      b->brightness != ppu->brightness ||
      b->screenEnabled[0] != ppu->screenEnabled[0] ||
      b->screenEnabled[1] != ppu->screenEnabled[1] ||
      b->addSubscreen != ppu->addSubscreen ||
      b->subtractColor != ppu->subtractColor ||
      b->halfColor != ppu->halfColor ||
      b->mathEnabled != ppu->mathEnabled ||
      b->preventMathMode != ppu->preventMathMode ||
      b->fixedColorR != ppu->fixedColorR ||
      b->fixedColorG != ppu->fixedColorG ||
      b->fixedColorB != ppu->fixedColorB ||
      b->mosaicSize != ppu->mosaicSize ||
      b->mosaicEnabled != ppu->mosaicEnabled) {
    return false;
  }
  for (int i = 0; i < 3; i++) {
    // Allow BG1/BG2 hScroll to vary per scanline without splitting bands (wavy HDMA).
    if ((i == 2 && b->bgLayer[i].hScroll != ppu->bgLayer[i].hScroll) ||
        b->bgLayer[i].vScroll != ppu->bgLayer[i].vScroll ||
        b->bgLayer[i].tilemapAdr != ppu->bgLayer[i].tilemapAdr ||
        b->bgLayer[i].tileAdr != ppu->bgLayer[i].tileAdr ||
        b->bgLayer[i].tilemapWider != ppu->bgLayer[i].tilemapWider ||
        b->bgLayer[i].tilemapHigher != ppu->bgLayer[i].tilemapHigher) {
      return false;
    }
  }
  if (b->bgLayer[0].hScroll != ppu->bgLayer[0].hScroll)
    b->has_hscroll_wave[0] = true;
  if (b->bgLayer[1].hScroll != ppu->bgLayer[1].hScroll)
    b->has_hscroll_wave[1] = true;
  return true;
}

static void CollectBandsCb(Ppu *ppu, int line, void *ctx) {
  BandCollector *bc = (BandCollector *)ctx;
  if (ppu->mode == 7)
    bc->saw_mode7 = true;

  if (line >= 0 && line < 224) {
    ScanlineWin *sw = &s_scan_win[line];
    sw->w1l = ppu->window1left;
    sw->w1r = ppu->window1right;
    sw->w2l = ppu->window2left;
    sw->w2r = ppu->window2right;
    sw->cw_flags = (uint8_t)((ppu->windowsel >> 20) & 0xf);
    sw->bg1_win_flags = (uint8_t)(ppu->windowsel & 0xf);
    sw->bg2_win_flags = (uint8_t)((ppu->windowsel >> 4) & 0xf);
    sw->screenWindowed0 = ppu->screenWindowed[0];
    sw->screenWindowed1 = ppu->screenWindowed[1];
    sw->clipMode = ppu->clipMode;
    sw->preventMathMode = ppu->preventMathMode;
    s_scan_hscroll[line][0] = ppu->bgLayer[0].hScroll;
    s_scan_hscroll[line][1] = ppu->bgLayer[1].hScroll;
  }

  if (bc->count > 0 && BandStateMatches(&bc->bands[bc->count - 1], ppu)) {
    bc->bands[bc->count - 1].y1 = (uint16_t)(line + 1);
    return;
  }
  if (bc->count >= kMaxBands) {
    bc->bands[bc->count - 1].y1 = (uint16_t)(line + 1);
    return;
  }
  PpuBand *b = &bc->bands[bc->count++];
  b->y0 = (uint16_t)line;
  b->y1 = (uint16_t)(line + 1);
  b->mode = ppu->mode;
  b->brightness = ppu->brightness;
  b->forcedBlank = ppu->forcedBlank;
  b->screenEnabled[0] = ppu->screenEnabled[0];
  b->screenEnabled[1] = ppu->screenEnabled[1];
  b->addSubscreen = ppu->addSubscreen;
  b->subtractColor = ppu->subtractColor;
  b->halfColor = ppu->halfColor;
  b->mathEnabled = ppu->mathEnabled;
  b->preventMathMode = ppu->preventMathMode;
  b->fixedColorR = ppu->fixedColorR;
  b->fixedColorG = ppu->fixedColorG;
  b->fixedColorB = ppu->fixedColorB;
  b->mosaicSize = ppu->mosaicSize;
  b->mosaicEnabled = ppu->mosaicEnabled;
  b->has_hscroll_wave[0] = false;
  b->has_hscroll_wave[1] = false;
  for (int i = 0; i < 3; i++)
    b->bgLayer[i] = ppu->bgLayer[i];
}

static void EnsureBank4bppMask(Ppu *ppu, int bank, uint64_t want_mask) {
  uint64_t to_check = want_mask & ~s_bank4_checked_tiles[bank];
  if (!to_check)
    return;
  uint64_t t0 = get_ticks();
  s_bank4_checked_tiles[bank] |= to_check;

  int base_word = bank * kBankTiles * 16;
  const uint16_t *src = &ppu->vram[base_word];
  uint16_t *sh = &s_vram_shadow_4bpp[base_word];
  uint8_t *dst_bank = s_atlas_4bpp[bank];
  bool dirty = false;
  uint64_t nonempty = s_bank4_nonempty[bank];
  uint64_t opaque = s_bank4_opaque[bank];
  uint64_t solid = s_bank4_solid[bank];
  uint64_t dec_once = s_bank4_decoded_once[bank];

  while (to_check) {
    int lt = __builtin_ctzll(to_check);
    to_check &= to_check - 1;
    uint64_t lbit = 1ULL << lt;

    const uint64_t *tsrc64 = (const uint64_t *)(src + lt * 16);
    uint64_t *tsh64 = (uint64_t *)(sh + lt * 16);
    if ((dec_once & lbit) &&
        (((tsrc64[0] ^ tsh64[0]) | (tsrc64[1] ^ tsh64[1]) |
          (tsrc64[2] ^ tsh64[2]) | (tsrc64[3] ^ tsh64[3])) == 0)) {
      continue;
    }
    dec_once |= lbit;
    tsh64[0] = tsrc64[0];
    tsh64[1] = tsrc64[1];
    tsh64[2] = tsrc64[2];
    tsh64[3] = tsrc64[3];
    dirty = true;

    const uint16_t *tsrc = src + lt * 16;
    int col4 = (lt & 15) * 4;
    int ty = (lt >> 4) * 8;
    uint32_t any_px = 0;
    uint32_t all_nz = 0x11111111u;
    uint32_t solid_pat = 0;
    bool is_solid = true;
    for (int r = 0; r < 8; r++) {
      uint32_t w0 = tsrc[r];
      uint32_t w1 = tsrc[r + 8];
      uint32_t p = s_plane_to_nibble[w0 & 0xff] |
                   (s_plane_to_nibble[w0 >> 8] << 1) |
                   (s_plane_to_nibble[w1 & 0xff] << 2) |
                   (s_plane_to_nibble[w1 >> 8] << 3);
      *(uint32_t *)&dst_bank[(ty + r) * kBankStride + col4] = p;
      any_px |= p;
      all_nz &= (p | (p >> 1) | (p >> 2) | (p >> 3));
      if (r == 0) {
        uint32_t nib = p & 0xfu;
        solid_pat = nib * 0x11111111u;
        if (nib == 0 || p != solid_pat)
          is_solid = false;
      } else if (p != solid_pat) {
        is_solid = false;
      }
    }
    if (any_px)
      nonempty |= lbit;
    else
      nonempty &= ~lbit;
    if (all_nz == 0x11111111u)
      opaque |= lbit;
    else
      opaque &= ~lbit;
    if (is_solid)
      solid |= lbit;
    else
      solid &= ~lbit;
    for (int r = 0; r < 8; r++)
      data_cache_hit_writeback(&dst_bank[(ty + r) * kBankStride + col4], 4);
  }

  s_bank4_decoded_once[bank] = dec_once;
  s_bank4_nonempty[bank] = nonempty;
  s_bank4_opaque[bank] = opaque;
  s_bank4_solid[bank] = solid;
  (void)dirty;
  ppu->profBg += get_ticks() - t0;
}

static void EnsureBank2bppMask(Ppu *ppu, uint16_t tile_adr, int bank, uint64_t want_mask) {
  if (tile_adr != s_bg3_tile_adr_cached) {
    memset(s_bank2_decoded_once, 0, sizeof(s_bank2_decoded_once));
    memset(s_bank2_nonempty, 0, sizeof(s_bank2_nonempty));
    memset(s_bank2_checked_tiles, 0, sizeof(s_bank2_checked_tiles));
    s_bg3_tile_adr_cached = tile_adr;
  }
  uint64_t to_check = want_mask & ~s_bank2_checked_tiles[bank];
  if (!to_check)
    return;
  uint64_t t0 = get_ticks();
  s_bank2_checked_tiles[bank] |= to_check;

  int bank_word_off = bank * kBankTiles * 8;
  uint16_t *sh = &s_vram_shadow_2bpp[bank_word_off];
  uint8_t *dst_bank = s_atlas_2bpp[bank];
  bool dirty = false;
  uint64_t nonempty = s_bank2_nonempty[bank];
  uint64_t dec_once = s_bank2_decoded_once[bank];

  while (to_check) {
    int lt = __builtin_ctzll(to_check);
    to_check &= to_check - 1;
    uint64_t lbit = 1ULL << lt;

    int vram_off = (tile_adr + bank_word_off + lt * 8) & 0x7fff;
    const uint64_t *tsrc64 = (const uint64_t *)&ppu->vram[vram_off];
    uint64_t *tsh64 = (uint64_t *)(sh + lt * 8);
    if ((dec_once & lbit) &&
        (((tsrc64[0] ^ tsh64[0]) | (tsrc64[1] ^ tsh64[1])) == 0)) {
      continue;
    }
    dec_once |= lbit;
    tsh64[0] = tsrc64[0];
    tsh64[1] = tsrc64[1];
    dirty = true;

    const uint16_t *tsrc = &ppu->vram[vram_off];
    int col4 = (lt & 15) * 4;
    int ty = (lt >> 4) * 8;
    uint32_t any_px = 0;
    for (int r = 0; r < 8; r++) {
      uint32_t w0 = tsrc[r];
      uint32_t p = s_plane_to_nibble[w0 & 0xff] |
                   (s_plane_to_nibble[w0 >> 8] << 1);
      *(uint32_t *)&dst_bank[(ty + r) * kBankStride + col4] = p;
      any_px |= p;
    }
    if (any_px)
      nonempty |= lbit;
    else
      nonempty &= ~lbit;
    for (int r = 0; r < 8; r++)
      data_cache_hit_writeback(&dst_bank[(ty + r) * kBankStride + col4], 4);
  }

  s_bank2_decoded_once[bank] = dec_once;
  s_bank2_nonempty[bank] = nonempty;
  (void)dirty;
  ppu->profBg += get_ticks() - t0;
}

static inline uint16_t SnesColorToRgba5551(uint16_t c, uint8_t b, uint16_t alpha) {
  const uint8_t *lut = s_bright_lut[b];
  uint32_t r = lut[c & 0x1f];
  uint32_t g = lut[(c >> 5) & 0x1f];
  uint32_t bl = lut[(c >> 10) & 0x1f];
  return (uint16_t)((r << 11) | (g << 6) | (bl << 1) | alpha);
}

static void BuildTluts(const Ppu *ppu, uint8_t brightness) {
  if ((int)brightness == s_tlut_base_brightness &&
      memcmp(s_cgram_shadow, ppu->cgram, sizeof(s_cgram_shadow)) == 0) {
    return;
  }
  s_tlut_base_slot = (s_tlut_base_slot + 1) % kTlutSlots;
  memcpy(s_cgram_shadow, ppu->cgram, sizeof(s_cgram_shadow));
  s_tlut_base_brightness = (int)brightness;

  uint16_t *t4 = s_tlut_4bpp[s_tlut_base_slot];
  uint16_t *t2 = s_tlut_2bpp[s_tlut_base_slot];
  for (int i = 0; i < 256; i++) {
    uint16_t alpha = (i & 0xf) ? 1 : 0;
    t4[i] = SnesColorToRgba5551(ppu->cgram[i], brightness, alpha);
  }
  for (int pal = 0; pal < 8; pal++) {
    for (int c = 0; c < 4; c++) {
      uint16_t alpha = c ? 1 : 0;
      t2[pal * 16 + c] =
          SnesColorToRgba5551(ppu->cgram[pal * 4 + c], brightness, alpha);
    }
    for (int c = 4; c < 16; c++)
      t2[pal * 16 + c] = 0;
  }
  data_cache_hit_writeback(t4, 256 * sizeof(uint16_t));
  data_cache_hit_writeback(t2, 128 * sizeof(uint16_t));
  if (s_loaded_tlut_kind == 1 || s_loaded_tlut_kind == 2)
    s_loaded_tlut_kind = 0;
}

static void BuildMathTlut4bpp(const Ppu *ppu, const PpuBand *band) {
  uint16_t *tm = s_tlut_4bpp_math[s_tlut_slot];
  uint32_t r2 = band->fixedColorR;
  uint32_t g2 = band->fixedColorG;
  uint32_t b2 = band->fixedColorB;
  uint8_t br = band->brightness;
  bool sub = band->subtractColor;
  // When addSubscreen is true and subscreen is empty (s==0), SNES does not halve.
  bool half = band->halfColor && !band->addSubscreen;

  for (int i = 0; i < 256; i++) {
    uint16_t alpha = (i & 0xf) ? 1 : 0;
    uint16_t c = ppu->cgram[i];
    int r = c & 0x1f;
    int g = (c >> 5) & 0x1f;
    int bl = (c >> 10) & 0x1f;
    if (sub) {
      r = (r > (int)r2) ? r - (int)r2 : 0;
      g = (g > (int)g2) ? g - (int)g2 : 0;
      bl = (bl > (int)b2) ? bl - (int)b2 : 0;
    } else {
      r += (int)r2;
      g += (int)g2;
      bl += (int)b2;
    }
    if (half) {
      r >>= 1;
      g >>= 1;
      bl >>= 1;
    }
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    const uint8_t *lut = s_bright_lut[br];
    uint32_t ro = lut[r];
    uint32_t go = lut[g];
    uint32_t bo = lut[bl];
    tm[i] = (uint16_t)((ro << 11) | (go << 6) | (bo << 1) | alpha);
  }
  data_cache_hit_writeback(tm, 256 * sizeof(uint16_t));
  if (s_loaded_tlut_kind == 3)
    s_loaded_tlut_kind = 0;
}

// Build 2x-boosted TLUT for safe non-wrapping additive subscreen blending
// (e.g. rain/storm yellow lightning flashes with CGADSUB=0x32). Combined with
// RDPQ_BLENDER((IN_RGB, FOG_ALPHA, MEMORY_RGB, ONE)) at fog_alpha=120 (~0.47),
// max sum is 1.0*0.47 + 1.0 = 1.47 < 1.5, so RDP hardware clamps cleanly to 1.0
// without ever wrapping to black while approximating min(main + sub, 1.0).
static void BuildSubAdditiveTlut4bpp(const Ppu *ppu, uint8_t br) {
  uint16_t *tm = s_tlut_4bpp_math[s_tlut_slot];
  const uint8_t *lut = s_bright_lut[br];
  for (int i = 0; i < 256; i++) {
    uint16_t alpha = (i & 0xf) ? 1 : 0;
    uint16_t c = ppu->cgram[i];
    int r = (c & 0x1f) << 1;
    int g = ((c >> 5) & 0x1f) << 1;
    int bl = ((c >> 10) & 0x1f) << 1;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    uint32_t ro = lut[r];
    uint32_t go = lut[g];
    uint32_t bo = lut[bl];
    tm[i] = (uint16_t)((ro << 11) | (go << 6) | (bo << 1) | alpha);
  }
  data_cache_hit_writeback(tm, 256 * sizeof(uint16_t));
  if (s_loaded_tlut_kind == 3)
    s_loaded_tlut_kind = 0;
}

// Build outer-halo darkness-mask TLUT for subtractive subscreen (dark dungeon lantern):
// outer halo (non-zero cgram[i] > threshold) -> opaque black (alpha=1); inner circle & outside -> alpha=0.
// (Pass A uses constant s_tlut_lantern_out initialized once in N64RdpPpu_Init.)
static void BuildLanternHaloTlut4bpp(const Ppu *ppu) {
  uint16_t *th = s_tlut_lantern_halo[s_tlut_slot];
  for (int i = 0; i < 256; i++) {
    if ((i & 0xf) == 0) {
      th[i] = 0x0000;
    } else {
      uint16_t c = ppu->cgram[i];
      int sum = (c & 0x1f) + ((c >> 5) & 0x1f) + ((c >> 10) & 0x1f);
      th[i] = (sum > 6) ? 0x0001 : 0x0000;
    }
  }
  data_cache_hit_writeback(th, 256 * sizeof(uint16_t));
  if (s_loaded_tlut_kind == 5)
    s_loaded_tlut_kind = 0;
}

static inline void EnsureTlutLoaded(int kind) {
  if (s_loaded_tlut_kind == kind)
    return;
  if (kind == 1)
    rdpq_tex_upload_tlut(s_tlut_4bpp[s_tlut_base_slot], 0, 256);
  else if (kind == 2)
    rdpq_tex_upload_tlut(s_tlut_2bpp[s_tlut_base_slot], 0, 128);
  else if (kind == 3)
    rdpq_tex_upload_tlut(s_tlut_4bpp_math[s_tlut_slot], 0, 256);
  else if (kind == 4)
    rdpq_tex_upload_tlut(s_tlut_lantern_out, 0, 256);
  else
    rdpq_tex_upload_tlut(s_tlut_lantern_halo[s_tlut_slot], 0, 256);
  s_loaded_tlut_kind = kind;
}

static inline void EmitTile8x8(rdpq_tile_t tile, int sx, int sy, int u, int v, int flip) {
  int dsdx = (flip & 1) ? -1024 : 1024;
  int dtdy = (flip & 2) ? -1024 : 1024;
  int s0 = (flip & 1) ? (u + 7) : u;
  int t0 = (flip & 2) ? (v + 7) : v;
  // Fast interior path (~90% of tiles): skip all 4 screen-edge clipping checks.
  if ((unsigned)sx <= (unsigned)(kScreenW - 8) && (unsigned)sy <= (unsigned)(224 - 8)) {
    __rdpq_texture_rectangle_raw_fx(tile,
                                    (uint16_t)(sx << 2), (uint16_t)(sy << 2),
                                    (uint16_t)((sx + 8) << 2), (uint16_t)((sy + 8) << 2),
                                    (uint16_t)(s0 << 5), (uint16_t)(t0 << 5),
                                    (int16_t)dsdx, (int16_t)dtdy);
    return;
  }
  int x0 = sx, y0 = sy, x1 = sx + 8, y1 = sy + 8;
  if (x0 < 0) {
    s0 += (flip & 1) ? x0 : -x0;
    x0 = 0;
  }
  if (y0 < 0) {
    t0 += (flip & 2) ? y0 : -y0;
    y0 = 0;
  }
  if (x1 > kScreenW) x1 = kScreenW;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1) {
    __rdpq_texture_rectangle_raw_fx(tile,
                                    (uint16_t)(x0 << 2), (uint16_t)(y0 << 2),
                                    (uint16_t)(x1 << 2), (uint16_t)(y1 << 2),
                                    (uint16_t)(s0 << 5), (uint16_t)(t0 << 5),
                                    (int16_t)dsdx, (int16_t)dtdy);
  }
}

static inline void EmitSolidRun8x8(rdpq_tile_t tile, int sx, int sy, int w, int u, int v) {
  int x0 = sx, y0 = sy, x1 = sx + w, y1 = sy + 8;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > kScreenW) x1 = kScreenW;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1) {
    __rdpq_texture_rectangle_raw_fx(tile,
                                    (uint16_t)(x0 << 2), (uint16_t)(y0 << 2),
                                    (uint16_t)(x1 << 2), (uint16_t)(y1 << 2),
                                    (uint16_t)(u << 5), (uint16_t)(v << 5),
                                    0, 0);
  }
}

static inline void EmitTileMosaic8x8(rdpq_tile_t tile, int sx, int sy, int u, int v,
                                     int flip, int mosaic_size) {
  bool hflip = (flip & 1) != 0;
  bool vflip = (flip & 2) != 0;
  // Screen-aligned m x m SNES mosaic blocks: each block at (k*m, j*m) samples the
  // single pixel at its top-left corner and stretches it to m x m with dsdx=dtdy=0.
  // Clamp m=2 to 3 to keep rect count well within 60 fps while preserving 14 smooth steps (3..16).
  int m = (mosaic_size < 3) ? 3 : mosaic_size;
  int x_min = (sx < 0) ? 0 : sx;
  int x_max = (sx + 8 > kScreenW) ? kScreenW : (sx + 8);
  int y_min = (sy < 0) ? 0 : sy;
  int y_max = (sy + 8 > 224) ? 224 : (sy + 8);
  if (x_min >= x_max || y_min >= y_max)
    return;

  // Exact 16-bit fixed-point reciprocals ceil(65536 / m) for m in 3..16 (zero divisions).
  static const uint16_t kMosaicRecip[17] = {
    0, 0, 32768, 21846, 16384, 13108, 10923, 9363,
    8192, 7282, 6554, 5958, 5462, 5042, 4682, 4370, 4096,
  };
  uint32_t recip = kMosaicRecip[m];
  int bx0 = (int)((((uint32_t)(x_min + m - 1) * recip) >> 16) * (uint32_t)m);
  int by0 = (int)((((uint32_t)(y_min + m - 1) * recip) >> 16) * (uint32_t)m);

  for (int by = by0; by < y_max; by += m) {
    int y1 = by + m;
    if (y1 > 224) y1 = 224;
    int ly = by - sy;
    int t0 = v + (vflip ? (7 - ly) : ly);
    for (int bx = bx0; bx < x_max; bx += m) {
      int x1 = bx + m;
      if (x1 > kScreenW) x1 = kScreenW;
      int lx = bx - sx;
      int s0 = u + (hflip ? (7 - lx) : lx);
      __rdpq_texture_rectangle_raw_fx(tile,
                                      (uint16_t)(bx << 2), (uint16_t)(by << 2),
                                      (uint16_t)(x1 << 2), (uint16_t)(y1 << 2),
                                      (uint16_t)(s0 << 5), (uint16_t)(t0 << 5),
                                      0, 0);
    }
  }
}

static inline void EmitTileWave8x8(rdpq_tile_t tile, int sx_base, int sy, int u, int v,
                                   int flip, int base_hscroll, int layer) {
  bool hflip = (flip & 1) != 0;
  bool vflip = (flip & 2) != 0;
  int dsdx = hflip ? -1024 : 1024;
  int dtdy = vflip ? -1024 : 1024;
  // Two 4-pixel-tall horizontal slices per 8x8 tile for smooth 60 fps wavy HDMA scroll.
  for (int slice = 0; slice < 2; slice++) {
    int y0 = sy + slice * 4;
    int y1 = y0 + 4;
    int sample_y = y0 + 2;
    if (sample_y < 0) sample_y = 0;
    if (sample_y > 223) sample_y = 223;
    int dx_wave = base_hscroll - (int)s_scan_hscroll[sample_y][layer];
    int x0 = sx_base + dx_wave;
    int x1 = x0 + 8;
    int s0 = hflip ? (u + 7) : u;
    int t0 = vflip ? (v + 7 - slice * 4) : (v + slice * 4);
    if (x0 < 0) {
      s0 += hflip ? x0 : -x0;
      x0 = 0;
    }
    if (y0 < 0) {
      t0 += vflip ? y0 : -y0;
      y0 = 0;
    }
    if (x1 > kScreenW) x1 = kScreenW;
    if (y1 > 224) y1 = 224;
    if (x0 < x1 && y0 < y1) {
      __rdpq_texture_rectangle_raw_fx(tile,
                                      (uint16_t)(x0 << 2), (uint16_t)(y0 << 2),
                                      (uint16_t)(x1 << 2), (uint16_t)(y1 << 2),
                                      (uint16_t)(s0 << 5), (uint16_t)(t0 << 5),
                                      (int16_t)dsdx, (int16_t)dtdy);
    }
  }
}

static bool s_skip_empty_tiles = true;
// 0=all, 1=non-math (pal<12), 2=all math (pal>=12), 3=pal 13 (SP5F), 4=math other (12,14,15)
static int s_sprite_pal_filter = 0;
static bool s_sprites_sub_blend = false;
static bool s_sprites_sub_half = false;
static uint8_t s_sprites_sp5_alpha = 0;

static bool s_bg1_culls_bg2 = false;

// Per-band cached single-pass BG scans: each layer's tilemap is walked ONCE per band,
// binning prio-0 and prio-1 tiles into separate per-bank lists that are reused by every
// pass of that band (prio 0, prio 1, subscreen/windowed passes, deferred HUD).
enum { kLayerPoolSize = 1536 };
typedef struct BgScanCache {
  uint32_t gen;                            // band generation this scan belongs to
  bool culled;                             // BG2 scan used BG1 occlusion culling
  uint32_t bank_used[2];                   // per prio
  uint8_t pal_used[2][kNum4bppBanks];      // per prio, per bank
  uint16_t bank_head[2][kNum4bppBanks];    // per prio, per bank
} BgScanCache;
static BgScanCache s_bg_scan[3];
static TileDraw s_layer_draws[3][kLayerPoolSize];
static uint16_t s_layer_next[3][kLayerPoolSize];
static uint32_t s_scan_gen = 1;

// BG1 per-cell occlusion grid built during BG1's scan (bit0 = opaque prio-0 tile,
// bit1 = opaque prio-1 tile). Valid for BG2 culling when s_bg1_cover_gen == s_scan_gen.
enum { kCoverRows = 32, kCoverCols = 48 };
static uint8_t s_bg1_cover[kCoverRows][kCoverCols];
static uint32_t s_bg1_cover_gen;
static int s_bg1_cover_tx0, s_bg1_cover_ty0;

static void ScanBgLayer(Ppu *ppu, const PpuBand *band, int layer, bool is_2bpp, bool cull) {
  BgScanCache *sc = &s_bg_scan[layer];
  TileDraw *pool = s_layer_draws[layer];
  uint16_t *next = s_layer_next[layer];
  sc->gen = s_scan_gen;
  sc->culled = cull;
  if (is_2bpp)
    EnsureBank2bppMask(ppu, band->bgLayer[layer].tileAdr, 0, 0);  // resets cache on tileAdr change
  sc->bank_used[0] = sc->bank_used[1] = 0;
  memset(sc->bank_head, 0xff, sizeof(sc->bank_head));
  memset(sc->pal_used, 0, sizeof(sc->pal_used));

  const BgLayer *bgl = &band->bgLayer[layer];
  int hscroll = bgl->hScroll;
  int vscroll = bgl->vScroll;
  bool hwave = (layer < 2) && band->has_hscroll_wave[layer];
  int mosaic_sz = (band->mosaicSize > 1 && (band->mosaicEnabled & (1 << layer)))
                      ? band->mosaicSize : 0;
  bool can_coalesce = !is_2bpp && !hwave && !mosaic_sz;

  // SNES scanline y (1..224) maps to framebuffer row (y - 1), and PpuDrawBackground_*
  // samples at (y + vscroll) = (fb_row + 1 + vscroll).
  int start_vy = band->y0 + 1 + vscroll;
  int end_vy = band->y1 + 1 + vscroll;
  int first_ty = start_vy >> 3;
  int last_ty = (end_vy - 1) >> 3;
  int min_hs = hscroll, max_hs = hscroll;
  if (hwave) {
    for (int y = band->y0; y < band->y1; y++) {
      int hs = s_scan_hscroll[y][layer];
      if (hs < min_hs) min_hs = hs;
      if (hs > max_hs) max_hs = hs;
    }
  }
  int exL = is_2bpp ? 0 : ppu->extraLeftCur;
  int exR = is_2bpp ? 0 : ppu->extraRightCur;
  int first_tx = (min_hs - exL) >> 3;
  int last_tx = (max_hs + 255 + exR) >> 3;

  bool build_cover = (layer == 0 && !is_2bpp);
  if (build_cover) {
    if (last_tx - first_tx + 1 <= kCoverCols && last_ty - first_ty + 1 <= kCoverRows) {
      s_bg1_cover_gen = s_scan_gen;
      s_bg1_cover_tx0 = first_tx;
      s_bg1_cover_ty0 = first_ty;
    } else {
      s_bg1_cover_gen = 0;
      build_cover = false;
    }
  }

  int cover_dx = first_tx - s_bg1_cover_tx0;
  int cover_dy = first_ty - s_bg1_cover_ty0;
  uint32_t tile_base_4bpp = (uint32_t)bgl->tileAdr >> 4;
  int draw_cnt = 0;

  for (int ty = first_ty; ty <= last_ty; ty++) {
    int sy = (ty << 3) - vscroll - 1;
    int map_y = ty & 63;
    int sc_offs = bgl->tilemapAdr + ((map_y & 31) << 5);
    if ((map_y & 32) && bgl->tilemapHigher)
      sc_offs += bgl->tilemapWider ? 0x800 : 0x400;
    // Tilemap pages are 0x400-word aligned, so each 32-entry row never wraps mid-row.
    const uint16_t *row_pages[2] = {
      &ppu->vram[sc_offs & 0x7fff],
      &ppu->vram[(sc_offs + (bgl->tilemapWider ? 0x400 : 0)) & 0x7fff],
    };
    const uint8_t *cover_row = NULL;
    uint8_t *cover_out = NULL;
    if (cull) {
      int cy = ty - first_ty + cover_dy;
      if (cy >= 0 && cy < kCoverRows)
        cover_row = s_bg1_cover[cy];
    }
    if (build_cover)
      cover_out = s_bg1_cover[ty - first_ty];

    int prev_solid_draw = -1;
    uint32_t prev_solid_key = 0;
    int sx = kBaseX + (first_tx << 3) - hscroll;

    for (int tx = first_tx; tx <= last_tx; tx++, sx += 8) {
      int map_x = tx & 63;
      uint16_t tile = row_pages[map_x >> 5][map_x & 31];
      int pbit = (tile >> 13) & 1;

      uint32_t t_idx = is_2bpp
                           ? (uint32_t)(tile & 0x3ff)
                           : ((tile_base_4bpp + (tile & 0x3ff)) & 0x7ff);
      int bank = (int)(t_idx >> 6);
      uint8_t lt = (uint8_t)(t_idx & 63);
      uint64_t lbit = 1ULL << lt;

      // Lazily verify/decode each unique tile once per frame so blank tiles are skipped
      // upfront and solid-color tiles coalesce into wide horizontal runs.
      bool nonempty;
      if (is_2bpp) {
        if (!(s_bank2_checked_tiles[bank] & lbit))
          EnsureBank2bppMask(ppu, bgl->tileAdr, bank, lbit);
        nonempty = (s_bank2_nonempty[bank] & lbit) != 0;
      } else {
        if (!(s_bank4_checked_tiles[bank] & lbit))
          EnsureBank4bppMask(ppu, bank, lbit);
        nonempty = (s_bank4_nonempty[bank] & lbit) != 0;
        if (cover_out)
          cover_out[tx - first_tx] =
              (s_bank4_opaque[bank] & lbit) ? (uint8_t)(pbit ? 2 : 1) : 0;
      }
      if (s_skip_empty_tiles && !nonempty) {
        prev_solid_draw = -1;
        continue;
      }

      // Skip BG2 tiles completely covered by a 100%-opaque BG1 tile at the same cell
      // (BG2 prio 0 is under any BG1 tile; BG2 prio 1 is only under BG1 prio 1).
      if (cover_row) {
        int cx = tx - first_tx + cover_dx;
        if (cx >= 0 && cx < kCoverCols) {
          uint8_t cv = cover_row[cx];
          if (pbit ? (cv & 2) : (cv & 3)) {
            prev_solid_draw = -1;
            continue;
          }
        }
      }

      uint8_t pal = (uint8_t)((tile >> 10) & 7);
      if (can_coalesce && (s_bank4_solid[bank] & lbit)) {
        uint32_t key = (t_idx << 4) | ((uint32_t)pal << 1) | (uint32_t)pbit;
        if (prev_solid_draw >= 0 && prev_solid_key == key && pool[prev_solid_draw].run < 255) {
          pool[prev_solid_draw].run++;
          continue;
        }
        if (draw_cnt >= kLayerPoolSize) {
          prev_solid_draw = -1;
          continue;
        }
        TileDraw *d = &pool[draw_cnt];
        d->sx = (int16_t)sx;
        d->sy = (int16_t)sy;
        d->local_t = lt;
        d->pal = pal;
        d->flip = 0x80;
        d->run = 1;
        next[draw_cnt] = sc->bank_head[pbit][bank];
        sc->bank_head[pbit][bank] = (uint16_t)draw_cnt;
        sc->bank_used[pbit] |= (1u << bank);
        sc->pal_used[pbit][bank] |= (uint8_t)(1u << pal);
        prev_solid_draw = draw_cnt;
        prev_solid_key = key;
        draw_cnt++;
        continue;
      }

      prev_solid_draw = -1;
      if (draw_cnt >= kLayerPoolSize)
        continue;
      TileDraw *d = &pool[draw_cnt];
      d->sx = (int16_t)sx;
      d->sy = (int16_t)sy;
      d->local_t = lt;
      d->pal = pal;
      d->flip = (uint8_t)(((tile >> 14) & 1) | ((tile >> 14) & 2));
      d->run = 1;
      next[draw_cnt] = sc->bank_head[pbit][bank];
      sc->bank_head[pbit][bank] = (uint16_t)draw_cnt;
      sc->bank_used[pbit] |= (1u << bank);
      sc->pal_used[pbit][bank] |= (uint8_t)(1u << pal);
      draw_cnt++;
    }
  }
}

static inline void EnsureBgScan(Ppu *ppu, const PpuBand *band, int layer, bool is_2bpp, bool cull) {
  BgScanCache *sc = &s_bg_scan[layer];
  if (sc->gen == s_scan_gen && sc->culled == cull)
    return;
  ScanBgLayer(ppu, band, layer, is_2bpp, cull);
}

static void DrawBgLayerRdp(Ppu *ppu, const PpuBand *band, int layer,
                           int prio_want, bool is_2bpp, bool use_math_tlut) {
  bool cull = false;
  if (layer == 1 && !is_2bpp && s_bg1_culls_bg2) {
    EnsureBgScan(ppu, band, 0, false, false);
    cull = (s_bg1_cover_gen == s_scan_gen);
  }
  EnsureBgScan(ppu, band, layer, is_2bpp, cull);

  const BgScanCache *sc = &s_bg_scan[layer];
  uint32_t used = sc->bank_used[prio_want];
  if (!used)
    return;

  const BgLayer *bgl = &band->bgLayer[layer];
  int hscroll = bgl->hScroll;
  bool hwave = (layer < 2) && band->has_hscroll_wave[layer];
  int mosaic_sz = (band->mosaicSize > 1 && (band->mosaicEnabled & (1 << layer)))
                      ? band->mosaicSize : 0;
  const TileDraw *pool = s_layer_draws[layer];
  const uint16_t *next = s_layer_next[layer];

  EnsureTlutLoaded(is_2bpp ? 2 : (use_math_tlut ? s_math_tlut_kind : 1));

  while (used) {
    int bank = __builtin_ctz(used);
    used &= used - 1;
    uint8_t pal_used = sc->pal_used[prio_want][bank];
    uint8_t *atlas_ptr = is_2bpp ? s_atlas_2bpp[bank] : s_atlas_4bpp[bank];

    // Upload the 64-tile bank once into TMEM, then bind TILE0..TILE5 to palettes 0..5
    // so palette switches never trigger SYNC_TILE pipeline stalls!
    surface_t surf = surface_make(atlas_ptr, FMT_CI4, kBankWidth, kBankHeight, kBankStride);
    rdpq_tex_upload(TILE0, &surf, &(rdpq_texparms_t){ .palette = 0 });
    for (int p = 1; p <= 5; p++) {
      if (pal_used & (1u << p)) {
        rdpq_set_tile((rdpq_tile_t)(TILE0 + p), FMT_CI4, 0, kBankStride,
                      &(rdpq_tileparms_t){ .palette = (uint8_t)p });
        rdpq_set_tile_size((rdpq_tile_t)(TILE0 + p), 0, 0, kBankWidth, kBankHeight);
      }
    }
    int tile6_pal = -1;

    for (int idx = sc->bank_head[prio_want][bank]; idx != 0xFFFF; idx = next[idx]) {
      const TileDraw *d = &pool[idx];
      rdpq_tile_t td;
      if (d->pal <= 5) {
        td = (rdpq_tile_t)(TILE0 + d->pal);
      } else {
        td = TILE6;
        if (d->pal != tile6_pal) {
          tile6_pal = d->pal;
          rdpq_set_tile(TILE6, FMT_CI4, 0, kBankStride,
                        &(rdpq_tileparms_t){ .palette = (uint8_t)tile6_pal });
          rdpq_set_tile_size(TILE6, 0, 0, kBankWidth, kBankHeight);
        }
      }
      int u = (d->local_t & 15) * 8;
      int v = (d->local_t >> 4) * 8;
      if (d->flip & 0x80)
        EmitSolidRun8x8(td, d->sx, d->sy, (int)d->run << 3, u, v);
      else if (mosaic_sz)
        EmitTileMosaic8x8(td, d->sx, d->sy, u, v, d->flip, mosaic_sz);
      else if (hwave)
        EmitTileWave8x8(td, d->sx, d->sy, u, v, d->flip, hscroll, layer);
      else
        EmitTile8x8(td, d->sx, d->sy, u, v, d->flip);
    }
  }
}

static void PreScanOam(const Ppu *ppu) {
  s_oam_prio_cnt[0] = s_oam_prio_cnt[1] = s_oam_prio_cnt[2] = s_oam_prio_cnt[3] = 0;
  uint8_t sz0 = kSpriteSizes[ppu->objSize][0];
  uint8_t sz1 = kSpriteSizes[ppu->objSize][1];
  int extra = ppu->extraLeftRight;
  int exL = ppu->extraLeftCur;
  int exR = ppu->extraRightCur;

  // Iterate OAM backwards so lower OAM indices draw on top of higher indices.
  for (int i = 254; i >= 0; i -= 2) {
    uint16_t oam0 = ppu->oam[i];
    int yy = oam0 >> 8;
    if (yy == 0xf0)
      continue;

    int high_oam = ppu->oam[0x100 + (i >> 4)] >> (i & 15);
    int size = (high_oam & 2) ? sz1 : sz0;

    // Handle top-of-screen wrap (e.g. yy=248 with size=16 appears at y=-8..7).
    int sy_base = yy;
    if (sy_base >= 240 && sy_base + size > 256)
      sy_base -= 256;
    if (sy_base >= 224 || sy_base + size <= 0)
      continue;

    int sx_base = (oam0 & 0xff) + ((high_oam & 1) ? 256 : 0);
    if (sx_base >= 256 + extra)
      sx_base -= 512;
    if (sx_base >= 256 + exR || sx_base + size <= -exL)
      continue;

    uint16_t oam1 = ppu->oam[i + 1];
    int prio = (oam1 >> 12) & 3;
    SpriteCache *sc = &s_oam_prio[prio][s_oam_prio_cnt[prio]++];
    sc->sx_base = (int16_t)sx_base;
    sc->sy_base = (int16_t)sy_base;
    sc->oam1 = oam1;
    sc->size = (uint8_t)size;
    sc->pal = (uint8_t)(8 + ((oam1 >> 9) & 7));
    sc->oam_idx = (uint8_t)(i >> 1);
  }

  // Detect any overlap where a lower-OAM-index sprite has a lower priority than a
  // higher-index sprite (the only case where per-priority drawing differs from SNES).
  s_sprite_zmode = false;
  for (int pa = 0; pa < 3 && !s_sprite_zmode; pa++) {
    for (int ia = 0; ia < s_oam_prio_cnt[pa] && !s_sprite_zmode; ia++) {
      const SpriteCache *a = &s_oam_prio[pa][ia];
      for (int pb = pa + 1; pb < 4 && !s_sprite_zmode; pb++) {
        for (int ib = 0; ib < s_oam_prio_cnt[pb]; ib++) {
          const SpriteCache *b = &s_oam_prio[pb][ib];
          if (b->oam_idx > a->oam_idx &&
              a->sx_base < b->sx_base + b->size && b->sx_base < a->sx_base + a->size &&
              a->sy_base < b->sy_base + b->size && b->sy_base < a->sy_base + a->size) {
            s_sprite_zmode = true;
            break;
          }
        }
      }
    }
  }
}

static void EmitSpriteTiles(Ppu *ppu, const SpriteCache *sc, int y0, int y1,
                            int *cur_bank, uint8_t *bound_pal_mask) {
  uint16_t oam1 = sc->oam1;
  int pal = sc->pal;
  int obj_adr = (oam1 & 0x100) ? ppu->objTileAdr2 : ppu->objTileAdr1;
  bool hflip = (oam1 & 0x4000) != 0;
  bool vflip = (oam1 & 0x8000) != 0;
  int flip = (hflip ? 1 : 0) | (vflip ? 2 : 0);
  int base_row = (oam1 & 0xff) >> 4;
  int base_col = oam1 & 0xf;
  int tiles_n = sc->size >> 3;
  int sx_base = sc->sx_base;
  int sy_base = sc->sy_base;
  int p_slot = pal - 8;
  rdpq_tile_t td = (rdpq_tile_t)(TILE0 + p_slot);

  for (int cy = 0; cy < tiles_n; cy++) {
    int sy = sy_base + cy * 8;
    if (sy >= y1 || sy + 8 <= y0)
      continue;
    int ty = vflip ? (tiles_n - 1 - cy) : cy;
    int row_hi = ((base_row + ty) & 0xf) << 4;

    for (int cx = 0; cx < tiles_n; cx++) {
      int sx = kBaseX + sx_base + cx * 8;
      if (sx >= s_vis_x1 || sx + 8 <= s_vis_x0)
        continue;
      int tx = hflip ? (tiles_n - 1 - cx) : cx;
      int used_tile = row_hi | ((base_col + tx) & 0xf);
      int t_idx = ((obj_adr + used_tile * 16) & 0x7fff) >> 4;
      int bank = t_idx >> 6;
      int lt = t_idx & 63;

      EnsureBank4bppMask(ppu, bank, 1ULL << lt);
      if (!(s_bank4_nonempty[bank] & (1ULL << lt)))
        continue;

      if (bank != *cur_bank) {
        surface_t surf = surface_make(s_atlas_4bpp[bank], FMT_CI4,
                                      kBankWidth, kBankHeight, kBankStride);
        rdpq_tex_upload(TILE0, &surf, &(rdpq_texparms_t){ .palette = 8 });
        *cur_bank = bank;
        *bound_pal_mask = 1u;
      }
      if (!(*bound_pal_mask & (1u << p_slot))) {
        rdpq_set_tile(td, FMT_CI4, 0, kBankStride,
                      &(rdpq_tileparms_t){ .palette = (uint8_t)pal });
        rdpq_set_tile_size(td, 0, 0, kBankWidth, kBankHeight);
        *bound_pal_mask |= (uint8_t)(1u << p_slot);
      }

      EmitTile8x8(td, sx, sy, (lt & 15) * 8, (lt >> 4) * 8, flip);
    }
  }
}

// Z pre-pass: write each visible sprite's OAM-index depth (alpha-tested, color unchanged).
static void DrawSpriteZPrepass(Ppu *ppu) {
  rdpq_set_scissor(s_vis_x0, 0, s_vis_x1, 224);
  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);
  rdpq_mode_blender(RDPQ_BLENDER((MEMORY_RGB, ZERO, MEMORY_RGB, ONE)));
  rdpq_mode_zbuf(true, true);
  rdpq_mode_zoverride(true, 0, 0);
  EnsureTlutLoaded(1);
  int cur_bank = -1;
  uint8_t bound_pal_mask = 0;
  for (int p = 0; p < 4; p++) {
    for (int i = 0; i < s_oam_prio_cnt[p]; i++) {
      const SpriteCache *sc = &s_oam_prio[p][i];
      rdpq_set_prim_depth_raw((uint16_t)(kSpriteZBase + sc->oam_idx * kSpriteZStep), 0);
      EmitSpriteTiles(ppu, sc, 0, 224, &cur_bank, &bound_pal_mask);
    }
  }
  rdpq_mode_zbuf(false, false);
  rdpq_mode_zoverride(false, 0, 0);
  rdpq_mode_blender(0);
}

static void DrawSpritesRdp(Ppu *ppu, const PpuBand *band, int prio_want,
                           bool use_math_tlut) {
  int cnt = s_oam_prio_cnt[prio_want];
  if (cnt == 0)
    return;

  const SpriteCache *list = s_oam_prio[prio_want];
  int cur_bank = -1;
  uint8_t bound_pal_mask = 0;
  int cur_tlut = 0;
  bool z_on = false;

  for (int idx = 0; idx < cnt; idx++) {
    const SpriteCache *sc = &list[idx];
    int sy_base = sc->sy_base;
    int size = sc->size;
    if (sy_base >= (int)band->y1 || sy_base + size <= (int)band->y0)
      continue;

    int pal = sc->pal;
    if (s_sprite_pal_filter == 1 && pal >= 12)
      continue;
    if (s_sprite_pal_filter == 2 && pal < 12)
      continue;
    if (s_sprite_pal_filter == 3 && pal != 13)
      continue;
    if (s_sprite_pal_filter == 4 && (pal < 12 || pal == 13))
      continue;
    // On SNES, only sprite palettes 4..7 (CGRAM 0xc0..0xff, pal >= 12) participate in color math.
    int want_tlut = (use_math_tlut && pal >= 12) ? 3 : 1;
    if (want_tlut != cur_tlut) {
      EnsureTlutLoaded(want_tlut);
      cur_tlut = want_tlut;
    }

    if (s_sprite_zmode) {
      if (!z_on) {
        rdpq_mode_zbuf(true, false);
        rdpq_mode_zoverride(true, 0, 0);
        z_on = true;
      }
      // Pass only where this sprite is the frontmost (lowest OAM index) opaque sprite.
      rdpq_set_prim_depth_raw(
          (uint16_t)(kSpriteZBase + sc->oam_idx * kSpriteZStep - kSpriteZStep / 2), 0);
    }
    EmitSpriteTiles(ppu, sc, (int)band->y0, (int)band->y1, &cur_bank, &bound_pal_mask);
  }

  if (z_on) {
    rdpq_mode_zbuf(false, false);
    rdpq_mode_zoverride(false, 0, 0);
  }
}

static void DrawSpritesLayerSlot(Ppu *ppu, const PpuBand *band, int prio,
                                 uint8_t math_mask) {
  if (!s_sprites_sub_blend) {
    DrawSpritesRdp(ppu, band, prio, (math_mask & (1 << 4)) != 0);
    return;
  }

  // Sprites-only color math: draw non-math sprites (pal < 12) opaque, then
  // math sprites (pal >= 12) blended at this exact SNES priority level.
  s_sprite_pal_filter = 1;
  DrawSpritesRdp(ppu, band, prio, false);

  if (s_sprites_sub_half) {
    s_sprite_pal_filter = 2;
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
    rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
    DrawSpritesRdp(ppu, band, prio, false);
    rdpq_mode_blender(0);
  } else {
    if (s_sprites_sp5_alpha > 0) {
      s_sprite_pal_filter = 3;
      rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
      rdpq_set_fog_color(RGBA32(0, 0, 0, s_sprites_sp5_alpha));
      DrawSpritesRdp(ppu, band, prio, false);
      rdpq_mode_blender(0);
    }
    s_sprite_pal_filter = 4;
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
    rdpq_set_fog_color(RGBA32(0, 0, 0, 160));
    DrawSpritesRdp(ppu, band, prio, false);
    rdpq_mode_blender(0);
  }
  s_sprite_pal_filter = 0;
}

static void DrawScreenLayersMask(Ppu *ppu, const PpuBand *band, uint8_t en,
                                 uint8_t math_mask, bool draw_bg3_hi) {
  if (!en)
    return;
  s_bg1_culls_bg2 =
      ((en & 3) == 3) &&
      !band->has_hscroll_wave[0] && !band->has_hscroll_wave[1] &&
      !(band->mosaicSize > 1 && (band->mosaicEnabled & 3)) &&
      band->bgLayer[0].hScroll == band->bgLayer[1].hScroll &&
      band->bgLayer[0].vScroll == band->bgLayer[1].vScroll;

  // Exact back-to-front Mode 1 priority order (matches snes/ppu.c PpuDrawBackgrounds):
  //  1: BG3 prio 0,  2: Spr prio 0,  6: Spr prio 1,  7: BG2 prio 0,  8: BG1 prio 0,
  // 10: Spr prio 2, 11: BG2 prio 1, 12: BG1 prio 1, 14: Spr prio 3, 15: BG3 prio 1
  if (en & (1 << 2)) DrawBgLayerRdp(ppu, band, 2, 0, true, false);
  if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 0, math_mask);
  if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 1, math_mask);
  if (en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 0, false, (math_mask & (1 << 1)) != 0);
  if (en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 0, false, (math_mask & (1 << 0)) != 0);
  if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 2, math_mask);
  if (en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 1, false, (math_mask & (1 << 1)) != 0);
  if (en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 1, false, (math_mask & (1 << 0)) != 0);
  if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 3, math_mask);
  if (draw_bg3_hi && (en & (1 << 2))) {
    N64CItems_DrawHudFrameRdp();
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
    DrawBgLayerRdp(ppu, band, 2, 1, true, false);
  }
}

static inline void SafeFillRect(int x0, int y0, int x1, int y1);

// Fast single-scan dark-dungeon lantern mask renderer:
// Replaces 3 full-screen tilemap scans (~1,100 CI4 rects) with 1 scan, 4 solid
// outer-band fill rects, and ~100 CI4 cone tiles reused for both Pass A and Pass B.
static void DrawLanternMaskPasses(Ppu *ppu, const PpuBand *band, uint8_t ts_bg,
                                  uint8_t dark_alpha) {
  if (dark_alpha == 0 || !ts_bg)
    return;

  int layer = (ts_bg & 1) ? 0 : 1;
  const BgLayer *bgl = &band->bgLayer[layer];
  int hscroll = bgl->hScroll;
  int vscroll = bgl->vScroll;

  int start_vy = band->y0 + 1 + vscroll;
  int end_vy = band->y1 + 1 + vscroll;
  int first_ty = start_vy >> 3;
  int last_ty = (end_vy - 1) >> 3;
  int first_tx = hscroll >> 3;
  int last_tx = (hscroll + 255) >> 3;

  static uint64_t bank_tile_mask[kNum4bppBanks];
  for (int b = 0; b < kNum4bppBanks; b++) {
    s_bank_head[b] = 0xFFFF;
    bank_tile_mask[b] = 0;
  }

  uint32_t tile_base_4bpp = (uint32_t)bgl->tileAdr >> 4;
  uint32_t bank_used_mask = 0;
  int draw_cnt = 0;
  int cone_x0 = s_vis_x1, cone_y0 = (int)band->y1, cone_x1 = s_vis_x0, cone_y1 = (int)band->y0;

  // First pass: check tilemap and ensure only referenced banks are decoded,
  // binning all tiles so we can distinguish empty vs non-empty cone tiles.
  for (int ty = first_ty; ty <= last_ty; ty++) {
    int sy = (ty << 3) - vscroll - 1;
    int map_y = ty & 63;
    int sc_offs = bgl->tilemapAdr + ((map_y & 31) << 5);
    if ((map_y & 32) && bgl->tilemapHigher)
      sc_offs += bgl->tilemapWider ? 0x800 : 0x400;

    for (int tx = first_tx; tx <= last_tx; tx++) {
      int map_x = tx & 63;
      int x_page = ((map_x & 32) && bgl->tilemapWider) ? 0x400 : 0;
      uint16_t tile = ppu->vram[(sc_offs + x_page + (map_x & 31)) & 0x7fff];
      uint32_t t_idx = (tile_base_4bpp + (tile & 0x3ff)) & 0x7ff;
      int bank = (int)(t_idx >> 6);
      uint8_t lt = (uint8_t)(t_idx & 63);
      uint64_t lbit = 1ULL << lt;

      // Ensure tile is decoded so s_bank4_nonempty is accurate.
      if (!(s_bank4_checked_tiles[bank] & lbit))
        EnsureBank4bppMask(ppu, bank, lbit);
      if (!(s_bank4_nonempty[bank] & lbit))
        continue;
      if (draw_cnt >= kMaxTileDraws)
        break;

      int sx = kBaseX + (tx << 3) - hscroll;
      if (sx < cone_x0) cone_x0 = sx;
      if (sx + 8 > cone_x1) cone_x1 = sx + 8;
      if (sy < cone_y0) cone_y0 = sy;
      if (sy + 8 > cone_y1) cone_y1 = sy + 8;

      TileDraw *d = &s_draws[draw_cnt];
      d->sx = (int16_t)sx;
      d->sy = (int16_t)sy;
      d->local_t = lt;
      d->pal = (uint8_t)((tile >> 10) & 7);
      d->flip = (uint8_t)(((tile >> 14) & 1) | ((tile >> 14) & 2));
      s_draw_next[draw_cnt] = s_bank_head[bank];
      s_bank_head[bank] = (uint16_t)draw_cnt;
      bank_tile_mask[bank] |= lbit;
      bank_used_mask |= (1u << bank);
      draw_cnt++;
    }
  }

  // Configure flat black fill (opaque for dark_alpha >= 250, blended otherwise).
  if (dark_alpha >= 250) {
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  } else {
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_FLAT);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    rdpq_set_prim_color(RGBA32(0, 0, 0, dark_alpha));
  }

  // Entire screen dark (no lantern cone visible): 1 single fill rect.
  if (draw_cnt == 0) {
    SafeFillRect(s_vis_x0, band->y0, s_vis_x1, band->y1);
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
    return;
  }

  if (cone_x0 < s_vis_x0) cone_x0 = s_vis_x0;
  if (cone_x1 > s_vis_x1) cone_x1 = s_vis_x1;
  if (cone_y0 < (int)band->y0) cone_y0 = band->y0;
  if (cone_y1 > (int)band->y1) cone_y1 = band->y1;

  // Fill the 4 solid strips outside the lantern cone's bounding box.
  SafeFillRect(s_vis_x0, band->y0, s_vis_x1, cone_y0);
  SafeFillRect(s_vis_x0, cone_y1, s_vis_x1, band->y1);
  SafeFillRect(s_vis_x0, cone_y0, cone_x0, cone_y1);
  SafeFillRect(cone_x1, cone_y0, s_vis_x1, cone_y1);

  // Fill any empty corner tiles inside the cone's bounding box (coalesced by row).
  for (int ty = first_ty; ty <= last_ty; ty++) {
    int sy = (ty << 3) - vscroll - 1;
    if (sy + 8 <= cone_y0 || sy >= cone_y1)
      continue;
    int map_y = ty & 63;
    int sc_offs = bgl->tilemapAdr + ((map_y & 31) << 5);
    if ((map_y & 32) && bgl->tilemapHigher)
      sc_offs += bgl->tilemapWider ? 0x800 : 0x400;

    int run_x0 = -1;
    for (int tx = first_tx; tx <= last_tx; tx++) {
      int sx = kBaseX + (tx << 3) - hscroll;
      if (sx + 8 <= cone_x0 || sx >= cone_x1)
        continue;
      int map_x = tx & 63;
      int x_page = ((map_x & 32) && bgl->tilemapWider) ? 0x400 : 0;
      uint16_t tile = ppu->vram[(sc_offs + x_page + (map_x & 31)) & 0x7fff];
      uint32_t t_idx = (tile_base_4bpp + (tile & 0x3ff)) & 0x7ff;
      bool is_empty = !(s_bank4_nonempty[t_idx >> 6] & (1ULL << (t_idx & 63)));
      if (is_empty) {
        if (run_x0 < 0)
          run_x0 = sx;
      } else if (run_x0 >= 0) {
        SafeFillRect(run_x0, sy, sx, sy + 8);
        run_x0 = -1;
      }
    }
    if (run_x0 >= 0)
      SafeFillRect(run_x0, sy, cone_x1, sy + 8);
  }

  // Pass A (cone tiles: index 0 -> dark_alpha black) & Pass B (outer halo -> dark_alpha/2 black)
  // reusing the exact same binned non-empty cone tiles.
  BuildLanternHaloTlut4bpp(ppu);
  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);

  for (int pass = 0; pass < 2; pass++) {
    uint8_t alpha = (pass == 0) ? dark_alpha : (uint8_t)(dark_alpha >> 1);
    if (alpha == 0)
      continue;
    EnsureTlutLoaded((pass == 0) ? 4 : 5);
    if (alpha < 250) {
      rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
      rdpq_set_fog_color(RGBA32(0, 0, 0, alpha));
    } else {
      rdpq_mode_blender(0);
    }

    for (int bank = 0; bank < kNum4bppBanks; bank++) {
      if (!(bank_used_mask & (1u << bank)))
        continue;
      surface_t surf = surface_make(s_atlas_4bpp[bank], FMT_CI4, kBankWidth, kBankHeight, kBankStride);
      rdpq_tex_upload(TILE0, &surf, &(rdpq_texparms_t){ .palette = 0 });
      uint8_t pal_used = 0;
      for (int idx = s_bank_head[bank]; idx != 0xFFFF; idx = s_draw_next[idx])
        pal_used |= (uint8_t)(1u << s_draws[idx].pal);
      for (int p = 1; p <= 5; p++) {
        if (pal_used & (1u << p)) {
          rdpq_set_tile((rdpq_tile_t)(TILE0 + p), FMT_CI4, 0, kBankStride,
                        &(rdpq_tileparms_t){ .palette = (uint8_t)p });
          rdpq_set_tile_size((rdpq_tile_t)(TILE0 + p), 0, 0, kBankWidth, kBankHeight);
        }
      }
      int tile6_pal = -1;
      for (int idx = s_bank_head[bank]; idx != 0xFFFF; idx = s_draw_next[idx]) {
        const TileDraw *d = &s_draws[idx];
        rdpq_tile_t td;
        if (d->pal <= 5) {
          td = (rdpq_tile_t)(TILE0 + d->pal);
        } else {
          td = TILE6;
          if (d->pal != tile6_pal) {
            tile6_pal = d->pal;
            rdpq_set_tile(TILE6, FMT_CI4, 0, kBankStride,
                          &(rdpq_tileparms_t){ .palette = (uint8_t)tile6_pal });
            rdpq_set_tile_size(TILE6, 0, 0, kBankWidth, kBankHeight);
          }
        }
        EmitTile8x8(td, d->sx, d->sy, (d->local_t & 15) * 8, (d->local_t >> 4) * 8, d->flip);
      }
    }
  }
  rdpq_mode_blender(0);
}

static void DrawScreenLayers(Ppu *ppu, const PpuBand *band, int screen_idx,
                             uint8_t math_mask, bool draw_bg3_hi) {
  DrawScreenLayersMask(ppu, band, band->screenEnabled[screen_idx], math_mask, draw_bg3_hi);
}

// Evaluates SNES Window spans for a given 4-bit window flags nibble on a single scanline.
static int CalcWindowSpans(const ScanlineWin *sw, uint8_t flags, int16_t edges[6], uint8_t *out_bits) {
  int nr = 1;
  edges[0] = 0;
  edges[1] = 256;
  bool w1_ena = (flags & 2) && sw->w1l <= sw->w1r;
  if (w1_ena) {
    if (sw->w1l > 0) {
      edges[nr] = sw->w1l;
      edges[++nr] = 256;
    }
    if (sw->w1r + 1 < 256) {
      edges[nr] = (int16_t)(sw->w1r + 1);
      edges[++nr] = 256;
    }
  }
  bool w2_ena = (flags & 8) && sw->w2l <= sw->w2r;
  if (w2_ena) {
    int i, j;
    for (i = 0; i <= nr && sw->w2l != edges[i]; i++) {
      if (sw->w2l < edges[i]) {
        for (j = nr++; j >= i; j--) edges[j + 1] = edges[j];
        edges[i] = sw->w2l;
        break;
      }
    }
    int r2 = sw->w2r + 1;
    for (; i <= nr && r2 != edges[i]; i++) {
      if (r2 < edges[i]) {
        for (j = nr++; j >= i; j--) edges[j + 1] = edges[j];
        edges[i] = (int16_t)r2;
        break;
      }
    }
  }
  uint8_t w1_bits = 0, w2_bits = 0;
  if (w1_ena) {
    int i, j;
    for (i = 0; edges[i] != sw->w1l; i++) {}
    for (j = i; edges[j] != sw->w1r + 1; j++) {}
    w1_bits = (uint8_t)(((1u << (j - i)) - 1u) << i);
  }
  if ((flags & 3) == 3)
    w1_bits = (uint8_t)~w1_bits;
  if (w2_ena) {
    int i, j;
    for (i = 0; edges[i] != sw->w2l; i++) {}
    for (j = i; edges[j] != sw->w2r + 1; j++) {}
    w2_bits = (uint8_t)(((1u << (j - i)) - 1u) << i);
  }
  if ((flags & 12) == 12)
    w2_bits = (uint8_t)~w2_bits;
  *out_bits = (uint8_t)(w1_bits | w2_bits);
  return nr;
}

static bool BandHasColorWindowSplit(const PpuBand *band) {
  for (int y = band->y0; y < band->y1; y++) {
    const ScanlineWin *sw = &s_scan_win[y];
    if ((sw->clipMode == 1 || sw->clipMode == 2 ||
         sw->preventMathMode == 1 || sw->preventMathMode == 2) &&
        (sw->cw_flags & (2 | 8))) {
      return true;
    }
  }
  return false;
}

static inline uint8_t GetIrisLayerWinFlags(const PpuBand *band, const ScanlineWin *sw) {
  uint8_t bg_en = band->screenEnabled[0] & 3;
  if (!bg_en || (sw->screenWindowed0 & bg_en) != bg_en)
    return 0;
  uint8_t flags = (bg_en & 2) ? sw->bg2_win_flags : sw->bg1_win_flags;
  return (flags & (2 | 8)) ? flags : 0;
}

static bool BandHasLayerIrisMask(const PpuBand *band) {
  for (int y = band->y0; y < band->y1; y++) {
    if (GetIrisLayerWinFlags(band, &s_scan_win[y]) != 0)
      return true;
  }
  return false;
}

static inline void SafeFillRect(int x0, int y0, int x1, int y1) {
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > kScreenW) x1 = kScreenW;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1)
    rdpq_fill_rectangle(x0, y0, x1, y1);
}

static bool BandHasSubscreenBg1Window(const PpuBand *band) {
  if (!(band->screenEnabled[1] & 1))
    return false;
  // When a Color Window clip or layer iris is active (e.g. Lost Woods cave iris),
  // DrawColorWindowPass already masks the outside to black; don't re-draw the
  // entire BG1 subscreen once per scanline of the circular iris!
  if (BandHasColorWindowSplit(band) || BandHasLayerIrisMask(band))
    return false;
  for (int y = band->y0; y < band->y1; y++) {
    const ScanlineWin *sw = &s_scan_win[y];
    if ((sw->screenWindowed1 & 1) && (sw->bg1_win_flags & (2 | 8)))
      return true;
  }
  return false;
}

static void DrawSubscreenWindowed(Ppu *ppu, const PpuBand *band, uint8_t math_mask) {
  if (!BandHasSubscreenBg1Window(band)) {
    DrawScreenLayers(ppu, band, 1, math_mask, true);
    return;
  }
  // Swamp Palace water-gate flooding (TS=BG1, TSW=1, W12SEL=3):
  // scissor BG1 subscreen to the coalesced visible window spans.
  int y = band->y0;
  while (y < band->y1) {
    const ScanlineWin *sw = &s_scan_win[y];
    int y_end = y + 1;
    while (y_end < band->y1 &&
           s_scan_win[y_end].w1l == sw->w1l && s_scan_win[y_end].w1r == sw->w1r &&
           s_scan_win[y_end].w2l == sw->w2l && s_scan_win[y_end].w2r == sw->w2r &&
           s_scan_win[y_end].bg1_win_flags == sw->bg1_win_flags &&
           s_scan_win[y_end].screenWindowed1 == sw->screenWindowed1) {
      y_end++;
    }
    if ((sw->screenWindowed1 & 1) && (sw->bg1_win_flags & (2 | 8))) {
      int16_t edges[6];
      uint8_t bits = 0;
      int nr = CalcWindowSpans(sw, sw->bg1_win_flags, edges, &bits);
      for (int wi = 0; wi < nr; wi++) {
        // Window bit == 0 means layer is VISIBLE (bit == 1 masks it out).
        if (!(bits & (1u << wi)) && edges[wi] < edges[wi + 1]) {
          rdpq_set_scissor(MapWinEdgeX(edges[wi]), y, MapWinEdgeX(edges[wi + 1]), y_end);
          DrawScreenLayers(ppu, band, 1, math_mask, true);
        }
      }
    } else {
      rdpq_set_scissor(s_vis_x0, y, s_vis_x1, y_end);
      DrawScreenLayers(ppu, band, 1, math_mask, true);
    }
    y = y_end;
  }
  rdpq_set_scissor(s_vis_x0, band->y0, s_vis_x1, band->y1);
}

static void DrawColorWindowPass(const PpuBand *band, bool apply_tint, bool apply_layer_iris) {
  static const uint8_t kCwBitsMod[8] = {
    0x00, 0xff, 0xff, 0x00,
    0xff, 0x00, 0xff, 0x00,
  };

  // Precompute tint color for per-scanline math regions (never use RDPQ_BLENDER_ADDITIVE,
  // which wraps channels > 1.5 back to 0 on N64 RDP hardware).
  color_t tint_color = RGBA32(0, 0, 0, 0);
  if (apply_tint) {
    uint32_t r2 = band->fixedColorR;
    uint32_t g2 = band->fixedColorG;
    uint32_t b2 = band->fixedColorB;
    if (band->subtractColor) {
      uint32_t m = r2;
      if (g2 > m) m = g2;
      if (b2 > m) m = b2;
      uint8_t a = (uint8_t)((m * 220u) / 31u);
      uint8_t tr = (uint8_t)((m - r2) * 5u);
      uint8_t tg = (uint8_t)((m - g2) * 5u);
      uint8_t tb = (uint8_t)((m - b2) * 5u);
      tint_color = RGBA32(tr, tg, tb, a);
    } else if (band->halfColor && !band->addSubscreen) {
      tint_color = RGBA32((uint8_t)(r2 << 3), (uint8_t)(g2 << 3), (uint8_t)(b2 << 3), 128);
    } else {
      uint32_t m = r2;
      if (g2 > m) m = g2;
      if (b2 > m) m = b2;
      uint8_t a = (uint8_t)((m * 180u) / 31u);
      tint_color = RGBA32((uint8_t)(r2 << 3), (uint8_t)(g2 << 3), (uint8_t)(b2 << 3), a);
    }
  }

  // Pass 1: Clip-to-black spans (Color Window clipMode AND indoor layer-window iris).
  bool clip_mode_set = false;
  int y = band->y0;
  while (y < band->y1) {
    const ScanlineWin *sw = &s_scan_win[y];
    int y_end = y + 1;
    while (y_end < band->y1 && memcmp(&s_scan_win[y_end], sw, sizeof(*sw)) == 0)
      y_end++;

    if (sw->clipMode != 0) {
      int16_t edges[6];
      uint8_t bits = 0;
      int nr = CalcWindowSpans(sw, sw->cw_flags, edges, &bits);
      uint8_t clip_bits = (uint8_t)((bits & kCwBitsMod[sw->clipMode]) ^ kCwBitsMod[sw->clipMode + 4]);
      for (int wi = 0; wi < nr; wi++) {
        if (!(clip_bits & (1u << wi))) {
          if (!clip_mode_set) {
            rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
            clip_mode_set = true;
          }
          SafeFillRect(MapWinEdgeX(edges[wi]), y, MapWinEdgeX(edges[wi + 1]), y_end);
        }
      }
    }

    uint8_t iris_flags = apply_layer_iris ? GetIrisLayerWinFlags(band, sw) : 0;
    if (iris_flags != 0) {
      int16_t edges[6];
      uint8_t bits = 0;
      int nr = CalcWindowSpans(sw, iris_flags, edges, &bits);
      for (int wi = 0; wi < nr; wi++) {
        if (bits & (1u << wi)) {
          if (!clip_mode_set) {
            rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
            clip_mode_set = true;
          }
          SafeFillRect(MapWinEdgeX(edges[wi]), y, MapWinEdgeX(edges[wi + 1]), y_end);
        }
      }
    }

    y = y_end;
  }

  // Pass 2: Per-scanline fixed-color tint spans (e.g. spotlight / night blue outside window).
  if (apply_tint && tint_color.a > 0) {
    bool tint_mode_set = false;
    y = band->y0;
    while (y < band->y1) {
      const ScanlineWin *sw = &s_scan_win[y];
      int y_end = y + 1;
      while (y_end < band->y1 && memcmp(&s_scan_win[y_end], sw, sizeof(*sw)) == 0)
        y_end++;

      int16_t edges[6];
      uint8_t bits = 0;
      int nr = CalcWindowSpans(sw, sw->cw_flags, edges, &bits);
      uint8_t clip_bits = (uint8_t)((bits & kCwBitsMod[sw->clipMode]) ^ kCwBitsMod[sw->clipMode + 4]);
      uint8_t math_bits = (uint8_t)((bits & kCwBitsMod[sw->preventMathMode]) ^ kCwBitsMod[sw->preventMathMode + 4]);
      for (int wi = 0; wi < nr; wi++) {
        // Only tint unclipped spans where color math is active.
        if ((clip_bits & (1u << wi)) && (math_bits & (1u << wi))) {
          if (!tint_mode_set) {
            rdpq_set_mode_standard();
            rdpq_mode_combiner(RDPQ_COMBINER_FLAT);
            rdpq_set_prim_color(tint_color);
            rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
            tint_mode_set = true;
          }
          SafeFillRect(MapWinEdgeX(edges[wi]), y, MapWinEdgeX(edges[wi + 1]), y_end);
        }
      }
      y = y_end;
    }
  }
}

static void DrawPerfOverlayRdp(const char *text) {
  if (!text || !text[0])
    return;
  static const uint16_t kDigits[10] = {
    075557, 026227, 071747, 071717, 055711,
    074717, 074757, 071111, 075757, 075717,
  };
  int len = (int)strlen(text);
  int box_w = len * 4 + 3;
  int ox = s_vis_x0 + 8;
  rdpq_set_scissor(0, 0, kScreenW, 224);
  rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  SafeFillRect(ox, 4, ox + box_w, 11);
  rdpq_set_mode_fill(RGBA32(255, 255, 255, 255));
  for (int i = 0; i < len; i++) {
    char c = text[i];
    uint16_t bits = 0;
    if (c >= '0' && c <= '9') bits = kDigits[c - '0'];
    else if (c == 'G') bits = 074557;
    else if (c == 'A') bits = 025755;
    else if (c == 'V') bits = 055552;
    else if (c == 'S') bits = 074717;
    else if (c == 'B') bits = 065656;
    else if (c == 'P') bits = 075744;
    else if (c == ':') bits = 002020;
    else continue;

    int x0 = ox + 2 + i * 4;
    for (int row = 0; row < 5; row++) {
      uint16_t r = (bits >> ((4 - row) * 3)) & 7;
      if (!r) continue;
      if (r == 7) {
        SafeFillRect(x0, 5 + row, x0 + 3, 6 + row);
      } else if (r == 6) {
        SafeFillRect(x0, 5 + row, x0 + 2, 6 + row);
      } else if (r == 3) {
        SafeFillRect(x0 + 1, 5 + row, x0 + 3, 6 + row);
      } else {
        for (int col = 0; col < 3; col++) {
          if (r & (4 >> col))
            SafeFillRect(x0 + col, 5 + row, x0 + col + 1, 6 + row);
        }
      }
    }
  }
}

void N64RdpPpu_Init(void) {
  for (int i = 0; i < 256; i++) {
    uint32_t v = 0;
    for (int b = 0; b < 8; b++) {
      if (i & (0x80 >> b))
        v |= 1u << ((7 - b) * 4);
    }
    s_plane_to_nibble[i] = v;
  }
  memset(s_bank4_decoded_once, 0, sizeof(s_bank4_decoded_once));
  memset(s_bank2_decoded_once, 0, sizeof(s_bank2_decoded_once));
  memset(s_bank4_nonempty, 0, sizeof(s_bank4_nonempty));
  memset(s_bank4_opaque, 0, sizeof(s_bank4_opaque));
  memset(s_bank4_solid, 0, sizeof(s_bank4_solid));
  memset(s_bank2_nonempty, 0, sizeof(s_bank2_nonempty));
  for (int i = 0; i < 256; i++)
    s_tlut_lantern_out[i] = ((i & 0xf) == 0) ? 0x0001 : 0x0000;
  data_cache_hit_writeback(s_tlut_lantern_out, sizeof(s_tlut_lantern_out));
  for (int b = 0; b < 16; b++) {
    for (int c = 0; c < 32; c++)
      s_bright_lut[b][c] = (uint8_t)((c * b) / 15);
  }
  s_tlut_slot = 0;
  s_tlut_base_slot = 0;
  s_tlut_base_brightness = -1;
  s_math_tlut_kind = 3;
  s_bg3_tile_adr_cached = 0xFFFF;
  N64Map3D_Init();
}

typedef struct Mode7Ctx {
  uint16_t *fb;
  int stride_px;
  uint8_t last_br;
} Mode7Ctx;

static void Mode7ScanlineCb(Ppu *ppu, int line, void *ctx) {
  if (line < 0 || line >= 224)
    return;
  Mode7Ctx *m = (Mode7Ctx *)ctx;
  uint16_t *dst = m->fb + line * m->stride_px;

  if (ppu->forcedBlank || ppu->brightness == 0) {
    memset(dst, 0, 256 * sizeof(uint16_t));
    return;
  }
  uint16_t *t4 = s_tlut_4bpp[s_tlut_slot];
  if (ppu->brightness != m->last_br) {
    m->last_br = ppu->brightness;
    s_tlut_base_brightness = -1;
    for (int i = 0; i < 256; i++)
      t4[i] = SnesColorToRgba5551(ppu->cgram[i], ppu->brightness, 1);
  }
  uint16_t bg_col = t4[0];
  if (!(ppu->screenEnabled[0] & 1)) {
    for (int x = 0; x < 256; x++)
      dst[x] = bg_col;
    return;
  }

  int hScroll = ((int16_t)(ppu->m7matrix[6] << 3)) >> 3;
  int vScroll = ((int16_t)(ppu->m7matrix[7] << 3)) >> 3;
  int xCenter = ((int16_t)(ppu->m7matrix[4] << 3)) >> 3;
  int yCenter = ((int16_t)(ppu->m7matrix[5] << 3)) >> 3;
  int clippedH = hScroll - xCenter;
  int clippedV = vScroll - yCenter;
  clippedH = (clippedH & 0x2000) ? (clippedH | ~1023) : (clippedH & 1023);
  clippedV = (clippedV & 0x2000) ? (clippedV | ~1023) : (clippedV & 1023);

  uint32_t y = (uint32_t)(line + 1);
  uint32_t ry = ppu->m7yFlip ? (255u - y) : y;
  uint32_t xpos = ((uint32_t)(ppu->m7matrix[0] * clippedH) & ~63u) +
                  ((uint32_t)(ppu->m7matrix[1] * ry) & ~63u) +
                  ((uint32_t)(ppu->m7matrix[1] * clippedV) & ~63u) +
                  ((uint32_t)xCenter << 8);
  uint32_t ypos = ((uint32_t)(ppu->m7matrix[2] * clippedH) & ~63u) +
                  ((uint32_t)(ppu->m7matrix[3] * ry) & ~63u) +
                  ((uint32_t)(ppu->m7matrix[3] * clippedV) & ~63u) +
                  ((uint32_t)yCenter << 8);
  uint32_t dx = ppu->m7xFlip ? (uint32_t)(-ppu->m7matrix[0]) : (uint32_t)ppu->m7matrix[0];
  uint32_t dy = ppu->m7xFlip ? (uint32_t)(-ppu->m7matrix[2]) : (uint32_t)ppu->m7matrix[2];
  if (ppu->m7xFlip) {
    xpos += (uint32_t)ppu->m7matrix[0] * 255u;
    ypos += (uint32_t)ppu->m7matrix[2] * 255u;
  }

  uint32_t outside_val = ppu->m7largeField ? 0x3ffffu : 0xffffffffu;
  bool char_fill = ppu->m7charFill;
  const uint16_t *vram = ppu->vram;

  for (int x = 0; x < 256; x++, xpos += dx, ypos += dy) {
    uint32_t tile;
    if ((xpos | ypos) > outside_val) {
      if (!char_fill) {
        dst[x] = bg_col;
        continue;
      }
      tile = 0;
    } else {
      tile = vram[((ypos >> 4) & 0x3f80u) | ((xpos >> 11) & 0x7fu)] & 0xffu;
    }
    uint8_t px = (uint8_t)(vram[(tile << 6) | ((ypos >> 5) & 0x38u) | ((xpos >> 8) & 7u)] >> 8);
    dst[x] = px ? t4[px] : bg_col;
  }
}

static void RenderMode7Frame(Ppu *ppu, surface_t *surf, const char *perf_text) {
  if (N64Map3D_Render(ppu, surf, perf_text))
    return;
  uint64_t t0 = get_ticks();
  s_tlut_slot = (s_tlut_slot + 1) % kTlutSlots;
  s_vis_x0 = kBaseX;
  s_vis_x1 = kBaseX + 256;
  uint16_t *fb = (uint16_t *)CachedAddr(surf->buffer);
  int stride_px = (int)(surf->stride >> 1);
  for (int y = 0; y < 224; y++) {
    memset(fb + y * stride_px, 0, kBaseX * sizeof(uint16_t));
    memset(fb + y * stride_px + kBaseX + 256, 0, kBaseX * sizeof(uint16_t));
  }
  Mode7Ctx m7 = {
    .fb = fb + kBaseX,
    .stride_px = stride_px,
    .last_br = 0xff,
  };
  ZeldaRunPpuFrameWithCallback(Mode7ScanlineCb, &m7);
  data_cache_hit_writeback(fb, surf->stride * 224);

  // Draw Mode 7 OAM sprites (Link icon, blinking X, dungeon markers) via RDP.
  memset(s_bank4_checked_tiles, 0, sizeof(s_bank4_checked_tiles));
  PreScanOam(ppu);
  s_sprite_zmode = false;
  s_loaded_tlut_kind = 0;
  rdpq_attach(surf, NULL);
  rdpq_set_scissor(s_vis_x0, 0, s_vis_x1, 224);

  if (!ppu->forcedBlank && ppu->brightness > 0 && (ppu->screenEnabled[0] & (1 << 4))) {
    BuildTluts(ppu, ppu->brightness);
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
    PpuBand band = { .y0 = 0, .y1 = 224, .brightness = ppu->brightness };
    for (int pr = 0; pr < 4; pr++)
      DrawSpritesRdp(ppu, &band, pr, false);
  }

  DrawPerfOverlayRdp(perf_text);
  rdpq_detach_show();
  ppu->profPixels += get_ticks() - t0;
}

bool N64RdpPpu_RenderFrame(surface_t *surf, const char *perf_text) {
  Ppu *ppu = g_zenv.ppu;
  if (ppu->mode == 7) {
    RenderMode7Frame(ppu, surf, perf_text);
    return true;
  }

  BandCollector bc;
  bc.count = 0;
  bc.saw_mode7 = false;
  ZeldaRunPpuFrameWithCallback(CollectBandsCb, &bc);

  if (bc.saw_mode7 || bc.count == 0)
    return false;

  uint64_t t_rdp0 = get_ticks();
  uint64_t bg_before = ppu->profBg;
  s_tlut_slot = (s_tlut_slot + 1) % kTlutSlots;
  s_loaded_tlut_kind = 0;
  s_math_tlut_kind = 3;

  memset(s_bank4_checked_tiles, 0, sizeof(s_bank4_checked_tiles));
  memset(s_bank2_checked_tiles, 0, sizeof(s_bank2_checked_tiles));
  PreScanOam(ppu);
  int last_brightness = -1;

  s_vis_x0 = kBaseX - ppu->extraLeftCur;
  s_vis_x1 = kBaseX + 256 + ppu->extraRightCur;
  if (s_vis_x0 < 0) s_vis_x0 = 0;
  if (s_vis_x1 > kScreenW) s_vis_x1 = kScreenW;

  if (s_sprite_zmode && !s_sprite_zbuf_alloc) {
    s_sprite_zbuf = surface_alloc(FMT_RGBA16, kScreenW, 224);
    s_sprite_zbuf_alloc = (s_sprite_zbuf.buffer != NULL);
  }
  if (!s_sprite_zbuf_alloc)
    s_sprite_zmode = false;
  bool zprepass_pending = s_sprite_zmode;
  rdpq_attach(surf, s_sprite_zmode ? &s_sprite_zbuf : NULL);
  if (s_sprite_zmode)
    rdpq_clear_z(0xFFFC);

  // Clear black pillarboxes outside the active horizontal span.
  if (s_vis_x0 > 0 || s_vis_x1 < kScreenW) {
    rdpq_set_scissor(0, 0, kScreenW, 224);
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
    if (s_vis_x0 > 0)
      SafeFillRect(0, 0, s_vis_x0, 224);
    if (s_vis_x1 < kScreenW)
      SafeFillRect(s_vis_x1, 0, kScreenW, 224);
  }

  for (int bi = 0; bi < bc.count; bi++) {
    const PpuBand *band = &bc.bands[bi];
    if (band->y0 >= band->y1)
      continue;
    s_scan_gen++;  // invalidate cached per-band BG scans
    rdpq_set_scissor(s_vis_x0, band->y0, s_vis_x1, band->y1);

    if (band->forcedBlank) {
      rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
      SafeFillRect(s_vis_x0, band->y0, s_vis_x1, band->y1);
      continue;
    }

    if ((int)band->brightness != last_brightness) {
      BuildTluts(ppu, band->brightness);
      last_brightness = band->brightness;
    }

    if (zprepass_pending) {
      DrawSpriteZPrepass(ppu);
      zprepass_pending = false;
      rdpq_set_scissor(s_vis_x0, band->y0, s_vis_x1, band->y1);
    }

    bool has_fixed = (band->fixedColorR | band->fixedColorG | band->fixedColorB) != 0;
    bool has_cw_split = BandHasColorWindowSplit(band);
    bool has_layer_iris = BandHasLayerIrisMask(band);
    bool whole_screen_fixed_math =
        !has_cw_split && band->mathEnabled && band->preventMathMode == 0 &&
        (has_fixed || (band->halfColor && !band->addSubscreen)) &&
        (!band->addSubscreen || band->screenEnabled[1] == 0);

    // Fill backdrop with CGRAM[0] (dimmed by brightness, plus exact fixed math if active).
    uint16_t bgc = ppu->cgram[0];
    int br_c = bgc & 0x1f, bg_c = (bgc >> 5) & 0x1f, bb_c = (bgc >> 10) & 0x1f;
    if (whole_screen_fixed_math && (band->mathEnabled & (1 << 5))) {
      if (band->subtractColor) {
        br_c = (br_c > band->fixedColorR) ? br_c - band->fixedColorR : 0;
        bg_c = (bg_c > band->fixedColorG) ? bg_c - band->fixedColorG : 0;
        bb_c = (bb_c > band->fixedColorB) ? bb_c - band->fixedColorB : 0;
      } else {
        br_c += band->fixedColorR;
        bg_c += band->fixedColorG;
        bb_c += band->fixedColorB;
      }
      if (band->halfColor && !band->addSubscreen) {
        br_c >>= 1; bg_c >>= 1; bb_c >>= 1;
      }
      if (br_c > 31) br_c = 31;
      if (bg_c > 31) bg_c = 31;
      if (bb_c > 31) bb_c = 31;
    }
    const uint8_t *blut = s_bright_lut[band->brightness];
    uint8_t br = (uint8_t)(blut[br_c] << 3);
    uint8_t bg = (uint8_t)(blut[bg_c] << 3);
    uint8_t bb = (uint8_t)(blut[bb_c] << 3);
    rdpq_set_mode_fill(RGBA32(br, bg, bb, 255));
    SafeFillRect(s_vis_x0, band->y0, s_vis_x1, band->y1);

    if (whole_screen_fixed_math)
      BuildMathTlut4bpp(ppu, band);

    // Configure standard 1-cycle CI4 textured mode with alpha-compare transparency.
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);

    // Subscreen math handling:
    // - If mathEnabled is backdrop-only (0x20), draw subscreen behind mainscreen.
    // - If mathEnabled targets specific mainscreen layers (e.g. title screen CGADSUB=0x22
    //   where BG2 blends with TS while BG1 logo & Sprites are opaque!), draw math-enabled
    //   mainscreen layers, then blended subscreen, then non-math mainscreen layers opaque on top.
    bool sub_active = band->addSubscreen && band->mathEnabled && band->screenEnabled[1] &&
                      band->preventMathMode != 3;
    bool sub_backdrop_only = sub_active && ((band->mathEnabled & 0x1f) == 0);
    bool defer_hud = (has_cw_split || has_layer_iris) && !(band->mathEnabled & (1 << 2));

    if (sub_backdrop_only) {
      if (band->halfColor) {
        rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
        rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
      }
      DrawScreenLayers(ppu, band, 1, 0, true);
      if (band->halfColor)
        rdpq_mode_blender(0);
      DrawScreenLayers(ppu, band, 0, whole_screen_fixed_math ? band->mathEnabled : 0, !defer_hud);
    } else if (sub_active && band->subtractColor) {
      // Dark dungeon lantern mode (e.g. CGADSUB=0xb3, COLDATA=0..31, TS=BG1 lantern cone):
      // Handles all COLDATA values including 0 (during torch burn-out transitions) without
      // falling into the additive subscreen path (which caused a bright flash).
      uint8_t main_en = band->screenEnabled[0];
      uint8_t math_en = main_en & (band->mathEnabled & 0x1f);
      uint8_t non_math_en = main_en & (uint8_t)~math_en;
      DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);

      uint32_t m = band->fixedColorR;
      if (band->fixedColorG > m) m = band->fixedColorG;
      if (band->fixedColorB > m) m = band->fixedColorB;
      uint8_t dark_alpha = (uint8_t)((m * 255u) / 31u);

      uint8_t ts_bg = band->screenEnabled[1] & 0x03;
      DrawLanternMaskPasses(ppu, band, ts_bg, dark_alpha);

      // Draw non-math mainscreen layers (e.g. BG3 HUD/dialog) opaque on top.
      DrawScreenLayersMask(ppu, band, non_math_en, 0, !defer_hud);
    } else if (sub_active) {
      uint8_t main_en = band->screenEnabled[0];
      uint8_t math_en = main_en & (band->mathEnabled & 0x1f);
      uint8_t non_math_en = main_en & (uint8_t)~math_en;
      if (math_en == (1 << 4)) {
        // Sprites-only color math (e.g. Haunted Grove Flute Boy, Wishing Ponds, Crystals,
        // ghosts/fairies): interleave non-math opaque sprites and blended math sprites
        // at their exact SNES priority slots.
        s_sprites_sub_blend = true;
        s_sprites_sub_half = band->halfColor;
        if (!band->halfColor) {
          // PaletteFilter_SP5F fades CGRAM 0xd0..0xd7 (palette 5, entries 1..7).
          int max_ch = 0;
          for (int ci = 0xd1; ci < 0xd8; ci++) {
            uint16_t c = ppu->cgram[ci];
            int r = c & 0x1f, g = (c >> 5) & 0x1f, bl = (c >> 10) & 0x1f;
            if (r > max_ch) max_ch = r;
            if (g > max_ch) max_ch = g;
            if (bl > max_ch) max_ch = bl;
          }
          s_sprites_sp5_alpha = (uint8_t)((max_ch * 224) / 31);
        }
        DrawScreenLayersMask(ppu, band, main_en, 0, !defer_hud);
        s_sprites_sub_blend = false;
      } else {
        if (band->halfColor) {
          DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);
          rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
          rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
          DrawSubscreenWindowed(ppu, band, 0);
          rdpq_mode_blender(0);
        } else {
          // Pure additive subscreen (e.g. rain/storm yellow lightning CGADSUB=0x32):
          // compute 0.5*min(2*main, 31) + 0.5*min(2*sub, 31) == min(main + sub, 31)
          // using standard 50/50 alpha blend (A+B=1.0), which NEVER wraps on N64 RDP.
          BuildSubAdditiveTlut4bpp(ppu, band->brightness);
          DrawScreenLayersMask(ppu, band, math_en, 0x1f, !defer_hud);
          rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
          rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
          DrawSubscreenWindowed(ppu, band, 0x1f);
          rdpq_mode_blender(0);
        }
        DrawScreenLayersMask(ppu, band, non_math_en, 0, !defer_hud);
      }
    } else {
      DrawScreenLayers(ppu, band, 0, whole_screen_fixed_math ? band->mathEnabled : 0, !defer_hud);
    }

    // Apply per-scanline SNES Color Window + indoor layer-window iris.
    if (has_cw_split || has_layer_iris || s_scan_win[band->y0].clipMode != 0) {
      bool window_tint = has_cw_split && band->mathEnabled &&
                         (has_fixed || (band->halfColor && !band->addSubscreen));
      DrawColorWindowPass(band, window_tint, has_layer_iris);
    }

    // Draw deferred BG3 prio 1 (HUD hearts/rupees/dialog box) on top of window/iris.
    if (defer_hud && (band->screenEnabled[0] & (1 << 2))) {
      N64CItems_DrawHudFrameRdp();
      rdpq_set_mode_standard();
      rdpq_mode_tlut(TLUT_RGBA16);
      rdpq_mode_alphacompare(1);
      rdpq_mode_filter(FILTER_POINT);
      DrawBgLayerRdp(ppu, band, 2, 1, true, false);
    }
  }

  N64CItems_DrawRdp();
  N64Options_DrawRdp();
  DrawPerfOverlayRdp(perf_text);
  rdpq_detach_show();
  uint64_t total_rdp = get_ticks() - t_rdp0;
  uint64_t bg_spent = ppu->profBg - bg_before;
  ppu->profPixels += (total_rdp > bg_spent) ? (total_rdp - bg_spent) : 0;
  return true;
}
