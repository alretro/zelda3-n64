// Services the game core requires from the platform layer.
//
// Each platform (the N64 build, and the test-only headless harness in
// tools/headless) must provide all of these.
#ifndef ZELDA3_PLATFORM_H_
#define ZELDA3_PLATFORM_H_

#include "types.h"

// Fatal error. Declared in types.h:
//   void NORETURN Die(const char *error);

// Guard SPC/DSP state if audio is generated concurrently with the game loop
// (e.g. from an interrupt or a separate thread). May be no-ops when audio
// generation runs on the main loop. Declared in zelda_rtl.h:
//   void ZeldaApuLock();
//   void ZeldaApuUnlock();

// Battery-backed cart SRAM. |size| is kZeldaSramSize (8 KB). The data is kept
// in SNES byte order and must be stored/restored verbatim.
// PlatformReadSram returns false (leaving |dst| untouched) if no save exists.
bool PlatformReadSram(uint8 *dst, size_t size);
void PlatformWriteSram(const uint8 *src, size_t size);

// Per-file save slot lifecycle hooks (slot index 0..2).
void PlatformOnCopySaveFile(int src_slot, int dst_slot);
void PlatformOnEraseSaveFile(int slot);

// Optional N64 Rumble Pak hooks (OoT-style Sigma-Delta rumble manager).
// |dist_sq| is squared pixel distance from source to Link (0 = on Link).
void PlatformRumbleRequest(int dist_sq, uint8 source_strength, uint8 duration, uint8 decrease_rate);
void PlatformRumbleOverride(int dist_sq, uint8 source_strength, uint8 duration, uint8 decrease_rate);
void PlatformRumbleClear(void);

#endif  // ZELDA3_PLATFORM_H_
