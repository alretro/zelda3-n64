#include "n64_rdp_ppu.h"
#include "n64_map3d.h"
#include "n64_options.h"
#include "n64_c_items.h"

#include <math.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/ancilla.h"
#include "src/variables.h"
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

// Optional N64 hardware-enhanced overlays (soft radial lantern, bilinear forest mist & sunbeams, rain, magic blooms).
static bool s_n64_effects_enabled = true;
static uint8_t s_n64_lantern_mask[64 * 64] __attribute__((aligned(64)));
static uint8_t s_n64_lantern_glow[64 * 64] __attribute__((aligned(64)));
static uint8_t s_n64_mist_tex[64 * 64] __attribute__((aligned(64)));
static uint8_t s_n64_radial_bloom[64 * 64] __attribute__((aligned(64)));
// Cached 832x512 CI4 bake of the actual SNES 0x9e Lost Woods leaf-shadow BG1 overlay
// (512px pattern + 320px right wrap apron so every horizontal strip is a single
// 12-row TMEM upload: 19 uploads total instead of 38-76 CI8 strips).
enum { kCanopyW = 832, kCanopyStride = kCanopyW / 2 };  // 416 B/row (16-byte aligned)
static uint8_t s_canopy_ci4[512 * kCanopyStride] __attribute__((aligned(64)));
static uint16_t s_canopy_tm_shadow[64 * 64];
static uint16_t s_canopy_tm_adr = 0xFFFF;
static uint16_t s_canopy_tile_adr = 0xFFFF;
static uint8_t s_canopy_pal = 0;
static float s_lantern_ox = 0.0f;
static float s_lantern_oy = 0.0f;
static uint32_t s_lantern_last_frame = 0;
static uint32_t s_n64_fx_frame = 0;

void N64RdpPpu_SetN64Effects(bool enabled) {
  s_n64_effects_enabled = enabled;
}

bool N64RdpPpu_GetN64Effects(void) {
  return s_n64_effects_enabled;
}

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
// Build subscreen backdrop TLUT for CGADSUB=0x20 when CGRAM[0] != 0:
// exact SNES backdrop math: clamp(CGRAM[0] + CGRAM[s], 0..31) for non-transparent subscreen pixels.
static void BuildSubBackdropTlut4bpp(const Ppu *ppu, uint8_t br) {
  uint16_t *tm = s_tlut_4bpp_math[s_tlut_slot];
  const uint8_t *lut = s_bright_lut[br];
  uint16_t bg0 = ppu->cgram[0];
  int r0 = bg0 & 0x1f, g0 = (bg0 >> 5) & 0x1f, b0 = (bg0 >> 10) & 0x1f;
  for (int i = 0; i < 256; i++) {
    if ((i & 0xf) == 0) {
      tm[i] = 0;
      continue;
    }
    uint16_t c = ppu->cgram[i];
    int r = (c & 0x1f) + r0; if (r > 31) r = 31;
    int g = ((c >> 5) & 0x1f) + g0; if (g > 31) g = 31;
    int b = ((c >> 10) & 0x1f) + b0; if (b > 31) b = 31;
    uint32_t ro = lut[r];
    uint32_t go = lut[g];
    uint32_t bo = lut[b];
    tm[i] = (uint16_t)((ro << 11) | (go << 6) | (bo << 1) | 1u);
  }
  data_cache_hit_writeback(tm, 256 * sizeof(uint16_t));
  if (s_loaded_tlut_kind == 3)
    s_loaded_tlut_kind = 0;
}

// Build brightened subscreen TLUT for pure additive subscreen (addSubscreen=1, halfColor=0):
// shifts non-transparent subscreen pixels bright so blending over 1x mainscreen always
// brightens without wrapping on N64 RDP or darkening/clipping bright mainscreen tiles.
static void BuildSubAdditiveTlut4bpp(const Ppu *ppu, uint8_t br) {
  uint16_t *tm = s_tlut_4bpp_math[s_tlut_slot];
  const uint8_t *lut = s_bright_lut[br];
  for (int i = 0; i < 256; i++) {
    uint16_t c = ppu->cgram[i];
    int r0 = c & 0x1f;
    int g0 = (c >> 5) & 0x1f;
    int b0 = (c >> 10) & 0x1f;
    // Skip transparent and near-black subscreen background fill entries so 1x
    // mainscreen stays at 100% full brightness (matching SNES min(main + sub, 31)).
    if ((i & 0xf) == 0 || (r0 <= 6 && g0 <= 6 && b0 <= 6)) {
      tm[i] = 0;
      continue;
    }
    int r = (r0 << 1) + 8;
    int g = (g0 << 1) + 8;
    int bl = (b0 << 1) + 8;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    uint32_t ro = lut[r];
    uint32_t go = lut[g];
    uint32_t bo = lut[bl];
    tm[i] = (uint16_t)((ro << 11) | (go << 6) | (bo << 1) | 1u);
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

static inline int WrapDelta10(int a, int b) {
  int d = (a - b) & 0x3ff;
  return (d >= 512) ? (d - 1024) : d;
}

static inline void EmitTileWave8x8(rdpq_tile_t tile, int sx_base, int sy, int u, int v,
                                   int flip, int base_hscroll, int layer) {
  bool hflip = (flip & 1) != 0;
  bool vflip = (flip & 2) != 0;
  int dsdx = hflip ? -1024 : 1024;
  int dtdy = vflip ? -1024 : 1024;

  // Sample even scanlines (0, 2, 4, ...) so interlaced HDMA effects like Magic Mirror
  // (which only writes even entries of hdma_table_dynamic) wave regardless of vscroll parity.
  int sy0 = (sy + 2) & ~1;
  int sy1 = (sy + 6) & ~1;
  if (sy0 < 0) sy0 = 0; else if (sy0 > 222) sy0 = 222;
  if (sy1 < 0) sy1 = 0; else if (sy1 > 222) sy1 = 222;
  int dx0 = WrapDelta10(base_hscroll, (int)s_scan_hscroll[sy0][layer]);
  int dx1 = WrapDelta10(base_hscroll, (int)s_scan_hscroll[sy1][layer]);

  // Fast path: when both 4px halves share the same HDMA scroll (e.g. Magic Mirror
  // steps in 8-scanline bands!), emit a single 8x8 rect instead of two 8x4 slices.
  if (dx0 == dx1) {
    int x0 = sx_base + dx0;
    int x1 = x0 + 8;
    if (x1 <= s_vis_x0 || x0 >= s_vis_x1)
      return;
    EmitTile8x8(tile, x0, sy, u, v, flip);
    return;
  }

  // Two 4-pixel-tall horizontal slices per 8x8 tile for fine wavy HDMA scroll.
  int dxs[2] = { dx0, dx1 };
  for (int slice = 0; slice < 2; slice++) {
    int y0 = sy + slice * 4;
    int y1 = y0 + 4;
    int x0 = sx_base + dxs[slice];
    int x1 = x0 + 8;
    if (x1 <= s_vis_x0 || x0 >= s_vis_x1)
      continue;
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
static bool s_bg2_culls_bg1 = false;
static surface_t s_wave_buf;
static bool s_wave_buf_alloc = false;
static bool s_fb_wave_mode = false;
static float s_wave_amp = 0.0f;

float N64RdpPpu_GetWaveStrength(void) {
  if (s_wave_amp <= 0.05f)
    return 0.0f;
  float u = s_wave_amp * 0.1f;
  if (u > 1.0f) u = 1.0f;
  return u * u * (3.0f - 2.0f * u);
}

// Per-band cached single-pass BG scans: each layer's tilemap is walked ONCE per band,
// binning prio-0 and prio-1 tiles into separate per-bank lists that are reused by every
// pass of that band (prio 0, prio 1, subscreen/windowed passes, deferred HUD).
enum { kLayerPoolSize = 2560 };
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

// Per-cell occlusion grid built during the occluder layer's scan:
// bit0 = opaque (any prio), bit1 = opaque prio-1 (or Mainscreen BG2 over Subscreen BG1).
enum { kCoverRows = 32, kCoverCols = 48 };
static uint8_t s_bg1_cover[kCoverRows][kCoverCols];
static uint32_t s_bg1_cover_gen;
static int s_cover_layer = -1;
static int s_bg1_cover_tx0, s_bg1_cover_ty0;
static int s_bg1_cover_cols, s_bg1_cover_rows;
static int s_bg1_cover_sx0, s_bg1_cover_sy0;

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
  bool hwave = !s_fb_wave_mode && (layer < 2) && band->has_hscroll_wave[layer];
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
    int min_dx = 0, max_dx = 0;
    for (int y = band->y0; y < band->y1; y++) {
      int d = WrapDelta10((int)s_scan_hscroll[y][layer], hscroll);
      if (d < min_dx) min_dx = d;
      if (d > max_dx) max_dx = d;
    }
    min_hs = hscroll + min_dx;
    max_hs = hscroll + max_dx;
  }
  int exL = is_2bpp ? 0 : ppu->extraLeftCur;
  int exR = is_2bpp ? 0 : ppu->extraRightCur;
  int first_tx = (min_hs - exL) >> 3;
  int last_tx = (max_hs + 255 + exR) >> 3;

  bool build_cover = !is_2bpp &&
                     ((layer == 0 && !s_bg2_culls_bg1) || (layer == 1 && s_bg2_culls_bg1));
  if (build_cover) {
    if (last_tx - first_tx + 1 <= kCoverCols && last_ty - first_ty + 1 <= kCoverRows) {
      s_bg1_cover_gen = s_scan_gen;
      s_cover_layer = layer;
      s_bg1_cover_tx0 = first_tx;
      s_bg1_cover_ty0 = first_ty;
      s_bg1_cover_cols = last_tx - first_tx + 1;
      s_bg1_cover_rows = last_ty - first_ty + 1;
      s_bg1_cover_sx0 = kBaseX + (first_tx << 3) - hscroll;
      s_bg1_cover_sy0 = (first_ty << 3) - vscroll - 1;
    } else {
      s_bg1_cover_gen = 0;
      s_cover_layer = -1;
      build_cover = false;
    }
  }

  int occ_layer = s_cover_layer;
  bool same_scroll_cull = cull && occ_layer >= 0 &&
      band->bgLayer[occ_layer].hScroll == hscroll &&
      band->bgLayer[occ_layer].vScroll == vscroll;
  int cover_dx = first_tx - s_bg1_cover_tx0;
  int cover_dy = first_ty - s_bg1_cover_ty0;
  uint32_t tile_base_4bpp = (uint32_t)bgl->tileAdr >> 4;
  // In N64 3-item HUD mode, nudge the rupee icon + 3 digits (VRAM rows 0x6040/0x6060,
  // cols 15..17) right by 4 px so they sit evenly between Hearts (..col 14) and Keys (col 19).
  bool n64_hud_rupee_shift = is_2bpp && bgl->tilemapAdr == 0x6000 &&
      ppu->vram[0x6062] == 0x2854 && ppu->vram[0x6064] == 0x6854;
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
    bool rupee_row = n64_hud_rupee_shift && (sc_offs == 0x6040 || sc_offs == 0x6060);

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
              (s_bank4_opaque[bank] & lbit) ? (uint8_t)((layer == 1 || pbit) ? 3 : 1) : 0;
      }
      if (s_skip_empty_tiles && !nonempty) {
        prev_solid_draw = -1;
        continue;
      }

      // Skip tiles completely covered by 100%-opaque occluder tile(s) at the same screen area.
      // Works for both aligned scroll (1-cell check) and parallax scroll (2x2 check, e.g. Tower of Hera).
      if (same_scroll_cull && cover_row) {
        int cx = tx - first_tx + cover_dx;
        if (cx >= 0 && cx < kCoverCols) {
          uint8_t cv = cover_row[cx];
          if ((occ_layer == 0 && pbit) ? (cv & 2) : (cv & 1)) {
            prev_solid_draw = -1;
            continue;
          }
        }
      } else if (cull) {
        int bx0 = (sx - s_bg1_cover_sx0) >> 3;
        int bx1 = (sx + 7 - s_bg1_cover_sx0) >> 3;
        int by0 = (sy - s_bg1_cover_sy0) >> 3;
        int by1 = (sy + 7 - s_bg1_cover_sy0) >> 3;
        if (bx0 >= 0 && bx1 < s_bg1_cover_cols && by0 >= 0 && by1 < s_bg1_cover_rows) {
          uint8_t mask = s_bg1_cover[by0][bx0] & s_bg1_cover[by0][bx1] &
                         s_bg1_cover[by1][bx0] & s_bg1_cover[by1][bx1];
          if ((occ_layer == 0 && pbit) ? (mask & 2) : (mask & 1)) {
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
      int tile_sx = (rupee_row && map_x >= 15 && map_x <= 17) ? (sx + 4) : sx;
      d->sx = (int16_t)tile_sx;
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
    cull = (s_bg1_cover_gen == s_scan_gen && s_cover_layer == 0);
  } else if (layer == 0 && !is_2bpp && s_bg2_culls_bg1) {
    EnsureBgScan(ppu, band, 1, false, false);
    cull = (s_bg1_cover_gen == s_scan_gen && s_cover_layer == 1);
  }
  EnsureBgScan(ppu, band, layer, is_2bpp, cull);

  const BgScanCache *sc = &s_bg_scan[layer];
  uint32_t used = sc->bank_used[prio_want];
  if (!used)
    return;

  const BgLayer *bgl = &band->bgLayer[layer];
  int hscroll = bgl->hScroll;
  bool hwave = !s_fb_wave_mode && (layer < 2) && band->has_hscroll_wave[layer];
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
  if (s_fb_wave_mode)
    en &= (uint8_t)~(1 << 4);  // draw sprites un-waved on top of the waved world
  if (!en)
    return;
  s_bg1_culls_bg2 =
      ((en & 3) == 3) &&
      (s_fb_wave_mode || (!band->has_hscroll_wave[0] && !band->has_hscroll_wave[1])) &&
      !(band->mosaicSize > 1 && (band->mosaicEnabled & 3));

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

static void BuildN64EffectTextures(void) {
  const float kPi2 = 6.283185307f;
  for (int y = 0; y < 64; y++) {
    float dy = ((float)y + 0.5f - 32.0f) / 31.0f;
    float v = kPi2 * ((float)y / 64.0f);
    for (int x = 0; x < 64; x++) {
      float dx = ((float)x + 0.5f - 32.0f) / 31.0f;
      float r = sqrtf(dx * dx + dy * dy);

      // 1. Radial lantern darkness mask: 0 in inner core, smoothstep to 255 at edge.
      float ma;
      if (r <= 0.34f) {
        ma = 0.0f;
      } else if (r >= 0.96f) {
        ma = 1.0f;
      } else {
        float t = (r - 0.34f) / 0.62f;
        ma = t * t * (3.0f - 2.0f * t);
      }
      s_n64_lantern_mask[y * 64 + x] = (uint8_t)(ma * 255.0f + 0.5f);

      // 2. Warm torchlight halo ring: gentle peak around mid-falloff, 0 at edge.
      float ga = 0.0f;
      if (r > 0.08f && r < 0.92f) {
        float t = (r - 0.08f) / 0.84f;
        float s = sinf(t * 3.14159265f);
        ga = s * s;
      }
      s_n64_lantern_glow[y * 64 + x] = (uint8_t)(ga * 255.0f + 0.5f);

      // 3. Seamless tileable 2D periodic mist/cloud puffs with clear transparent gaps.
      float u = kPi2 * ((float)x / 64.0f);
      float n =
          0.44f * sinf(u + 0.85f * sinf(v)) * cosf(v + 0.75f * cosf(u)) +
          0.28f * sinf(2.0f * u - v + 0.8f) +
          0.18f * cosf(u + 2.0f * v - 0.5f) +
          0.10f * sinf(3.0f * u + 2.0f * v + 1.2f);
      // Threshold so ~45% is clear (0) and clouds form distinct, soft-edged billowy banks.
      float m = (n + 0.08f) / 0.72f;
      if (m < 0.0f) m = 0.0f;
      if (m > 1.0f) m = 1.0f;
      m = m * m * (3.0f - 2.0f * m);
      s_n64_mist_tex[y * 64 + x] = (uint8_t)(m * 255.0f + 0.5f);
      // 4. Soft Gaussian-like radial bloom (1.0 at center, smooth falloff to 0 at r=0.96).
      float ba = 0.0f;
      if (r < 0.96f) {
        float t = 1.0f - (r / 0.96f);
        ba = t * t * (3.0f - 2.0f * t);
        ba *= ba;  // Tighter bright core, wide soft tail.
      }
      s_n64_radial_bloom[y * 64 + x] = (uint8_t)(ba * 255.0f + 0.5f);
    }
  }
  data_cache_hit_writeback(s_n64_lantern_mask, sizeof(s_n64_lantern_mask));
  data_cache_hit_writeback(s_n64_lantern_glow, sizeof(s_n64_lantern_glow));
  data_cache_hit_writeback(s_n64_mist_tex, sizeof(s_n64_mist_tex));
  data_cache_hit_writeback(s_n64_radial_bloom, sizeof(s_n64_radial_bloom));
}

// N64-enhanced soft radial lantern darkness mask + warm flame glow.
static void DrawLanternMaskN64(const PpuBand *band, uint8_t dark_alpha) {
  if (dark_alpha == 0)
    return;

  // Center on Link's screen coordinates + smooth directional bias when carrying the lantern.
  float lx = (float)(kBaseX + (int)(int16_t)(link_x_coord - BG2HOFS_copy2) + 8);
  float ly = (float)((int)(int16_t)(link_y_coord - BG2VOFS_copy2) + 12);

  bool has_lantern = (link_item_torch != 0);
  float cx = lx;
  float cy = ly;
  float radius = 34.0f;
  float flicker = 0.0f;

  if (has_lantern) {
    static const float kDirOx[4] = { 0.0f,  0.0f, -14.0f, 14.0f };
    static const float kDirOy[4] = { -14.0f, 14.0f,  0.0f,  0.0f };
    uint8_t dir = (link_direction_facing >> 1) & 3;
    cx += s_lantern_ox;
    cy += s_lantern_oy;
    // Update smooth directional offset once per frame regardless of band splits.
    if (s_lantern_last_frame != s_n64_fx_frame) {
      s_lantern_last_frame = s_n64_fx_frame;
      s_lantern_ox += (kDirOx[dir] - s_lantern_ox) * 0.22f;
      s_lantern_oy += (kDirOy[dir] - s_lantern_oy) * 0.22f;
    }
    float t = (float)s_n64_fx_frame;
    flicker = 1.6f * sinf(t * 0.13f) + 0.9f * sinf(t * 0.31f);
    radius = 74.0f + flicker;
  }

  int rx0 = (int)floorf(cx - radius);
  int ry0 = (int)floorf(cy - radius);
  int rx1 = (int)ceilf(cx + radius);
  int ry1 = (int)ceilf(cy + radius);

  int bx0 = rx0 < s_vis_x0 ? s_vis_x0 : (rx0 > s_vis_x1 ? s_vis_x1 : rx0);
  int bx1 = rx1 < s_vis_x0 ? s_vis_x0 : (rx1 > s_vis_x1 ? s_vis_x1 : rx1);
  int by0 = ry0 < (int)band->y0 ? (int)band->y0 : (ry0 > (int)band->y1 ? (int)band->y1 : ry0);
  int by1 = ry1 < (int)band->y0 ? (int)band->y0 : (ry1 > (int)band->y1 ? (int)band->y1 : ry1);

  // Fill the 4 solid dark strips outside the radial mask's bounding box.
  if (dark_alpha >= 250) {
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  } else {
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_FLAT);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    rdpq_set_prim_color(RGBA32(0, 0, 0, dark_alpha));
  }
  SafeFillRect(s_vis_x0, band->y0, s_vis_x1, by0);
  SafeFillRect(s_vis_x0, by1, s_vis_x1, band->y1);
  SafeFillRect(s_vis_x0, by0, bx0, by1);
  SafeFillRect(bx1, by0, s_vis_x1, by1);

  // Draw the smooth bilinear-filtered radial darkness gradient.
  if (bx1 > bx0 && by1 > by0) {
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_NONE);
    rdpq_mode_alphacompare(0);
    rdpq_mode_filter(FILTER_BILINEAR);
    rdpq_mode_combiner(RDPQ_COMBINER1((0, 0, 0, PRIM), (TEX0, 0, PRIM, 0)));
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    rdpq_set_prim_color(RGBA32(0, 0, 0, dark_alpha));

    surface_t mask_surf = surface_make(s_n64_lantern_mask, FMT_I8, 64, 64, 64);
    rdpq_tex_upload(TILE0, &mask_surf, NULL);
    rdpq_texture_rectangle_scaled(TILE0, rx0, ry0, rx1, ry1, 0, 0, 64, 64);

    // Subtle warm amber torchlight fringe (standard alpha blend — never wraps on RDP).
    if (has_lantern && dark_alpha >= 48) {
      int ga = ((int)(34.0f + flicker * 2.5f) * (int)dark_alpha) / 255;
      if (ga > 4) {
        rdpq_set_prim_color(RGBA32(255, 168, 56, (uint8_t)ga));
        surface_t glow_surf = surface_make(s_n64_lantern_glow, FMT_I8, 64, 64, 64);
        rdpq_tex_upload(TILE0, &glow_surf, NULL);
        rdpq_texture_rectangle_scaled(TILE0, rx0, ry0, rx1, ry1, 0, 0, 64, 64);
      }
    }
    s_loaded_tlut_kind = 0;  // 4 KB I8 texture overwrote TMEM TLUT region.
  }

  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);
}

// Draw a soft Gouraud-shaded diagonal sunbeam (0 alpha at left/right edges, peak in center).
static void DrawSunbeamQuad(float top_x, float bot_x, float half_w,
                            float r, float g, float b, float alpha) {
  const float y0 = 0.0f;
  const float y1 = 224.0f;
  float tl[6] = { top_x - half_w, y0, r, g, b, 0.0f };
  float tc[6] = { top_x,          y0, r, g, b, alpha };
  float tr[6] = { top_x + half_w, y0, r, g, b, 0.0f };
  float bl[6] = { bot_x - half_w * 1.35f, y1, r, g, b, 0.0f };
  float bc[6] = { bot_x,                  y1, r, g, b, alpha * 0.45f };
  float br[6] = { bot_x + half_w * 1.35f, y1, r, g, b, 0.0f };

  rdpq_triangle(&TRIFMT_SHADE, tl, tc, bc);
  rdpq_triangle(&TRIFMT_SHADE, tl, bc, bl);
  rdpq_triangle(&TRIFMT_SHADE, tc, tr, br);
  rdpq_triangle(&TRIFMT_SHADE, tc, br, bc);
}

// Incrementally bake visible SNES BG1 leaf-shadow tiles (0x9e) into an 832x512 CI4
// surface (512px + 320px wrap apron) and blit in 15-19 non-wrapping TMEM strips.
static void DrawSnesCanopyOverlayN64(Ppu *ppu, const PpuBand *band) {
  const BgLayer *bgl = &band->bgLayer[0];
  if (bgl->tilemapAdr != s_canopy_tm_adr || bgl->tileAdr != s_canopy_tile_adr) {
    memset(s_canopy_tm_shadow, 0xff, sizeof(s_canopy_tm_shadow));
    s_canopy_tm_adr = bgl->tilemapAdr;
    s_canopy_tile_adr = bgl->tileAdr;
    s_canopy_pal = 0;
  }

  int hscroll = bgl->hScroll;
  int vscroll = bgl->vScroll;
  int first_ty = (band->y0 + 1 + vscroll) >> 3;
  int last_ty  = (band->y1 + vscroll) >> 3;
  int first_tx = (hscroll + s_vis_x0 - kBaseX) >> 3;
  int last_tx  = (hscroll + s_vis_x1 - kBaseX - 1) >> 3;
  uint32_t tile_base = (uint32_t)bgl->tileAdr >> 4;

  // Only bake tiles whose BG1 tilemap entry changed since last frame.
  for (int ty = first_ty; ty <= last_ty; ty++) {
    int my = ty & 63;
    int sc_offs = bgl->tilemapAdr + ((my & 31) << 5);
    if ((my & 32) && bgl->tilemapHigher)
      sc_offs += bgl->tilemapWider ? 0x800 : 0x400;
    const uint16_t *row_pages[2] = {
      &ppu->vram[sc_offs & 0x7fff],
      &ppu->vram[(sc_offs + (bgl->tilemapWider ? 0x400 : 0)) & 0x7fff],
    };
    uint16_t *sh_row = &s_canopy_tm_shadow[my * 64];
    for (int tx = first_tx; tx <= last_tx; tx++) {
      int mx = tx & 63;
      uint16_t tile = row_pages[mx >> 5][mx & 31];
      if (sh_row[mx] == tile)
        continue;
      sh_row[mx] = tile;

      uint32_t t_idx = (tile_base + (tile & 0x3ff)) & 0x7ff;
      int bank = (int)(t_idx >> 6);
      uint8_t lt = (uint8_t)(t_idx & 63);
      uint64_t lbit = 1ULL << lt;
      if (!(s_bank4_checked_tiles[bank] & lbit))
        EnsureBank4bppMask(ppu, bank, lbit);

      uint8_t *dst_base = &s_canopy_ci4[(my * 8) * kCanopyStride + mx * 4];
      uint8_t *apron_base = (mx < 40) ? (dst_base + 64 * 4) : NULL;
      if (!(s_bank4_nonempty[bank] & lbit)) {
        for (int r = 0; r < 8; r++) {
          uint8_t *dp = dst_base + r * kCanopyStride;
          dp[0] = dp[1] = dp[2] = dp[3] = 0;
          data_cache_hit_writeback(dp, 4);
          if (apron_base) {
            uint8_t *ap = apron_base + r * kCanopyStride;
            ap[0] = ap[1] = ap[2] = ap[3] = 0;
            data_cache_hit_writeback(ap, 4);
          }
        }
        continue;
      }

      s_canopy_pal = (uint8_t)((tile >> 10) & 7);
      bool hflip = (tile & 0x4000) != 0;
      bool vflip = (tile & 0x8000) != 0;
      int src_col4 = (lt & 15) * 4;
      int src_ty = (lt >> 4) * 8;
      const uint8_t *atlas = s_atlas_4bpp[bank];

      for (int r = 0; r < 8; r++) {
        int sr = vflip ? (7 - r) : r;
        const uint8_t *sp = &atlas[(src_ty + sr) * kBankStride + src_col4];
        uint8_t *dp = dst_base + r * kCanopyStride;
        if (!hflip) {
          dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
        } else {
          for (int b = 0; b < 4; b++) {
            uint8_t v = sp[3 - b];
            dp[b] = (uint8_t)((v << 4) | (v >> 4));
          }
        }
        data_cache_hit_writeback(dp, 4);
        if (apron_base) {
          uint8_t *ap = apron_base + r * kCanopyStride;
          ap[0] = dp[0]; ap[1] = dp[1]; ap[2] = dp[2]; ap[3] = dp[3];
          data_cache_hit_writeback(ap, 4);
        }
      }
    }
  }

  // Blit the 832x512 CI4 surface in single non-wrapping TMEM strips (<= 2 KB per upload,
  // fitting cleanly alongside the 2 KB RGBA5551 TLUT in upper TMEM).
  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);
  rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
  rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
  EnsureTlutLoaded(1);

  surface_t canopy_surf = surface_make(s_canopy_ci4, FMT_CI4, kCanopyW, 512, kCanopyStride);
  rdpq_texparms_t tparms = { .palette = s_canopy_pal };
  int vis_w = s_vis_x1 - s_vis_x0;
  int strip_h = (vis_w <= 256) ? 15 : 12;
  int sx = (hscroll + s_vis_x0 - kBaseX) & 511;
  int s0_a = sx & ~15;
  int s1_a = (sx + vis_w + 15) & ~15;
  if (s1_a > kCanopyW) s1_a = kCanopyW;

  int y = band->y0;
  while (y < band->y1) {
    int t0 = (y + 1 + vscroll) & 511;
    int h = band->y1 - y;
    if (h > strip_h) h = strip_h;
    if (t0 + h > 512) h = 512 - t0;

    rdpq_tex_upload_sub(TILE0, &canopy_surf, &tparms, s0_a, t0, s1_a, t0 + h);
    rdpq_texture_rectangle(TILE0, s_vis_x0, y, s_vis_x0 + vis_w, y + h, sx, t0);
    y += h;
  }
  rdpq_mode_blender(0);
}

// N64-enhanced Lost Woods / Skull Woods / Master Sword Grove overlay.
static void DrawForestOverlayN64(Ppu *ppu, const PpuBand *band, uint8_t oi) {
  float br_scale = (float)band->brightness / 15.0f;
  if (br_scale <= 0.01f)
    return;

  float t = (float)s_n64_fx_frame;
  float cam_x = (float)BG2HOFS_copy2;
  float cam_y = (float)BG2VOFS_copy2;
  bool is_dark_world = ((overworld_screen_index & 0x40) != 0);

  int x0 = s_vis_x0, y0 = (int)band->y0;
  int x1 = s_vis_x1, y1 = (int)band->y1;
  float bw = (float)(x1 - x0);
  float bh = (float)(y1 - y0);

  if (oi == 0x9d || oi == 0x97) {
    uint8_t vr, vg, vb, va;
    uint8_t mr, mg, mb;
    float a1, a2;
    if (is_dark_world) {
      // Skull Woods: deep twilight purple veil + pale violet mist banks.
      vr = 48; vg = 24; vb = 84; va = (uint8_t)(124.0f * br_scale);
      mr = 204; mg = 156; mb = 244;
      a1 = 148.0f; a2 = 104.0f;
    } else if (oi == 0x97) {
      // Master Sword Grove: softer teal-blue veil + sunlit mist wisps.
      vr = 24; vg = 78; vb = 112; va = (uint8_t)(92.0f * br_scale);
      mr = 184; mg = 248; mb = 232;
      a1 = 128.0f; a2 = 88.0f;
    } else {
      // Lost Woods: iconic deep cool teal-blue veil + ethereal cyan-mint mist banks.
      vr = 20; vg = 94; vb = 156; va = (uint8_t)(144.0f * br_scale);
      mr = 148; mg = 244; mb = 236;
      a1 = 146.0f; a2 = 104.0f;
    }

    float breathe = 0.92f + 0.08f * sinf(t * 0.025f);
    uint8_t alpha1 = (uint8_t)(a1 * br_scale * breathe);
    uint8_t alpha2 = (uint8_t)(a2 * br_scale * (1.88f - breathe));

    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_NONE);
    rdpq_mode_alphacompare(0);
    rdpq_mode_filter(FILTER_BILINEAR);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);

    surface_t mist_surf = surface_make(s_n64_mist_tex, FMT_I8, 64, 64, 64);
    rdpq_tex_upload(TILE0, &mist_surf, &(rdpq_texparms_t){
      .s = { .repeats = REPEAT_INFINITE },
      .t = { .repeats = REPEAT_INFINITE },
    });

    // Pass 1: Fuse ambient forest veil (ENV) + broad mist banks (PRIM) into a single
    // 1-cycle pass via lerp(ENV, PRIM, TEX0) — saves an entire full-screen RMW pass.
    if (va > 2 || alpha1 > 2) {
      uint8_t peak_a = (uint8_t)(va + (((255 - va) * alpha1) / 255));
      float s0 = fmodf((cam_x + t * 0.36f) / 3.5f, 64.0f);
      float t0 = fmodf((cam_y + (float)y0 + t * 0.16f) / 3.5f, 64.0f);
      if (s0 < 0.0f) s0 += 64.0f;
      if (t0 < 0.0f) t0 += 64.0f;
      rdpq_mode_combiner(RDPQ_COMBINER1((PRIM, ENV, TEX0, ENV), (PRIM, ENV, TEX0, ENV)));
      rdpq_set_env_color(RGBA32(vr, vg, vb, va));
      rdpq_set_prim_color(RGBA32(mr, mg, mb, peak_a));
      rdpq_texture_rectangle_scaled(TILE0, x0, y0, x1, y1,
                                    s0, t0, s0 + bw / 3.5f, t0 + bh / 3.5f);
    }

    // Pass 2: Counter-drifting upper mist wisps with alpha-compare enabled so ~45%
    // transparent gaps skip RDRAM read-modify-write blending completely.
    if (alpha2 > 2) {
      float s0 = fmodf((cam_x * 1.25f - t * 0.24f + 19.0f) / 2.25f, 64.0f);
      float t0 = fmodf((cam_y * 1.25f + (float)y0 + t * 0.28f + 37.0f) / 2.25f, 64.0f);
      if (s0 < 0.0f) s0 += 64.0f;
      if (t0 < 0.0f) t0 += 64.0f;
      rdpq_mode_alphacompare(1);
      rdpq_mode_combiner(RDPQ_COMBINER1((0, 0, 0, PRIM), (TEX0, 0, PRIM, 0)));
      rdpq_set_prim_color(RGBA32(mr, mg, mb, alpha2));
      rdpq_texture_rectangle_scaled(TILE0, x0, y0, x1, y1,
                                    s0, t0, s0 + bw / 2.25f, t0 + bh / 2.25f);
    }
    s_loaded_tlut_kind = 0;
  }

  // Post-Master Sword Lost Woods (0x9e): fast strip-blitted actual SNES leaf-shadow
  // BG1 overlay (100% authentic dark leafy forest at 60 fps) + N64 sunbeams below.
  if (oi == 0x9e) {
    DrawSnesCanopyOverlayN64(ppu, band);
  }

  // Soft Gouraud-shaded diagonal golden sunbeams for Master Sword Grove (0x97)
  // and Post-Master Sword Lost Woods (0x9e).
  if (oi == 0x9e || oi == 0x97) {
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_NONE);
    rdpq_mode_alphacompare(0);
    rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);

    float sway = 6.0f * sinf(t * 0.022f);
    float pulse = 0.85f + 0.15f * sinf(t * 0.037f);
    float base_a = ((oi == 0x97) ? 0.22f : 0.20f) * br_scale * pulse;

    // Anchor beams in world-scroll space (period 384px) so they parallax smoothly as Link walks.
    float scroll_mod = fmodf(cam_x * 0.75f, 384.0f);
    if (scroll_mod < 0.0f) scroll_mod += 384.0f;

    static const float kBeamPos[3] = { 48.0f, 176.0f, 304.0f };
    static const float kBeamW[3]   = { 18.0f,  24.0f,  20.0f };
    for (int i = 0; i < 3; i++) {
      float bx = kBeamPos[i] - scroll_mod + sway * (i & 1 ? 1.0f : -0.7f);
      while (bx < -80.0f) bx += 384.0f;
      while (bx > 400.0f) bx -= 384.0f;
      float beam_a = base_a * (0.85f + 0.15f * sinf(t * 0.03f + (float)i * 1.7f));
      DrawSunbeamQuad((float)kBaseX + bx, (float)kBaseX + bx - 72.0f, kBeamW[i],
                      1.0f, 0.96f, 0.74f, beam_a);
    }
  }

  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);
}

// N64-enhanced rain storm overlay (Opening Storm & Misery Mire, overlay_index == 0x9f).
static void DrawRainOverlayN64(const PpuBand *band, bool is_lightning) {
  float br_scale = (float)band->brightness / 15.0f;
  if (br_scale <= 0.01f)
    return;

  int x0 = s_vis_x0, y0 = (int)band->y0;
  int x1 = s_vis_x1, y1 = (int)band->y1;
  float bw = (float)(x1 - x0);
  float bh = (float)(y1 - y0);
  float span_w = bw + 40.0f;
  float t = (float)s_n64_fx_frame;
  float cam_x = (float)BG2HOFS_copy2;
  float cam_y = (float)BG2VOFS_copy2;

  if (is_lightning) {
    // Dramatic N64 overhead lightning flash: bright electric blue-white at the top
    // of the screen tapering softly downward (never blows out/clips terrain colors).
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_NONE);
    rdpq_mode_alphacompare(0);
    rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    float top_a = 0.54f * br_scale;
    float bot_a = 0.24f * br_scale;
    float tl[6] = { (float)x0, (float)y0, 0.90f, 0.96f, 1.0f, top_a };
    float tr[6] = { (float)x1, (float)y0, 0.90f, 0.96f, 1.0f, top_a };
    float br[6] = { (float)x1, (float)y1, 0.84f, 0.92f, 1.0f, bot_a };
    float bl[6] = { (float)x0, (float)y1, 0.84f, 0.92f, 1.0f, bot_a };
    rdpq_triangle(&TRIFMT_SHADE, tl, tr, br);
    rdpq_triangle(&TRIFMT_SHADE, tl, br, bl);
  } else {
    // Moody stormy night darkness matching SNES's 50% dark-blue rain subscreen.
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_FLAT);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    rdpq_set_prim_color(RGBA32(8, 18, 44, (uint8_t)(124.0f * br_scale)));
    SafeFillRect(x0, y0, x1, y1);

    // Faint wind-blown storm mist drifting quickly across the night sky.
    uint8_t ma = (uint8_t)(34.0f * br_scale);
    if (ma > 2) {
      rdpq_set_mode_standard();
      rdpq_mode_tlut(TLUT_NONE);
      rdpq_mode_alphacompare(0);
      rdpq_mode_filter(FILTER_BILINEAR);
      rdpq_mode_combiner(RDPQ_COMBINER1((0, 0, 0, PRIM), (TEX0, 0, PRIM, 0)));
      rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
      surface_t mist_surf = surface_make(s_n64_mist_tex, FMT_I8, 64, 64, 64);
      rdpq_tex_upload(TILE0, &mist_surf, &(rdpq_texparms_t){
        .s = { .repeats = REPEAT_INFINITE },
        .t = { .repeats = REPEAT_INFINITE },
      });
      float s0 = fmodf((cam_x + t * 0.95f) / 3.5f, 64.0f);
      float t0 = fmodf((cam_y + (float)y0 - t * 0.45f) / 3.5f, 64.0f);
      if (s0 < 0.0f) s0 += 64.0f;
      if (t0 < 0.0f) t0 += 64.0f;
      rdpq_set_prim_color(RGBA32(128, 160, 212, ma));
      rdpq_texture_rectangle_scaled(TILE0, x0, y0, x1, y1,
                                    s0, t0, s0 + bw / 3.5f, t0 + bh / 3.5f);
      s_loaded_tlut_kind = 0;
    }
  }

  // Three organic depth layers of tapered Gouraud-shaded rain streaks with per-drop
  // speed, length, and angle variation so drops never move as a rigid grid.
  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_NONE);
  rdpq_mode_alphacompare(0);
  rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
  rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);

  static const int   kLayerCount[3] = { 24, 22, 16 };
  static const float kLayerPar[3]   = { 0.80f, 1.05f, 1.35f };
  static const float kLayerSpdY[3]  = { 4.8f,  7.2f,  10.2f };
  static const float kLayerLenY[3]  = { 12.0f, 19.0f, 27.0f };
  static const float kLayerHalfW[3] = { 0.85f, 1.05f, 1.30f };
  static const float kLayerAlpha[3] = { 0.24f, 0.40f, 0.56f };

  for (int layer = 0; layer < 3; layer++) {
    int count = kLayerCount[layer];
    float parallax = kLayerPar[layer];
    float r = is_lightning ? 0.96f : (0.68f + 0.10f * (float)layer);
    float g = is_lightning ? 0.98f : (0.80f + 0.08f * (float)layer);
    float b = 1.0f;
    float base_a = kLayerAlpha[layer] * br_scale * (is_lightning ? 1.35f : 1.0f);
    if (base_a > 0.85f) base_a = 0.85f;

    for (int i = 0; i < count; i++) {
      // Independent well-mixed hashes per drop for organic spacing & velocity variance.
      uint32_t h1 = (uint32_t)(i * 37 + layer * 131 + 17) * 2246822519u;
      h1 ^= h1 >> 13;
      uint32_t h2 = (h1 ^ 0x9e3779b9u) * 3266489917u;
      h2 ^= h2 >> 16;

      float spd_var = 0.82f + 0.36f * ((float)(h2 & 0xff) / 255.0f);
      float len_var = 0.78f + 0.44f * ((float)((h2 >> 8) & 0xff) / 255.0f);
      float alpha_var = 0.75f + 0.25f * ((float)((h2 >> 16) & 0xff) / 255.0f);

      float speed_y = kLayerSpdY[layer] * spd_var;
      float speed_x = -speed_y * 0.36f;
      float len_y = kLayerLenY[layer] * len_var;
      float len_x = -len_y * 0.36f;
      float half_w = kLayerHalfW[layer];
      float head_a = base_a * alpha_var;

      float seed_x = (float)(h1 & 0xfff) * (span_w / 4096.0f);
      float seed_y = (float)((h1 >> 12) & 0xfff) * (272.0f / 4096.0f);

      float px = fmodf(seed_x - cam_x * parallax + t * speed_x, span_w);
      if (px < 0.0f) px += span_w;
      px += (float)x0 - 20.0f;

      float py = fmodf(seed_y - cam_y * parallax + t * speed_y, 272.0f);
      if (py < 0.0f) py += 272.0f;
      py -= 24.0f;

      if (py + len_y < (float)y0 || py > (float)y1)
        continue;

      float hx = px + len_x;
      float hy = py + len_y;
      float v0[6] = { px - half_w * 0.35f, py, r, g, b, 0.0f };
      float v1[6] = { px + half_w * 0.35f, py, r, g, b, 0.0f };
      float v2[6] = { hx + half_w,         hy, r, g, b, head_a };
      float v3[6] = { hx - half_w,         hy, r, g, b, head_a };
      rdpq_triangle(&TRIFMT_SHADE, v0, v1, v2);
      rdpq_triangle(&TRIFMT_SHADE, v0, v2, v3);
    }
  }

  // Subtle animated raindrop ground splashes (small expanding diamond glints).
  for (int i = 0; i < 12; i++) {
    uint32_t period = 18u + (uint32_t)(i * 7) % 13u;
    uint32_t tick = s_n64_fx_frame + (uint32_t)(i * 29);
    uint32_t phase = tick % period;
    if (phase >= 6u)
      continue;
    uint32_t cycle = tick / period;
    uint32_t hs = (cycle * 747796405u + (uint32_t)i * 2891336453u) ^ 0x5bf03635u;
    hs ^= hs >> 15;
    float sx = (float)x0 + 8.0f + (float)(hs & 0x3ff) * ((bw - 16.0f) / 1024.0f);
    float sy = (float)y0 + 16.0f + (float)((hs >> 10) & 0x3ff) * ((bh - 24.0f) / 1024.0f);
    float p = (float)phase / 5.0f;
    float rw = 1.5f + 3.2f * p;
    float rh = 0.8f + 1.5f * p;
    float sa = (1.0f - p) * (is_lightning ? 0.55f : 0.36f) * br_scale;
    float top[6] = { sx,      sy - rh, 0.85f, 0.94f, 1.0f, sa };
    float rgt[6] = { sx + rw, sy,      0.85f, 0.94f, 1.0f, sa * 0.5f };
    float bot[6] = { sx,      sy + rh, 0.85f, 0.94f, 1.0f, sa };
    float lft[6] = { sx - rw, sy,      0.85f, 0.94f, 1.0f, sa * 0.5f };
    rdpq_triangle(&TRIFMT_SHADE, top, rgt, bot);
    rdpq_triangle(&TRIFMT_SHADE, top, bot, lft);
  }

  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);
}

static inline void SetBloomColorsN64(uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool hot_core) {
  if (hot_core) {
    // Two-tone incandescent core (ENV) -> saturated colored halo (PRIM).
    uint8_t er = (uint8_t)(255 - ((255 - r) >> 2));
    uint8_t eg = (uint8_t)(255 - ((255 - g) >> 2));
    uint8_t eb = (uint8_t)(255 - ((255 - b) >> 2));
    rdpq_set_env_color(RGBA32(er, eg, eb, 255));
  } else {
    // Single pure saturated color (ENV == PRIM -> combiner outputs PRIM).
    rdpq_set_env_color(RGBA32(r, g, b, 255));
  }
  rdpq_set_prim_color(RGBA32(r, g, b, a));
}

// Helper to draw a soft bilinear-filtered radial bloom/ring centered at (cx, cy).
static void DrawRadialTexN64(uint8_t *tex, float cx, float cy, float radius,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t alpha, bool hot_core) {
  if (alpha <= 2 || radius <= 2.0f)
    return;
  int rx0 = (int)floorf(cx - radius);
  int ry0 = (int)floorf(cy - radius);
  int rx1 = (int)ceilf(cx + radius);
  int ry1 = (int)ceilf(cy + radius);
  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_NONE);
  rdpq_mode_alphacompare(0);
  rdpq_mode_filter(FILTER_BILINEAR);
  rdpq_mode_combiner(RDPQ_COMBINER1((ENV, PRIM, TEX0, PRIM), (TEX0, 0, PRIM, 0)));
  rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
  SetBloomColorsN64(r, g, b, alpha, hot_core);
  surface_t surf = surface_make(tex, FMT_I8, 64, 64, 64);
  rdpq_tex_upload(TILE0, &surf, NULL);
  rdpq_texture_rectangle_scaled(TILE0, rx0, ry0, rx1, ry1, 0, 0, 64, 64);
  s_loaded_tlut_kind = 0;
}

// Returns true if screen point (cx, cy) is covered by an opaque pixel of a prio-1
// Mainscreen BG1/BG2 tile (e.g. treetops, roofs, bridges, doorways that occlude prio-2 sprites).
static bool IsPointBehindHighPrioBg(const Ppu *ppu, const PpuBand *band, float cx, float cy) {
  int px_s = (int)cx - kBaseX;
  int py_s = (int)cy;
  for (int layer = 0; layer < 2; layer++) {
    if (!(band->screenEnabled[0] & (1 << layer)))
      continue;
    const BgLayer *bgl = &band->bgLayer[layer];
    int vx = px_s + bgl->hScroll;
    int vy = py_s + 1 + bgl->vScroll;
    int tx = vx >> 3;
    int ty = vy >> 3;
    int map_x = tx & 63;
    int map_y = ty & 63;
    int sc_offs = bgl->tilemapAdr + ((map_y & 31) << 5);
    if ((map_y & 32) && bgl->tilemapHigher)
      sc_offs += bgl->tilemapWider ? 0x800 : 0x400;
    if ((map_x & 32) && bgl->tilemapWider)
      sc_offs += 0x400;
    uint16_t tile = ppu->vram[(sc_offs + (map_x & 31)) & 0x7fff];
    if (!(tile & 0x2000))  // prio 0 does not occlude prio-2 sprites
      continue;
    uint32_t t_idx = (((uint32_t)bgl->tileAdr >> 4) + (tile & 0x3ff)) & 0x7ff;
    int bank = (int)(t_idx >> 6);
    uint8_t lt = (uint8_t)(t_idx & 63);
    if (!(s_bank4_nonempty[bank] & (1ULL << lt)))
      continue;
    int lx = vx & 7;
    int ly = vy & 7;
    if (tile & 0x4000) lx = 7 - lx;
    if (tile & 0x8000) ly = 7 - ly;
    int u = (lt & 15) * 8 + lx;
    int v = (lt >> 4) * 8 + ly;
    uint8_t packed = s_atlas_4bpp[bank][v * kBankStride + (u >> 1)];
    uint8_t nib = (u & 1) ? (packed & 0xf) : (packed >> 4);
    if (nib != 0)
      return true;
  }
  return false;
}

// N64-enhanced dungeon lamp/torch glows, Fire/Ice Rod & Cane glows,
// and Medallion / Master Sword radial blooms.
static void DrawLightsAndBloomsN64(Ppu *ppu, const PpuBand *band) {
  if (!s_n64_effects_enabled || band->brightness == 0)
    return;
  uint8_t eff_mod = main_module_index;
  if (eff_mod == 14 && (submodule_index == 2 || submodule_index == 11 ||
                        submodule_index == 4 || submodule_index == 8 ||
                        submodule_index == 9)) {
    eff_mod = saved_module_for_menu;
  }
  if (eff_mod != 7 && eff_mod != 9 && eff_mod != 11 && eff_mod != 26)
    return;

  float br_scale = (float)band->brightness / 15.0f;
  // Track world BG CGRAM luminance (palettes 2..7, skipping HUD palettes 0..1 which
  // stay bright white during dungeon stair fades while the room fades to black).
  // Also track dungeon room palettes 2..6 separately (32..111), excluding palette 7
  // (112..127) which stays bright for the spinning Crystal during Maiden cutscenes.
  int max_bg_ch = 0, max_room_ch = 0;
  for (int ci = 32; ci < 128; ci++) {
    if ((ci & 0xf) == 0)
      continue;
    uint16_t c = ppu->cgram[ci];
    int r = c & 0x1f, g = (c >> 5) & 0x1f, b = (c >> 10) & 0x1f;
    int ch = r;
    if (g > ch) ch = g;
    if (b > ch) ch = b;
    if (ch > max_bg_ch) max_bg_ch = ch;
    if (ci < 112 && ch > max_room_ch) max_room_ch = ch;
  }
  if (max_bg_ch < 24)
    br_scale *= (float)max_bg_ch / 24.0f;
  if (br_scale <= 0.02f)
    return;
  float t = (float)s_n64_fx_frame;
  bool drew_any = false;
  bool bloom_bound = false;

  // Bind s_n64_radial_bloom once on first draw to avoid redundant TMEM uploads.
  #define BIND_BLOOM_TEX() do { \
    if (!bloom_bound) { \
      rdpq_set_mode_standard(); \
      rdpq_mode_tlut(TLUT_NONE); \
      rdpq_mode_alphacompare(0); \
      rdpq_mode_filter(FILTER_BILINEAR); \
      rdpq_mode_combiner(RDPQ_COMBINER1((ENV, PRIM, TEX0, PRIM), (TEX0, 0, PRIM, 0))); \
      rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY); \
      surface_t bsurf = surface_make(s_n64_radial_bloom, FMT_I8, 64, 64, 64); \
      rdpq_tex_upload(TILE0, &bsurf, NULL); \
      bloom_bound = true; \
      drew_any = true; \
      s_loaded_tlut_kind = 0; \
    } \
  } while (0)

  // 1. Dungeon & cave wall lamps / lit floor torches (scan visible BG1/BG2 tilemap).
  uint8_t max_sub = 0;
  if (band->subtractColor) {
    max_sub = band->fixedColorR;
    if (band->fixedColorG > max_sub) max_sub = band->fixedColorG;
    if (band->fixedColorB > max_sub) max_sub = band->fixedColorB;
  }
  float room_br = (float)band->brightness / 15.0f;
  if (max_room_ch < 24)
    room_br *= (float)max_room_ch / 24.0f;
  if (band->subtractColor)
    room_br *= (1.0f - (float)max_sub / 31.0f);
  if (!(band->screenEnabled[0] & 0x03))
    room_br = 0.0f;
  if (eff_mod == 7 && room_br > 0.02f && (!band->subtractColor || max_sub < 24)) {
    float torch_br = room_br;
    // Sheet 33 (caves) & sheet 34 in Castle/Sewers (main_tile_theme_index=1) use 0x163/0x165
    // for candle sconces, whereas Swamp Palace (main_tile_theme_index=8) reuses them for
    // Pirogusu wall drain holes (Swamp Palace's real sconces are animated 0x1c6/0x1c7 torches).
    bool has_sconce_sheet =
        (aux_bg_subset_2 == 33 || (aux_bg_subset_2 == 34 && main_tile_theme_index != 8));
    typedef struct { float x, y, r; uint8_t cr, cg, cb; } TorchLight;
    TorchLight torches[24];
    int n_torches = 0;

    uint8_t vis_bg = band->screenEnabled[0] | (band->addSubscreen ? band->screenEnabled[1] : 0);
    for (int layer = 0; layer < 2 && n_torches < 24; layer++) {
      if (!(vis_bg & (1 << layer)))
        continue;
      bool sub_only = !(band->screenEnabled[0] & (1 << layer));
      const BgLayer *bgl = &band->bgLayer[layer];
      int hscroll = bgl->hScroll;
      int vscroll = bgl->vScroll;
      int first_ty = (band->y0 + 1 + vscroll) >> 3;
      int last_ty  = (band->y1 + vscroll) >> 3;
      int first_tx = (hscroll + s_vis_x0 - kBaseX) >> 3;
      int last_tx  = (hscroll + s_vis_x1 - kBaseX - 1) >> 3;

      for (int ty = first_ty; ty <= last_ty && n_torches < 24; ty++) {
        int sy = (ty << 3) - vscroll - 1;
        int map_y = ty & 63;
        int sc_offs = bgl->tilemapAdr + ((map_y & 31) << 5);
        if ((map_y & 32) && bgl->tilemapHigher)
          sc_offs += bgl->tilemapWider ? 0x800 : 0x400;

        for (int tx = first_tx; tx <= last_tx && n_torches < 24; tx++) {
          int map_x = tx & 63;
          int x_page = ((map_x & 32) && bgl->tilemapWider) ? 0x400 : 0;
          uint16_t tile = ppu->vram[(sc_offs + x_page + (map_x & 31)) & 0x7fff];
          uint16_t tid = tile & 0x3ff;
          bool hflip = (tile & 0x4000) != 0;
          bool vflip = (tile & 0x8000) != 0;

          float cx = 0.0f, cy = 0.0f, rad = 0.0f;
          int sx = kBaseX + (tx << 3) - hscroll;
          bool is_sconce = false;
          if (tid == 0x1c6 && !hflip) {
            // North (vflip=0) or South (vflip=1) Wall Torch sconce pair.
            cx = (float)(sx + 8);
            cy = (float)(vflip ? sy : sy + 8);
            rad = 44.0f;
          } else if (tid == 0x1c7 && !vflip) {
            // West (hflip=0) or East (hflip=1) Wall Torch sconce pair.
            cx = (float)(sx + 4);
            cy = (float)(sy + 8);
            rad = 44.0f;
          } else if (tid == 0x1c0 && !hflip && !vflip) {
            // Lit Floor Brazier.
            cx = (float)(sx + 8);
            cy = (float)(sy + 4);
            rad = 50.0f;
          } else if (tid == 0x1c2 && !hflip && !vflip) {
            // Standing Pillar Torch.
            cx = (float)(sx + 8);
            cy = (float)(sy + 4);
            rad = 46.0f;
          } else if (tid == 0x163 && !hflip && has_sconce_sheet) {
            // 4x3 North/South Wall Candle/Fire-Box Sconce (sheets 34 & 33: Castle, Sewers, Caves).
            cx = (float)(sx + 8);
            cy = (float)(sy + 4);
            rad = 36.0f;
            is_sconce = true;
          } else if (tid == 0x165 && !vflip && has_sconce_sheet) {
            // 3x4 West/East Wall Candle/Fire-Box Sconce (sheets 34 & 33).
            cx = (float)(sx + 4);
            cy = (float)(sy + 8);
            rad = 36.0f;
            is_sconce = true;
          } else {
            continue;
          }

          // If this torch lives on a Subscreen-only layer (e.g. Tower of Hera L1 BG1),
          // skip it if Mainscreen BG2 has an opaque pixel covering its center.
          if (sub_only && (band->screenEnabled[0] & (1 << 1))) {
            const BgLayer *mbg = &band->bgLayer[1];
            int vx = (int)cx - kBaseX + mbg->hScroll;
            int vy = (int)cy + 1 + mbg->vScroll;
            int mtx = vx >> 3, mty = vy >> 3;
            int mmx = mtx & 63, mmy = mty & 63;
            int msc = mbg->tilemapAdr + ((mmy & 31) << 5);
            if ((mmy & 32) && mbg->tilemapHigher)
              msc += mbg->tilemapWider ? 0x800 : 0x400;
            if ((mmx & 32) && mbg->tilemapWider)
              msc += 0x400;
            uint16_t mt = ppu->vram[(msc + (mmx & 31)) & 0x7fff];
            uint32_t midx = (((uint32_t)mbg->tileAdr >> 4) + (mt & 0x3ff)) & 0x7ff;
            int mb = (int)(midx >> 6);
            uint8_t mlt = (uint8_t)(midx & 63);
            if (s_bank4_nonempty[mb] & (1ULL << mlt)) {
              int mlx = vx & 7, mly = vy & 7;
              if (mt & 0x4000) mlx = 7 - mlx;
              if (mt & 0x8000) mly = 7 - mly;
              int mu = (mlt & 15) * 8 + mlx;
              int mv = (mlt >> 4) * 8 + mly;
              uint8_t mp = s_atlas_4bpp[mb][mv * kBankStride + (mu >> 1)];
              if (((mu & 1) ? (mp & 0xf) : (mp >> 4)) != 0)
                continue;
            }
          }

          // Deduplicate if the same torch appears on both BG1 and BG2.
          bool dup = false;
          for (int d = 0; d < n_torches; d++) {
            if (fabsf(torches[d].x - cx) < 8.0f && fabsf(torches[d].y - cy) < 8.0f) {
              dup = true;
              break;
            }
          }
          if (dup)
            continue;

          // Match glow color to the torch's CGRAM flame palette.
          uint8_t pal = (uint8_t)((tile >> 10) & 7);
          int fr = 255, fg = 156, fb = 44;
          if (is_sconce) {
            // Wall Decor (0x163/0x165) is candle sconces in some rooms and blue windows
            // or stone emblems in others. Only glow when the palette actually has a
            // bright warm candle-flame color (skips blue stained-glass windows!).
            bool has_warm_flame = false;
            int best_score = 0;
            for (int ci = 1; ci < 16; ci++) {
              uint16_t fc = ppu->cgram[pal * 16 + ci];
              int r = (fc & 0x1f) << 3;
              int g = ((fc >> 5) & 0x1f) << 3;
              int b = ((fc >> 10) & 0x1f) << 3;
              if (r >= 24 && g >= 16 && r > b + (r >> 2)) {
                int score = (r - b) * 2 + r + g;
                if (score > best_score) {
                  best_score = score;
                  fr = r; fg = g; fb = b;
                  has_warm_flame = true;
                }
              }
            }
            if (!has_warm_flame)
              continue;
            int maxc = fr > fg ? fr : fg;
            fr = (fr * 255) / maxc;
            fg = (fg * 210) / maxc;
            fb = (fb * 160) / maxc;
          } else {
            uint16_t fc = ppu->cgram[pal * 16 + 6];
            fr = (fc & 0x1f) << 3;
            fg = ((fc >> 5) & 0x1f) << 3;
            fb = ((fc >> 10) & 0x1f) << 3;
            int maxc = fr > fg ? (fr > fb ? fr : fb) : (fg > fb ? fg : fb);
            if (maxc < 48) {
              fr = 255; fg = 156; fb = 44;
            } else {
              fr = (fr * 255) / maxc;
              fg = (fg * 255) / maxc;
              fb = (fb * 255) / maxc;
              if (fr > 200 && fg > 140 && fb < 120) {
                fg = (fg * 4) / 5;
                fb = (fb * 3) / 4;
              }
            }
          }
          torches[n_torches++] = (TorchLight){ cx, cy, rad, (uint8_t)fr, (uint8_t)fg, (uint8_t)fb };
        }
      }
    }

    for (int i = 0; i < n_torches; i++) {
      float flick = 0.88f + 0.12f * sinf(t * 0.18f + (float)i * 2.1f);
      float rad = torches[i].r * (0.94f + 0.06f * flick);
      uint8_t a = (uint8_t)(88.0f * flick * torch_br);
      if (a <= 2)
        continue;
      BIND_BLOOM_TEX();
      SetBloomColorsN64(torches[i].cr, torches[i].cg, torches[i].cb, a, false);
      rdpq_texture_rectangle_scaled(TILE0,
                                    (int)floorf(torches[i].x - rad), (int)floorf(torches[i].y - rad),
                                    (int)ceilf(torches[i].x + rad),  (int)ceilf(torches[i].y + rad),
                                    0, 0, 64, 64);
    }
  }

  // 2. Projectile & Flame glows (Fire Rod, Ice Rod, Lamp Flame, Somaria, Byrna).
  uint8_t magic = 0;
  for (int k = 0; k < 10; k++) {
    uint8_t tp = ancilla_type[k];
    if (tp == 0)
      continue;
    if (tp == 0x18 || tp == 0x19 || tp == 0x1c || tp == 0x35 ||
        (tp == 0x22 && ancilla_item_to_link[k] == 1)) {
      magic = (tp == 0x22) ? 0x35 : tp;
      continue;
    }

    uint8_t cr = 0, cg = 0, cb = 0;
    float rad = 0.0f, base_a = 0.0f;
    if (tp == 0x02) {
      // Fire Rod shot: fiery orange-amber glow.
      cr = 255; cg = 128; cb = 24;
      rad = 28.0f + 3.0f * sinf(t * 0.45f + (float)k);
      base_a = 104.0f;
    } else if (tp == 0x0b) {
      // Ice Rod shot head: compact crisp cyan-blue frost glow.
      cr = 96; cg = 216; cb = 255;
      rad = 18.0f + 2.0f * sinf(t * 0.50f + (float)k);
      base_a = 84.0f;
    } else if (tp == 0x13) {
      // Ice Rod trailing frost sparkles: small twinkling per-sparkle glints.
      float tw = 0.78f + 0.22f * sinf(t * 0.65f + (float)k * 2.3f);
      cr = 120; cg = 228; cb = 255;
      rad = 14.0f * tw;
      base_a = 72.0f * tw;
    } else if (tp == 0x11) {
      // Ice Rod wall shatter burst.
      cr = 148; cg = 232; cb = 255;
      rad = 26.0f;
      base_a = 88.0f;
    } else if (tp == 0x2f || tp == 0x34) {
      // Lamp flame / Skull Woods fire.
      float flick = 0.86f + 0.14f * sinf(t * 0.25f + (float)k * 1.9f);
      cr = 255; cg = 148; cb = 36;
      rad = 28.0f * flick;
      base_a = 88.0f * flick;
    } else if (tp == 0x01) {
      // Cane of Somaria bullet.
      cr = 255; cg = 104; cb = 64;
      rad = 24.0f;
      base_a = 78.0f;
    } else if (tp == 0x31) {
      // Cane of Byrna orbiting spark: warm golden-yellow two-tone glow tracking the orbiting star.
      float tw = 0.88f + 0.12f * sinf(t * 0.50f + (float)k);
      cr = 255; cg = 224; cb = 96;
      rad = 17.0f * tw;
      base_a = 94.0f * tw;
    } else if (tp == 0x0c) {
      // Master Sword magic beam: warm golden-yellow glow tracking the swirling star.
      float tw = 0.88f + 0.12f * sinf(t * 0.55f + (float)k);
      cr = 255; cg = 224; cb = 96;
      rad = 17.5f * tw;
      base_a = 96.0f * tw;
    } else if (tp == 0x04) {
      // Master Sword beam impact burst.
      cr = 255; cg = 228; cb = 112;
      rad = 22.0f;
      base_a = 96.0f;
    } else if (tp == 0x22 || tp == 0x29) {
      // Pendants (0x37 Green, 0x38 Red, 0x39 Blue) & Crystals (0x20) when dropped or held up.
      uint8_t item = ancilla_item_to_link[k];
      if (tp == 0x29 && (!(dung_savegame_state_bits & 0x8000) || byte_7E04C2 != 0))
        continue;
      float pulse = 0.85f + 0.15f * sinf(t * 0.14f + (float)k);
      if (item == 0x37) {
        cr = 72; cg = 240; cb = 112;
      } else if (item == 0x38) {
        cr = 255; cg = 88; cb = 96;
      } else if (item == 0x39) {
        cr = 88; cg = 176; cb = 255;
      } else if (item == 0x20) {
        cr = 168; cg = 212; cb = 255;
      } else {
        continue;
      }
      rad = 34.0f * pulse;
      base_a = 104.0f * pulse;
    } else {
      continue;
    }

    uint16_t ax_w = (uint16_t)ancilla_x_lo[k] | ((uint16_t)ancilla_x_hi[k] << 8);
    uint16_t ay_w = (uint16_t)ancilla_y_lo[k] | ((uint16_t)ancilla_y_hi[k] << 8);
    float cx = (float)(kBaseX + (int)(int16_t)(ax_w - BG2HOFS_copy2) + 8);
    float cy = (float)((int)(int16_t)(ay_w - BG2VOFS_copy2) + 8);
    if (tp == 0x0c || tp == 0x31) {
      // Track the exact swirling/orbiting leading star of Ancilla_SwordBeam / Ancilla31_ByrnaSpark.
      Point16U pt = Sparkle_PrepOamFromRadial(Ancilla_GetRadialProjection(g_ram[0x15800], g_ram[0x15808]));
      cx = (float)(kBaseX + (int)(int16_t)pt.x + 4);
      cy = (float)((int)(int16_t)pt.y + 4);
    } else if (tp == 0x0b) {
      // Slightly trail the Ice Rod head so it blends into the sparkle cluster.
      cx -= (float)((int8_t)ancilla_x_vel[k]) * 0.14f;
      cy -= (float)((int8_t)ancilla_y_vel[k]) * 0.14f;
    } else if (tp == 0x29) {
      // Dropped milestone pendant/crystal floats at height ancilla_z[k].
      cy -= (float)ancilla_z[k];
    }
    if (tp != 0x22 && tp != 0x29 && IsPointBehindHighPrioBg(ppu, band, cx, cy))
      continue;
    uint8_t a = (uint8_t)(base_a * br_scale);
    if (a <= 2)
      continue;
    bool is_pendant = (tp == 0x22 || tp == 0x29) &&
                      (ancilla_item_to_link[k] >= 0x37 && ancilla_item_to_link[k] <= 0x39);
    bool hot_core = (tp == 0x0c || tp == 0x04 || tp == 0x31 ||
                     tp == 0x0b || tp == 0x13 || tp == 0x11 || is_pendant);
    BIND_BLOOM_TEX();
    SetBloomColorsN64(cr, cg, cb, a, hot_core);
    rdpq_texture_rectangle_scaled(TILE0,
                                  (int)floorf(cx - rad), (int)floorf(cy - rad),
                                  (int)ceilf(cx + rad),  (int)ceilf(cy + rad),
                                  0, 0, 64, 64);
  }

  // 2b. Enemy fire & magic projectiles + Master Sword pull ceremony sprites.
  for (int k = 0; k < 16; k++) {
    if (sprite_state[k] == 0)
      continue;
    uint8_t st = sprite_type[k];
    uint8_t cr = 0, cg = 0, cb = 0;
    float rad = 0.0f, base_a = 0.0f;
    float ox = 8.0f, oy = 8.0f;
    bool hot_core = false;
    bool skip_occlude = false;
    if (st == 0x55 && sprite_E[k] != 0) {
      // Red fireball dot fired by Zoras, wall turrets, Blind, etc. (8x8 sprite).
      float tw = 0.90f + 0.10f * sinf(t * 0.45f + (float)k * 1.7f);
      cr = 255; cg = 96; cb = 36;
      rad = 11.5f * tw;
      base_a = 92.0f * tw;
      ox = 4.0f; oy = 4.0f;
    } else if (st == 0x87) {
      // Kodongo (mini-dino) fire breath.
      float flick = 0.86f + 0.14f * sinf(t * 0.35f + (float)k * 2.1f);
      cr = 255; cg = 136; cb = 28;
      rad = 24.0f * flick;
      base_a = 80.0f * flick;
    } else if (st == 0x70) {
      // King Helmasaur fireball.
      cr = 255; cg = 104; cb = 32;
      rad = 24.0f;
      base_a = 82.0f;
    } else if (st == 0x62) {
      // Master Sword pull ceremony (pendants, pedestal light well/fountain, light beams).
      uint8_t sub = sprite_subtype2[k];
      hot_core = true;
      skip_occlude = true;
      if (sub == 3) {
        // Rising / flashing / flying Pendants around the pedestal.
        uint8_t pflag = (sprite_ai_state[k] == 1) ? sprite_A[k] : sprite_oam_flags[k];
        if (pflag == 9) {
          cr = 88; cg = 176; cb = 255;   // Blue Pendant
        } else if (pflag == 11) {
          cr = 72; cg = 240; cb = 112;   // Green Pendant
        } else {
          cr = 255; cg = 88; cb = 96;    // Red Pendant (15)
        }
        float pulse = (sprite_ai_state[k] == 1)
                          ? (0.85f + 0.25f * sinf(t * 0.55f + (float)k * 2.0f))
                          : (0.88f + 0.12f * sinf(t * 0.22f + (float)k * 2.0f));
        rad = ((sprite_ai_state[k] == 1) ? 30.0f : 25.0f) * pulse;
        base_a = ((sprite_ai_state[k] == 1) ? 112.0f : 94.0f) * pulse;
      } else if (sub == 4) {
        // LightWell at pedestal while Pendants charge the Master Sword.
        float pulse = 0.82f + 0.18f * sinf(t * 0.28f);
        cr = 208; cg = 242; cb = 255;
        rad = 42.0f * pulse;
        base_a = 96.0f * pulse;
        ox = 2.0f; oy = 12.0f;
      } else if (sub == 1) {
        // LightFountain erupting from the pedestal.
        float pulse = 0.85f + 0.15f * sinf(t * 0.40f);
        cr = 255; cg = 246; cb = 176;
        rad = (52.0f + 16.0f * (float)sprite_graphics[k]) * pulse;
        base_a = 118.0f * pulse;
        ox = 2.0f; oy = 12.0f;
      } else if (sub == 2) {
        // Radiating light beams from the Master Sword.
        cr = 255; cg = 248; cb = 192;
        rad = 18.0f;
        base_a = 72.0f;
      } else {
        continue;
      }
    } else {
      continue;
    }

    uint16_t sx_w = (uint16_t)sprite_x_lo[k] | ((uint16_t)sprite_x_hi[k] << 8);
    uint16_t sy_w = (uint16_t)sprite_y_lo[k] | ((uint16_t)sprite_y_hi[k] << 8);
    float cx = (float)(kBaseX + (int)(int16_t)(sx_w - BG2HOFS_copy2)) + ox;
    float cy = (float)((int)(int16_t)(sy_w - BG2VOFS_copy2) - (int)sprite_z[k]) + oy;
    if (cx + rad < (float)s_vis_x0 || cx - rad > (float)s_vis_x1 ||
        cy + rad < (float)band->y0 || cy - rad > (float)band->y1)
      continue;
    if (!skip_occlude && IsPointBehindHighPrioBg(ppu, band, cx, cy))
      continue;
    uint8_t a = (uint8_t)(base_a * br_scale);
    if (a <= 2)
      continue;
    BIND_BLOOM_TEX();
    SetBloomColorsN64(cr, cg, cb, a, hot_core);
    rdpq_texture_rectangle_scaled(TILE0,
                                  (int)floorf(cx - rad), (int)floorf(cy - rad),
                                  (int)ceilf(cx + rad),  (int)ceilf(cy + rad),
                                  0, 0, 64, 64);
  }

  #undef BIND_BLOOM_TEX

  // 3. Medallion spells (Ether, Bombos, Quake) & Master Sword pull blooms.
  if (magic) {
    drew_any = true;
    float lx = (float)(kBaseX + (int)(int16_t)(link_x_coord - BG2HOFS_copy2) + 8);
    float ly = (float)((int)(int16_t)(link_y_coord - BG2VOFS_copy2) + 8);

    if (magic == 0x18) {
      // Ether Medallion: crackling electric cyan-white bloom + expanding shock ring.
      float pulse = 0.72f + 0.28f * sinf(t * 0.55f);
      float ring_t = fmodf(t * 0.045f, 1.0f);
      DrawRadialTexN64(s_n64_radial_bloom, lx, ly, 76.0f + 26.0f * pulse,
                       112, 232, 255, (uint8_t)(108.0f * pulse * br_scale), true);
      DrawRadialTexN64(s_n64_lantern_glow, lx, ly, 28.0f + 104.0f * ring_t,
                       188, 248, 255, (uint8_t)(92.0f * (1.0f - ring_t) * br_scale), true);
    } else if (magic == 0x19) {
      // Bombos Medallion: intense fiery amber-gold bloom + outer heat wave ring.
      float pulse = 0.75f + 0.25f * sinf(t * 0.42f);
      float ring_t = fmodf(t * 0.04f, 1.0f);
      DrawRadialTexN64(s_n64_radial_bloom, lx, ly, 82.0f + 30.0f * pulse,
                       255, 140, 32, (uint8_t)(116.0f * pulse * br_scale), false);
      DrawRadialTexN64(s_n64_lantern_glow, lx, ly, 32.0f + 108.0f * ring_t,
                       255, 204, 72, (uint8_t)(88.0f * (1.0f - ring_t) * br_scale), false);
    } else if (magic == 0x1c) {
      // Quake Medallion: expanding golden seismic shockwave rings + warm core glow.
      float pulse = 0.75f + 0.25f * sinf(t * 0.35f);
      float ring1 = fmodf(t * 0.055f, 1.0f);
      float ring2 = fmodf(t * 0.055f + 0.5f, 1.0f);
      DrawRadialTexN64(s_n64_radial_bloom, lx, ly, 64.0f + 16.0f * pulse,
                       255, 200, 64, (uint8_t)(88.0f * pulse * br_scale), false);
      DrawRadialTexN64(s_n64_lantern_glow, lx, ly, 20.0f + 116.0f * ring1,
                       255, 224, 96, (uint8_t)(96.0f * (1.0f - ring1) * br_scale), false);
      DrawRadialTexN64(s_n64_lantern_glow, lx, ly, 20.0f + 116.0f * ring2,
                       255, 184, 56, (uint8_t)(80.0f * (1.0f - ring2) * br_scale), false);
    } else if (magic == 0x35) {
      // Master Sword pull: radiant golden-white heavenly bloom centered on Link's raised blade.
      float pulse = 0.80f + 0.20f * sinf(t * 0.20f);
      DrawRadialTexN64(s_n64_radial_bloom, lx + 6.0f, ly - 10.0f, 84.0f + 22.0f * pulse,
                       255, 248, 188, (uint8_t)(122.0f * pulse * br_scale), true);
      DrawRadialTexN64(s_n64_lantern_glow, lx + 6.0f, ly - 10.0f, 52.0f + 24.0f * pulse,
                       184, 240, 255, (uint8_t)(64.0f * pulse * br_scale), true);
    }
  }

  // 4. Thieves' Town (Blind's Boss Room 0xac): volumetric sunlight shaft & soft floor bounce
  //    when the cracked attic floor (room 0x65) has been bombed open.
  if (eff_mod == 7 && room_br > 0.02f && dungeon_room_index == 0xac && (save_dung_info[0x65] & 0x100)) {
    float cx = (float)(kBaseX + (int)(int16_t)(0x1980 - BG2HOFS_copy2));
    float cy = (float)((int)(int16_t)(0x1568 - BG2VOFS_copy2));
    if (cx > -80.0f && cx < 400.0f && cy > -80.0f && cy < 320.0f) {
      drew_any = true;

      // Steady soft golden-white bounce glow on the 64x64 floor patch.
      DrawRadialTexN64(s_n64_radial_bloom, cx, cy, 40.0f,
                       255, 248, 200, (uint8_t)(74.0f * room_br), true);

      // Feathered volumetric sunlight shaft tapering from ceiling hole to the bottom corners of the bright patch.
      float top_y = (float)band->y0;
      float bot_y = cy + 38.0f;
      if (bot_y > (float)band->y1) bot_y = (float)band->y1;
      if (bot_y > top_y + 4.0f) {
        rdpq_set_mode_standard();
        rdpq_mode_tlut(TLUT_NONE);
        rdpq_mode_alphacompare(0);
        rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
        rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
        s_loaded_tlut_kind = 0;

        float a_top = 0.24f * room_br;
        float a_bot = 0.17f * room_br;
        float r = 1.0f, g = 0.97f, b = 0.80f;

        // Tapers from 44px at the ceiling to 72px (bright core +/-28px, soft feather +/-36px)
        // reaching cleanly into the bottom corners of the 64x64 illuminated floor area.
        float tx0 = cx - 22.0f, tx1 = cx - 12.0f, tx2 = cx + 12.0f, tx3 = cx + 22.0f;
        float bx0 = cx - 36.0f, bx1 = cx - 28.0f, bx2 = cx + 28.0f, bx3 = cx + 36.0f;

        float v_t0[6] = { tx0, top_y, r, g, b, 0.0f };
        float v_t1[6] = { tx1, top_y, r, g, b, a_top };
        float v_t2[6] = { tx2, top_y, r, g, b, a_top };
        float v_t3[6] = { tx3, top_y, r, g, b, 0.0f };
        float v_b0[6] = { bx0, bot_y, r, g, b, 0.0f };
        float v_b1[6] = { bx1, bot_y, r, g, b, a_bot };
        float v_b2[6] = { bx2, bot_y, r, g, b, a_bot };
        float v_b3[6] = { bx3, bot_y, r, g, b, 0.0f };

        // Left feathered edge
        rdpq_triangle(&TRIFMT_SHADE, v_t0, v_t1, v_b1);
        rdpq_triangle(&TRIFMT_SHADE, v_t0, v_b1, v_b0);
        // Bright center shaft
        rdpq_triangle(&TRIFMT_SHADE, v_t1, v_t2, v_b2);
        rdpq_triangle(&TRIFMT_SHADE, v_t1, v_b2, v_b1);
        // Right feathered edge
        rdpq_triangle(&TRIFMT_SHADE, v_t2, v_t3, v_b3);
        rdpq_triangle(&TRIFMT_SHADE, v_t2, v_b3, v_b2);
      }
    }
  }

  // 5. Indoor Window Lights (object 0x70, e.g. Light World Blind's Hideout & Sanctuary):
  //    non-tapering feathered vertical volumetric light shafts + soft floor bounce glow.
  if (eff_mod == 7 && room_br > 0.02f && g_n64_window_light_count > 0 &&
      g_n64_window_light_room == dungeon_room_index) {
    for (int wi = 0; wi < g_n64_window_light_count; wi++) {
      float cx = (float)(kBaseX + (int)(int16_t)(g_n64_window_lights[wi].x - BG2HOFS_copy2)) + 16.0f;
      float wy = (float)((int)(int16_t)(g_n64_window_lights[wi].y - BG2VOFS_copy2));
      if (cx < -48.0f || cx > 368.0f || wy + 88.0f < (float)band->y0 || wy - 8.0f > (float)band->y1)
        continue;
      drew_any = true;

      // Soft warm floor bounce glow on the illuminated floor patch.
      DrawRadialTexN64(s_n64_radial_bloom, cx, wy + 64.0f, 26.0f,
                       255, 248, 200, (uint8_t)(56.0f * room_br), true);

      // Straight (non-tapering) feathered volumetric sunlight column from window to floor.
      float top_y = wy + 8.0f;
      float bot_y = wy + 78.0f;
      if (top_y < (float)band->y0) top_y = (float)band->y0;
      if (bot_y > (float)band->y1) bot_y = (float)band->y1;
      if (bot_y > top_y + 4.0f) {
        rdpq_set_mode_standard();
        rdpq_mode_tlut(TLUT_NONE);
        rdpq_mode_alphacompare(0);
        rdpq_mode_combiner(RDPQ_COMBINER_SHADE);
        rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
        s_loaded_tlut_kind = 0;

        float a_top = 0.22f * room_br;
        float a_bot = 0.14f * room_br;
        float r = 1.0f, g = 0.97f, b = 0.80f;

        float x0 = cx - 20.0f, x1 = cx - 12.0f, x2 = cx + 12.0f, x3 = cx + 20.0f;
        float v_t0[6] = { x0, top_y, r, g, b, 0.0f };
        float v_t1[6] = { x1, top_y, r, g, b, a_top };
        float v_t2[6] = { x2, top_y, r, g, b, a_top };
        float v_t3[6] = { x3, top_y, r, g, b, 0.0f };
        float v_b0[6] = { x0, bot_y, r, g, b, 0.0f };
        float v_b1[6] = { x1, bot_y, r, g, b, a_bot };
        float v_b2[6] = { x2, bot_y, r, g, b, a_bot };
        float v_b3[6] = { x3, bot_y, r, g, b, 0.0f };

        rdpq_triangle(&TRIFMT_SHADE, v_t0, v_t1, v_b1);
        rdpq_triangle(&TRIFMT_SHADE, v_t0, v_b1, v_b0);
        rdpq_triangle(&TRIFMT_SHADE, v_t1, v_t2, v_b2);
        rdpq_triangle(&TRIFMT_SHADE, v_t1, v_b2, v_b1);
        rdpq_triangle(&TRIFMT_SHADE, v_t2, v_t3, v_b3);
        rdpq_triangle(&TRIFMT_SHADE, v_t2, v_b3, v_b2);
      }
    }
  }

  if (drew_any) {
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
  }
}

// Fast single-scan dark-dungeon lantern mask renderer:
// Replaces 3 full-screen tilemap scans (~1,100 CI4 rects) with 1 scan, 4 solid
// outer-band fill rects, and ~100 CI4 cone tiles reused for both Pass A and Pass B.
static void DrawLanternMaskPasses(Ppu *ppu, const PpuBand *band, uint8_t ts_bg,
                                  uint8_t dark_alpha) {
  if (dark_alpha == 0 || !ts_bg)
    return;
  if (s_n64_effects_enabled) {
    DrawLanternMaskN64(band, dark_alpha);
    return;
  }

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
  if (!s_wave_buf_alloc) {
    s_wave_buf = surface_alloc(FMT_RGBA16, kScreenW, 224);
    s_wave_buf_alloc = (s_wave_buf.buffer != NULL);
  }
  BuildN64EffectTextures();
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
  s_n64_fx_frame++;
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

  bool frame_has_wave = false;
  for (int bi = 0; bi < bc.count; bi++) {
    if (bc.bands[bi].has_hscroll_wave[0] || bc.bands[bi].has_hscroll_wave[1]) {
      frame_has_wave = true;
      break;
    }
  }
  if (!frame_has_wave) {
    s_wave_amp = 0.0f;
  } else if (!s_wave_buf_alloc) {
    s_wave_buf = surface_alloc(FMT_RGBA16, kScreenW, 224);
    s_wave_buf_alloc = (s_wave_buf.buffer != NULL);
  }
  s_fb_wave_mode = frame_has_wave && s_wave_buf_alloc;
  if (s_fb_wave_mode) {
    // Anchor waving BG layers to stationary odd scanline 1 (BG2HOFS_copy2) so s_wave_buf
    // never jumps horizontally with scanline 0's HDMA offset before the sine wave is applied.
    for (int bi = 0; bi < bc.count; bi++) {
      PpuBand *wb = &bc.bands[bi];
      if (wb->y1 - wb->y0 >= 2) {
        int odd_y = (wb->y0 & 1) ? wb->y0 : (wb->y0 + 1);
        if (wb->has_hscroll_wave[0]) wb->bgLayer[0].hScroll = s_scan_hscroll[odd_y][0];
        if (wb->has_hscroll_wave[1]) wb->bgLayer[1].hScroll = s_scan_hscroll[odd_y][1];
      }
    }
  }

  if (s_sprite_zmode && !s_sprite_zbuf_alloc) {
    s_sprite_zbuf = surface_alloc(FMT_RGBA16, kScreenW, 224);
    s_sprite_zbuf_alloc = (s_sprite_zbuf.buffer != NULL);
  }
  if (!s_sprite_zbuf_alloc)
    s_sprite_zmode = false;
  bool zprepass_pending = s_sprite_zmode;
  rdpq_attach(s_fb_wave_mode ? &s_wave_buf : surf, s_sprite_zmode ? &s_sprite_zbuf : NULL);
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

    uint8_t active_math = (uint8_t)((band->screenEnabled[0] & band->mathEnabled & 0x1f) |
                                    (band->mathEnabled & 0x20));
    bool has_fixed = (band->fixedColorR | band->fixedColorG | band->fixedColorB) != 0;
    bool has_cw_split = BandHasColorWindowSplit(band);
    bool has_layer_iris = BandHasLayerIrisMask(band);
    bool whole_screen_fixed_math =
        !has_cw_split && active_math && band->preventMathMode == 0 &&
        (has_fixed || (band->halfColor && !band->addSubscreen)) &&
        (!band->addSubscreen || band->screenEnabled[1] == 0);
    // On SNES, when backdrop math is enabled (bit 5) and subscreen has no pixel (s==0),
    // the backdrop still combines with COLDATA (e.g. Death Mountain sky haze (6,12,12)).
    bool backdrop_fixed_math =
        !has_cw_split && (band->mathEnabled & (1 << 5)) && band->preventMathMode == 0 &&
        (has_fixed || (band->halfColor && !band->addSubscreen));

    // Fill backdrop with CGRAM[0] (dimmed by brightness, plus exact fixed math if active).
    uint16_t bgc = ppu->cgram[0];
    int br_c = bgc & 0x1f, bg_c = (bgc >> 5) & 0x1f, bb_c = (bgc >> 10) & 0x1f;
    if (backdrop_fixed_math) {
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
    // - Only layers actually enabled on Mainscreen (plus Backdrop bit 0x20) can participate.
    //   For example, the Title Screen sets TM=0x15, TS=0x02, CGADSUB=0x22: BG2 is NOT on
    //   Mainscreen, so only Backdrop (0x20) blends with Subscreen BG2 (at 100% exact color).
    // - If mathEnabled targets specific enabled Mainscreen layers, draw math-enabled
    //   Mainscreen layers, then blended Subscreen, then non-math Mainscreen layers opaque on top.
    bool sub_active = band->addSubscreen && active_math && band->screenEnabled[1] &&
                      band->preventMathMode != 3;
    bool sub_backdrop_only = sub_active && ((active_math & 0x1f) == 0);
    bool defer_hud = s_fb_wave_mode ||
                     ((has_cw_split || has_layer_iris) && !(band->mathEnabled & (1 << 2))) ||
                     (s_n64_effects_enabled && main_module_index == 14 &&
                      (submodule_index == 2 || submodule_index == 11));

    if (sub_backdrop_only) {
      // Any BG layer drawn opaque on Mainscreen completely covers itself on Subscreen
      // (e.g. Tower of Hera pit rooms set TM=0x16, TS=3 so BG2 would otherwise draw twice).
      uint8_t sub_en = band->halfColor
                           ? band->screenEnabled[1]
                           : (uint8_t)(band->screenEnabled[1] & ~(band->screenEnabled[0] & 0x03));
      // When Mainscreen BG2 is opaque over Subscreen BG1 (Tower of Hera / Death Mountain),
      // build BG2's opaque cover grid first and skip BG1 tiles completely hidden behind BG2.
      s_bg2_culls_bg1 = !band->halfColor && (sub_en & 1) && (band->screenEnabled[0] & 2) &&
                        (s_fb_wave_mode || (!band->has_hscroll_wave[0] && !band->has_hscroll_wave[1])) &&
                        !(band->mosaicSize > 1 && (band->mosaicEnabled & 3));
      if (band->halfColor) {
        rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
        rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
        DrawScreenLayersMask(ppu, band, sub_en, 0, true);
        rdpq_mode_blender(0);
      } else if (!band->subtractColor && (ppu->cgram[0] & 0x7fff) != 0) {
        BuildSubBackdropTlut4bpp(ppu, band->brightness);
        DrawScreenLayersMask(ppu, band, sub_en, 0x1f, true);
      } else {
        DrawScreenLayersMask(ppu, band, sub_en, 0, true);
      }
      s_bg2_culls_bg1 = false;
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
      } else if (!(math_en & (1 << 4)) && (non_math_en & (1 << 4))) {
        // BG-only subscreen math with opaque Sprites (e.g. Watergate / Swamp Palace /
        // Ice Palace with CGADSUB=0x62, TM=0x16, TS=0x01): preserve exact SNES Mode 1
        // priority so Link (Spr prio 2) walks over the translucent floor (BG2 prio 0 + TS)
        // while staying behind door archways and upper walls (BG2 prio 1).
        uint8_t en = main_en;
        if (s_fb_wave_mode)
          en &= (uint8_t)~(1 << 4);
        s_bg1_culls_bg2 = false;
        if (en & (1 << 2)) DrawBgLayerRdp(ppu, band, 2, 0, true, false);
        if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 0, 0);
        if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 1, 0);
        if (math_en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 0, false, false);
        if (math_en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 0, false, false);
        if (band->halfColor) {
          rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
          rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
          DrawSubscreenWindowed(ppu, band, 0);
          rdpq_mode_blender(0);
        } else {
          BuildSubAdditiveTlut4bpp(ppu, band->brightness);
          rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
          rdpq_set_fog_color(RGBA32(0, 0, 0, 144));
          DrawSubscreenWindowed(ppu, band, 0x1f);
          rdpq_mode_blender(0);
        }
        if (non_math_en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 0, false, false);
        if (non_math_en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 0, false, false);
        if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 2, 0);
        if (en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 1, false, false);
        if (en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 1, false, false);
        if (en & (1 << 4)) DrawSpritesLayerSlot(ppu, band, 3, 0);
        if (!defer_hud && (en & (1 << 2))) {
          N64CItems_DrawHudFrameRdp();
          rdpq_set_mode_standard();
          rdpq_mode_tlut(TLUT_RGBA16);
          rdpq_mode_alphacompare(1);
          rdpq_mode_filter(FILTER_POINT);
          DrawBgLayerRdp(ppu, band, 2, 1, true, false);
        }
      } else {
        if (band->halfColor) {
          DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);
          uint8_t oi = BYTE(overlay_index);
          bool use_n64_forest = s_n64_effects_enabled &&
                                (oi == 0x9d || oi == 0x97 || oi == 0x9e);
          bool use_n64_rain = s_n64_effects_enabled && (oi == 0x9f);
          if (use_n64_forest) {
            DrawForestOverlayN64(ppu, band, oi);
          } else if (use_n64_rain) {
            DrawRainOverlayN64(band, false);
          } else {
            rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
            rdpq_set_fog_color(RGBA32(0, 0, 0, 128));
            DrawSubscreenWindowed(ppu, band, 0);
            rdpq_mode_blender(0);
          }
        } else {
          // Pure additive subscreen (e.g. rain/storm lightning CGADSUB=0x32).
          uint8_t oi = BYTE(overlay_index);
          bool use_n64_rain = s_n64_effects_enabled && (oi == 0x9f);
          if (use_n64_rain) {
            // Draw normal un-clipped terrain, then layer N64 overhead lightning flash + rain.
            DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);
            DrawRainOverlayN64(band, true);
          } else {
            // Pure additive subscreen (e.g. rain/storm lightning CGADSUB=0x32):
            // draw mainscreen at clean 1x brightness (never 2x-clipped) and blend
            // brightened subscreen on top without RDP additive wrap.
            BuildSubAdditiveTlut4bpp(ppu, band->brightness);
            DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);
            rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
            rdpq_set_fog_color(RGBA32(0, 0, 0, 144));
            DrawSubscreenWindowed(ppu, band, 0x1f);
            rdpq_mode_blender(0);
          }
        }
        DrawScreenLayersMask(ppu, band, non_math_en, 0, !defer_hud);
      }
    } else {
      DrawScreenLayers(ppu, band, 0, whole_screen_fixed_math ? band->mathEnabled : 0, !defer_hud);
    }

    // N64-enhanced dungeon torch glows, Fire/Ice Rod & Cane glows, and Medallion/Master Sword blooms.
    DrawLightsAndBloomsN64(ppu, band);

    // Apply per-scanline SNES Color Window + indoor layer-window iris.
    if (has_cw_split || has_layer_iris || s_scan_win[band->y0].clipMode != 0) {
      bool window_tint = has_cw_split && active_math &&
                         (has_fixed || (band->halfColor && !band->addSubscreen));
      DrawColorWindowPass(band, window_tint, has_layer_iris);
    }

    // Draw deferred BG3 prio 1 (HUD hearts/rupees/dialog box) on top of window/iris.
    if (defer_hud && !s_fb_wave_mode && (band->screenEnabled[0] & (1 << 2))) {
      N64CItems_DrawHudFrameRdp();
      rdpq_set_mode_standard();
      rdpq_mode_tlut(TLUT_RGBA16);
      rdpq_mode_alphacompare(1);
      rdpq_mode_filter(FILTER_POINT);
      DrawBgLayerRdp(ppu, band, 2, 1, true, false);
    }
  }

  // Fast N64 RDP framebuffer wave pass (e.g. Magic Mirror / Dark World warp):
  // Blit the already-rendered 60fps world surface in 4px horizontal strips shifted
  // by the HDMA wave table (~1ms total instead of 2,200+ uncoalesced per-tile wave rects).
  if (s_fb_wave_mode) {
    rdpq_detach();
    s_fb_wave_mode = false;
    rdpq_attach(surf, NULL);
    if (s_vis_x0 > 0 || s_vis_x1 < kScreenW) {
      rdpq_set_scissor(0, 0, kScreenW, 224);
      rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
      if (s_vis_x0 > 0) SafeFillRect(0, 0, s_vis_x0, 224);
      if (s_vis_x1 < kScreenW) SafeFillRect(s_vis_x1, 0, kScreenW, 224);
    }
    int vis_w = s_vis_x1 - s_vis_x0;
    for (int bi = 0; bi < bc.count; bi++) {
      const PpuBand *band = &bc.bands[bi];
      if (band->y0 >= band->y1)
        continue;
      rdpq_set_scissor(s_vis_x0, band->y0, s_vis_x1, band->y1);
      if (band->forcedBlank) {
        rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
        SafeFillRect(s_vis_x0, band->y0, s_vis_x1, band->y1);
        continue;
      }
      if (band->has_hscroll_wave[0] || band->has_hscroll_wave[1]) {
        int wlayer = band->has_hscroll_wave[1] ? 1 : 0;
        int ref_hs = (int)s_scan_hscroll[1][wlayer];

        // Whole-screen smooth amplitude ramp (0 -> max -> 0):
        // Use exact MirrorWarp/KillAgahnim phase when active so waving_in never dips
        // during the first frames or HDMA zero-crossings; fall back to top-32px check.
        bool waving_in = false;
        if (main_module_index == 9 && (submodule_index == 35 || submodule_index == 44)) {
          waving_in = (subsubmodule_index <= 2);
        } else if (main_module_index == 21) {
          waving_in = (submodule_index <= 3);
        } else {
          for (int k = 0; k <= 24; k += 8) {
            if (WrapDelta10(ref_hs, (int)s_scan_hscroll[k][wlayer]) != 0) {
              waving_in = true;
              break;
            }
          }
        }
        if (waving_in) {
          s_wave_amp += 0.28f;
          if (s_wave_amp > 10.0f) s_wave_amp = 10.0f;
        } else {
          s_wave_amp -= 0.26f;
          if (s_wave_amp < 0.0f) s_wave_amp = 0.0f;
        }

        if (s_wave_amp <= 0.05f) {
          rdpq_set_mode_copy(false);
          rdpq_tex_blit(&s_wave_buf, (float)s_vis_x0, (float)band->y0, &(rdpq_blitparms_t){
            .s0 = s_vis_x0, .t0 = band->y0, .width = vis_w, .height = band->y1 - band->y0,
          });
        } else {
          // Smoothstep ease on the normalized 0..1 envelope for organic acceleration/deceleration.
          float u = s_wave_amp * 0.1f;
          float amp = 10.0f * (u * u * (3.0f - 2.0f * u));

          // Fill black behind the waved ribbon so shifted edges reveal clean black borders
          // instead of clamped/stretched edge pixels.
          rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
          SafeFillRect(s_vis_x0, band->y0, s_vis_x1, band->y1);

          // True N64 hardware bilinear-sheared triangle ribbon:
          // Shift vertex X by +dx(y) while keeping S in [fx0, fx1] so the entire frame
          // waves cleanly inside the black border with 1-scanline bilinear smoothness.
          rdpq_set_mode_standard();
          rdpq_mode_tlut(TLUT_NONE);
          rdpq_mode_alphacompare(0);
          rdpq_mode_combiner(RDPQ_COMBINER_TEX);
          rdpq_mode_filter(FILTER_BILINEAR);

          int strip_h = (vis_w <= 256) ? 7 : 5;
          float phase_t = (float)s_n64_fx_frame * 0.22f;
          float fx0 = (float)s_vis_x0;
          float fx1 = (float)s_vis_x1;

          float dx0 = amp * sinf((float)band->y0 * 0.055f - phase_t);
          for (int y = band->y0; y < band->y1; y += strip_h) {
            int y_end = (y + strip_h <= band->y1) ? (y + strip_h) : (int)band->y1;
            float dx1 = amp * sinf((float)y_end * 0.055f - phase_t);

            int y_load_end = (y_end < 224) ? (y_end + 1) : 224;
            rdpq_tex_upload_sub(TILE0, &s_wave_buf, NULL, s_vis_x0, y, s_vis_x1, y_load_end);

            float fy0 = (float)y;
            float fy1 = (float)y_end;
            float v_tl[5] = { fx0 + dx0, fy0, fx0, fy0, 1.0f };
            float v_tr[5] = { fx1 + dx0, fy0, fx1, fy0, 1.0f };
            float v_bl[5] = { fx0 + dx1, fy1, fx0, fy1, 1.0f };
            float v_br[5] = { fx1 + dx1, fy1, fx1, fy1, 1.0f };
            rdpq_triangle(&TRIFMT_TEX, v_tl, v_tr, v_br);
            rdpq_triangle(&TRIFMT_TEX, v_tl, v_br, v_bl);
            dx0 = dx1;
          }
        }
      } else {
        rdpq_set_mode_copy(false);
        rdpq_tex_blit(&s_wave_buf, (float)s_vis_x0, (float)band->y0, &(rdpq_blitparms_t){
          .s0 = s_vis_x0, .t0 = band->y0, .width = vis_w, .height = band->y1 - band->y0,
        });
      }
      // Draw sprites (Link, mirror sparkles, etc.) un-waved on top of the waved world.
      if (band->screenEnabled[0] & (1 << 4)) {
        s_loaded_tlut_kind = 0;
        rdpq_set_mode_standard();
        rdpq_mode_tlut(TLUT_RGBA16);
        rdpq_mode_alphacompare(1);
        rdpq_mode_filter(FILTER_POINT);
        for (int pr = 0; pr < 4; pr++)
          DrawSpritesLayerSlot(ppu, band, pr, 0);
      }
      if (band->screenEnabled[0] & (1 << 2)) {
        s_loaded_tlut_kind = 0;
        s_scan_gen++;
        N64CItems_DrawHudFrameRdp();
        rdpq_set_mode_standard();
        rdpq_mode_tlut(TLUT_RGBA16);
        rdpq_mode_alphacompare(1);
        rdpq_mode_filter(FILTER_POINT);
        DrawBgLayerRdp(ppu, band, 2, 1, true, false);
      }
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
