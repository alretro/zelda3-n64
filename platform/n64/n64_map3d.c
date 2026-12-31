#include "n64_map3d.h"

#include <math.h>
#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/variables.h"
#include "src/zelda_rtl.h"
#include "snes/ppu.h"

// ---------------------------------------------------------------------------
// Perspective-Correct 3D Overworld / Dark World / Flute Map via N64 rdpq
//
// Texture & TMEM strategy (4 KB N64 TMEM):
//   - Upper 2 KB TMEM: 256-entry RGBA5551 TLUT for FMT_CI8.
//   - Lower 2 KB TMEM: 33x33 CI8 sub-tile (padded to 40 B/row -> 1,320 B <= 2 KB)
//     uploaded directly via rdpq_tex_upload_sub() from a baked 512x512 CI8 map
//     surface in RDRAM (256 KB .bss, built once on map entry from ppu->vram).
//   - The 1-pixel right/bottom overlap lets FILTER_BILINEAR interpolate seamlessly
//     across every 32x32 tile boundary on the 16x16 subdivided 3D grid.
// ---------------------------------------------------------------------------

enum {
  kMapSize = 512,        // 64x64 Mode 7 tiles * 8 px
  kGridN = 16,           // 16x16 subdivided quads (32x32 texels per quad)
  kTileSize = 32,        // kMapSize / kGridN
  kTlutSlots = 3,        // triple-buffered across async RDP frames
};

static bool s_enabled;

// Baked 512x512 CI8 map surface in RDRAM (64-byte aligned for DMA/cache).
static uint8_t s_map_ci8[kMapSize * kMapSize] __attribute__((aligned(64)));
static uint16_t s_map_tlut[kTlutSlots][256] __attribute__((aligned(16)));
// Triple-buffered 16x16 RGBA5551 scratch buffers for native SNES OAM map markers.
static uint16_t s_marker_fb[kTlutSlots][20][16 * 16] __attribute__((aligned(64)));
static int s_tlut_slot;

// Dirty tracking so we only bake the 512x512 CI8 surface once per map entry/world.
static uint32_t s_baked_hash;
static int s_baked_world = -1;

// Smooth zoom & camera target interpolation state.
static bool s_camera_inited;
static bool s_prev_zoomed_in;
static float s_zoom_progress;  // 0.0 = zoomed out (full map), 1.0 = zoomed in
static float s_cur_cam_x;
static float s_cur_cam_y;
static float s_pan_x;
static float s_pan_y;

typedef struct Map3DCamera {
  float eye_x, eye_y, eye_z;
  float sin_p, cos_p;
  float focal;
} Map3DCamera;

typedef struct Map3DVert {
  float sx, sy;
  float vz;
  float inv_w;
} Map3DVert;

// ---------------------------------------------------------------------------
// Helpers: Bake 512x512 CI8 map from ppu->vram + build TLUT
// ---------------------------------------------------------------------------

static uint32_t HashMode7MapVram(const Ppu *ppu) {
  // Sample across all 4 quadrants of the 64x64 Mode 7 tilemap + character data.
  uint32_t h = 2166136261u;
  for (int ty = 0; ty < 64; ty += 4) {
    for (int tx = 0; tx < 64; tx += 4) {
      uint16_t w = ppu->vram[(ty << 7) | tx];
      h ^= (uint32_t)(w & 0xffu);
      h *= 16777619u;
    }
  }
  return h;
}

static void BakeMode7MapCi8(const Ppu *ppu, int world_id) {
  uint32_t h = HashMode7MapVram(ppu);
  if (s_baked_world == world_id && s_baked_hash == h)
    return;

  const uint16_t *vram = ppu->vram;
  for (int ty = 0; ty < 64; ty++) {
    int tm_row = ty << 7;
    int py_base = ty << 3;
    for (int tx = 0; tx < 64; tx++) {
      uint32_t tile = vram[tm_row | tx] & 0xffu;
      const uint16_t *chr = &vram[tile << 6];
      int px_base = tx << 3;
      for (int r = 0; r < 8; r++) {
        uint8_t *dst = &s_map_ci8[(py_base + r) * kMapSize + px_base];
        const uint16_t *crow = &chr[r << 3];
        for (int c = 0; c < 8; c++)
          dst[c] = (uint8_t)(crow[c] >> 8);
      }
    }
  }

  data_cache_hit_writeback(s_map_ci8, sizeof(s_map_ci8));
  s_baked_world = world_id;
  s_baked_hash = h;
}

static inline uint16_t SnesColorToRgba5551Full(uint16_t c) {
  uint32_t r = c & 0x1fu;
  uint32_t g = (c >> 5) & 0x1fu;
  uint32_t b = (c >> 10) & 0x1fu;
  return (uint16_t)((r << 11) | (g << 6) | (b << 1) | 1u);
}

static void BuildMapTlut(const Ppu *ppu) {
  uint16_t *tlut = s_map_tlut[s_tlut_slot];
  // Index 0 maps to CGRAM[0] (opaque backdrop color); brightness & tint are
  // applied cleanly in the RDP combiner via prim color.
  uint16_t c0 = SnesColorToRgba5551Full(ppu->cgram[0]);
  tlut[0] = c0;
  for (int i = 1; i < 256; i++)
    tlut[i] = SnesColorToRgba5551Full(ppu->cgram[i]);
  data_cache_hit_writeback(tlut, 256 * sizeof(uint16_t));
}

// ---------------------------------------------------------------------------
// 3D Projection & Marker Rendering
// ---------------------------------------------------------------------------

static inline bool ProjectPoint(const Map3DCamera *cam, float wx, float wy, float wz,
                                Map3DVert *out) {
  float dx = wx - cam->eye_x;
  float dy = wy - cam->eye_y;
  float dz = wz - cam->eye_z;

  float vx = dx;
  float vy = dy * cam->cos_p - dz * cam->sin_p;
  float vz = -dy * cam->sin_p - dz * cam->cos_p;

  out->vz = vz;
  if (vz < 16.0f)
    return false;

  float inv_w = 1.0f / vz;
  out->inv_w = inv_w;
  out->sx = 160.0f + vx * cam->focal * inv_w;
  out->sy = 112.0f - vy * cam->focal * inv_w;
  return true;
}

static inline uint16_t SnesColorToRgba5551Bright(uint16_t c, uint8_t br) {
  uint32_t r = ((c & 0x1fu) * br) / 15u;
  uint32_t g = (((c >> 5) & 0x1fu) * br) / 15u;
  uint32_t b = (((c >> 10) & 0x1fu) * br) / 15u;
  return (uint16_t)((r << 11) | (g << 6) | (b << 1) | 1u);
}

// Decode a native SNES 4bpp OAM marker sprite (8x8 or 16x16) from ppu->vram/cgram
// into a 16x16 RGBA5551 surface (top-left sz x sz region) for crisp RDP blitting.
static void DecodeOamMarkerSprite(const Ppu *ppu, const Map3DMarker *m,
                                  uint16_t *dst, uint8_t brightness) {
  int sz = (m->big & 2) ? 16 : 8;
  int tiles_n = sz >> 3;
  int pal_base = 128 + (((m->flags >> 1) & 7) << 4);
  int obj_adr = (m->flags & 1) ? ppu->objTileAdr2 : ppu->objTileAdr1;
  bool hflip = (m->flags & 0x40) != 0;
  bool vflip = (m->flags & 0x80) != 0;
  int base_row = (m->ch >> 4) & 0xf;
  int base_col = m->ch & 0xf;

  uint16_t pal[16];
  pal[0] = 0;
  for (int c = 1; c < 16; c++)
    pal[c] = SnesColorToRgba5551Bright(ppu->cgram[pal_base + c], brightness);

  const uint16_t *vram = ppu->vram;
  for (int cy = 0; cy < tiles_n; cy++) {
    int ty = vflip ? (tiles_n - 1 - cy) : cy;
    int row_hi = ((base_row + ty) & 0xf) << 4;
    for (int cx = 0; cx < tiles_n; cx++) {
      int tx = hflip ? (tiles_n - 1 - cx) : cx;
      int used_tile = row_hi | ((base_col + tx) & 0xf);
      const uint16_t *tsrc = &vram[(obj_adr + used_tile * 16) & 0x7fff];
      for (int r = 0; r < 8; r++) {
        int sr = vflip ? (7 - r) : r;
        uint16_t w0 = tsrc[sr];
        uint16_t w1 = tsrc[sr + 8];
        uint8_t p0 = (uint8_t)(w0 & 0xff);
        uint8_t p1 = (uint8_t)(w0 >> 8);
        uint8_t p2 = (uint8_t)(w1 & 0xff);
        uint8_t p3 = (uint8_t)(w1 >> 8);
        uint16_t *out_row = &dst[(cy * 8 + r) * 16 + cx * 8];
        for (int col = 0; col < 8; col++) {
          int sc = hflip ? col : (7 - col);
          uint8_t idx = (uint8_t)(((p0 >> sc) & 1) |
                                  (((p1 >> sc) & 1) << 1) |
                                  (((p2 >> sc) & 1) << 2) |
                                  (((p3 >> sc) & 1) << 3));
          out_row[col] = pal[idx];
        }
      }
    }
  }
}

// Project and draw all active ALTTP map markers (Link, Pendants, numbered Crystals,
// Sahasrahla/Agahnim/Pyramid pins, Bird, and Flute 1..8 warp icons) using their
// native SNES OAM sprite graphics through the exact 3D camera matrix.
static void Map3D_DrawMarkers3D(const Ppu *ppu, const Map3DCamera *cam,
                                uint8_t brightness) {
  int count = g_map3d_marker_count;
  if (count <= 0 || !(ppu->screenEnabled[0] & (1 << 4)))
    return;
  if (count > 20)
    count = 20;

  rdpq_set_mode_standard();
  rdpq_mode_tlut(TLUT_NONE);
  rdpq_mode_alphacompare(1);
  rdpq_mode_filter(FILTER_POINT);

  // Iterate backwards so Link's icon (slot 0) draws on top of dungeon/flute pins.
  for (int i = count - 1; i >= 0; i--) {
    const Map3DMarker *m = &g_map3d_markers[i];
    float wx = 128.0f + (float)m->wx * (1.0f / 16.0f);
    float wz = 128.0f + (float)m->wy * (1.0f / 16.0f);

    Map3DVert mv;
    if (!ProjectPoint(cam, wx, 2.0f, wz, &mv))
      continue;

    int sz = (m->big & 2) ? 16 : 8;
    int half = sz >> 1;
    int dx = (int)(mv.sx + 0.5f) - half;
    int dy = (int)(mv.sy + 0.5f) - half;
    if (dx + sz <= 0 || dx >= 320 || dy + sz <= 0 || dy >= 224)
      continue;

    uint16_t *fb = s_marker_fb[s_tlut_slot][i];
    DecodeOamMarkerSprite(ppu, m, fb, brightness);
    data_cache_hit_writeback(fb, 16 * 16 * sizeof(uint16_t));

    surface_t ms = surface_make(fb, FMT_RGBA16, sz, sz, 16 * sizeof(uint16_t));
    rdpq_tex_blit(&ms, dx, dy, NULL);
  }
}

// ---------------------------------------------------------------------------
// Perspective-Correct 3D Plane Renderer
// ---------------------------------------------------------------------------

static void RenderMapPlane3D(const Ppu *ppu, float cam_x, float cam_y,
                             float zoom_progress, uint8_t brightness) {
  // Smooth cubic ease-in-out on zoom_progress [0..1].
  float zt = zoom_progress;
  if (zt < 0.0f) zt = 0.0f;
  else if (zt > 1.0f) zt = 1.0f;
  float ease = zt * zt * (3.0f - 2.0f * zt);

  // Steep, readable camera pitch: 66 deg full overview -> 56 deg zoomed-in depth.
  // Hyrule's playable landmass occupies [128..384] inside the 512x512 cloud sea.
  const float kDegToRad = 3.14159265f / 180.0f;
  float pitch_deg = 66.0f + (56.0f - 66.0f) * ease;
  float pitch_rad = pitch_deg * kDegToRad;
  float dist = 335.0f + (185.0f - 335.0f) * ease;

  Map3DCamera cam;
  cam.sin_p = sinf(pitch_rad);
  cam.cos_p = cosf(pitch_rad);
  cam.eye_x = cam_x;
  cam.eye_y = dist * cam.sin_p;
  cam.eye_z = cam_y + dist * cam.cos_p;
  // Vertical FOV = 45 deg -> focal = (224 / 2) / tan(22.5 deg) ~= 270.39.
  cam.focal = 270.39f;

  // Project the (kGridN + 1) x (kGridN + 1) mesh vertices once.
  Map3DVert grid[kGridN + 1][kGridN + 1];
  bool valid[kGridN + 1][kGridN + 1];

  for (int gy = 0; gy <= kGridN; gy++) {
    float wz = (float)(gy * kTileSize);
    for (int gx = 0; gx <= kGridN; gx++) {
      float wx = (float)(gx * kTileSize);
      valid[gy][gx] = ProjectPoint(&cam, wx, 0.0f, wz, &grid[gy][gx]);
    }
  }

  // Configure RDP for perspective-correct CI8 textured triangles with brightness prim color.
  uint8_t br = (uint8_t)((brightness * 255u) / 15u);
  rdpq_set_mode_standard();
  rdpq_mode_persp(true);
  rdpq_mode_tlut(TLUT_RGBA16);
  rdpq_mode_filter(FILTER_BILINEAR);
  rdpq_mode_combiner(RDPQ_COMBINER_TEX_FLAT);
  rdpq_set_prim_color(RGBA32(br, br, br, 255));
  rdpq_tex_upload_tlut(s_map_tlut[s_tlut_slot], 0, 256);

  surface_t map_surf = surface_make(s_map_ci8, FMT_CI8, kMapSize, kMapSize, kMapSize);

  // Draw each visible 32x32 tile as 2 perspective-correct triangles.
  for (int gy = 0; gy < kGridN; gy++) {
    int t0 = gy * kTileSize;
    int t1 = t0 + kTileSize;
    int t1_load = (t1 < kMapSize) ? (t1 + 1) : kMapSize;
    float ft0 = (float)t0;
    float ft1 = (float)((t1 < kMapSize) ? t1 : (kMapSize - 1));

    for (int gx = 0; gx < kGridN; gx++) {
      if (!valid[gy][gx] || !valid[gy][gx + 1] ||
          !valid[gy + 1][gx] || !valid[gy + 1][gx + 1]) {
        continue;
      }

      const Map3DVert *v00 = &grid[gy][gx];
      const Map3DVert *v10 = &grid[gy][gx + 1];
      const Map3DVert *v01 = &grid[gy + 1][gx];
      const Map3DVert *v11 = &grid[gy + 1][gx + 1];

      // Fast 2D screen-space frustum cull (320x224).
      float min_x = v00->sx;
      if (v10->sx < min_x) min_x = v10->sx;
      if (v01->sx < min_x) min_x = v01->sx;
      if (v11->sx < min_x) min_x = v11->sx;
      if (min_x >= 320.0f) continue;

      float max_x = v00->sx;
      if (v10->sx > max_x) max_x = v10->sx;
      if (v01->sx > max_x) max_x = v01->sx;
      if (v11->sx > max_x) max_x = v11->sx;
      if (max_x <= 0.0f) continue;

      float min_y = v00->sy;
      if (v10->sy < min_y) min_y = v10->sy;
      if (v01->sy < min_y) min_y = v01->sy;
      if (v11->sy < min_y) min_y = v11->sy;
      if (min_y >= 224.0f) continue;

      float max_y = v00->sy;
      if (v10->sy > max_y) max_y = v10->sy;
      if (v01->sy > max_y) max_y = v01->sy;
      if (v11->sy > max_y) max_y = v11->sy;
      if (max_y <= 0.0f) continue;

      int s0 = gx * kTileSize;
      int s1 = s0 + kTileSize;
      int s1_load = (s1 < kMapSize) ? (s1 + 1) : kMapSize;
      float fs0 = (float)s0;
      float fs1 = (float)((s1 < kMapSize) ? s1 : (kMapSize - 1));

      // Upload 33x33 CI8 tile (<= 1,320 B) into lower 2 KB TMEM.
      rdpq_tex_upload_sub(TILE0, &map_surf, NULL, s0, t0, s1_load, t1_load);

      float tri00[5] = { v00->sx, v00->sy, fs0, ft0, v00->inv_w };
      float tri10[5] = { v10->sx, v10->sy, fs1, ft0, v10->inv_w };
      float tri01[5] = { v01->sx, v01->sy, fs0, ft1, v01->inv_w };
      float tri11[5] = { v11->sx, v11->sy, fs1, ft1, v11->inv_w };

      rdpq_triangle(&TRIFMT_TEX, tri00, tri10, tri11);
      rdpq_triangle(&TRIFMT_TEX, tri00, tri11, tri01);
    }
  }

  rdpq_mode_persp(false);

  // Draw 3D-projected native SNES OAM markers (Link, Pendants, Crystals, Bird, Flute 1..8).
  Map3D_DrawMarkers3D(ppu, &cam, brightness);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void N64Map3D_Init(void) {
  s_enabled = false;
  g_map3d_enabled = false;
  g_map3d_marker_count = 0;
  s_tlut_slot = 0;
  s_baked_world = -1;
  s_baked_hash = 0;
  s_camera_inited = false;
  s_prev_zoomed_in = false;
  s_zoom_progress = 0.0f;
  s_cur_cam_x = 256.0f;
  s_cur_cam_y = 256.0f;
  s_pan_x = 256.0f;
  s_pan_y = 256.0f;
}

void N64Map3D_SetEnabled(bool enabled) {
  s_enabled = enabled;
  g_map3d_enabled = enabled;
}

bool N64Map3D_IsEnabled(void) {
  return s_enabled;
}

static void DummyScanlineCb(Ppu *ppu, int line, void *ctx) {
  (void)ppu;
  (void)line;
  (void)ctx;
}

bool N64Map3D_Render(Ppu *ppu, surface_t *surf, const char *perf_text) {
  (void)perf_text;
  if (!s_enabled)
    return false;

  // Handle both Overworld/Dark World Map (Submodule 7) and Flute/Bird Travel Map (Submodule 10).
  if (main_module_index != 14 || (submodule_index != 7 && submodule_index != 10)) {
    s_camera_inited = false;
    g_map3d_marker_count = 0;
    return false;
  }

  // Advance SNES PPU/HDMA state for this frame without running software Mode 7 pixels.
  ZeldaRunPpuFrameWithCallback(DummyScanlineCb, NULL);

  s_tlut_slot = (s_tlut_slot + 1) % kTlutSlots;
  int world_id = (overworld_screen_index & 0x40) ? 1 : 0;

  // Reset camera and clear any stale markers from a previous map open (states 0..3).
  if (overworld_map_state < 4) {
    s_camera_inited = false;
    g_map3d_marker_count = 0;
  }

  bool wide = (ppu->extraLeftRight > 0);
  int vx0 = wide ? 0 : 32;
  int vx1 = wide ? 320 : 288;

  rdpq_attach(surf, NULL);
  if (!wide) {
    rdpq_set_scissor(0, 0, 320, 224);
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
    rdpq_fill_rectangle(0, 0, 32, 224);
    rdpq_fill_rectangle(288, 0, 320, 224);
  }
  rdpq_set_scissor(vx0, 0, vx1, 224);

  if (ppu->forcedBlank || ppu->brightness == 0 || !(ppu->screenEnabled[0] & 1)) {
    rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
    rdpq_fill_rectangle(vx0, 0, vx1, 224);
    rdpq_detach_show();
    return true;
  }

  BakeMode7MapCi8(ppu, world_id);
  BuildMapTlut(ppu);

  // Fill backdrop with the exact corner cloud pixel color of the baked map
  // (s_map_ci8[0]) so Light World and Dark World map edges blend seamlessly.
  uint8_t cloud_idx = s_map_ci8[0];
  uint16_t bgc = ppu->cgram[cloud_idx];
  uint8_t br = (uint8_t)((ppu->brightness * 255u) / 15u);
  uint8_t br_r = (uint8_t)((((bgc & 0x1fu) << 3) * br) / 255u);
  uint8_t br_g = (uint8_t)(((((bgc >> 5) & 0x1fu) << 3) * br) / 255u);
  uint8_t br_b = (uint8_t)(((((bgc >> 10) & 0x1fu) << 3) * br) / 255u);
  rdpq_set_mode_fill(RGBA32(br_r, br_g, br_b, 255));
  rdpq_fill_rectangle(vx0, 0, vx1, 224);

  // Target zoom & camera center.
  // Flute / Bird Travel map (submodule 10) always stays zoomed out.
  bool zoomed_in = (submodule_index == 7) && ((overworld_map_flags & 1) != 0);
  float target_zoom = zoomed_in ? 1.0f : 0.0f;
  // Slightly south/west look-at compensates for perspective foreshortening and
  // Hyrule's map artwork centering so the zoomed-out trapezoid sits dead-center.
  float target_x = 250.0f;
  float target_y = 284.0f;

  if (zoomed_in) {
    // When entering zoomed-in mode, center on Link's current overworld position.
    if (!s_camera_inited || !s_prev_zoomed_in) {
      s_pan_x = 128.0f + (float)link_x_coord_spexit * (1.0f / 16.0f);
      s_pan_y = 128.0f + (float)link_y_coord_spexit * (1.0f / 16.0f);
    } else {
      // Full-deflection pan speed: 1.6 map px/frame (192 px span in ~2.0 s at 60 fps).
      const float kMaxPanSpeed = 1.6f;
      joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
      float dx = 0.0f, dy = 0.0f;
      if (in.btn.d_left || in.btn.d_right || in.btn.d_up || in.btn.d_down) {
        if (in.btn.d_right) dx += 1.0f;
        if (in.btn.d_left)  dx -= 1.0f;
        if (in.btn.d_down)  dy += 1.0f;
        if (in.btn.d_up)    dy -= 1.0f;
        if (dx != 0.0f && dy != 0.0f) {
          dx *= 0.70710678f;
          dy *= 0.70710678f;
        }
        s_pan_x += dx * kMaxPanSpeed;
        s_pan_y += dy * kMaxPanSpeed;
      } else {
        // 360-degree proportional analog stick pan (N64 +Y is up, map +Y is south).
        float sx = (float)in.stick_x;
        float sy = (float)(-in.stick_y);
        float r = sqrtf(sx * sx + sy * sy);
        const float kDeadzone = 14.0f;
        const float kMaxRad = 72.0f;
        if (r > kDeadzone) {
          float mag = (r - kDeadzone) / (kMaxRad - kDeadzone);
          if (mag > 1.0f)
            mag = 1.0f;
          s_pan_x += (sx / r) * mag * kMaxPanSpeed;
          s_pan_y += (sy / r) * mag * kMaxPanSpeed;
        }
      }
    }

    if (s_pan_x < 160.0f) s_pan_x = 160.0f;
    else if (s_pan_x > 352.0f) s_pan_x = 352.0f;
    if (s_pan_y < 160.0f) s_pan_y = 160.0f;
    else if (s_pan_y > 352.0f) s_pan_y = 352.0f;

    target_x = s_pan_x;
    target_y = s_pan_y;
  }
  s_prev_zoomed_in = zoomed_in;

  if (!s_camera_inited) {
    s_zoom_progress = target_zoom;
    s_cur_cam_x = target_x;
    s_cur_cam_y = target_y;
    s_camera_inited = true;
  } else {
    const float kZoomStep = 1.0f / 14.0f;
    if (s_zoom_progress < target_zoom) {
      s_zoom_progress += kZoomStep;
      if (s_zoom_progress > target_zoom) s_zoom_progress = target_zoom;
    } else if (s_zoom_progress > target_zoom) {
      s_zoom_progress -= kZoomStep;
      if (s_zoom_progress < target_zoom) s_zoom_progress = target_zoom;
    }
    s_cur_cam_x += (target_x - s_cur_cam_x) * 0.25f;
    s_cur_cam_y += (target_y - s_cur_cam_y) * 0.25f;
  }

  RenderMapPlane3D(ppu, s_cur_cam_x, s_cur_cam_y, s_zoom_progress, ppu->brightness);

  rdpq_detach_show();
  return true;
}
