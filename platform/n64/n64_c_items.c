#include "n64_c_items.h"

#include <stddef.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/platform.h"
#include "src/variables.h"
#include "src/zelda_rtl.h"
#include "src/hud.h"
#include "snes/ppu.h"
#include "n64_sram.h"

enum {
  kCSlotsMagic = 0x5A363443u,  // "Z64C"
  kCSlotsVersion = 1,
  kCSlotsSramOffset = 0x2100u,
  kSnesBit_Y = 1 << 1,
};

typedef struct N64CSlotsSave {
  uint32_t magic;
  uint16_t version;
  uint8_t slots[3][3];  // 3 save files x 3 C-buttons (C-Left, C-Down, C-Right)
  uint8_t reserved[13];
  uint32_t checksum;
} N64CSlotsSave;

_Static_assert(sizeof(N64CSlotsSave) == 32, "N64CSlotsSave must be 32 bytes");

static N64CSlotsSave s_save;
static int s_loaded_file = -1;
static int s_active_slot = -1;
static bool s_pending_pulse = false;

static uint32_t CalcChecksum(const N64CSlotsSave *d) {
  const uint8_t *p = (const uint8_t *)d;
  size_t n = offsetof(N64CSlotsSave, checksum);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

static int ActiveSaveFileIndex(void) {
  if (srm_var1 == 2) return 0;
  if (srm_var1 == 4) return 1;
  if (srm_var1 == 6) return 2;
  return -1;
}

static void WriteCSlotsSave(void) {
  s_save.magic = kCSlotsMagic;
  s_save.version = kCSlotsVersion;
  s_save.checksum = CalcChecksum(&s_save);
  N64Sram_WriteAux(kCSlotsSramOffset, &s_save, sizeof(s_save));
}

static void PersistCSlots(int file_idx) {
  if (file_idx < 0 || file_idx >= 3)
    return;
  for (int s = 0; s < 3; s++)
    s_save.slots[file_idx][s] = g_n64_c_slots[s];
  WriteCSlotsSave();
}

void PlatformOnCopySaveFile(int src_slot, int dst_slot) {
  if (src_slot < 0 || src_slot >= 3 || dst_slot < 0 || dst_slot >= 3)
    return;
  for (int s = 0; s < 3; s++)
    s_save.slots[dst_slot][s] = s_save.slots[src_slot][s];
  WriteCSlotsSave();
}

void PlatformOnEraseSaveFile(int slot) {
  if (slot < 0 || slot >= 3)
    return;
  for (int s = 0; s < 3; s++)
    s_save.slots[slot][s] = 0;
  WriteCSlotsSave();
}

void N64CItems_Init(void) {
  N64CSlotsSave loaded;
  if (N64Sram_ReadAux(kCSlotsSramOffset, &loaded, sizeof(loaded)) &&
      loaded.magic == kCSlotsMagic &&
      loaded.version == kCSlotsVersion &&
      loaded.checksum == CalcChecksum(&loaded)) {
    s_save = loaded;
  } else {
    memset(&s_save, 0, sizeof(s_save));
    s_save.magic = kCSlotsMagic;
    s_save.version = kCSlotsVersion;
    s_save.checksum = CalcChecksum(&s_save);
  }
  s_loaded_file = -1;
  s_active_slot = -1;
  s_pending_pulse = false;
  memset(g_n64_c_slots, 0, sizeof(g_n64_c_slots));
}

void N64CItems_Update(N64InputState *in) {
  if (!g_n64_c_items_enabled) {
    s_active_slot = -1;
    s_pending_pulse = false;
    return;
  }

  // When back on title/file select, reset loaded file so next file load restores its slots.
  if (main_module_index <= 4) {
    s_loaded_file = -1;
    s_active_slot = -1;
    s_pending_pulse = false;
    return;
  }

  // Load persisted C-slots once when entering gameplay for a save file.
  int file_idx = ActiveSaveFileIndex();
  if (file_idx >= 0 && file_idx != s_loaded_file) {
    for (int s = 0; s < 3; s++)
      g_n64_c_slots[s] = s_save.slots[file_idx][s];
    Hud_N64SyncCSlots();
    s_loaded_file = file_idx;
  }

  // Pause / Inventory menu: C-Left, C-Down, C-Right assign the highlighted item.
  bool in_pause_menu =
      (main_module_index == 14 && submodule_index == 1 &&
       (overworld_map_state == 4 || overworld_map_state == 10));

  static const N64Button kSlotBtns[3] = {
    kN64Btn_CLeft, kN64Btn_CDown, kN64Btn_CRight
  };

  if (in_pause_menu) {
    s_active_slot = -1;
    s_pending_pulse = false;
    for (int s = 0; s < 3; s++) {
      if (in->phys_pressed & (1u << kSlotBtns[s])) {
        if (hud_cur_item > 0) {
          Hud_N64AssignCSlot(s, hud_cur_item);
          sound_effect_1 = 0x2c;
          PersistCSlots(file_idx);
        }
        break;
      }
    }
    return;
  }

  // Modal interface screens (dialogue, Wishing Pond item selector, maps, flute, save menu):
  // do not equip C-slots or inject SNES Y (which would prematurely confirm prompts).
  if (main_module_index == 14) {
    s_active_slot = -1;
    s_pending_pulse = false;
    return;
  }

  // Gameplay: pressing C-Left / C-Down / C-Right equips that slot's item and triggers SNES Y.
  bool switched_while_held = false;
  for (int s = 0; s < 3; s++) {
    if (in->phys_pressed & (1u << kSlotBtns[s])) {
      if (Hud_N64CanUseSlot(s)) {
        if (s_active_slot >= 0 && s_active_slot != s) {
          switched_while_held = true;
          s_pending_pulse = true;
        }
        s_active_slot = s;
        hud_cur_item = g_n64_c_slots[s];
        Hud_UpdateEquippedItem();
      }
      break;
    }
  }

  if (switched_while_held) {
    // Release SNES Y for 1 frame so ALTTP sees a clean rising edge on the next frame.
    return;
  }

  if (s_active_slot >= 0) {
    bool held = (in->phys_mask & (1u << kSlotBtns[s_active_slot])) != 0;
    if ((held || s_pending_pulse) && Hud_N64CanUseSlot(s_active_slot)) {
      in->snes_mask |= kSnesBit_Y;
      s_pending_pulse = false;
      if (!held)
        s_active_slot = -1;
    } else {
      s_active_slot = -1;
      s_pending_pulse = false;
    }
  }
}

// ---------------------------------------------------------------------------
// RDP Overlay: yellow C-button directional pips + OoT-style ammo counters.
// ---------------------------------------------------------------------------
enum { kBaseX = 32 };  // Centered 256px SNES BG3 HUD inside 320x224 framebuffer.

static inline void FillClip(int x0, int y0, int x1, int y1) {
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > 320) x1 = 320;
  if (y1 > 224) y1 = 224;
  if (x0 < x1 && y0 < y1)
    rdpq_fill_rectangle(x0, y0, x1, y1);
}

static inline color_t DimColor(uint8_t r, uint8_t g, uint8_t b, uint8_t br) {
  return RGBA32((uint8_t)((r * br) / 15), (uint8_t)((g * br) / 15),
                (uint8_t)((b * br) / 15), 255);
}

// Draw a tiny 5x5 yellow C-button arrow (slot 0=Left, 1=Down, 2=Right) with 1px black outline.
static void DrawCButtonPip(int x, int y, int slot, uint8_t br) {
  // 5 rows x 5 bits (MSB = col 0)
  static const uint8_t kTri[3][5] = {
    { 0x04, 0x0C, 0x1C, 0x0C, 0x04 },  // Left  <
    { 0x00, 0x1F, 0x0E, 0x04, 0x00 },  // Down  v
    { 0x04, 0x06, 0x07, 0x06, 0x04 },  // Right >
  };
  const uint8_t *t = kTri[slot];

  // Black outline pass (1px halo).
  rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  for (int r = 0; r < 5; r++) {
    uint8_t bits = t[r];
    if (!bits) continue;
    for (int c = 0; c < 5; c++) {
      if (bits & (0x10u >> c))
        FillClip(x + c - 1, y + r - 1, x + c + 2, y + r + 2);
    }
  }

  // Bright N64 C-button yellow foreground pass (scaled by screen brightness).
  rdpq_set_mode_fill(DimColor(255, 224, 32, br));
  for (int r = 0; r < 5; r++) {
    uint8_t bits = t[r];
    if (!bits) continue;
    for (int c = 0; c < 5; c++) {
      if (bits & (0x10u >> c))
        FillClip(x + c, y + r, x + c + 1, y + r + 1);
    }
  }
}

// Crisp 3x5 outlined digits for OoT-style ammo count in bottom-right of item box.
static void DrawMiniDigits(int x, int y, int value, color_t fg) {
  static const uint16_t kDigits[10] = {
    075557, 026227, 071747, 071717, 055711,
    074717, 074757, 071111, 075757, 075717,
  };
  if (value < 0) value = 0;
  if (value > 99) value = 99;
  int d[2] = { value / 10, value % 10 };

  // Black 1px outline box behind both digits for instant legibility over icons.
  rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  FillClip(x - 1, y - 1, x + 8, y + 6);

  rdpq_set_mode_fill(fg);
  for (int i = 0; i < 2; i++) {
    uint16_t bits = kDigits[d[i]];
    int dx = x + i * 4;
    for (int r = 0; r < 5; r++) {
      uint16_t row = (bits >> ((4 - r) * 3)) & 7u;
      if (!row) continue;
      if (row == 7) {
        FillClip(dx, y + r, dx + 3, y + r + 1);
      } else if (row == 6) {
        FillClip(dx, y + r, dx + 2, y + r + 1);
      } else if (row == 3) {
        FillClip(dx + 1, y + r, dx + 3, y + r + 1);
      } else {
        for (int c = 0; c < 3; c++) {
          if (row & (4u >> c))
            FillClip(dx + c, y + r, dx + c + 1, y + r + 1);
        }
      }
    }
  }
}

// Returns true if and only if ALTTP's gameplay HUD is currently active in BG3 VRAM.
// Checking BG3 VRAM directly (Magic Meter left/right wall tiles at 0x6062 & 0x6064)
// automatically covers every gameplay state, iris, map fade, death red screen, fairy
// revival, boss victory, and cutscene without maintaining a fragile module allowlist.
static bool IsGameplayHudActive(void) {
  if ((BGMODE_copy & 7) == 7)
    return false;
  if (!(TM_copy & 0x04))
    return false;
  Ppu *ppu = g_zenv.ppu;
  if (!ppu || ppu->bgLayer[2].tilemapAdr != 0x6000)
    return false;
  // Magic Meter left/right wall tiles at row 3 (0x6064 is 0x6854 in N64 mode,
  // or 0x2858 in SNES/GBA mode where it shares a border with the item box).
  return ppu->vram[0x6062] == 0x2854 &&
         (ppu->vram[0x6064] == 0x6854 || ppu->vram[0x6064] == 0x2858);
}

// Effective HUD brightness (0..15), tracking both INIDISP_copy master brightness
// and CGRAM palette fades on BG3 palette 2 (Magic Meter border, CGRAM 9..11).
static uint8_t GetHudBrightness(void) {
  if (INIDISP_copy & 0x80)
    return 0;
  uint8_t br = INIDISP_copy & 0x0f;
  if (br == 0)
    return 0;
  Ppu *ppu = g_zenv.ppu;
  if (!ppu)
    return br;
  int max_ch = 0;
  for (int i = 9; i <= 11; i++) {
    uint16_t c = ppu->cgram[i];
    int r = c & 0x1f, g = (c >> 5) & 0x1f, b = (c >> 10) & 0x1f;
    if (r > max_ch) max_ch = r;
    if (g > max_ch) max_ch = g;
    if (b > max_ch) max_ch = b;
  }
  return (uint8_t)((br * max_ch + 15) / 31);
}

static void FillRoundedRect(int x0, int y0, int x1, int y1) {
  FillClip(x0 + 1, y0, x1 - 1, y1);
  FillClip(x0, y0 + 1, x1, y1 - 1);
}

void N64CItems_DrawHudFrameRdp(void) {
  if (!g_n64_c_items_enabled)
    return;
  if (!IsGameplayHudActive())
    return;
  uint8_t br = GetHudBrightness();
  if (br == 0)
    return;

  int voff = -(int16_t)BG3VOFS_copy2;
  if (19 + voff >= 224 || 43 + voff <= 0)
    return;

  // 3 symmetric 20x20 black boxes centered around the 16x16 BG3 item icons
  // (icons at kBaseX + 168..184, 192..208, 216..232; y=23..39 + voff).
  rdpq_set_mode_fill(DimColor(248, 176, 48, br));
  FillRoundedRect(kBaseX + 164, 19 + voff, kBaseX + 236, 43 + voff);

  for (int s = 0; s < 3; s++) {
    int ix0 = kBaseX + 166 + s * 24;
    int ix1 = ix0 + 20;
    int iy0 = 21 + voff;
    int iy1 = 41 + voff;

    rdpq_set_mode_fill(DimColor(248, 248, 248, br));
    FillRoundedRect(ix0 - 1, iy0 - 1, ix1 + 1, iy1 + 1);

    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
    FillRoundedRect(ix0, iy0, ix1, iy1);
  }
}

// Draw an 8x16 ALTTP-style bold glyph at (x, y) over a black 8x16 backdrop.
static void DrawPauseLabel8x16(int x, int y, const uint8_t rows[16], color_t col) {
  rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  FillClip(x, y, x + 8, y + 16);
  rdpq_set_mode_fill(col);
  for (int r = 0; r < 16; r++) {
    uint8_t bits = rows[r];
    if (!bits) continue;
    int c = 0;
    while (c < 8) {
      if (!(bits & (0x80u >> c))) {
        c++;
        continue;
      }
      int start = c;
      while (c < 8 && (bits & (0x80u >> c)))
        c++;
      FillClip(x + start, y + r, x + c, y + r + 1);
    }
  }
}

static void DrawPauseButtonLabels(uint8_t br) {
  if (main_module_index != 14 || submodule_index != 1)
    return;
  if (overworld_map_state < 2 || overworld_map_state > 12)
    return;

  // Bold 8x16 glyphs matching ALTTP's original Pause menu Y/A style.
  static const uint8_t kGlyphA[16] = {
    0x00, 0x3C, 0x7E, 0x66, 0x66, 0x66, 0x66, 0x7E,
    0x7E, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00,
  };
  static const uint8_t kGlyphB[16] = {
    0x00, 0x7C, 0x7E, 0x66, 0x66, 0x66, 0x7C, 0x7C,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x7E, 0x7C, 0x00,
  };
  static const uint8_t kGlyphC[16] = {
    0x00, 0x3C, 0x7E, 0x66, 0x60, 0x60, 0x60, 0x60,
    0x60, 0x60, 0x60, 0x60, 0x66, 0x7E, 0x3C, 0x00,
  };
  static const uint8_t kGlyphR[16] = {
    0x00, 0x7C, 0x7E, 0x66, 0x66, 0x66, 0x66, 0x7E,
    0x7C, 0x6C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00,
  };
  static const uint8_t kGlyphCDown[16] = {
    0x00, 0x3C, 0x7E, 0x60, 0x60, 0x60, 0x60, 0x7E,
    0x3C, 0x00, 0x00, 0x7E, 0x3C, 0x18, 0x00, 0x00,
  };

  int voff = -(int16_t)BG3VOFS_copy2;
  int sy_item = voff - 209;
  int sy_do = voff - 81;

  color_t green = DimColor(48, 216, 48, br);
  color_t red = DimColor(232, 48, 48, br);

  N64ButtonLayout layout = N64Input_GetLayout();
  const uint8_t *item_glyph = kGlyphC;
  const uint8_t *do_glyph = kGlyphA;
  if (layout == kN64Layout_SNES) {
    item_glyph = kGlyphB;
    do_glyph = kGlyphCDown;
  } else if (layout == kN64Layout_GBA) {
    item_glyph = kGlyphA;
    do_glyph = kGlyphR;
  }

  if (sy_item > -16 && sy_item < 224)
    DrawPauseLabel8x16(kBaseX + 16, sy_item, item_glyph, green);
  if (sy_do > -16 && sy_do < 224)
    DrawPauseLabel8x16(kBaseX + 16, sy_do, do_glyph, red);
}

static void DrawItemAmmo(int icon_x, int icon_y, uint8 it, uint8_t br) {
  int cnt, max_cnt;
  if (it == 1 && link_item_bow) {
    cnt = link_num_arrows;
    max_cnt = Hud_N64GetMaxArrows();
  } else if (it == kHudItem_Bombs) {
    cnt = link_item_bombs;
    max_cnt = Hud_N64GetMaxBombs();
  } else {
    return;
  }
  color_t col = (cnt >= max_cnt) ? DimColor(120, 255, 0, br)
              : (cnt == 0)       ? DimColor(192, 96, 96, br)
                                 : DimColor(255, 255, 255, br);
  DrawMiniDigits(icon_x + 10, icon_y + 12, cnt, col);
}

void N64CItems_DrawRdp(void) {
  if (!IsGameplayHudActive())
    return;
  uint8_t br = GetHudBrightness();
  if (br == 0)
    return;

  rdpq_set_scissor(0, 0, 320, 224);

  // Draw layout-matched ITEM / DO button labels on the Pause menu for all layouts.
  DrawPauseButtonLabels(br);

  if (!g_n64_c_items_enabled)
    return;

  int voff = -(int16_t)BG3VOFS_copy2;

  // Case 1: Gameplay HUD pips + ammo (slides smoothly down with BG3 when pausing).
  if (14 + voff < 224 && 41 + voff > 0) {
    for (int s = 0; s < 3; s++) {
      int box_x = kBaseX + 168 + s * 24;
      // Yellow C-button directional pip centered above the top border.
      DrawCButtonPip(box_x + 5, 14 + voff, s, br);
      // OoT-style ammo count in bottom-right of box for Bow (1) and Bombs (4).
      DrawItemAmmo(box_x, 23 + voff, g_n64_c_slots[s], br);
    }
  }

  // Case 2: Pause / Inventory menu item grid pips + Bow/Bomb ammo counts (slides with BG3).
  if (main_module_index == 14 && submodule_index == 1 &&
      overworld_map_state >= 2 && overworld_map_state <= 12) {
    int row0_y = 7 * 8 - 25 + (voff - 232);
    if (row0_y + 18 > 0 && row0_y < 224) {
      if (link_item_bow)
        DrawItemAmmo(kBaseX + 4 * 8, row0_y, 1, br);
      if (link_item_bombs > 0)
        DrawItemAmmo(kBaseX + (3 * 3 + 4) * 8, row0_y, kHudItem_Bombs, br);
    }
    for (int s = 0; s < 3; s++) {
      uint8 it = g_n64_c_slots[s];
      if (it < 1 || it > 20)
        continue;
      int idx = it - 1;
      int gx = kBaseX + ((idx % 5) * 3 + 4) * 8;
      int gy = ((idx / 5) * 3 + 7) * 8 - 25 + (voff - 232);
      if (gy + 6 > 0 && gy - 2 < 224)
        DrawCButtonPip(gx + 12, gy - 1, s, br);
    }
  }
}
