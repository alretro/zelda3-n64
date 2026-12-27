#include "n64_rdp_ppu.h"

#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"

enum {
  kBankTiles = 64,
  kBankWidth = 128,   // 16 tiles * 8 px
  kBankHeight = 32,   // 4 tiles * 8 px
  kBankStride = 64,   // 128 px * 4 bpp / 8
  kBankBytes = 2048,  // fits in lower half of TMEM alongside 2 KB TLUT
  kNum4bppBanks = 32, // 2048 4bpp tiles = 64 KB VRAM
  kNum2bppBanks = 16, // 1024 2bpp tiles = 16 KB VRAM window for BG3
  kMaxBands = 32,
  kMaxTileDraws = 1024,
};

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
static uint16_t s_vram_shadow_4bpp[0x8000];
static uint16_t s_vram_shadow_2bpp[0x2000];
static uint16_t s_bg3_tile_adr_cached = 0xFFFF;

// Per-frame checked flags so each bank is scanned against shadow VRAM at most once per frame.
static uint32_t s_bank4_checked_mask;
static uint16_t s_bank2_checked_mask;

// 256-entry RGBA5551 TLUTs (8-byte aligned for rdpq_tex_upload_tlut).
static uint16_t s_tlut_4bpp[256] __attribute__((aligned(16)));
static uint16_t s_tlut_4bpp_math[256] __attribute__((aligned(16)));
static uint16_t s_tlut_2bpp[128] __attribute__((aligned(16)));
static int s_loaded_tlut_kind;  // 0=none, 1=4bpp, 2=2bpp, 3=4bpp_math

// Per-scanline color/layer window state (captured without splitting BG bands).
typedef struct ScanlineWin {
  uint8_t w1l, w1r, w2l, w2r;
  uint8_t cw_flags;       // (windowsel >> 20) & 0xf  (Window 5: Color Window)
  uint8_t bg1_win_flags;  // windowsel & 0xf          (BG1 window flags)
  uint8_t bg2_win_flags;  // (windowsel >> 4) & 0xf   (BG2 window flags for indoor iris)
  uint8_t screenWindowed0;// ppu->screenWindowed[0]   (TMW)
  uint8_t clipMode;
  uint8_t preventMathMode;
} ScanlineWin;

static ScanlineWin s_scan_win[224];

// O(N) bank-binning buffers for BG tile draws.
typedef struct TileDraw {
  int16_t sx;
  int16_t sy;
  uint8_t local_t;
  uint8_t pal;
  uint8_t flip;  // bit0=hflip, bit1=vflip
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
  BgLayer bgLayer[3];
} PpuBand;

typedef struct BandCollector {
  PpuBand bands[kMaxBands];
  int count;
  bool saw_mode7;
} BandCollector;

static bool BandStateMatches(const PpuBand *b, const Ppu *ppu) {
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
      b->fixedColorB != ppu->fixedColorB) {
    return false;
  }
  for (int i = 0; i < 3; i++) {
    if (b->bgLayer[i].hScroll != ppu->bgLayer[i].hScroll ||
        b->bgLayer[i].vScroll != ppu->bgLayer[i].vScroll ||
        b->bgLayer[i].tilemapAdr != ppu->bgLayer[i].tilemapAdr ||
        b->bgLayer[i].tileAdr != ppu->bgLayer[i].tileAdr ||
        b->bgLayer[i].tilemapWider != ppu->bgLayer[i].tilemapWider ||
        b->bgLayer[i].tilemapHigher != ppu->bgLayer[i].tilemapHigher) {
      return false;
    }
  }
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
    sw->clipMode = ppu->clipMode;
    sw->preventMathMode = ppu->preventMathMode;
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
  for (int i = 0; i < 3; i++)
    b->bgLayer[i] = ppu->bgLayer[i];
}

static void EnsureBank4bpp(const Ppu *ppu, int bank) {
  uint32_t bit = 1u << bank;
  if (s_bank4_checked_mask & bit)
    return;
  s_bank4_checked_mask |= bit;

  int base_word = bank * kBankTiles * 16;
  const uint16_t *src = &ppu->vram[base_word];
  uint16_t *sh = &s_vram_shadow_4bpp[base_word];
  uint8_t *dst_bank = s_atlas_4bpp[bank];
  bool dirty = false;

  for (int lt = 0; lt < kBankTiles; lt++) {
    const uint16_t *tsrc = src + lt * 16;
    uint16_t *tsh = sh + lt * 16;
    if (memcmp(tsrc, tsh, 32) == 0)
      continue;
    memcpy(tsh, tsrc, 32);
    dirty = true;

    int col4 = (lt & 15) * 4;
    int ty = (lt >> 4) * 8;
    for (int r = 0; r < 8; r++) {
      uint32_t w0 = tsrc[r];
      uint32_t w1 = tsrc[r + 8];
      uint32_t p = s_plane_to_nibble[w0 & 0xff] |
                   (s_plane_to_nibble[w0 >> 8] << 1) |
                   (s_plane_to_nibble[w1 & 0xff] << 2) |
                   (s_plane_to_nibble[w1 >> 8] << 3);
      *(uint32_t *)&dst_bank[(ty + r) * kBankStride + col4] = p;
    }
  }

  if (dirty)
    data_cache_hit_writeback(dst_bank, kBankBytes);
}

static void EnsureBank2bpp(const Ppu *ppu, uint16_t tile_adr, int bank) {
  if (tile_adr != s_bg3_tile_adr_cached) {
    memset(s_vram_shadow_2bpp, 0xff, sizeof(s_vram_shadow_2bpp));
    s_bg3_tile_adr_cached = tile_adr;
    s_bank2_checked_mask = 0;
  }
  uint16_t bit = (uint16_t)(1u << bank);
  if (s_bank2_checked_mask & bit)
    return;
  s_bank2_checked_mask |= bit;

  int bank_word_off = bank * kBankTiles * 8;
  uint16_t *sh = &s_vram_shadow_2bpp[bank_word_off];
  uint8_t *dst_bank = s_atlas_2bpp[bank];
  bool dirty = false;

  for (int lt = 0; lt < kBankTiles; lt++) {
    int vram_off = (tile_adr + bank_word_off + lt * 8) & 0x7fff;
    const uint16_t *tsrc = &ppu->vram[vram_off];
    uint16_t *tsh = sh + lt * 8;
    if (memcmp(tsrc, tsh, 16) == 0)
      continue;
    memcpy(tsh, tsrc, 16);
    dirty = true;

    int col4 = (lt & 15) * 4;
    int ty = (lt >> 4) * 8;
    for (int r = 0; r < 8; r++) {
      uint32_t w0 = tsrc[r];
      uint32_t p = s_plane_to_nibble[w0 & 0xff] |
                   (s_plane_to_nibble[w0 >> 8] << 1);
      *(uint32_t *)&dst_bank[(ty + r) * kBankStride + col4] = p;
    }
  }

  if (dirty)
    data_cache_hit_writeback(dst_bank, kBankBytes);
}

static inline uint16_t SnesColorToRgba5551(uint16_t c, uint8_t b, uint16_t alpha) {
  uint32_t r = ((c & 0x1f) * b) / 15;
  uint32_t g = (((c >> 5) & 0x1f) * b) / 15;
  uint32_t bl = (((c >> 10) & 0x1f) * b) / 15;
  return (uint16_t)((r << 11) | (g << 6) | (bl << 1) | alpha);
}

static void BuildTluts(const Ppu *ppu, uint8_t brightness) {
  for (int i = 0; i < 256; i++) {
    uint16_t alpha = (i & 0xf) ? 1 : 0;
    s_tlut_4bpp[i] = SnesColorToRgba5551(ppu->cgram[i], brightness, alpha);
  }
  for (int pal = 0; pal < 8; pal++) {
    for (int c = 0; c < 4; c++) {
      uint16_t alpha = c ? 1 : 0;
      s_tlut_2bpp[pal * 16 + c] =
          SnesColorToRgba5551(ppu->cgram[pal * 4 + c], brightness, alpha);
    }
    for (int c = 4; c < 16; c++)
      s_tlut_2bpp[pal * 16 + c] = 0;
  }
  data_cache_hit_writeback(s_tlut_4bpp, sizeof(s_tlut_4bpp));
  data_cache_hit_writeback(s_tlut_2bpp, sizeof(s_tlut_2bpp));
  s_loaded_tlut_kind = 0;
}

static void BuildMathTlut4bpp(const Ppu *ppu, const PpuBand *band) {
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
    uint32_t ro = ((uint32_t)r * br) / 15;
    uint32_t go = ((uint32_t)g * br) / 15;
    uint32_t bo = ((uint32_t)bl * br) / 15;
    s_tlut_4bpp_math[i] = (uint16_t)((ro << 11) | (go << 6) | (bo << 1) | alpha);
  }
  data_cache_hit_writeback(s_tlut_4bpp_math, sizeof(s_tlut_4bpp_math));
  if (s_loaded_tlut_kind == 3)
    s_loaded_tlut_kind = 0;
}

static inline void EnsureTlutLoaded(int kind) {
  if (s_loaded_tlut_kind == kind)
    return;
  if (kind == 1)
    rdpq_tex_upload_tlut(s_tlut_4bpp, 0, 256);
  else if (kind == 2)
    rdpq_tex_upload_tlut(s_tlut_2bpp, 0, 128);
  else
    rdpq_tex_upload_tlut(s_tlut_4bpp_math, 0, 256);
  s_loaded_tlut_kind = kind;
}

static inline void EmitTile8x8(int sx, int sy, int u, int v, int flip) {
  int x0 = sx, y0 = sy, x1 = sx + 8, y1 = sy + 8;
  bool hflip = (flip & 1) != 0;
  bool vflip = (flip & 2) != 0;
  int s0 = hflip ? (u + 7) : u;
  int t0 = vflip ? (v + 7) : v;
  int dsdx = hflip ? -1024 : 1024;
  int dtdy = vflip ? -1024 : 1024;
  if (x0 < 0) {
    s0 += hflip ? x0 : -x0;
    x0 = 0;
  }
  if (y0 < 0) {
    t0 += vflip ? y0 : -y0;
    y0 = 0;
  }
  if (x1 > 256) x1 = 256;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1) {
    __rdpq_texture_rectangle_raw_fx(TILE0,
                                    (uint16_t)(x0 << 2), (uint16_t)(y0 << 2),
                                    (uint16_t)(x1 << 2), (uint16_t)(y1 << 2),
                                    (uint16_t)(s0 << 5), (uint16_t)(t0 << 5),
                                    (int16_t)dsdx, (int16_t)dtdy);
  }
}

static void DrawBgLayerRdp(const Ppu *ppu, const PpuBand *band, int layer,
                           int prio_want, bool is_2bpp, bool use_math_tlut) {
  const BgLayer *bgl = &band->bgLayer[layer];
  int hscroll = bgl->hScroll;
  int vscroll = bgl->vScroll;

  // SNES scanline y (1..224) maps to framebuffer row (y - 1), and PpuDrawBackground_*
  // samples at (y + vscroll) = (fb_row + 1 + vscroll).
  int start_vy = band->y0 + 1 + vscroll;
  int end_vy = band->y1 + 1 + vscroll;
  int first_ty = start_vy >> 3;
  int last_ty = (end_vy - 1) >> 3;
  int first_tx = hscroll >> 3;
  int last_tx = (hscroll + 255) >> 3;

  int num_banks = is_2bpp ? kNum2bppBanks : kNum4bppBanks;
  for (int b = 0; b < num_banks; b++)
    s_bank_head[b] = 0xFFFF;

  int draw_cnt = 0;
  uint32_t tile_base_4bpp = (uint32_t)bgl->tileAdr >> 4;
  uint32_t bank_used_mask = 0;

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
      if (((tile >> 13) & 1) != prio_want)
        continue;
      if (draw_cnt >= kMaxTileDraws)
        break;

      uint32_t t_idx = is_2bpp
                           ? (uint32_t)(tile & 0x3ff)
                           : ((tile_base_4bpp + (tile & 0x3ff)) & 0x7ff);
      int bank = (int)(t_idx >> 6);
      TileDraw *d = &s_draws[draw_cnt];
      d->sx = (int16_t)((tx << 3) - hscroll);
      d->sy = (int16_t)sy;
      d->local_t = (uint8_t)(t_idx & 63);
      d->pal = (uint8_t)((tile >> 10) & 7);
      d->flip = (uint8_t)(((tile >> 14) & 1) | ((tile >> 14) & 2));
      s_draw_next[draw_cnt] = s_bank_head[bank];
      s_bank_head[bank] = (uint16_t)draw_cnt;
      bank_used_mask |= (1u << bank);
      draw_cnt++;
    }
  }

  if (draw_cnt == 0)
    return;

  EnsureTlutLoaded(is_2bpp ? 2 : (use_math_tlut ? 3 : 1));

  for (int bank = 0; bank < num_banks; bank++) {
    if (!(bank_used_mask & (1u << bank)))
      continue;

    uint8_t *atlas_ptr;
    if (is_2bpp) {
      EnsureBank2bpp(ppu, bgl->tileAdr, bank);
      atlas_ptr = s_atlas_2bpp[bank];
    } else {
      EnsureBank4bpp(ppu, bank);
      atlas_ptr = s_atlas_4bpp[bank];
    }

    int idx = s_bank_head[bank];
    int cur_pal = s_draws[idx].pal;
    surface_t surf = surface_make(atlas_ptr, FMT_CI4, kBankWidth, kBankHeight, kBankStride);
    rdpq_tex_upload(TILE0, &surf, &(rdpq_texparms_t){ .palette = (uint8_t)cur_pal });

    while (idx != 0xFFFF) {
      const TileDraw *d = &s_draws[idx];
      if (d->pal != cur_pal) {
        cur_pal = d->pal;
        rdpq_set_tile(TILE0, FMT_CI4, 0, kBankStride,
                      &(rdpq_tileparms_t){ .palette = (uint8_t)cur_pal });
      }
      int u = (d->local_t & 15) * 8;
      int v = (d->local_t >> 4) * 8;
      EmitTile8x8(d->sx, d->sy, u, v, d->flip);
      idx = s_draw_next[idx];
    }
  }
}

static void DrawSpritesRdp(const Ppu *ppu, const PpuBand *band, int prio_want,
                           bool use_math_tlut) {
  uint8_t sz0 = kSpriteSizes[ppu->objSize][0];
  uint8_t sz1 = kSpriteSizes[ppu->objSize][1];
  int cur_bank = -1;
  int cur_pal = -1;
  int cur_tlut = 0;

  // Iterate OAM backwards so lower OAM indices draw on top of higher indices.
  for (int i = 254; i >= 0; i -= 2) {
    uint16_t oam0 = ppu->oam[i];
    int yy = oam0 >> 8;
    if (yy == 0xf0)
      continue;

    uint16_t oam1 = ppu->oam[i + 1];
    int prio = (oam1 >> 12) & 3;
    if (prio != prio_want)
      continue;

    int high_oam = ppu->oam[0x100 + (i >> 4)] >> (i & 15);
    int size = (high_oam & 2) ? sz1 : sz0;

    // Handle top-of-screen wrap (e.g. yy=248 with size=16 appears at y=-8..7).
    int sy_base = yy;
    if (sy_base >= 240 && sy_base + size > 256)
      sy_base -= 256;
    if (sy_base >= (int)band->y1 || sy_base + size <= (int)band->y0)
      continue;

    int sx_base = (oam0 & 0xff) + ((high_oam & 1) ? 256 : 0);
    if (sx_base >= 256)
      sx_base -= 512;
    if (sx_base >= 256 || sx_base + size <= 0)
      continue;

    int pal = 8 + ((oam1 >> 9) & 7);
    // On SNES, only sprite palettes 4..7 (CGRAM 0xc0..0xff, pal >= 12) participate in color math.
    int want_tlut = (use_math_tlut && pal >= 12) ? 3 : 1;
    if (want_tlut != cur_tlut) {
      EnsureTlutLoaded(want_tlut);
      cur_tlut = want_tlut;
    }

    int obj_adr = (oam1 & 0x100) ? ppu->objTileAdr2 : ppu->objTileAdr1;
    bool hflip = (oam1 & 0x4000) != 0;
    bool vflip = (oam1 & 0x8000) != 0;
    int flip = (hflip ? 1 : 0) | (vflip ? 2 : 0);
    int base_row = (oam1 & 0xff) >> 4;
    int base_col = oam1 & 0xf;
    int tiles_n = size >> 3;

    for (int cy = 0; cy < tiles_n; cy++) {
      int sy = sy_base + cy * 8;
      if (sy >= (int)band->y1 || sy + 8 <= (int)band->y0)
        continue;
      int ty = vflip ? (tiles_n - 1 - cy) : cy;
      int row_hi = ((base_row + ty) & 0xf) << 4;

      for (int cx = 0; cx < tiles_n; cx++) {
        int sx = sx_base + cx * 8;
        if (sx >= 256 || sx + 8 <= 0)
          continue;
        int tx = hflip ? (tiles_n - 1 - cx) : cx;
        int used_tile = row_hi | ((base_col + tx) & 0xf);
        int t_idx = ((obj_adr + used_tile * 16) & 0x7fff) >> 4;
        int bank = t_idx >> 6;
        int lt = t_idx & 63;

        if (bank != cur_bank) {
          EnsureBank4bpp(ppu, bank);
          surface_t surf = surface_make(s_atlas_4bpp[bank], FMT_CI4,
                                        kBankWidth, kBankHeight, kBankStride);
          rdpq_tex_upload(TILE0, &surf, &(rdpq_texparms_t){ .palette = (uint8_t)pal });
          cur_bank = bank;
          cur_pal = pal;
        } else if (pal != cur_pal) {
          rdpq_set_tile(TILE0, FMT_CI4, 0, kBankStride,
                        &(rdpq_tileparms_t){ .palette = (uint8_t)pal });
          cur_pal = pal;
        }

        EmitTile8x8(sx, sy, (lt & 15) * 8, (lt >> 4) * 8, flip);
      }
    }
  }
}

static void DrawScreenLayersMask(const Ppu *ppu, const PpuBand *band, uint8_t en,
                                 uint8_t math_mask, bool draw_bg3_hi) {
  if (!en)
    return;

  // Exact back-to-front Mode 1 priority order (matches snes/ppu.c PpuDrawBackgrounds):
  //  1: BG3 prio 0,  2: Spr prio 0,  6: Spr prio 1,  7: BG2 prio 0,  8: BG1 prio 0,
  // 10: Spr prio 2, 11: BG2 prio 1, 12: BG1 prio 1, 14: Spr prio 3, 15: BG3 prio 1
  if (en & (1 << 2)) DrawBgLayerRdp(ppu, band, 2, 0, true, false);
  if (en & (1 << 4)) DrawSpritesRdp(ppu, band, 0, (math_mask & (1 << 4)) != 0);
  if (en & (1 << 4)) DrawSpritesRdp(ppu, band, 1, (math_mask & (1 << 4)) != 0);
  if (en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 0, false, (math_mask & (1 << 1)) != 0);
  if (en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 0, false, (math_mask & (1 << 0)) != 0);
  if (en & (1 << 4)) DrawSpritesRdp(ppu, band, 2, (math_mask & (1 << 4)) != 0);
  if (en & (1 << 1)) DrawBgLayerRdp(ppu, band, 1, 1, false, (math_mask & (1 << 1)) != 0);
  if (en & (1 << 0)) DrawBgLayerRdp(ppu, band, 0, 1, false, (math_mask & (1 << 0)) != 0);
  if (en & (1 << 4)) DrawSpritesRdp(ppu, band, 3, (math_mask & (1 << 4)) != 0);
  if (draw_bg3_hi && (en & (1 << 2))) DrawBgLayerRdp(ppu, band, 2, 1, true, false);
}

static void DrawScreenLayers(const Ppu *ppu, const PpuBand *band, int screen_idx,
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
  if (x1 > 256) x1 = 256;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1)
    rdpq_fill_rectangle(x0, y0, x1, y1);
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
          SafeFillRect(edges[wi], y, edges[wi + 1], y_end);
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
          SafeFillRect(edges[wi], y, edges[wi + 1], y_end);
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
          SafeFillRect(edges[wi], y, edges[wi + 1], y_end);
        }
      }
      y = y_end;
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
  memset(s_vram_shadow_4bpp, 0xff, sizeof(s_vram_shadow_4bpp));
  memset(s_vram_shadow_2bpp, 0xff, sizeof(s_vram_shadow_2bpp));
  s_bg3_tile_adr_cached = 0xFFFF;
}

bool N64RdpPpu_RenderFrame(surface_t *surf) {
  Ppu *ppu = g_zenv.ppu;
  if (ppu->mode == 7)
    return false;  // Let software PPU handle rare Mode 7 frames (intro / world map).

  BandCollector bc;
  bc.count = 0;
  bc.saw_mode7 = false;
  ZeldaRunPpuFrameWithCallback(CollectBandsCb, &bc);

  if (bc.saw_mode7 || bc.count == 0)
    return false;

  s_bank4_checked_mask = 0;
  s_bank2_checked_mask = 0;
  int last_brightness = -1;

  rdpq_attach(surf, NULL);

  for (int bi = 0; bi < bc.count; bi++) {
    const PpuBand *band = &bc.bands[bi];
    if (band->y0 >= band->y1)
      continue;
    rdpq_set_scissor(0, band->y0, 256, band->y1);

    if (band->forcedBlank) {
      rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
      SafeFillRect(0, band->y0, 256, band->y1);
      continue;
    }

    if ((int)band->brightness != last_brightness) {
      BuildTluts(ppu, band->brightness);
      last_brightness = band->brightness;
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
    uint8_t br = (uint8_t)(((br_c * band->brightness) / 15) << 3);
    uint8_t bg = (uint8_t)(((bg_c * band->brightness) / 15) << 3);
    uint8_t bb = (uint8_t)(((bb_c * band->brightness) / 15) << 3);
    rdpq_set_mode_fill(RGBA32(br, bg, bb, 255));
    SafeFillRect(0, band->y0, 256, band->y1);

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
    } else if (sub_active) {
      uint8_t main_en = band->screenEnabled[0];
      uint8_t math_en = main_en & (band->mathEnabled & 0x1f);
      uint8_t non_math_en = main_en & (uint8_t)~math_en;
      DrawScreenLayersMask(ppu, band, math_en, 0, !defer_hud);
      rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY_CONST);
      rdpq_set_fog_color(RGBA32(0, 0, 0, band->halfColor ? 128 : 160));
      DrawScreenLayers(ppu, band, 1, 0, true);
      rdpq_mode_blender(0);
      DrawScreenLayersMask(ppu, band, non_math_en, 0, !defer_hud);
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
      rdpq_set_mode_standard();
      rdpq_mode_tlut(TLUT_RGBA16);
      rdpq_mode_alphacompare(1);
      rdpq_mode_filter(FILTER_POINT);
      DrawBgLayerRdp(ppu, band, 2, 1, true, false);
    }
  }

  rdpq_detach_wait();
  return true;
}
