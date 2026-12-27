#ifndef ZELDA64_N64_INPUT_H_
#define ZELDA64_N64_INPUT_H_

#include <stdint.h>

// Physical N64 controller buttons.
typedef enum N64Button {
  kN64Btn_A = 0,
  kN64Btn_B,
  kN64Btn_Z,
  kN64Btn_Start,
  kN64Btn_DUp,
  kN64Btn_DDown,
  kN64Btn_DLeft,
  kN64Btn_DRight,
  kN64Btn_L,
  kN64Btn_R,
  kN64Btn_CUp,
  kN64Btn_CDown,
  kN64Btn_CLeft,
  kN64Btn_CRight,
  kN64Btn_Count,
} N64Button;

// Selectable controller layouts (persisted in Zelda64Options).
typedef enum N64ButtonLayout {
  kN64Layout_N64 = 0,      // B=Sword, A=Action, C-L/D/R=3 Items, C-Up=Map
  kN64Layout_SNES,         // A=Sword(B), B=Item(Y), C-Down=Action(A), C-Up=Map(X), C-L/R=Cycle
  kN64Layout_GBA,          // B=Sword(B), A=Item(Y), R=Action(A), L=Map(X), C-L/R=Cycle
  kN64Layout_Count,
} N64ButtonLayout;

// Logical actions produced by the input mapping layer.
// The three kN64Act_ItemSlot* entries are reserved so C-Left, C-Down, and
// C-Right can later be independently assigned to three inventory items.
typedef enum N64InputAction {
  kN64Act_None = 0,
  kN64Act_SnesB,
  kN64Act_SnesY,
  kN64Act_SnesSelect,
  kN64Act_SnesStart,
  kN64Act_SnesUp,
  kN64Act_SnesDown,
  kN64Act_SnesLeft,
  kN64Act_SnesRight,
  kN64Act_SnesA,
  kN64Act_SnesX,
  kN64Act_SnesL,
  kN64Act_SnesR,
  // Reserved for future independent 3-item C-button assignment.
  kN64Act_ItemSlot0,
  kN64Act_ItemSlot1,
  kN64Act_ItemSlot2,
} N64InputAction;

typedef struct N64InputState {
  // 12-bit SNES joypad bitmask passed directly to ZeldaRunFrame().
  int snes_mask;
  // Bitmask of held reserved item-slot actions (bit 0..2 = ItemSlot0..2).
  uint8_t item_slot_mask;
  // Raw physical N64 button bitmasks (bit N = 1u << kN64Btn_*).
  uint32_t phys_mask;
  uint32_t phys_pressed;
  // Raw analog stick axes (N64: +X right, +Y up).
  int8_t stick_x;
  int8_t stick_y;
} N64InputState;

void N64Input_Init(void);
void N64Input_SetLayout(N64ButtonLayout layout);
N64ButtonLayout N64Input_GetLayout(void);
N64InputState N64Input_Poll(void);

#endif  // ZELDA64_N64_INPUT_H_
