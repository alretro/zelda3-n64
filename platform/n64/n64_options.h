#ifndef ZELDA64_N64_OPTIONS_H_
#define ZELDA64_N64_OPTIONS_H_

#include <stdbool.h>
#include <stdint.h>

#include "n64_input.h"

typedef struct Zelda64Options {
  uint32_t magic;
  uint16_t version;
  uint8_t button_layout;     // N64ButtonLayout
  uint8_t skip_intro;        // 0=Off, 1=On (always on, kept for SRAM layout compat)
  uint8_t perf_overlay;      // 0=Off, 1=On
  uint8_t analog_stick;      // 0=8-Way, 1=Analog (360-degree proportional)
  uint8_t disable_low_beep;  // 0=Off, 1=On
  uint8_t modern_text;       // 0=Classic, 1=Modern
  uint8_t misc_bugfixes;     // 0=Off, 1=On (kFeatures0_MiscBugFixes)
  uint8_t gba_item_tweaks;   // 0=Off, 1=On (g_gba_item_tweaks_enabled)
  uint8_t sword_collects;    // 0=Off, 1=On (kFeatures0_CollectItemsWithSword)
  uint8_t cancel_bird;       // unused (always on, kept for SRAM layout compat)
  uint8_t more_bombs;        // 0=Off, 1=On (kFeatures0_MoreActiveBombs)
  uint8_t map_3d;            // 0=Mode 7, 1=3D (rdpq 3D world map)
  uint8_t widescreen;        // 0=Classic (256x224), 1=Wide (320x224)
  uint8_t rumble_off;        // 0=On (default), 1=Off (N64 Rumble Pak)
  uint8_t turn_while_dashing;// 0=Off (default), 1=On (kFeatures0_TurnWhileDashing)
  uint8_t analog_boomerang;  // 0=8-Way (default), 1=Analog (360-degree boomerang; requires analog_stick)
  uint8_t n64_effects_off;   // 0=On (default), 1=Off (N64 smooth lantern & forest mist/sunbeams)
  uint8_t link_hair_color;   // 0=Pink (vanilla), 1=Light Brown (Ocarina), 2=Blonde (Wind Waker)
  uint8_t reserved[36];
  uint32_t checksum;
} Zelda64Options;

_Static_assert(sizeof(Zelda64Options) == 64, "Zelda64Options must be 64 bytes");

// Load persisted options from SRAM (offset 0x2000) or initialize defaults,
// and apply them to input and engine feature flags.
void N64Options_Init(void);

// Update options menu state from this frame's input.
// Returns true while the options menu is open (caller should pass 0 input to ZeldaRunFrame).
bool N64Options_Update(const N64InputState *in);

// Draw either the open options menu or the File Select "[R] OPTIONS" hint via RDP.
// Must be called while an rdpq surface is attached.
void N64Options_DrawRdp(void);

bool N64Options_IsOpen(void);
bool N64Options_ShouldPauseGame(void);
bool N64Options_PerfOverlayEnabled(void);
const Zelda64Options *N64Options_Get(void);

#endif  // ZELDA64_N64_OPTIONS_H_
