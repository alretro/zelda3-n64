#include "n64_input.h"

#include <libdragon.h>

// SNES bit positions expected by ZeldaRunFrame() (reversed into joypad1H/L in NMI_ReadJoypads).
enum {
  kSnesBit_B      = 1 << 0,
  kSnesBit_Y      = 1 << 1,
  kSnesBit_Select = 1 << 2,
  kSnesBit_Start  = 1 << 3,
  kSnesBit_Up     = 1 << 4,
  kSnesBit_Down   = 1 << 5,
  kSnesBit_Left   = 1 << 6,
  kSnesBit_Right  = 1 << 7,
  kSnesBit_A      = 1 << 8,
  kSnesBit_X      = 1 << 9,
  kSnesBit_L      = 1 << 10,
  kSnesBit_R      = 1 << 11,
};

// Initial button-to-action mapping table:
//   C-Up   -> SNES X (map)
//   C-Down -> SNES Y (equipped item)
//   C-Left / C-Right -> unbound for now (reserved for future 3-item C-button slots).
static const N64InputAction kDefaultButtonMap[kN64Btn_Count] = {
  [kN64Btn_A]      = kN64Act_SnesA,
  [kN64Btn_B]      = kN64Act_SnesB,
  [kN64Btn_Z]      = kN64Act_SnesSelect,
  [kN64Btn_Start]  = kN64Act_SnesStart,
  [kN64Btn_DUp]    = kN64Act_SnesUp,
  [kN64Btn_DDown]  = kN64Act_SnesDown,
  [kN64Btn_DLeft]  = kN64Act_SnesLeft,
  [kN64Btn_DRight] = kN64Act_SnesRight,
  [kN64Btn_L]      = kN64Act_SnesL,
  [kN64Btn_R]      = kN64Act_SnesR,
  [kN64Btn_CUp]    = kN64Act_SnesX,
  [kN64Btn_CDown]  = kN64Act_SnesY,
  [kN64Btn_CLeft]  = kN64Act_None,
  [kN64Btn_CRight] = kN64Act_None,
};

static uint32_t ReadPhysicalButtons(joypad_buttons_t b) {
  uint32_t mask = 0;
  if (b.a)       mask |= 1u << kN64Btn_A;
  if (b.b)       mask |= 1u << kN64Btn_B;
  if (b.z)       mask |= 1u << kN64Btn_Z;
  if (b.start)   mask |= 1u << kN64Btn_Start;
  if (b.d_up)    mask |= 1u << kN64Btn_DUp;
  if (b.d_down)  mask |= 1u << kN64Btn_DDown;
  if (b.d_left)  mask |= 1u << kN64Btn_DLeft;
  if (b.d_right) mask |= 1u << kN64Btn_DRight;
  if (b.l)       mask |= 1u << kN64Btn_L;
  if (b.r)       mask |= 1u << kN64Btn_R;
  if (b.c_up)    mask |= 1u << kN64Btn_CUp;
  if (b.c_down)  mask |= 1u << kN64Btn_CDown;
  if (b.c_left)  mask |= 1u << kN64Btn_CLeft;
  if (b.c_right) mask |= 1u << kN64Btn_CRight;
  return mask;
}

static void ApplyAction(N64InputState *out, N64InputAction act) {
  switch (act) {
  case kN64Act_SnesB:      out->snes_mask |= kSnesBit_B; break;
  case kN64Act_SnesY:      out->snes_mask |= kSnesBit_Y; break;
  case kN64Act_SnesSelect: out->snes_mask |= kSnesBit_Select; break;
  case kN64Act_SnesStart:  out->snes_mask |= kSnesBit_Start; break;
  case kN64Act_SnesUp:     out->snes_mask |= kSnesBit_Up; break;
  case kN64Act_SnesDown:   out->snes_mask |= kSnesBit_Down; break;
  case kN64Act_SnesLeft:   out->snes_mask |= kSnesBit_Left; break;
  case kN64Act_SnesRight:  out->snes_mask |= kSnesBit_Right; break;
  case kN64Act_SnesA:      out->snes_mask |= kSnesBit_A; break;
  case kN64Act_SnesX:      out->snes_mask |= kSnesBit_X; break;
  case kN64Act_SnesL:      out->snes_mask |= kSnesBit_L; break;
  case kN64Act_SnesR:      out->snes_mask |= kSnesBit_R; break;
  case kN64Act_ItemSlot0:  out->item_slot_mask |= 1u << 0; break;
  case kN64Act_ItemSlot1:  out->item_slot_mask |= 1u << 1; break;
  case kN64Act_ItemSlot2:  out->item_slot_mask |= 1u << 2; break;
  default: break;
  }
}

void N64Input_Init(void) {
  joypad_init();
}

N64InputState N64Input_Poll(void) {
  N64InputState st = { 0, 0 };
  joypad_poll();

  joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
  uint32_t phys = ReadPhysicalButtons(in.btn);
  for (int i = 0; i < kN64Btn_Count; i++) {
    if (phys & (1u << i))
      ApplyAction(&st, kDefaultButtonMap[i]);
  }

  // Analog stick -> 8-way directional input (N64 stick_y is positive UP).
  enum { kStickDeadzone = 24 };
  if (in.stick_x > kStickDeadzone)       st.snes_mask |= kSnesBit_Right;
  else if (in.stick_x < -kStickDeadzone) st.snes_mask |= kSnesBit_Left;
  if (in.stick_y > kStickDeadzone)       st.snes_mask |= kSnesBit_Up;
  else if (in.stick_y < -kStickDeadzone) st.snes_mask |= kSnesBit_Down;

  return st;
}
