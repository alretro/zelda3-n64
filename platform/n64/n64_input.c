#include "n64_input.h"

#include <math.h>
#include <stdlib.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/variables.h"
#include "src/zelda_rtl.h"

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

// Z always maps to SNES Select across all layouts.
static const N64InputAction kLayoutMaps[kN64Layout_Count][kN64Btn_Count] = {
  [kN64Layout_N64] = {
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
    [kN64Btn_CDown]  = kN64Act_ItemSlot1,
    [kN64Btn_CLeft]  = kN64Act_ItemSlot0,
    [kN64Btn_CRight] = kN64Act_ItemSlot2,
  },
  [kN64Layout_SNES] = {
    [kN64Btn_A]      = kN64Act_SnesB,      // Sword
    [kN64Btn_B]      = kN64Act_SnesY,      // Item
    [kN64Btn_Z]      = kN64Act_SnesSelect,
    [kN64Btn_Start]  = kN64Act_SnesStart,
    [kN64Btn_DUp]    = kN64Act_SnesUp,
    [kN64Btn_DDown]  = kN64Act_SnesDown,
    [kN64Btn_DLeft]  = kN64Act_SnesLeft,
    [kN64Btn_DRight] = kN64Act_SnesRight,
    [kN64Btn_L]      = kN64Act_SnesL,      // SNES L
    [kN64Btn_R]      = kN64Act_SnesR,      // SNES R
    [kN64Btn_CUp]    = kN64Act_SnesX,      // Map
    [kN64Btn_CDown]  = kN64Act_SnesA,      // Action / Grab / Run
    [kN64Btn_CLeft]  = kN64Act_SnesL,      // Prev item (with kFeatures0_SwitchLR)
    [kN64Btn_CRight] = kN64Act_SnesR,      // Next item (with kFeatures0_SwitchLR)
  },
  [kN64Layout_GBA] = {
    [kN64Btn_A]      = kN64Act_SnesY,      // Item
    [kN64Btn_B]      = kN64Act_SnesB,      // Sword
    [kN64Btn_Z]      = kN64Act_SnesSelect,
    [kN64Btn_Start]  = kN64Act_SnesStart,
    [kN64Btn_DUp]    = kN64Act_SnesUp,
    [kN64Btn_DDown]  = kN64Act_SnesDown,
    [kN64Btn_DLeft]  = kN64Act_SnesLeft,
    [kN64Btn_DRight] = kN64Act_SnesRight,
    [kN64Btn_L]      = kN64Act_SnesX,      // Map
    [kN64Btn_R]      = kN64Act_SnesA,      // Action / Grab / Run
    [kN64Btn_CUp]    = kN64Act_None,
    [kN64Btn_CDown]  = kN64Act_None,
    [kN64Btn_CLeft]  = kN64Act_SnesL,      // Prev item (with kFeatures0_SwitchLR)
    [kN64Btn_CRight] = kN64Act_SnesR,      // Next item (with kFeatures0_SwitchLR)
  },
};

static N64ButtonLayout s_layout = kN64Layout_N64;
static uint32_t s_prev_phys = 0;

// Snapback suppression state for analog stick release overshoot.
static float s_snap_x = 0.0f;
static float s_snap_y = 0.0f;
static uint8_t s_snap_timer = 0;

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
  s_prev_phys = 0;
  s_snap_x = 0.0f;
  s_snap_y = 0.0f;
  s_snap_timer = 0;
}

void N64Input_SetLayout(N64ButtonLayout layout) {
  if (layout < kN64Layout_Count)
    s_layout = layout;
}

N64ButtonLayout N64Input_GetLayout(void) {
  return s_layout;
}

N64InputState N64Input_Poll(void) {
  N64InputState st = { 0 };
  joypad_poll();

  joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
  uint32_t phys = ReadPhysicalButtons(in.btn);
  st.phys_mask = phys;
  st.phys_pressed = phys & ~s_prev_phys;
  s_prev_phys = phys;
  // Filter analog stick snapback (recoil past center when released from a strong tilt).
  int8_t raw_x = in.stick_x;
  int8_t raw_y = in.stick_y;
  float raw_fx = (float)raw_x;
  float raw_fy = (float)raw_y;
  float raw_r = sqrtf(raw_fx * raw_fx + raw_fy * raw_fy);

  const float kSnapArmRad = 40.0f;
  const float kSnapMaxBounce = 56.0f;
  const uint8_t kSnapFrames = 6;

  bool snapback = false;
  if (s_snap_timer > 0) {
    float dot = raw_fx * s_snap_x + raw_fy * s_snap_y;
    if (dot < 0.0f && raw_r < kSnapMaxBounce)
      snapback = true;
    s_snap_timer--;
  }
  if (!snapback && raw_r >= kSnapArmRad) {
    s_snap_x = raw_fx;
    s_snap_y = raw_fy;
    s_snap_timer = kSnapFrames;
  }

  int8_t filt_x = snapback ? 0 : raw_x;
  int8_t filt_y = snapback ? 0 : raw_y;
  st.stick_x = filt_x;
  st.stick_y = filt_y;

  const N64InputAction *map = kLayoutMaps[s_layout];
  for (int i = 0; i < kN64Btn_Count; i++) {
    if (phys & (1u << i))
      ApplyAction(&st, map[i]);
  }

  const uint32_t kDpadMask =
      (1u << kN64Btn_DUp) | (1u << kN64Btn_DDown) |
      (1u << kN64Btn_DLeft) | (1u << kN64Btn_DRight);

  // In cursor-based menus (item/pause menu, file select, naming, dialogues — everywhere
  // except the World Map which pans diagonally), map the analog stick to whichever axis
  // has the greater deflection so slight vertical drift doesn't override left/right.
  bool menu_cardinal = (main_module_index <= 4) ||
                       (main_module_index == 14 && submodule_index != 7);

  if (menu_cardinal && (phys & kDpadMask) == 0) {
    g_analog_stick_x = 0;
    g_analog_stick_y = 0;
    enum { kMenuDeadzone = 24 };
    int ax = abs((int)filt_x);
    int ay = abs((int)filt_y);
    if (ax >= ay) {
      if (filt_x > kMenuDeadzone)       st.snes_mask |= kSnesBit_Right;
      else if (filt_x < -kMenuDeadzone) st.snes_mask |= kSnesBit_Left;
    } else {
      if (filt_y > kMenuDeadzone)       st.snes_mask |= kSnesBit_Up;
      else if (filt_y < -kMenuDeadzone) st.snes_mask |= kSnesBit_Down;
    }
  } else if (g_analog_move_enabled && (phys & kDpadMask) == 0) {
    // Full 360-degree proportional analog stick movement (N64 +Y is up, SNES +Y is down).
    float sx = (float)filt_x;
    float sy = (float)(-filt_y);
    float r = sqrtf(sx * sx + sy * sy);
    const float kDeadzone = 14.0f;
    const float kMaxRad = 72.0f;

    if (r > kDeadzone) {
      float mag = (r - kDeadzone) / (kMaxRad - kDeadzone);
      if (mag > 1.0f)
        mag = 1.0f;
      int ax = (int)((sx / r) * mag * 127.0f + (sx >= 0.0f ? 0.5f : -0.5f));
      int ay = (int)((sy / r) * mag * 127.0f + (sy >= 0.0f ? 0.5f : -0.5f));
      if (ax > 127) ax = 127; else if (ax < -127) ax = -127;
      if (ay > 127) ay = 127; else if (ay < -127) ay = -127;

      // Snap tiny off-axis drift so straight cardinal walking through doorways is effortless.
      if (ax > -9 && ax < 9 && (ay > 24 || ay < -24))
        ax = 0;
      if (ay > -9 && ay < 9 && (ax > 24 || ax < -24))
        ay = 0;

      g_analog_stick_x = (int8)ax;
      g_analog_stick_y = (int8)ay;

      if (ax > 0)      st.snes_mask |= kSnesBit_Right;
      else if (ax < 0) st.snes_mask |= kSnesBit_Left;
      if (ay > 0)      st.snes_mask |= kSnesBit_Down;
      else if (ay < 0) st.snes_mask |= kSnesBit_Up;
    } else {
      g_analog_stick_x = 0;
      g_analog_stick_y = 0;
    }
  } else {
    g_analog_stick_x = 0;
    g_analog_stick_y = 0;
    // 8-way digital mapping from analog stick when D-pad is idle (N64 stick_y is positive UP).
    if ((phys & kDpadMask) == 0) {
      enum { kStickDeadzone = 24 };
      if (filt_x > kStickDeadzone)       st.snes_mask |= kSnesBit_Right;
      else if (filt_x < -kStickDeadzone) st.snes_mask |= kSnesBit_Left;
      if (filt_y > kStickDeadzone)       st.snes_mask |= kSnesBit_Up;
      else if (filt_y < -kStickDeadzone) st.snes_mask |= kSnesBit_Down;
    }
  }

  return st;
}
