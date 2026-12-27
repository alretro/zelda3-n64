#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/assets.h"
#include "src/features.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"

#include "n64_video.h"
#include "n64_input.h"
#include "n64_rumble.h"
#include "n64_audio.h"
#include "n64_options.h"
#include "n64_c_items.h"

static void NORETURN ShowFatalScreen(const char *title, const char *detail) {
  if (N64Video_IsActive())
    N64Video_Close();
  console_init();
  console_set_render_mode(RENDER_MANUAL);
  printf("\n\n  %s\n\n  %s\n", title, detail);
  console_render();
  for (;;) {
  }
}

void NORETURN Die(const char *error) {
  fprintf(stderr, "Fatal error: %s\n", error);
  ShowFatalScreen("Zelda64 Fatal Error", error);
}

static void LoadAssetsFromDfs(void) {
  if (dfs_init(DFS_DEFAULT_LOCATION) != DFS_ESUCCESS)
    Die("Failed to initialize DFS filesystem");

  FILE *f = fopen("rom:/zelda3_assets.dat", "rb");
  if (!f)
    Die("Missing rom:/zelda3_assets.dat in DFS");

  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (len <= 0)
    Die("Empty zelda3_assets.dat");

  uint8 *data = (uint8 *)malloc((size_t)len);
  if (!data)
    Die("Out of memory loading zelda3_assets.dat");

  if (fread(data, 1, (size_t)len, f) != (size_t)len)
    Die("Failed reading zelda3_assets.dat");
  fclose(f);

  if (!LoadAssetsFromBuffer(data, (size_t)len))
    Die("Invalid zelda3_assets.dat");
}

int main(void) {
  debug_init_isviewer();

  if (!is_memory_expanded()) {
    ShowFatalScreen("Expansion Pak Required",
                    "Zelda64 requires the 8 MB N64 Expansion Pak.");
  }

  LoadAssetsFromDfs();

  ZeldaInitialize();
  g_zenv.ppu->extraLeftRight = 0;
  ZeldaSetLanguage(NULL);
  ZeldaReadSram();

  N64Video_Init();
  N64Input_Init();
  N64Rumble_Init();
  N64Options_Init();
  N64CItems_Init();
  N64Audio_Init();

  uint64_t prof_game = 0, prof_audio = 0, prof_video = 0;
  uint32_t prof_frames = 0;

  for (;;) {
    uint64_t t0 = get_ticks();
    N64InputState in = N64Input_Poll();
    bool menu_open = N64Options_Update(&in);
    if (!menu_open)
      N64CItems_Update(&in);
    if (!N64Options_ShouldPauseGame())
      ZeldaRunFrame(menu_open ? 0 : in.snes_mask);
    N64Rumble_Update(menu_open);
    uint64_t t1 = get_ticks();
    N64Audio_Update();
    uint64_t t2 = get_ticks();
    N64Video_RenderFrame();
    uint64_t t3 = get_ticks();

    prof_game += t1 - t0;
    prof_audio += t2 - t1;
    prof_video += t3 - t2;
    if (++prof_frames == 30) {
      uint32_t g_us = (uint32_t)(TICKS_TO_US(prof_game) / 30);
      uint32_t a_us = (uint32_t)(TICKS_TO_US(prof_audio) / 30);
      uint32_t v_us = (uint32_t)(TICKS_TO_US(prof_video) / 30);
      uint32_t s_us = (uint32_t)(TICKS_TO_US(g_zenv.ppu->profSprites) / 30);
      uint32_t b_us = (uint32_t)(TICKS_TO_US(g_zenv.ppu->profBg) / 30);
      uint32_t p_us = (uint32_t)(TICKS_TO_US(g_zenv.ppu->profPixels) / 30);
      N64Video_SetPerfOverlay((g_us + 500) / 1000, (a_us + 500) / 1000, (v_us + 500) / 1000,
                              (s_us + 500) / 1000, (b_us + 500) / 1000, (p_us + 500) / 1000);
      prof_game = prof_audio = prof_video = 0;
      g_zenv.ppu->profSprites = g_zenv.ppu->profBg = g_zenv.ppu->profPixels = 0;
      prof_frames = 0;
    }
  }

  return 0;
}
