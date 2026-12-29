#ifndef ZELDA64_N64_RDP_PPU_H_
#define ZELDA64_N64_RDP_PPU_H_

#include <libdragon.h>
#include <stdbool.h>

void N64RdpPpu_Init(void);
void N64RdpPpu_SetN64Effects(bool enabled);
bool N64RdpPpu_GetN64Effects(void);
float N64RdpPpu_GetWaveStrength(void);

// Renders the current SNES PPU frame onto |surf| using the N64 RDP and submits
// it asynchronously via rdpq_detach_show(). If |perf_text| is non-empty, draws
// the compact perf readout via RDP before detaching.
// Returns true if rendered & shown via RDP, or false if the caller should fall
// back to the software PPU (e.g. Mode 7 frames).
bool N64RdpPpu_RenderFrame(surface_t *surf, const char *perf_text);

#endif  // ZELDA64_N64_RDP_PPU_H_
