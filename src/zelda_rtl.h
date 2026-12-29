// This file defines various things related to the runtime environment
// of the code
#ifndef ZELDA3_ZELDA_RTL_H_
#define ZELDA3_ZELDA_RTL_H_

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>

#include "types.h"
#include "features.h"

struct Snes;
struct Dsp;

typedef struct ZeldaEnv {
  uint8 *ram;
  uint8 *sram;
  uint16 *vram;
  struct Ppu *ppu;
  struct SpcPlayer *player;
  struct Dma *dma;
  
  MemBlk dialogue_blk;
  MemBlk dialogue_font_blk;
  uint8 dialogue_flags;
} ZeldaEnv;
extern ZeldaEnv g_zenv;
extern int frame_ctr_dbg;

// Optional proportional 360-degree analog stick movement (inactive when false).
extern bool g_analog_move_enabled;
extern bool g_analog_boomerang_enabled;
extern int8 g_analog_stick_x;  // -127..127 (+right)
extern int8 g_analog_stick_y;  // -127..127 (+down)

// Optional N64 3-item C-button inventory (C-Left, C-Down, C-Right; inactive when false).
extern bool g_n64_c_items_enabled;
extern uint8 g_n64_c_slots[3];

// Optional modernized item/credits text (inactive when false).
extern bool g_modern_text_enabled;
// Dynamic dialogue button prompt layout (0=vanilla SNES, 1=N64, 2=SNES-N64, 3=GBA).
extern uint8 g_n64_button_prompt_layout;

// Optional 3rd "Options" choice on the in-game Select menu (inactive when false).
extern bool g_n64_select_options_enabled;
extern bool g_n64_open_options_requested;

// Optional GBA-style item tweaks (inactive when false).
extern bool g_gba_item_tweaks_enabled;

// Recorded Window Light (object 0x70) positions in the current indoor room for N64 effects.
typedef struct N64WindowLight {
  uint16 x;
  uint16 y;
} N64WindowLight;
extern N64WindowLight g_n64_window_lights[16];
extern int g_n64_window_light_count;
extern uint16 g_n64_window_light_room;

// Optional N64 3D World Map marker capture (inactive when false).
typedef struct Map3DMarker {
  uint16 wx, wy;  // 0..4095 overworld coordinates
  uint8 ch;       // SNES OAM character index
  uint8 flags;    // SNES OAM flags (bit0=name table, bits1..3=pal, bit6=hflip, bit7=vflip)
  uint8 big;      // 0 = 8x8, non-zero = 16x16
} Map3DMarker;
extern bool g_map3d_enabled;
extern Map3DMarker g_map3d_markers[20];
extern int g_map3d_marker_count;

typedef void PlayerHandlerFunc();
typedef void HandlerFuncK(int k);

static inline void zelda_snes_dummy_write(uint32 adr, uint8 val) {}

void zelda_apu_write(uint32_t adr, uint8_t val);
uint8_t zelda_read_apui00();
uint8_t zelda_apu_read(uint32_t adr);
void zelda_ppu_write(uint32_t adr, uint8_t val);
void zelda_ppu_write_word(uint32_t adr, uint16_t val);


void HdmaSetup(uint32 addr6, uint32 addr7, uint8 transfer_unit, uint8 reg6, uint8 reg7, uint8 indirect_bank);

void ZeldaInitialize();
void ZeldaReset(bool preserve_sram);
void ZeldaDrawPpuFrame(uint8 *pixel_buffer, size_t pitch, uint32 render_flags);
typedef void (*ZeldaScanlineCallback)(struct Ppu *ppu, int line, void *ctx);
void ZeldaRunPpuFrameWithCallback(ZeldaScanlineCallback cb, void *ctx);
void ZeldaRunFrameInternal(uint16 input, int run_what);
void ZeldaRunFrame(int input_state);
void LoadSongBank(const uint8 *p);
void ZeldaApuLock();
void ZeldaApuUnlock();
bool ZeldaIsPlayingMusicTrack(uint8 track);
uint8 ZeldaGetEntranceMusicTrack(int track);
void ZeldaSetLanguage(const char *language);

// In-game battery-backed SRAM (cart save RAM), stored in SNES byte order.
enum {
  kZeldaSramSize = 8192,
};
void ZeldaWriteSram();
void ZeldaReadSram();

// Button definitions, zelda splits them in separate 8-bit high/low
enum {
  kJoypadL_A = 0x80,
  kJoypadL_X = 0x40,
  kJoypadL_L = 0x20,
  kJoypadL_R = 0x10,

  kJoypadH_B = 0x80,
  kJoypadH_Y = 0x40,
  kJoypadH_Select = 0x20,
  kJoypadH_Start = 0x10,

  kJoypadH_Up = 0x8,
  kJoypadH_Down = 0x4,
  kJoypadH_Left = 0x2,
  kJoypadH_Right = 0x1,

  kJoypadH_AnyDir = 0xf,
};

#endif  // ZELDA3_ZELDA_RTL_H_
