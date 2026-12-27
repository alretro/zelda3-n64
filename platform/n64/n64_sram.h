#ifndef ZELDA64_N64_SRAM_H_
#define ZELDA64_N64_SRAM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Read/write auxiliary data in unused cart SRAM (offset >= 0x2000, outside
// the 8 KB vanilla Zelda3 save area at 0x0000..0x1FFF).
// Both offset and size must be multiples of 16 bytes (PI DMA alignment).
bool N64Sram_ReadAux(uint32_t offset, void *dst, size_t size);
bool N64Sram_WriteAux(uint32_t offset, const void *src, size_t size);

#endif  // ZELDA64_N64_SRAM_H_
