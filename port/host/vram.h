/* RSX local memory for the renderer: one arena taken from PSL1GHT's heap at the first allocation, managed here with all
   bookkeeping in main memory. PSL1GHT's rsxMemalign keeps its block headers inside RSX memory, so every step of its
   free-list walk is an uncached read across the bus: 0.6-1.3 ms for a 64 KB texture with the heap full of textures,
   15 ms for an 8x8 one at times (2026-12-29, Freezy Flake's snow and the first-use spikes). USRDIR/old_rsx_heap (read
   at the first allocation): PSL1GHT's heap for everything, as before. */
#ifndef SMG_VRAM_H
#define SMG_VRAM_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void* vram_memalign(uint32_t alignment, uint32_t size);
void vram_free(void* p);
/* For the report: calls, time, arena use. */
void vram_stats(char* out, unsigned size);
#ifdef __cplusplus
}
#endif
#endif
