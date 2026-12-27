#ifndef ZELDA64_N64_RUMBLE_H_
#define ZELDA64_N64_RUMBLE_H_

#include <stdbool.h>
#include <stdint.h>

// Initialize the OoT-style N64 Rumble Pak manager.
void N64Rumble_Init(void);

// Enable or disable rumble output (wired to the Options menu toggle).
void N64Rumble_SetEnabled(bool enabled);
bool N64Rumble_IsEnabled(void);

// Step the 60 Hz Sigma-Delta rumble manager and drive joypad_set_rumble_active().
// Must be called once per frame after ZeldaRunFrame() and joypad_poll().
void N64Rumble_Update(bool menu_open);

// Clear all active rumble requests immediately.
void N64Rumble_Clear(void);

#endif  // ZELDA64_N64_RUMBLE_H_
