#include "n64_rumble.h"
#include "n64_rdp_ppu.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/platform.h"
#include "src/variables.h"

// ---------------------------------------------------------------------------
// OoT-Style N64 Rumble Pak Manager
//
// Faithful C implementation of Ocarina of Time's RumbleMgr (sys_rumble.c +
// z_rumble.c):
//   - 64 concurrent request slots + 1 override slot
//   - Linear distance attenuation (0..kRumbleMaxDist px in ALTTP world space)
//   - Hold for |duration| frames at 60 Hz, then decay by |decreaseRate|/frame
//   - 8-bit Sigma-Delta accumulator PWM: motor ON when (acc + strength) > 255
//   - Strongest active slot drives controller 1 (override takes priority)
//   - 2-minute (7200-frame) continuous rumble safety cutoff
// ---------------------------------------------------------------------------

enum {
  kRumbleMaxRequests = 64,
  kRumbleMaxDist = 256,       // Max pixel distance for linear falloff (1 screen width)
  kRumbleSafetyFrames = 7200, // 2 minutes at 60 Hz
};

typedef enum RumbleState {
  kRumbleState_Clear = 0,
  kRumbleState_Running = 1,
} RumbleState;

typedef struct RumbleMgr {
  uint8_t req_strength[kRumbleMaxRequests];
  uint8_t req_duration[kRumbleMaxRequests];
  uint8_t req_decrease[kRumbleMaxRequests];
  uint8_t req_accum[kRumbleMaxRequests];

  uint8_t override_strength;
  uint8_t override_duration;
  uint8_t override_decrease;
  uint8_t override_accum;

  uint8_t state;
  uint16_t on_timer;
  uint16_t off_timer;
  bool motor_on;
} RumbleMgr;

static RumbleMgr s_mgr;
static bool s_enabled = true;
static bool s_last_motor_sent = false;
static uint16_t s_prev_bg1_x;
static uint16_t s_prev_bg1_y;

static int AttenuateStrength(int dist_sq, uint8_t source_strength) {
  if (source_strength == 0)
    return 0;
  if (dist_sq <= 0)
    return (int)source_strength;
  if (dist_sq >= kRumbleMaxDist * kRumbleMaxDist)
    return 0;
  int dist = (int)sqrtf((float)dist_sq);
  if (dist >= kRumbleMaxDist)
    return 0;
  int s = (int)source_strength - (dist * 255) / kRumbleMaxDist;
  return (s > 0) ? s : 0;
}

static void ClearSlots(void) {
  memset(s_mgr.req_strength, 0, sizeof(s_mgr.req_strength));
  memset(s_mgr.req_duration, 0, sizeof(s_mgr.req_duration));
  memset(s_mgr.req_decrease, 0, sizeof(s_mgr.req_decrease));
  memset(s_mgr.req_accum, 0, sizeof(s_mgr.req_accum));
  s_mgr.override_strength = 0;
  s_mgr.override_duration = 0;
  s_mgr.override_decrease = 0;
  s_mgr.override_accum = 0;
  s_mgr.on_timer = 0;
  s_mgr.off_timer = 0;
  s_mgr.motor_on = false;
}

void PlatformRumbleRequest(int dist_sq, uint8 source_strength,
                           uint8 duration, uint8 decrease_rate) {
  if (!s_enabled || source_strength == 0 || decrease_rate == 0)
    return;
  int strength = AttenuateStrength(dist_sq, source_strength);
  if (strength <= 0)
    return;

  s_mgr.state = kRumbleState_Running;
  for (int i = 0; i < kRumbleMaxRequests; i++) {
    if (s_mgr.req_strength[i] == 0) {
      s_mgr.req_strength[i] = (uint8_t)strength;
      s_mgr.req_duration[i] = duration;
      s_mgr.req_decrease[i] = decrease_rate;
      s_mgr.req_accum[i] = 0;
      return;
    }
  }
}

void PlatformRumbleOverride(int dist_sq, uint8 source_strength,
                            uint8 duration, uint8 decrease_rate) {
  if (!s_enabled || source_strength == 0 || decrease_rate == 0)
    return;
  int strength = AttenuateStrength(dist_sq, source_strength);
  if (strength <= 0)
    return;

  s_mgr.state = kRumbleState_Running;
  s_mgr.override_strength = (uint8_t)strength;
  s_mgr.override_duration = duration;
  s_mgr.override_decrease = decrease_rate;
}

void PlatformRumbleClear(void) {
  ClearSlots();
  s_mgr.state = kRumbleState_Clear;
}

void N64Rumble_Init(void) {
  memset(&s_mgr, 0, sizeof(s_mgr));
  s_mgr.state = kRumbleState_Running;
  s_enabled = true;
  s_last_motor_sent = false;
  s_prev_bg1_x = 0;
  s_prev_bg1_y = 0;
}

void N64Rumble_SetEnabled(bool enabled) {
  s_enabled = enabled;
  if (!enabled) {
    ClearSlots();
    if (s_last_motor_sent && joypad_get_rumble_supported(JOYPAD_PORT_1))
      joypad_set_rumble_active(JOYPAD_PORT_1, false);
    s_last_motor_sent = false;
  }
}

bool N64Rumble_IsEnabled(void) {
  return s_enabled;
}

void N64Rumble_Clear(void) {
  PlatformRumbleClear();
}

static void CheckScreenShakeRumble(bool menu_open) {
  uint16_t bx = bg1_x_offset;
  uint16_t by = bg1_y_offset;
  bool changed = (bx != s_prev_bg1_x) || (by != s_prev_bg1_y);
  s_prev_bg1_x = bx;
  s_prev_bg1_y = by;

  if (menu_open)
    return;
  uint8 m = main_module_index;
  bool in_action = (m == 7 || m == 9 || m == 11 || m == 19 || m == 21 || m == 22 || m == 24);
  if (!in_action)
    return;

  // Trigger continuous rumble whenever ALTTP's screen-shake offsets are actively oscillating
  // (covers Quake/Bombos/Ether medallions, boss stomps, exploding walls, Ganon floor smash, etc.).
  if (changed && (bx != 0 || by != 0)) {
    int ax = abs((int)(int16_t)bx);
    int ay = abs((int)(int16_t)by);
    int amp = (ax > ay) ? ax : ay;
    // Matches OoT Actor_RequestQuakeAndRumble: >= 5 heavy (255), < 5 medium (180).
    if (amp >= 5)
      PlatformRumbleOverride(0, 255, 4, 150);
    else
      PlatformRumbleOverride(0, 180, 4, 100);
    return;
  }

  // Soft wave rumble during Light/Dark World warps, ramping up and down in lockstep
  // with the N64 RDP smoothstep wave envelope.
  float wave = N64RdpPpu_GetWaveStrength();
  if (wave > 0.0f) {
    int s = (int)(wave * 125.0f + 0.5f);
    if (s < 12) s = 12;
    PlatformRumbleOverride(0, (uint8)s, 2, 60);
  }
}

void N64Rumble_Update(bool menu_open) {
  bool supported = joypad_get_rumble_supported(JOYPAD_PORT_1);

  if (!s_enabled || !supported) {
    if (s_last_motor_sent && supported)
      joypad_set_rumble_active(JOYPAD_PORT_1, false);
    s_last_motor_sent = false;
    return;
  }

  // Silence rumble while paused, on title/intro, or inside the Options menu.
  bool in_pause = (main_module_index == 14 && submodule_index == 1);
  if (menu_open || in_pause || main_module_index == 0) {
    ClearSlots();
    if (s_last_motor_sent) {
      joypad_set_rumble_active(JOYPAD_PORT_1, false);
      s_last_motor_sent = false;
    }
    s_prev_bg1_x = bg1_x_offset;
    s_prev_bg1_y = bg1_y_offset;
    return;
  }

  CheckScreenShakeRumble(menu_open);

  s_mgr.motor_on = false;

  if (s_mgr.state == kRumbleState_Running) {
    int strongest_idx = -1;
    for (int i = 0; i < kRumbleMaxRequests; i++) {
      if (s_mgr.req_strength[i] != 0) {
        if (s_mgr.req_duration[i] > 0) {
          s_mgr.req_duration[i]--;
        } else {
          int s = (int)s_mgr.req_strength[i] - (int)s_mgr.req_decrease[i];
          s_mgr.req_strength[i] = (s > 0) ? (uint8_t)s : 0;
        }

        int sum = (int)s_mgr.req_accum[i] + (int)s_mgr.req_strength[i];
        s_mgr.req_accum[i] = (uint8_t)(sum & 0xff);

        if (strongest_idx == -1 ||
            s_mgr.req_strength[i] > s_mgr.req_strength[strongest_idx]) {
          strongest_idx = i;
          s_mgr.motor_on = (sum > 255);
        }
      }
    }

    if (s_mgr.override_strength != 0) {
      if (s_mgr.override_duration > 0) {
        s_mgr.override_duration--;
      } else {
        int s = (int)s_mgr.override_strength - (int)s_mgr.override_decrease;
        s_mgr.override_strength = (s > 0) ? (uint8_t)s : 0;
      }
      int sum = (int)s_mgr.override_accum + (int)s_mgr.override_strength;
      s_mgr.override_accum = (uint8_t)(sum & 0xff);
      s_mgr.motor_on = (sum > 255);
    }

    int active_strength = (s_mgr.override_strength != 0)
                              ? (int)s_mgr.override_strength
                              : ((strongest_idx == -1) ? 0 : (int)s_mgr.req_strength[strongest_idx]);

    if (active_strength == 0) {
      if (++s_mgr.off_timer > 5) {
        s_mgr.on_timer = 0;
        s_mgr.off_timer = 5;
      }
    } else {
      s_mgr.off_timer = 0;
      if (++s_mgr.on_timer > kRumbleSafetyFrames) {
        ClearSlots();
        s_mgr.state = kRumbleState_Clear;
      }
    }
  } else {
    ClearSlots();
  }

  if (s_mgr.motor_on != s_last_motor_sent) {
    joypad_set_rumble_active(JOYPAD_PORT_1, s_mgr.motor_on);
    s_last_motor_sent = s_mgr.motor_on;
  }
}
