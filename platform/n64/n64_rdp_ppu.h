#ifndef ZELDA64_N64_RDP_PPU_H_
#define ZELDA64_N64_RDP_PPU_H_

#include <libdragon.h>
#include <stdbool.h>

void N64RdpPpu_Init(void);

// Renders the current SNES PPU frame onto |surf| using the N64 RDP.
// Returns true if rendered via RDP, or false if the caller should fall back
// to the software PPU (e.g. Mode 7 frames).
bool N64RdpPpu_RenderFrame(surface_t *surf);

#endif  // ZELDA64_N64_RDP_PPU_H_
