#include "n64_options.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/features.h"
#include "src/hud.h"
#include "src/load_gfx.h"
#include "src/variables.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"
#include "n64_sram.h"
#include "n64_map3d.h"
#include "n64_rdp_ppu.h"
#include "n64_rumble.h"

enum {
  kOptionsMagic = 0x5A36344Fu,  // "Z64O"
  kOptionsVersion = 2,
  kOptionsSramOffset = 0x2000u,
};

enum {
  kRow_ButtonLayout = 0,
  kRow_RumblePak,
  kRow_Widescreen,
  kRow_N64Effects,
  kRow_AnalogStick,
  kRow_Boomerang,
  kRow_ModernText,
  kRow_Map3D,
  kRow_MiscBugfixes,
  kRow_GbaItemTweaks,
  kRow_SwordCollects,
  kRow_DisableLowBeep,
  kRow_MoreBombs,
  kRow_DashTurning,
  kRow_LinkHair,
  kRow_PerfOverlay,
  kRow_Count,
  kVisibleRows = 5,
};

// Geometry matching the existing File Select black areas (centered at +32 in 320x224).
enum {
  kBannerX = 32 + 33,
  kBannerY = 23,
  kBannerW = 124,  // 248-byte stride, 8-byte aligned; clears curved wood ends
  kBannerH = 16,

  kMenuX = 32 + 24,
  kMenuY = 61,
  kMenuW = 208,    // 416-byte stride, 8-byte aligned; fits cleanly inside wooden border
  kMenuH = 148,

  kHintX = 32 + 148,
  kHintY = 191,
  kHintW = 84,     // 168-byte stride, 8-byte aligned
  kHintH = 16,
};

static Zelda64Options s_opts;
static bool s_menu_open;
static bool s_opened_in_game;
static bool s_wait_release;
static bool s_dirty;
static bool s_redraw_menu;
static bool s_static_gfx_built;
static int s_cursor;
static int s_scroll_top;
static int8_t s_prev_stick_x_dir;
static int8_t s_prev_stick_y_dir;

// Pre-rendered RGBA5551 surfaces for zero-overhead RDP blitting.
static uint16_t s_menu_fb[kMenuW * kMenuH] __attribute__((aligned(64)));
static uint16_t s_banner_fb[kBannerW * kBannerH] __attribute__((aligned(64)));
static uint16_t s_hint_fb[kHintW * kHintH] __attribute__((aligned(64)));

static inline uint16_t Rgba5551(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  return (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (a ? 1 : 0));
}

static uint32_t CalcChecksum(const Zelda64Options *o) {
  const uint8_t *p = (const uint8_t *)o;
  size_t n = offsetof(Zelda64Options, checksum);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

static void SetDefaults(Zelda64Options *o) {
  memset(o, 0, sizeof(*o));
  o->magic = kOptionsMagic;
  o->version = kOptionsVersion;
  o->button_layout = kN64Layout_N64;
  o->skip_intro = 1;
  o->perf_overlay = 0;
  o->analog_stick = 1;
  o->disable_low_beep = 0;
  o->modern_text = 1;
  o->misc_bugfixes = 1;
  o->gba_item_tweaks = 1;
  o->map_3d = 1;
  o->checksum = CalcChecksum(o);
}

static void ApplyOptions(void) {
  if (s_opts.button_layout >= kN64Layout_Count)
    s_opts.button_layout = kN64Layout_N64;
  if (s_opts.link_hair_color > 2)
    s_opts.link_hair_color = 0;

  N64Input_SetLayout((N64ButtonLayout)s_opts.button_layout);
  g_n64_button_prompt_layout = (uint8)(s_opts.button_layout + 1);
  g_analog_move_enabled = (s_opts.analog_stick != 0);
  g_analog_boomerang_enabled = (s_opts.analog_stick != 0 && s_opts.analog_boomerang != 0);
  g_n64_c_items_enabled = (s_opts.button_layout == kN64Layout_N64);
  g_modern_text_enabled = (s_opts.modern_text != 0);
  g_gba_item_tweaks_enabled = (s_opts.gba_item_tweaks != 0);
  g_link_hair_color = s_opts.link_hair_color;
  N64Map3D_SetEnabled(s_opts.map_3d != 0);
  N64RdpPpu_SetN64Effects(s_opts.n64_effects_off == 0);
  N64Rumble_SetEnabled(s_opts.rumble_off == 0);
  g_zenv.ppu->extraLeftRight = s_opts.widescreen ? 32 : 0;
  ZeldaSetLanguage(g_modern_text_enabled ? "modern" : "us");

  uint32 feat = kFeatures0_SkipIntroOnKeypress | kFeatures0_CancelBirdTravel;
  if (s_opts.widescreen)
    feat |= kFeatures0_ExtendScreen64;
  if (s_opts.button_layout == kN64Layout_SNES || s_opts.button_layout == kN64Layout_GBA)
    feat |= kFeatures0_SwitchLR;
  if (s_opts.disable_low_beep)
    feat |= kFeatures0_DisableLowHealthBeep;
  if (s_opts.misc_bugfixes)
    feat |= kFeatures0_MiscBugFixes;
  if (s_opts.sword_collects)
    feat |= kFeatures0_CollectItemsWithSword;
  if (s_opts.more_bombs)
    feat |= kFeatures0_MoreActiveBombs;
  if (s_opts.turn_while_dashing)
    feat |= kFeatures0_TurnWhileDashing;

  g_wanted_zelda_features = feat;
}

static void SaveOptionsToSram(void) {
  s_opts.magic = kOptionsMagic;
  s_opts.version = kOptionsVersion;
  s_opts.checksum = CalcChecksum(&s_opts);
  N64Sram_WriteAux(kOptionsSramOffset, &s_opts, sizeof(s_opts));
}

static bool IsOnFileSelect(void) {
  return main_module_index == 1 && submodule_index == 5;
}

void N64Options_Init(void) {
  Zelda64Options loaded;
  if (N64Sram_ReadAux(kOptionsSramOffset, &loaded, sizeof(loaded)) &&
      loaded.magic == kOptionsMagic &&
      loaded.version == kOptionsVersion &&
      loaded.checksum == CalcChecksum(&loaded) &&
      loaded.button_layout < kN64Layout_Count) {
    s_opts = loaded;
  } else {
    SetDefaults(&s_opts);
  }
  s_menu_open = false;
  s_opened_in_game = false;
  s_wait_release = false;
  s_dirty = false;
  s_redraw_menu = true;
  s_static_gfx_built = false;
  s_cursor = 0;
  s_scroll_top = 0;
  s_prev_stick_x_dir = 0;
  s_prev_stick_y_dir = 0;
  g_n64_select_options_enabled = true;
  g_n64_open_options_requested = false;
  ApplyOptions();
}

static void AdjustRow(int row, int delta) {
  switch (row) {
  case kRow_ButtonLayout: {
    int v = (int)s_opts.button_layout + delta;
    if (v < 0) v = kN64Layout_Count - 1;
    if (v >= kN64Layout_Count) v = 0;
    s_opts.button_layout = (uint8_t)v;
    break;
  }
  case kRow_AnalogStick:
    s_opts.analog_stick = s_opts.analog_stick ? 0 : 1;
    break;
  case kRow_Boomerang:
    if (!s_opts.analog_stick)
      return;
    s_opts.analog_boomerang = s_opts.analog_boomerang ? 0 : 1;
    break;
  case kRow_RumblePak:
    s_opts.rumble_off = s_opts.rumble_off ? 0 : 1;
    break;
  case kRow_Widescreen:
    s_opts.widescreen = s_opts.widescreen ? 0 : 1;
    break;
  case kRow_ModernText:
    s_opts.modern_text = s_opts.modern_text ? 0 : 1;
    break;
  case kRow_Map3D:
    s_opts.map_3d = s_opts.map_3d ? 0 : 1;
    break;
  case kRow_N64Effects:
    s_opts.n64_effects_off = s_opts.n64_effects_off ? 0 : 1;
    break;
  case kRow_LinkHair: {
    int v = (int)s_opts.link_hair_color + delta;
    if (v < 0) v = 2;
    if (v > 2) v = 0;
    s_opts.link_hair_color = (uint8_t)v;
    break;
  }
  case kRow_DisableLowBeep:
    s_opts.disable_low_beep = s_opts.disable_low_beep ? 0 : 1;
    break;
  case kRow_MiscBugfixes:
    s_opts.misc_bugfixes = s_opts.misc_bugfixes ? 0 : 1;
    break;
  case kRow_GbaItemTweaks:
    s_opts.gba_item_tweaks = s_opts.gba_item_tweaks ? 0 : 1;
    break;
  case kRow_SwordCollects:
    s_opts.sword_collects = s_opts.sword_collects ? 0 : 1;
    break;
  case kRow_MoreBombs:
    s_opts.more_bombs = s_opts.more_bombs ? 0 : 1;
    break;
  case kRow_DashTurning:
    s_opts.turn_while_dashing = s_opts.turn_while_dashing ? 0 : 1;
    break;
  case kRow_PerfOverlay:
    s_opts.perf_overlay = s_opts.perf_overlay ? 0 : 1;
    break;
  default:
    return;
  }
  s_dirty = true;
  s_redraw_menu = true;
  bool prev_c_items = g_n64_c_items_enabled;
  ApplyOptions();
  if (s_opened_in_game && row == kRow_ButtonLayout && g_n64_c_items_enabled != prev_c_items) {
    Hud_Rebuild();
    nmi_load_bg_from_vram = 1;
  }
  if (row == kRow_LinkHair) {
    Palette_ApplyLinkHairColor();
  }
  sound_effect_2 = 0x20;
}

bool N64Options_Update(const N64InputState *in) {
  static const uint32_t kCloseButtonsMask =
      (1u << kN64Btn_A) | (1u << kN64Btn_B) | (1u << kN64Btn_R) | (1u << kN64Btn_Start);

  enum { kStickNavThresh = 36 };
  int8_t sx = (in->stick_x > kStickNavThresh) ? 1 : (in->stick_x < -kStickNavThresh ? -1 : 0);
  int8_t sy = (in->stick_y > kStickNavThresh) ? 1 : (in->stick_y < -kStickNavThresh ? -1 : 0);
  bool stick_up = (sy > 0 && s_prev_stick_y_dir <= 0);
  bool stick_down = (sy < 0 && s_prev_stick_y_dir >= 0);
  bool stick_left = (sx < 0 && s_prev_stick_x_dir >= 0);
  bool stick_right = (sx > 0 && s_prev_stick_x_dir <= 0);
  s_prev_stick_x_dir = sx;
  s_prev_stick_y_dir = sy;

  uint32_t p = in->phys_pressed;

  // Swallow remaining held close buttons after exiting so they never trigger File Select or gameplay.
  if (s_wait_release) {
    if ((in->phys_mask & kCloseButtonsMask) == 0) {
      s_wait_release = false;
      s_opened_in_game = false;
    }
    return true;
  }

  if (!s_menu_open) {
    if (g_n64_open_options_requested) {
      g_n64_open_options_requested = false;
      s_menu_open = true;
      s_opened_in_game = true;
      s_dirty = false;
      s_redraw_menu = true;
      s_cursor = 0;
      s_scroll_top = 0;
      return true;
    }
    if (IsOnFileSelect() && (p & (1u << kN64Btn_R))) {
      s_menu_open = true;
      s_opened_in_game = false;
      s_dirty = false;
      s_redraw_menu = true;
      s_cursor = 0;
      s_scroll_top = 0;
      sound_effect_2 = 0x20;
      return true;
    }
    return false;
  }

  // Menu is open.
  bool up = ((p & (1u << kN64Btn_DUp)) != 0) || stick_up;
  bool down = ((p & (1u << kN64Btn_DDown)) != 0) || stick_down;
  bool left = ((p & (1u << kN64Btn_DLeft)) != 0) || stick_left;
  bool right = ((p & (1u << kN64Btn_DRight)) != 0) || stick_right;
  bool confirm = (p & (1u << kN64Btn_A)) != 0;
  bool close_btn = (p & ((1u << kN64Btn_B) | (1u << kN64Btn_R) | (1u << kN64Btn_Start))) != 0;

  if (up) {
    s_cursor = (s_cursor + kRow_Count - 1) % kRow_Count;
    if (s_cursor < s_scroll_top)
      s_scroll_top = s_cursor;
    else if (s_cursor >= s_scroll_top + kVisibleRows)
      s_scroll_top = s_cursor - kVisibleRows + 1;
    s_redraw_menu = true;
    sound_effect_2 = 0x20;
  } else if (down) {
    s_cursor = (s_cursor + 1) % kRow_Count;
    if (s_cursor < s_scroll_top)
      s_scroll_top = s_cursor;
    else if (s_cursor >= s_scroll_top + kVisibleRows)
      s_scroll_top = s_cursor - kVisibleRows + 1;
    s_redraw_menu = true;
    sound_effect_2 = 0x20;
  } else if (left) {
    AdjustRow(s_cursor, -1);
  } else if (right || confirm) {
    AdjustRow(s_cursor, 1);
  } else if (close_btn) {
    if (s_dirty) {
      SaveOptionsToSram();
      s_dirty = false;
    }
    sound_effect_1 = 0x2c;
    s_menu_open = false;
    s_wait_release = true;
  }

  return true;
}

bool N64Options_IsOpen(void) {
  return s_menu_open;
}

bool N64Options_ShouldPauseGame(void) {
  return s_opened_in_game && (s_menu_open || s_wait_release);
}

bool N64Options_PerfOverlayEnabled(void) {
  return s_opts.perf_overlay != 0;
}

const Zelda64Options *N64Options_Get(void) {
  return &s_opts;
}

// ---------------------------------------------------------------------------
// Native ALTTP Dialogue VWF Font Renderer (from g_zenv.dialogue_font_blk)
// ---------------------------------------------------------------------------

// Map ASCII to US ALTTP dialogue font glyph index (-1 for fallback symbols).
static int AsciiToVwfIndex(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  switch (c) {
  case '!': return 62;
  case '?': return 63;
  case '-': return 64;
  case '.': return 65;
  case ',': return 66;
  case '>': return 68;
  case '(': return 69;
  case ')': return 70;
  case ' ': return 89;
  case '<': return 90;
  default:  return -1;
  }
}

// Fallback 1-bit glyphs (rows 3..13, 5 cols wide) for symbols absent from US VWF font
// (':', '+', '/', '[', ']'), drawn with a matching 1px outline so they blend seamlessly.
static bool GetExtraSymbol(char c, uint8_t rows[16], int *out_w) {
  memset(rows, 0, 16);
  switch (c) {
  case ':':
    rows[6] = 0x40; rows[7] = 0x40;
    rows[11] = 0x40; rows[12] = 0x40;
    *out_w = 4;
    return true;
  case '+':
    rows[7] = 0x20; rows[8] = 0x20;
    rows[9] = 0xF8;
    rows[10] = 0x20; rows[11] = 0x20;
    *out_w = 6;
    return true;
  case '/':
    rows[4] = 0x10; rows[5] = 0x10;
    rows[6] = 0x20; rows[7] = 0x20;
    rows[8] = 0x20; rows[9] = 0x40;
    rows[10] = 0x40; rows[11] = 0x40;
    rows[12] = 0x80; rows[13] = 0x80;
    *out_w = 6;
    return true;
  case '[':
    rows[3] = 0x60; rows[4] = 0x40; rows[5] = 0x40; rows[6] = 0x40;
    rows[7] = 0x40; rows[8] = 0x40; rows[9] = 0x40; rows[10] = 0x40;
    rows[11] = 0x40; rows[12] = 0x40; rows[13] = 0x60;
    *out_w = 5;
    return true;
  case ']':
    rows[3] = 0x60; rows[4] = 0x20; rows[5] = 0x20; rows[6] = 0x20;
    rows[7] = 0x20; rows[8] = 0x20; rows[9] = 0x20; rows[10] = 0x20;
    rows[11] = 0x20; rows[12] = 0x20; rows[13] = 0x60;
    *out_w = 5;
    return true;
  default:
    return false;
  }
}

static int MeasureVwfText(const char *s) {
  const uint8 *widths = FindIndexInMemblk(g_zenv.dialogue_font_blk, 1).ptr;
  int total = 0;
  for (; *s; s++) {
    int idx = AsciiToVwfIndex(*s);
    if (idx >= 0) {
      total += widths[idx];
    } else {
      uint8_t dummy[16];
      int w = 0;
      if (GetExtraSymbol(*s, dummy, &w))
        total += w;
    }
  }
  return total;
}

static inline void PutPx(uint16_t *fb, int fbw, int fbh, int x, int y, uint16_t col) {
  if ((unsigned)x < (unsigned)fbw && (unsigned)y < (unsigned)fbh)
    fb[y * fbw + x] = col;
}

static void DrawVwfText(uint16_t *fb, int fbw, int fbh, int x, int y,
                        const char *s, uint16_t fg_col, uint16_t outline_col) {
  const uint8 *font_data = FindIndexInMemblk(g_zenv.dialogue_font_blk, 0).ptr;
  const uint8 *widths = FindIndexInMemblk(g_zenv.dialogue_font_blk, 1).ptr;

  for (; *s; s++) {
    int idx = AsciiToVwfIndex(*s);
    if (idx >= 0) {
      int w = widths[idx];
      uint16 r10 = (uint16)((idx & 0x70) * 2 + (idx & 0xf));
      const LeU16 *src_top = (const LeU16 *)(font_data + r10 * 16);
      const LeU16 *src_bot = (const LeU16 *)(font_data + (r10 + 16) * 16);

      for (int row = 0; row < 16; row++) {
        uint16 bits = (row < 8) ? src_top[row].v : src_bot[row - 8].v;
        uint8 p0 = (uint8)(bits & 0xff);
        uint8 p1 = (uint8)(bits >> 8);
        for (int col = 0; col < w; col++) {
          uint8 m = (uint8)(0x80u >> col);
          uint8 px = ((p0 & m) ? 1u : 0u) | ((p1 & m) ? 2u : 0u);
          if (px == 1)
            PutPx(fb, fbw, fbh, x + col, y + row, outline_col);
          else if (px >= 2)
            PutPx(fb, fbw, fbh, x + col, y + row, fg_col);
        }
      }
      x += w;
    } else {
      uint8_t sym[16];
      int w = 0;
      if (GetExtraSymbol(*s, sym, &w)) {
        // Draw 1px outline around foreground pixels first, then foreground on top.
        for (int row = 1; row < 15; row++) {
          for (int col = 0; col < w; col++) {
            if (sym[row] & (0x80u >> col)) {
              for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                  if (dx || dy)
                    PutPx(fb, fbw, fbh, x + col + dx, y + row + dy, outline_col);
                }
              }
            }
          }
        }
        for (int row = 1; row < 15; row++) {
          for (int col = 0; col < w; col++) {
            if (sym[row] & (0x80u >> col))
              PutPx(fb, fbw, fbh, x + col, y + row, fg_col);
          }
        }
        x += w;
      }
    }
  }
}

static void FillRectFb(uint16_t *fb, int fbw, int fbh, int x0, int y0, int x1, int y1, uint16_t col) {
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > fbw) x1 = fbw;
  if (y1 > fbh) y1 = fbh;
  for (int y = y0; y < y1; y++) {
    uint16_t *row = &fb[y * fbw];
    for (int x = x0; x < x1; x++)
      row[x] = col;
  }
}

static const char *HairColorName(uint8_t hc) {
  switch (hc) {
  case 1:  return "Brown";
  case 2:  return "Blonde";
  default: return "Pink";
  }
}

static const char *LayoutName(uint8_t layout) {
  switch (layout) {
  case kN64Layout_N64:  return "N64";
  case kN64Layout_SNES: return "SNES";
  case kN64Layout_GBA:  return "GBA";
  default:              return "N64";
  }
}

static void LayoutHelpLines(uint8_t layout, const char **line1, const char **line2) {
  switch (layout) {
  case kN64Layout_N64:
    *line1 = "B: Sword   A: Action";
    *line2 = "C-L/D/R: Items   C-U: Map";
    break;
  case kN64Layout_SNES:
    *line1 = "A: Sword  B: Item  C-D: Action";
    *line2 = "C-U: Map   C-L/R: Cycle Items";
    break;
  case kN64Layout_GBA:
    *line1 = "B: Sword  A: Item  R: Action";
    *line2 = "L: Map   C-L/R: Cycle Items";
    break;
  default:
    *line1 = "";
    *line2 = "";
    break;
  }
}

static void OptionHelpLines(int row, uint8_t layout, const char **line1, const char **line2) {
  switch (row) {
  case kRow_ButtonLayout:
    LayoutHelpLines(layout, line1, line2);
    break;
  case kRow_AnalogStick:
    *line1 = "Analog: 360-degree movement";
    *line2 = "8-Way: Classic SNES directions";
    break;
  case kRow_Boomerang:
    if (!s_opts.analog_stick) {
      *line1 = "Requires Control Stick: Analog";
      *line2 = "Locked to 8-Way directions";
    } else {
      *line1 = "Analog: Throw in any direction";
      *line2 = "8-Way: Classic 8 directions";
    }
    break;
  case kRow_RumblePak:
    *line1 = "N64 Rumble Pak feedback";
    *line2 = "for hits, bombs, and quakes";
    break;
  case kRow_Widescreen:
    *line1 = "Wide: 320x224 expanded view";
    *line2 = "Classic: 256x224 SNES view";
    break;
  case kRow_ModernText:
    *line1 = "Modern: Updated item and";
    *line2 = "dialogue names (GBA style)";
    break;
  case kRow_Map3D:
    *line1 = "Hi-Res: N64 smooth world map";
    *line2 = "Mode 7: Classic SNES map";
    break;
  case kRow_N64Effects:
    *line1 = "Smooth N64 lantern, forest";
    *line2 = "mist, rain, and magic glows";
    break;
  case kRow_LinkHair:
    if (s_opts.link_hair_color == 1) {
      *line1 = "Light brown hair";
      *line2 = "(Ocarina of Time style)";
    } else if (s_opts.link_hair_color == 2) {
      *line1 = "Bright blonde hair";
      *line2 = "(Wind Waker style)";
    } else {
      *line1 = "Classic ALTTP pink hair";
      *line2 = "(Original SNES palette)";
    }
    break;
  case kRow_MiscBugfixes:
    *line1 = "Fixes vanilla SNES glitches,";
    *line2 = "softlocks, and visual bugs";
    break;
  case kRow_GbaItemTweaks:
    *line1 = "Arrows/Gold Sword break pots,";
    *line2 = "Hammer rocks, Lamp/Fire Rod+";
    break;
  case kRow_SwordCollects:
    *line1 = "Pick up rupees, hearts, and";
    *line2 = "drops with sword swings";
    break;
  case kRow_DisableLowBeep:
    *line1 = "Silences the low-health";
    *line2 = "warning beep";
    break;
  case kRow_MoreBombs:
    *line1 = "Allow up to 4 active bombs";
    *line2 = "instead of 2";
    break;
  case kRow_DashTurning:
    *line1 = "Change direction while dashing";
    *line2 = "with the Pegasus Boots";
    break;
  case kRow_PerfOverlay:
    *line1 = "Show frame timing stats";
    *line2 = "in the top-left corner";
    break;
  default:
    *line1 = "";
    *line2 = "";
    break;
  }
}

static void BuildStaticSurfaces(void) {
  uint16_t black = Rgba5551(0, 0, 0, 1);
  uint16_t white = Rgba5551(248, 248, 248, 1);
  uint16_t gold = Rgba5551(255, 224, 80, 1);
  uint16_t blue = Rgba5551(0, 48, 192, 1);

  // Top wooden banner: "OPTIONS" centered in the 132x16 black box.
  FillRectFb(s_banner_fb, kBannerW, kBannerH, 0, 0, kBannerW, kBannerH, black);
  const char *title = "OPTIONS";
  int tw = MeasureVwfText(title);
  DrawVwfText(s_banner_fb, kBannerW, kBannerH, (kBannerW - tw) / 2, 0, title, white, blue);
  data_cache_hit_writeback(s_banner_fb, sizeof(s_banner_fb));

  // File Select bottom-right hint: "[R] Options" with transparent background.
  memset(s_hint_fb, 0, sizeof(s_hint_fb));
  const char *hint = "[R] Options";
  int hw = MeasureVwfText(hint);
  DrawVwfText(s_hint_fb, kHintW, kHintH, kHintW - hw - 2, 0, hint, gold, blue);
  data_cache_hit_writeback(s_hint_fb, sizeof(s_hint_fb));

  s_static_gfx_built = true;
}

static void RebuildMenuSurface(void) {
  uint16_t black = Rgba5551(0, 0, 0, 1);
  uint16_t sel_bg = Rgba5551(20, 32, 84, 1);
  uint16_t divider = Rgba5551(56, 72, 136, 1);
  uint16_t white = Rgba5551(248, 248, 248, 1);
  uint16_t dim_white = Rgba5551(196, 212, 240, 1);
  uint16_t gold = Rgba5551(255, 224, 80, 1);
  uint16_t sky = Rgba5551(168, 224, 255, 1);
  uint16_t blue = Rgba5551(0, 48, 192, 1);
  uint16_t dark_blue = Rgba5551(0, 32, 128, 1);

  FillRectFb(s_menu_fb, kMenuW, kMenuH, 0, 0, kMenuW, kMenuH, black);

  static const char *const kLabels[kRow_Count] = {
    "Button Layout",
    "Rumble Pak",
    "Screen Size",
    "N64 Effects",
    "Control Stick",
    "Boomerang",
    "Script",
    "World Map",
    "Misc Bugfixes",
    "GBA Item Tweaks",
    "Sword Collects",
    "No Low HP Beep",
    "More Bombs",
    "Dash Turning",
    "Hair Color",
    "Perf Overlay",
  };

  const char *values[kRow_Count] = {
    LayoutName(s_opts.button_layout),
    s_opts.rumble_off ? "Off" : "On",
    s_opts.widescreen ? "Wide" : "Classic",
    s_opts.n64_effects_off ? "Off" : "On",
    s_opts.analog_stick ? "Analog" : "8-Way",
    (s_opts.analog_stick && s_opts.analog_boomerang) ? "Analog" : "8-Way",
    s_opts.modern_text ? "Modern" : "Classic",
    s_opts.map_3d ? "Hi-Res" : "Mode 7",
    s_opts.misc_bugfixes ? "On" : "Off",
    s_opts.gba_item_tweaks ? "On" : "Off",
    s_opts.sword_collects ? "On" : "Off",
    s_opts.disable_low_beep ? "On" : "Off",
    s_opts.more_bombs ? "On" : "Off",
    s_opts.turn_while_dashing ? "On" : "Off",
    HairColorName(s_opts.link_hair_color),
    s_opts.perf_overlay ? "On" : "Off",
  };

  uint16_t disabled_col = Rgba5551(104, 112, 136, 1);

  int row_y = 6;
  for (int v = 0; v < kVisibleRows; v++, row_y += 16) {
    int i = s_scroll_top + v;
    if (i >= kRow_Count)
      break;
    bool sel = (i == s_cursor);
    bool disabled = (i == kRow_Boomerang && !s_opts.analog_stick);
    if (sel) {
      FillRectFb(s_menu_fb, kMenuW, kMenuH, 4, row_y + 1, kMenuW - 10, row_y + 15, sel_bg);
      DrawVwfText(s_menu_fb, kMenuW, kMenuH, 7, row_y, ">", disabled ? disabled_col : gold, blue);
    }

    uint16_t label_col = disabled ? disabled_col : (sel ? white : dim_white);
    uint16_t val_col = disabled ? disabled_col : (sel ? gold : sky);
    uint16_t out_col = (sel && !disabled) ? blue : dark_blue;

    DrawVwfText(s_menu_fb, kMenuW, kMenuH, 18, row_y, kLabels[i], label_col, out_col);

    char vbuf[20];
    if (disabled)
      snprintf(vbuf, sizeof(vbuf), "%s", values[i]);
    else
      snprintf(vbuf, sizeof(vbuf), "< %s >", values[i]);
    int vw = MeasureVwfText(vbuf);
    DrawVwfText(s_menu_fb, kMenuW, kMenuH, kMenuW - 14 - vw, row_y, vbuf, val_col, out_col);
  }

  // Up/down scroll indicators on the right edge of the 5-row list.
  if (s_scroll_top > 0) {
    int ax = kMenuW - 6, ay = 8;
    for (int r = 0; r < 3; r++)
      FillRectFb(s_menu_fb, kMenuW, kMenuH, ax - r, ay + r, ax + r + 1, ay + r + 1, gold);
  }
  if (s_scroll_top + kVisibleRows < kRow_Count) {
    int ax = kMenuW - 6, ay = 82;
    for (int r = 0; r < 3; r++)
      FillRectFb(s_menu_fb, kMenuW, kMenuH, ax - (2 - r), ay + r, ax + (2 - r) + 1, ay + r + 1, gold);
  }

  // Divider line.
  FillRectFb(s_menu_fb, kMenuW, kMenuH, 8, 90, kMenuW - 8, 91, divider);

  // Live description for the currently highlighted option (2 centered lines).
  const char *help1 = NULL, *help2 = NULL;
  OptionHelpLines(s_cursor, s_opts.button_layout, &help1, &help2);
  int w1 = MeasureVwfText(help1);
  int w2 = MeasureVwfText(help2);
  DrawVwfText(s_menu_fb, kMenuW, kMenuH, (kMenuW - w1) / 2, 95, help1, sky, dark_blue);
  DrawVwfText(s_menu_fb, kMenuW, kMenuH, (kMenuW - w2) / 2, 110, help2, sky, dark_blue);

  // Footer tip.
  const char *footer = "B/R: Apply";
  int fw = MeasureVwfText(footer);
  DrawVwfText(s_menu_fb, kMenuW, kMenuH, (kMenuW - fw) / 2, 129, footer, gold, blue);

  data_cache_hit_writeback(s_menu_fb, sizeof(s_menu_fb));
  s_redraw_menu = false;
}

void N64Options_DrawRdp(void) {
  if (!s_static_gfx_built)
    BuildStaticSurfaces();

  rdpq_set_scissor(0, 0, 320, 224);
  rdpq_set_mode_standard();
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);

  if (!s_menu_open) {
    if (!IsOnFileSelect())
      return;
    surface_t hint_surf = surface_make(s_hint_fb, FMT_RGBA16, kHintW, kHintH, kHintW * 2);
    rdpq_tex_blit(&hint_surf, kHintX, kHintY, NULL);
    return;
  }

  if (s_redraw_menu) {
    // Ensure previous frame's RDP is no longer reading s_menu_fb before mutating it.
    rspq_wait();
    RebuildMenuSurface();
  }

  int banner_x = s_opened_in_game ? ((320 - kBannerW) / 2) : kBannerX;
  if (s_opened_in_game) {
    // Dim the paused game behind the panel and draw a clean dark-gold frame around both boxes.
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_FLAT);
    rdpq_mode_blender(RDPQ_BLENDER_MULTIPLY);
    rdpq_set_prim_color(RGBA32(0, 0, 0, 144));
    rdpq_fill_rectangle(0, 0, 320, 224);

    rdpq_set_mode_fill(RGBA32(216, 176, 64, 255));
    rdpq_fill_rectangle(banner_x - 2, kBannerY - 2, banner_x + kBannerW + 2, kBannerY + kBannerH + 2);
    rdpq_fill_rectangle(kMenuX - 2, kMenuY - 2, kMenuX + kMenuW + 2, kMenuY + kMenuH + 2);

    rdpq_set_mode_standard();
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
  }

  surface_t banner_surf = surface_make(s_banner_fb, FMT_RGBA16, kBannerW, kBannerH, kBannerW * 2);
  rdpq_tex_blit(&banner_surf, banner_x, kBannerY, NULL);

  surface_t menu_surf = surface_make(s_menu_fb, FMT_RGBA16, kMenuW, kMenuH, kMenuW * 2);
  rdpq_tex_blit(&menu_surf, kMenuX, kMenuY, NULL);
}
