/* Heap census (diagnostic builds only: SMG_HEAP_CENSUS=1 sh build_ps3_host.sh links with --wrap for malloc and its
 * kin): every live block's size kept by the place that asked for it (its two return addresses), and the places holding
 * the most logged as [heap-census] lines (tools: addr2line -e build-ps3/smg_nebula.elf). Freezeflame ran out of memory
 * after 18 galaxies in a row with 40-50 MB in the heap (2026-12-29): which of it is whose. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <malloc.h>

void smg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void* __real_malloc(size_t);
void __real_free(void*);
void* __real_realloc(void*, size_t);
void* __real_calloc(size_t, size_t);
void* __real_memalign(size_t, size_t);

#define SITES 4096u
#define BLOCKS (1u << 18) /* open addressing: the live blocks' pointers (up to ~200k) */
typedef struct Site { uint32_t a, b; int64_t live; uint32_t count, made; } Site;
typedef struct Block { uint32_t ptr, size; uint16_t site; uint16_t pad; } Block;
static Site gSites[SITES];
static Block* gBlocks; /* from the system, not the heap: its own memory is not counted */
static volatile int gLock;
static int gReady, gFull;
static int64_t gLiveAll;

#include <sys/memory.h>
static void lock(void) { while (__sync_lock_test_and_set(&gLock, 1)) {} }
static void unlock(void) { __sync_lock_release(&gLock); }
static int ready(void) {
    if (gReady) return gReady > 0;
    sys_mem_addr_t a = 0;
    const size_t bytes = ((size_t)BLOCKS * sizeof(Block) + 0xFFFFFu) & ~(size_t)0xFFFFFu;
    if (sysMemoryAllocate(bytes, SYS_MEMORY_PAGE_SIZE_1M, &a) != 0 || !a) { gReady = -1; return 0; }
    gBlocks = (Block*)(uintptr_t)a;
    memset(gBlocks, 0, bytes);
    gReady = 1;
    return 1;
}
static uint32_t site_of(uint32_t a, uint32_t b) {
    uint32_t h = (a * 2654435761u ^ b * 2246822519u) & (SITES - 1);
    for (uint32_t k = 0; k < SITES; k++, h = (h + 1) & (SITES - 1)) {
        if (gSites[h].a == a && gSites[h].b == b) return h;
        if (!gSites[h].a && !gSites[h].b) { gSites[h].a = a, gSites[h].b = b; return h; }
    }
    return 0;
}
static void note_new(void* p, size_t size, uint32_t a, uint32_t b) {
    if (!p) return;
    lock();
    if (ready()) {
        const uint32_t s = site_of(a, b), key = (uint32_t)(uintptr_t)p;
        uint32_t h = (key >> 3) * 2654435761u & (BLOCKS - 1);
        uint32_t k = 0;
        for (; k < 64; k++, h = (h + 1) & (BLOCKS - 1))
            if (gBlocks[h].ptr == 0 || gBlocks[h].ptr == 1u) break;
        if (k < 64) {
            const uint32_t real = (uint32_t)malloc_usable_size(p);
            gBlocks[h].ptr = key, gBlocks[h].size = real, gBlocks[h].site = (uint16_t)s;
            gSites[s].live += real, gSites[s].count++, gSites[s].made++;
            gLiveAll += real;
        } else gFull++;
    }
    unlock();
}
static void note_free(void* p) {
    if (!p || gReady <= 0) return;
    lock();
    const uint32_t key = (uint32_t)(uintptr_t)p;
    uint32_t h = (key >> 3) * 2654435761u & (BLOCKS - 1);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (BLOCKS - 1)) {
        if (gBlocks[h].ptr == key) {
            Site* s = &gSites[gBlocks[h].site];
            s->live -= gBlocks[h].size, s->count--;
            gLiveAll -= gBlocks[h].size;
            gBlocks[h].ptr = 1u; /* a tombstone: the chain past it stays whole */
            break;
        }
        if (gBlocks[h].ptr == 0) break;
    }
    unlock();
}
#define RA0 ((uint32_t)(uintptr_t)__builtin_return_address(0))
#define RA1 ((uint32_t)(uintptr_t)__builtin_extract_return_addr(__builtin_return_address(1)))
void* __wrap_malloc(size_t n) { void* p = __real_malloc(n); note_new(p, n, RA0, RA1); return p; }
void* __wrap_calloc(size_t a, size_t b) { void* p = __real_calloc(a, b); note_new(p, a * b, RA0, RA1); return p; }
void* __wrap_memalign(size_t al, size_t n) { void* p = __real_memalign(al, n); note_new(p, n, RA0, RA1); return p; }
void* __wrap_realloc(void* old, size_t n) {
    note_free(old);
    void* p = __real_realloc(old, n);
    if (p) note_new(p, n, RA0, RA1);
    else if (old && n) note_new(old, 0, RA0, RA1); /* failed: the old block is still there (its size taken again) */
    return p;
}
void __wrap_free(void* p) { note_free(p); __real_free(p); }

/* The places holding the most (live bytes), with their block counts and how many they made in all. */
void heap_census_report(const char* why) {
    if (gReady <= 0) return;
    static uint32_t order[40];
    uint32_t n = 0;
    lock();
    for (uint32_t i = 0; i < SITES; i++) {
        if (!gSites[i].live) continue;
        uint32_t at;
        if (n < 40) at = n++;
        else if (gSites[i].live > gSites[order[39]].live) at = 39;
        else continue;
        while (at > 0 && gSites[order[at - 1]].live < gSites[i].live) order[at] = order[at - 1], at--;
        order[at] = i;
    }
    Site copy[40];
    for (uint32_t k = 0; k < n; k++) copy[k] = gSites[order[k]];
    const int64_t all = gLiveAll;
    unlock();
    smg_log("[heap-census] %s: %lld KB live in counted blocks, %d blocks not counted (table full)\n", why, (long long)(all >> 10), gFull);
    for (uint32_t k = 0; k < n; k++)
        smg_log("[heap-census]   %6lld KB in %6u blocks (%u made) at %08x <- %08x\n", (long long)(copy[k].live >> 10), copy[k].count, copy[k].made,
                copy[k].a, copy[k].b);
}
