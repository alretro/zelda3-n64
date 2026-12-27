// Test-only headless host harness. NOT a playable desktop build.
//
// Runs the game core deterministically for N frames with scripted input and
// prints per-frame hashes of emulated SNES state (RAM, VRAM, CGRAM, OAM,
// SRAM), the rendered framebuffer and generated audio. Used to verify that
// refactors and the big-endian (N64) port do not change game behavior:
// run on a little-endian host and a big-endian target and diff the output.
//
// Usage:
//   headless [--frames N] [--input script.txt] [--sram sram.bin]
//            [--dump-frames a,b,c] [--dump-dir dir] [--assets zelda3_assets.dat]
//
// Input script format (one entry per line, '#' comments):
//   <frame> <keys>
// The key set applies from <frame> on until the next entry. <keys> is a string
// of: U D L R (dpad) A B X Y l r (shoulders) S (start) s (select), or '-' for none.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/types.h"
#include "src/zelda_rtl.h"
#include "src/audio.h"
#include "src/assets.h"
#include "src/platform.h"
#include "snes/ppu.h"


void NORETURN Die(const char *error) {
  fprintf(stderr, "Error: %s\n", error);
  exit(1);
}

void ZeldaApuLock() {}
void ZeldaApuUnlock() {}

// SRAM is injected with --sram after ZeldaInitialize(); in-game saves are
// counted but not persisted, so runs stay deterministic.
static int g_sram_writes;
bool PlatformReadSram(uint8 *dst, size_t size) { return false; }
void PlatformWriteSram(const uint8 *src, size_t size) { g_sram_writes++; }
void PlatformOnCopySaveFile(int src_slot, int dst_slot) { (void)src_slot; (void)dst_slot; }
void PlatformOnEraseSaveFile(int slot) { (void)slot; }
void PlatformRumbleRequest(int dist_sq, uint8 source_strength, uint8 duration, uint8 decrease_rate) {
  (void)dist_sq; (void)source_strength; (void)duration; (void)decrease_rate;
}
void PlatformRumbleOverride(int dist_sq, uint8 source_strength, uint8 duration, uint8 decrease_rate) {
  (void)dist_sq; (void)source_strength; (void)duration; (void)decrease_rate;
}
void PlatformRumbleClear(void) {}

enum {
  kBtn_B = 1 << 0, kBtn_Y = 1 << 1, kBtn_Select = 1 << 2, kBtn_Start = 1 << 3,
  kBtn_Up = 1 << 4, kBtn_Down = 1 << 5, kBtn_Left = 1 << 6, kBtn_Right = 1 << 7,
  kBtn_A = 1 << 8, kBtn_X = 1 << 9, kBtn_L = 1 << 10, kBtn_R = 1 << 11,
};

typedef struct InputEnt { int frame; int keys; } InputEnt;
static InputEnt *g_inputs;
static int g_num_inputs;

static uint8 *ReadFile(const char *name, size_t *len) {
  FILE *f = fopen(name, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  size_t n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8 *buf = malloc(n + 1);
  if (fread(buf, 1, n, f) != n) Die("read failed");
  fclose(f);
  buf[n] = 0;
  if (len) *len = n;
  return buf;
}

static int ParseKeys(const char *s) {
  int k = 0;
  for (; *s && *s != '\n' && *s != '\r' && *s != '#'; s++) {
    switch (*s) {
    case 'U': k |= kBtn_Up; break;
    case 'D': k |= kBtn_Down; break;
    case 'L': k |= kBtn_Left; break;
    case 'R': k |= kBtn_Right; break;
    case 'A': k |= kBtn_A; break;
    case 'B': k |= kBtn_B; break;
    case 'X': k |= kBtn_X; break;
    case 'Y': k |= kBtn_Y; break;
    case 'l': k |= kBtn_L; break;
    case 'r': k |= kBtn_R; break;
    case 'S': k |= kBtn_Start; break;
    case 's': k |= kBtn_Select; break;
    case '-': case ' ': case '\t': break;
    default: fprintf(stderr, "Bad key '%c'\n", *s); exit(1);
    }
  }
  return k;
}

static void LoadInputScript(const char *name) {
  char *data = (char *)ReadFile(name, NULL);
  if (!data) Die("Unable to read input script");
  int cap = 0;
  for (char *line = strtok(data, "\n"); line; line = strtok(NULL, "\n")) {
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '#' || *line == 0 || *line == '\r') continue;
    char *end;
    long frame = strtol(line, &end, 10);
    if (end == line) Die("Bad input script line");
    if (g_num_inputs == cap) {
      cap = cap ? cap * 2 : 64;
      g_inputs = realloc(g_inputs, cap * sizeof(InputEnt));
    }
    g_inputs[g_num_inputs].frame = (int)frame;
    g_inputs[g_num_inputs].keys = ParseKeys(end);
    g_num_inputs++;
  }
}

static int InputForFrame(int frame) {
  int keys = 0;
  for (int i = 0; i < g_num_inputs && g_inputs[i].frame <= frame; i++)
    keys = g_inputs[i].keys;
  return keys;
}

static uint64 Fnv1a(const void *data, size_t n) {
  const uint8 *p = (const uint8 *)data;
  uint64 h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++)
    h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

// Hash 16-bit arrays by value (byte-order independent) so that LE and BE
// hosts produce the same hash for the same logical contents.
static uint64 Fnv1a16(const uint16 *data, size_t count) {
  uint64 h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < count; i++) {
    h = (h ^ (data[i] & 0xff)) * 0x100000001b3ull;
    h = (h ^ (data[i] >> 8)) * 0x100000001b3ull;
  }
  return h;
}

enum {
  kFbWidth = 256,
  kFbHeight = 224,
  kFbPitch = kFbWidth * 4,
  kAudioSamples = 534,
};

// Hash pixels by value as 0xRRGGBB.
static uint64 HashFramebuffer(const uint8 *fb) {
  uint64 h = 0xcbf29ce484222325ull;
  for (int y = 0; y < kFbHeight; y++) {
    const uint32 *row = (const uint32 *)(fb + y * kFbPitch);
    for (int x = 0; x < kFbWidth; x++) {
      uint32 v = row[x] & 0xffffff;
      h = (h ^ (v & 0xff)) * 0x100000001b3ull;
      h = (h ^ ((v >> 8) & 0xff)) * 0x100000001b3ull;
      h = (h ^ (v >> 16)) * 0x100000001b3ull;
    }
  }
  return h;
}

static void DumpPpm(const char *dir, int frame, const uint8 *fb) {
  char name[512];
  snprintf(name, sizeof(name), "%s/frame_%06d.ppm", dir, frame);
  FILE *f = fopen(name, "wb");
  if (!f) { fprintf(stderr, "Unable to write %s\n", name); return; }
  fprintf(f, "P6\n%d %d\n255\n", kFbWidth, kFbHeight);
  for (int y = 0; y < kFbHeight; y++) {
    const uint32 *row = (const uint32 *)(fb + y * kFbPitch);
    for (int x = 0; x < kFbWidth; x++) {
      uint8 rgb[3] = { row[x] >> 16, row[x] >> 8, row[x] };
      fwrite(rgb, 1, 3, f);
    }
  }
  fclose(f);
}

static bool ShouldDump(const char *list, int frame) {
  if (!list) return false;
  const char *p = list;
  while (*p) {
    char *end;
    long v = strtol(p, &end, 10);
    if (end == p) break;
    if (v == frame) return true;
    p = (*end == ',') ? end + 1 : end;
  }
  return false;
}

int main(int argc, char **argv) {
  int frames = 600;
  const char *input_file = NULL, *sram_file = NULL, *dump_list = NULL;
  const char *dump_dir = ".", *assets_file = "zelda3_assets.dat";

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
    if (!strcmp(a, "--frames") && v) frames = atoi(v), i++;
    else if (!strcmp(a, "--input") && v) input_file = v, i++;
    else if (!strcmp(a, "--sram") && v) sram_file = v, i++;
    else if (!strcmp(a, "--dump-frames") && v) dump_list = v, i++;
    else if (!strcmp(a, "--dump-dir") && v) dump_dir = v, i++;
    else if (!strcmp(a, "--assets") && v) assets_file = v, i++;
    else { fprintf(stderr, "Unknown argument %s\n", a); return 1; }
  }

  size_t assets_len;
  uint8 *assets = ReadFile(assets_file, &assets_len);
  if (!assets) Die("Unable to read assets file");
  if (!LoadAssetsFromBuffer(assets, assets_len))
    Die("Invalid assets file");

  if (input_file)
    LoadInputScript(input_file);

  ZeldaInitialize();
  g_zenv.ppu->extraLeftRight = 0;
  g_wanted_zelda_features = 0;
  ZeldaSetLanguage(NULL);

  if (sram_file) {
    size_t n;
    uint8 *sram = ReadFile(sram_file, &n);
    if (!sram || n != 8192) Die("SRAM file must be 8192 bytes");
    memcpy(g_zenv.sram, sram, 8192);
    free(sram);
  }

  static uint8 fb[kFbPitch * (kFbHeight + 1)];
  static int16 audio[kAudioSamples * 2];

  for (int frame = 0; frame < frames; frame++) {
    ZeldaRunFrame(InputForFrame(frame));

    ZeldaRenderAudio(audio, kAudioSamples, 2);
    ZeldaDiscardUnusedAudioFrames();

    memset(fb, 0, sizeof(fb));
    ZeldaDrawPpuFrame(fb, kFbPitch, kPpuRenderFlags_NewRenderer);

    printf("%6d ram=%016llx vram=%016llx cgram=%016llx oam=%016llx sram=%016llx fb=%016llx audio=%016llx\n",
           frame,
           (unsigned long long)Fnv1a(g_zenv.ram, 0x20000),
           (unsigned long long)Fnv1a16(g_zenv.ppu->vram, 0x8000),
           (unsigned long long)Fnv1a16(g_zenv.ppu->cgram, 0x100),
           (unsigned long long)Fnv1a16(g_zenv.ppu->oam, 0x110),
           (unsigned long long)Fnv1a(g_zenv.sram, 0x2000),
           (unsigned long long)HashFramebuffer(fb),
           (unsigned long long)Fnv1a16((const uint16 *)audio, kAudioSamples * 2));

    if (ShouldDump(dump_list, frame))
      DumpPpm(dump_dir, frame, fb);
  }
  fprintf(stderr, "%d frames, %d SRAM writes\n", frames, g_sram_writes);
  return 0;
}
