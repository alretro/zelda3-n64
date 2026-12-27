#include "types.h"

// Kept in its own translation unit so GCC accesses g_ram through an extern
// declaration everywhere else; when g_ram is defined in the same TU, GCC 16
// emits sub-optimal __bswapdi2 calls for odd-address LE_U16 accesses.
uint8 g_ram[131072];
