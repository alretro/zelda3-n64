#include "n64_sram.h"

#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/platform.h"
#include "src/zelda_rtl.h"

// N64 Cartridge Domain 2 Address 2: 32 KB (256 Kbit) battery-backed SRAM.
// Zelda3 uses the first 8 KB (0x0000..0x1FFF) in SNES little-endian byte order.
// Offset 0x2000..0x7FFF is available for Zelda64 options/settings.
#define kCartSramBase 0x08000000ul
#define kCartSramSize 0x8000ul
#define kAuxSramMinOffset 0x2000ul

// 16-byte aligned staging buffers for PI DMA transfers.
static uint8 s_sram_dma_buf[kZeldaSramSize] __attribute__((aligned(16)));
static uint8 s_aux_dma_buf[256] __attribute__((aligned(16)));

bool PlatformReadSram(uint8 *dst, size_t size) {
  if (size > sizeof(s_sram_dma_buf))
    size = sizeof(s_sram_dma_buf);
  data_cache_hit_writeback_invalidate(s_sram_dma_buf, size);
  dma_read_raw_async(s_sram_dma_buf, kCartSramBase, size);
  dma_wait();
  memcpy(dst, s_sram_dma_buf, size);
  return true;
}

void PlatformWriteSram(const uint8 *src, size_t size) {
  if (size > sizeof(s_sram_dma_buf))
    size = sizeof(s_sram_dma_buf);
  memcpy(s_sram_dma_buf, src, size);
  data_cache_hit_writeback(s_sram_dma_buf, size);
  dma_write_raw_async(s_sram_dma_buf, kCartSramBase, size);
  dma_wait();
}

bool N64Sram_ReadAux(uint32_t offset, void *dst, size_t size) {
  if (offset < kAuxSramMinOffset || size == 0 || size > sizeof(s_aux_dma_buf) ||
      (offset & 15u) || (size & 15u) || offset + size > kCartSramSize) {
    return false;
  }
  data_cache_hit_writeback_invalidate(s_aux_dma_buf, size);
  dma_read_raw_async(s_aux_dma_buf, kCartSramBase + offset, size);
  dma_wait();
  memcpy(dst, s_aux_dma_buf, size);
  return true;
}

bool N64Sram_WriteAux(uint32_t offset, const void *src, size_t size) {
  if (offset < kAuxSramMinOffset || size == 0 || size > sizeof(s_aux_dma_buf) ||
      (offset & 15u) || (size & 15u) || offset + size > kCartSramSize) {
    return false;
  }
  memcpy(s_aux_dma_buf, src, size);
  data_cache_hit_writeback(s_aux_dma_buf, size);
  dma_write_raw_async(s_aux_dma_buf, kCartSramBase + offset, size);
  dma_wait();
  return true;
}
