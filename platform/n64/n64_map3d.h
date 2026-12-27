#ifndef ZELDA64_N64_MAP3D_H_
#define ZELDA64_N64_MAP3D_H_

#include <stdbool.h>
#include <libdragon.h>

typedef struct Ppu Ppu;

// Initialize 3D world map state (buffers, default toggle).
void N64Map3D_Init(void);

// Enable or disable the experimental rdpq 3D perspective world map.
// When disabled, RenderMode7Frame() falls back cleanly to stock Mode 7.
void N64Map3D_SetEnabled(bool enabled);
bool N64Map3D_IsEnabled(void);

// Render the Overworld / Dark World map using N64 3D hardware (rdpq).
// Returns true if this frame was rendered and submitted via rdpq_detach_show();
// returns false if disabled or if the current Mode 7 state should use stock Mode 7
// (e.g. Flute / Bird Travel menu in Phase 1).
bool N64Map3D_Render(Ppu *ppu, surface_t *surf, const char *perf_text);

#endif  // ZELDA64_N64_MAP3D_H_
