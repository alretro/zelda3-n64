#include "n64_video.h"
#include "n64_rdp_ppu.h"
#include "n64_options.h"

#include <stdio.h>
#include <string.h>
#include <libdragon.h>
#include <regsinternal.h>

#include "src/types.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"

static const resolution_t kRes320x224 = {
  .width = 320,
  .height = 224,
  .interlaced = false,
};

enum {
  kN64VideoBuffers = 3,
};

static bool s_video_active;
static char s_perf_text[48];

// Minimal 3x5 bitmap font for on-screen perf readout.
static void DrawPerfChar(uint16 *fb, int stride_px, int x, int y, char c, uint16 color) {
  static const uint16 kDigits[10] = {
    075557, 026227, 071747, 071717, 055711,
    074717, 074757, 071111, 075757, 075717,
  };
  uint16 bits = 0;
  if (c >= '0' && c <= '9') bits = kDigits[c - '0'];
  else if (c == 'G') bits = 074557;
  else if (c == 'A') bits = 025755;
  else if (c == 'V') bits = 055552;
  else if (c == 'S') bits = 074717;
  else if (c == 'B') bits = 065656;
  else if (c == 'P') bits = 075744;
  else if (c == ':') bits = 002020;
  else return;

  for (int row = 0; row < 5; row++) {
    uint16 r = (bits >> ((4 - row) * 3)) & 7;
    for (int col = 0; col < 3; col++) {
      if (r & (4 >> col))
        fb[(y + row) * stride_px + (x + col)] = color;
    }
  }
}

static void DrawPerfOverlay(uint16 *fb, int stride_px) {
  if (!s_perf_text[0])
    return;
  int len = (int)strlen(s_perf_text);
  int box_w = len * 4 + 3;
  for (int y = 4; y < 11; y++) {
    for (int x = 8; x < 8 + box_w; x++)
      fb[y * stride_px + x] = 0x0001;  // black background
  }
  for (int i = 0; i < len; i++)
    DrawPerfChar(fb, stride_px, 10 + i * 4, 5, s_perf_text[i], 0xFFFF);
}

void N64Video_SetPerfOverlay(uint32_t game_ms, uint32_t audio_ms, uint32_t video_ms,
                             uint32_t spr_ms, uint32_t bg_ms, uint32_t pix_ms) {
  snprintf(s_perf_text, sizeof(s_perf_text), "G:%lu A:%lu V:%lu S:%lu B:%lu P:%lu",
           (unsigned long)game_ms, (unsigned long)audio_ms, (unsigned long)video_ms,
           (unsigned long)spr_ms, (unsigned long)bg_ms, (unsigned long)pix_ms);
}

void N64Video_Init(void) {
  display_init(kRes320x224, DEPTH_16_BPP, kN64VideoBuffers,
               GAMMA_NONE, FILTERS_RESAMPLE);

  // Lock NTSC VI scaling to exact 1:1 integer pixel & scanline steps (2.10 fixed-point)
  // across the full 320x224 active window (exact 1:1 pixels; Classic 256px centers inside).
  if (get_tv_type() == TV_NTSC) {
    volatile VI_regs_t *vi = (volatile VI_regs_t *)0xA4400000;
    while ((vi->cur_line & ~1u) != 0) {}
    vi->h_scale = 0x200;
    vi->v_scale = 0x400;
    vi->h_limits = (108u << 16) | 748u;
    vi->v_limits = (53u << 16) | 501u;
  }

  rspq_init();
  rdpq_init();
  N64RdpPpu_Init();

  s_video_active = true;
}

void N64Video_Close(void) {
  if (s_video_active) {
    display_close();
    s_video_active = false;
  }
}

bool N64Video_IsActive(void) {
  return s_video_active;
}

void N64Video_RenderFrame(void) {
  uint64_t td0 = get_ticks();
  surface_t *surf = display_get();
  g_zenv.ppu->profSprites += get_ticks() - td0;

  const char *perf_str = N64Options_PerfOverlayEnabled() ? s_perf_text : NULL;
  if (N64RdpPpu_RenderFrame(surf, perf_str)) {
    // Frame was rendered and submitted asynchronously via rdpq_detach_show().
    return;
  }

  // Fallback to software PPU if ever needed.
  uint8 *base = (uint8 *)CachedAddr(surf->buffer);
  uint32 stride = surf->stride;
  memset(base, 0, stride * surf->height);
  int x_pad = 32 - g_zenv.ppu->extraLeftRight;
  if (x_pad < 0) x_pad = 0;
  ZeldaDrawPpuFrame(base + x_pad * 2, stride, kPpuRenderFlags_NewRenderer);
  if (perf_str)
    DrawPerfOverlay((uint16 *)base, (int)(stride >> 1));
  data_cache_hit_writeback(base, stride * surf->height);
  display_show(surf);
}
