// Parses zelda3_assets.dat (produced by assets/restool.py) into the
// g_asset_ptrs / g_asset_sizes tables used through assets.h.
#include <string.h>
#include "types.h"
#include "assets.h"

const uint8 *g_asset_ptrs[kNumberOfAssets];
uint32 g_asset_sizes[kNumberOfAssets];

// The .dat header stores 32-bit little-endian integers.
static uint32 ReadLe32(const uint8 *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

bool LoadAssetsFromBuffer(uint8 *data, size_t length) {
  static const char kAssetsSig[] = { kAssets_Sig };

  if (length < 16 + 32 + 32 + 8 + kNumberOfAssets * 4 ||
      memcmp(data, kAssetsSig, 48) != 0 ||
      ReadLe32(data + 80) != kNumberOfAssets)
    return false;

  uint32 offset = 88 + kNumberOfAssets * 4 + ReadLe32(data + 84);

  for (size_t i = 0; i < kNumberOfAssets; i++) {
    uint32 size = ReadLe32(data + 88 + i * 4);
    offset = (offset + 3) & ~3;
    if ((uint64)offset + size > length)
      return false;
    g_asset_sizes[i] = size;
    g_asset_ptrs[i] = data + offset;
    offset += size;
  }
  return true;
}

MemBlk FindInAssetArray(int asset, int idx) {
  return FindIndexInMemblk((MemBlk) { g_asset_ptrs[asset], g_asset_sizes[asset] }, idx);
}
