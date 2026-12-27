#ifndef ZELDA64_N64_C_ITEMS_H_
#define ZELDA64_N64_C_ITEMS_H_

#include "n64_input.h"

void N64CItems_Init(void);
void N64CItems_Update(N64InputState *in);
// Draw the 3-box gold/white/black frame behind BG3 prio 1 item icons.
void N64CItems_DrawHudFrameRdp(void);
// Draw C-button pips and OoT-style ammo counts on top of BG3 prio 1 item icons.
void N64CItems_DrawRdp(void);

#endif  // ZELDA64_N64_C_ITEMS_H_
