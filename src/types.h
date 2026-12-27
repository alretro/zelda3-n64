#ifndef ZELDA3_TYPES_H_
#define ZELDA3_TYPES_H_

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>

// Build time config options
enum {
#ifdef N64
  kEnableLargeScreen = 0,
#else
  kEnableLargeScreen = 1,
#endif
  // How much extra spacing to add on the sides
  kPpuExtraLeftRight = kEnableLargeScreen ? 96 : 0,
};

typedef uint8_t uint8;
typedef int8_t int8;
typedef uint16_t uint16;
typedef int16_t int16;
typedef uint32_t uint32;
typedef int32_t int32;
typedef uint64_t uint64;
typedef int64_t int64;
typedef unsigned int uint;

#define arraysize(x) sizeof(x)/sizeof(x[0])
#define sign8(x) ((x) & 0x80)
#define sign16(x) ((x) & 0x8000)

// ---------------------------------------------------------------------------
// Byte order.
//
// All SNES-domain memory (g_ram, cart SRAM, the asset blob, SPC RAM) is kept
// in SNES byte order (little-endian) and may be accessed at odd addresses.
// Multi-byte values in it must only be accessed through the LE_* accessors
// below. They use GCC's scalar_storage_order so they are plain lvalues
// (x += 1 works) that byte-swap on big-endian hosts such as the N64, and
// 'packed' so the compiler never emits aligned 16/32-bit loads (the VR4300
// traps on unaligned accesses). On little-endian hosts they cost nothing.
//
// Native objects (locals, struct fields of host structs, PPU VRAM/CGRAM/OAM
// arrays) use plain types. Never memcpy between the two domains for
// multi-byte data; use the conversion helpers instead.
// ---------------------------------------------------------------------------
#define LE_STRUCT __attribute__((packed, scalar_storage_order("little-endian")))
typedef struct LE_STRUCT LeU16 { uint16 v; } LeU16;
typedef struct LE_STRUCT LeI16 { int16 v; } LeI16;
typedef struct LE_STRUCT LeU32 { uint32 v; } LeU32;
// Array views. The size is nominal (large enough for any SNES-domain buffer);
// only element access through [] is valid. Do not let these decay to plain
// pointers (GCC warns with -Wscalar-storage-order); pass uint8 pointers or
// LeU16 element pointers instead.
typedef struct LE_STRUCT LeU16Arr { uint16 v[0]; } LeU16Arr;
typedef struct LE_STRUCT LeI16Arr { int16 v[0]; } LeI16Arr;
typedef struct LE_STRUCT LeU32Arr { uint32 v[0]; } LeU32Arr;

// Lvalue of a little-endian value at byte pointer p (any alignment).
#define LE_U16(p) (((LeU16 *)(p))->v)
#define LE_I16(p) (((LeI16 *)(p))->v)
#define LE_U32(p) (((LeU32 *)(p))->v)
// Little-endian array at byte pointer p; index it with [].
#define LE_U16A(p) (((LeU16Arr *)(p))->v)
#define LE_I16A(p) (((LeI16Arr *)(p))->v)
#define LE_U32A(p) (((LeU32Arr *)(p))->v)

static inline uint32 ReadLe24(const uint8 *p) { return p[0] | p[1] << 8 | (uint32)p[2] << 16; }
#define load24(x) ReadLe24((const uint8 *)&(x))

// Copy |nbytes| (must be even) from little-endian byte buffer |src| into
// native-endian uint16 array |dst| (e.g. PPU VRAM, CGRAM, OAM).
static inline void CopyLeToNative16(uint16 *dst, const void *src, size_t nbytes) {
  const uint8 *s = (const uint8 *)src;
  for (size_t i = 0, n = nbytes >> 1; i < n; i++, s += 2)
    dst[i] = (uint16)(s[0] | (s[1] << 8));
}

// Copy |count| native-endian uint16 values from |src| into little-endian |dst|.
static inline void CopyNativeToLe16(LeU16 *dst, const uint16 *src, size_t count) {
  for (size_t i = 0; i < count; i++)
    dst[i].v = src[i];
}

#ifdef _MSC_VER
#define countof _countof
#define NORETURN __declspec(noreturn)
#define FORCEINLINE __forceinline
#define NOINLINE __declspec(noinline)
#else
#define countof(a) (sizeof(a)/sizeof(*(a)))
#define NORETURN
#define FORCEINLINE inline
#define NOINLINE
#endif

#ifdef _DEBUG
#define kDebugFlag 1
#else
#define kDebugFlag 0
#endif

static FORCEINLINE uint16 abs16(uint16 t) { return sign16(t) ? -t : t; }
static FORCEINLINE uint8 abs8(uint8 t) { return sign8(t) ? -t : t; }
static FORCEINLINE int IntMin(int a, int b) { return a < b ? a : b; }
static FORCEINLINE int IntMax(int a, int b) { return a > b ? a : b; }
static FORCEINLINE uint UintMin(uint a, uint b) { return a < b ? a : b; }
static FORCEINLINE uint UintMax(uint a, uint b) { return a > b ? a : b; }

// windows.h defines this too
#ifdef HIBYTE
#undef HIBYTE
#endif

// Low / high byte of a 16/32-bit value, independent of where it is stored.
// These are rvalues; to modify a byte use SET_LO8 / SET_HI8.
#define BYTE(x) ((uint8)(x))
#define HIBYTE(x) ((uint8)(((x) >> 8) + 0 * sizeof(char[sizeof(x) >= 2 ? 1 : -1])))
#define SET_LO8(x, v) ((x) = (sizeof(x) == 1 ? (uint8)(v) : (((x) & ~0xff) | (uint8)(v))))
#define SET_HI8(x, v) ((x) = ((x) & ~0xff00) | (uint8)(v) << 8)
// Little-endian 16/32-bit value starting at byte lvalue x (e.g. an element of
// a uint8 buffer in SNES-domain memory).
#define WORD(x) LE_U16(&(x) + 0 * sizeof(char[sizeof(x) == 1 ? 1 : -1]))
#define DWORD(x) LE_U32(&(x) + 0 * sizeof(char[sizeof(x) == 1 ? 1 : -1]))
#define XY(x, y) ((y)*64+(x))

#ifndef swap16
static inline uint16 swap16(uint16 v) { return (v << 8) | (v >> 8); }
#endif

typedef struct Point16U {
  uint16 x, y;
} Point16U;

typedef struct PointU8 {
  uint8 x, y;
} PointU8;

typedef struct Pair16U {
  uint16 a, b;
} Pair16U;

typedef struct PairU8 {
  uint8 a, b;
} PairU8;

typedef struct ProjectSpeedRet {
  uint8 x, y;
  uint8 xdiff, ydiff;
} ProjectSpeedRet;

typedef struct OamEnt {
  uint8 x, y, charnum, flags;
} OamEnt;

typedef struct MemBlk {
  const uint8 *ptr;
  size_t size;
} MemBlk;
MemBlk FindIndexInMemblk(MemBlk data, size_t i);

void NORETURN Die(const char *error);

#endif  // ZELDA3_TYPES_H_
