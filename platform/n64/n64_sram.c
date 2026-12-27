#include <string.h>
#include <libdragon.h>

#include "src/types.h"
#include "src/platform.h"
#include "src/zelda_rtl.h"

// N64 Cartridge Domain 2 Address 2: 32 KB (256 Kbit) battery-backed SRAM.
// Zelda3 uses the first 8 KB in SNES little-endian byte order.
#define kCartSramBase 0x08000000ul

// 16-byte aligned staging buffer for PI DMA transfers.
static uint8 s_sram_dma_buf[kZeldaSramSize] __attribute__((aligned(16)));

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
