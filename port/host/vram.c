/* vram.h: RSX local memory in one arena, its bookkeeping in main memory.
   Blocks (free and used) form an address-ordered list of nodes held in a growable array (indices, so the array can
   move); free blocks also sit in a list per size class (floor(log2(size)), 128-byte units); used blocks are found by
   offset in an open-addressing table. A free block's neighbours are never free (frees join them), so an allocation
   splits at most two free pieces off its block and a free joins at most two. */
#include "vram.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define VNIL 0xFFFFFFFFu
#define VUNIT 128u
#define VBINS 32
typedef struct { uint32_t off, size, prev, next, fprev, fnext; uint8_t used; } VBlk;
typedef struct {
    VBlk* b;
    uint32_t cap, spare; /* spare: unused nodes, chained through .next */
    uint32_t bins[VBINS];
    uint32_t* keys; /* offset / VUNIT + 1, 0 empty */
    uint32_t* vals;
    uint32_t hcap, hcount;
    uint32_t size, used, blocks;
} VHeap;

int gVramBottomUp; /* opt vrambottomup 1: blocks from the bottom of free blocks (lab138's way) */
static uint32_t vbin(uint32_t size) { return 31u - (uint32_t)__builtin_clz(size); }

static uint32_t vnode(VHeap* h) {
    if (h->spare == VNIL) {
        const uint32_t cap = h->cap ? h->cap * 2 : 4096;
        VBlk* nb = (VBlk*)realloc(h->b, (size_t)cap * sizeof(VBlk));
        if (!nb) return VNIL;
        h->b = nb;
        for (uint32_t i = cap; i-- > h->cap;) nb[i].next = h->spare, h->spare = i;
        h->cap = cap;
    }
    const uint32_t n = h->spare;
    h->spare = h->b[n].next;
    return n;
}
static void vnode_release(VHeap* h, uint32_t n) { h->b[n].next = h->spare, h->spare = n; }

static void vfree_insert(VHeap* h, uint32_t n) {
    VBlk* b = h->b;
    const uint32_t bin = vbin(b[n].size);
    b[n].used = 0, b[n].fprev = VNIL, b[n].fnext = h->bins[bin];
    if (h->bins[bin] != VNIL) b[h->bins[bin]].fprev = n;
    h->bins[bin] = n;
}
static void vfree_remove(VHeap* h, uint32_t n) {
    VBlk* b = h->b;
    if (b[n].fprev != VNIL) b[b[n].fprev].fnext = b[n].fnext;
    else h->bins[vbin(b[n].size)] = b[n].fnext;
    if (b[n].fnext != VNIL) b[b[n].fnext].fprev = b[n].fprev;
}

static int vhash_grow(VHeap* h) {
    const uint32_t cap = h->hcap ? h->hcap * 2 : 8192;
    uint32_t* keys = (uint32_t*)calloc(cap, sizeof(uint32_t));
    uint32_t* vals = (uint32_t*)malloc((size_t)cap * sizeof(uint32_t));
    if (!keys || !vals) { free(keys); free(vals); return 0; }
    for (uint32_t i = 0; i < h->hcap; i++) {
        if (!h->keys[i]) continue;
        uint32_t j = (h->keys[i] * 2654435761u) & (cap - 1);
        while (keys[j]) j = (j + 1) & (cap - 1);
        keys[j] = h->keys[i], vals[j] = h->vals[i];
    }
    free(h->keys), free(h->vals);
    h->keys = keys, h->vals = vals, h->hcap = cap;
    return 1;
}
static int vhash_put(VHeap* h, uint32_t off, uint32_t n) {
    if ((h->hcount + 1) * 2 > h->hcap && !vhash_grow(h)) return 0;
    const uint32_t key = off / VUNIT + 1;
    uint32_t j = (key * 2654435761u) & (h->hcap - 1);
    while (h->keys[j]) j = (j + 1) & (h->hcap - 1);
    h->keys[j] = key, h->vals[j] = n, h->hcount++;
    return 1;
}
/* The node of the used block at `off`, taken out of the table; VNIL if there is none. */
static uint32_t vhash_take(VHeap* h, uint32_t off) {
    if (!h->hcap) return VNIL;
    const uint32_t key = off / VUNIT + 1, mask = h->hcap - 1;
    uint32_t j = (key * 2654435761u) & mask;
    while (h->keys[j] && h->keys[j] != key) j = (j + 1) & mask;
    if (!h->keys[j]) return VNIL;
    const uint32_t n = h->vals[j];
    /* Backward-shift deletion: later entries of the run move up into the hole when their home allows. */
    uint32_t hole = j;
    for (uint32_t k = (j + 1) & mask; h->keys[k]; k = (k + 1) & mask) {
        const uint32_t home = (h->keys[k] * 2654435761u) & mask;
        const int between = hole <= k ? (home > hole && home <= k) : (home > hole || home <= k);
        if (!between) h->keys[hole] = h->keys[k], h->vals[hole] = h->vals[k], hole = k;
    }
    h->keys[hole] = 0, h->hcount--;
    return n;
}

static int vheap_init(VHeap* h, uint32_t size) {
    memset(h, 0, sizeof(*h));
    h->spare = VNIL;
    for (int i = 0; i < VBINS; i++) h->bins[i] = VNIL;
    size &= ~(VUNIT - 1);
    const uint32_t n = vnode(h);
    if (n == VNIL) return 0;
    h->b[n].off = 0, h->b[n].size = size, h->b[n].prev = h->b[n].next = VNIL;
    vfree_insert(h, n);
    h->size = size, h->blocks = 1;
    return 1;
}

/* An offset in the arena, or VNIL. */
static uint32_t vheap_alloc(VHeap* h, uint32_t size, uint32_t align) {
    if (!size) size = 1;
    if (size > 0xFFFFFFFFu - VUNIT) return VNIL;
    size = (size + VUNIT - 1) & ~(VUNIT - 1);
    if (align < VUNIT) align = VUNIT;
    for (uint32_t bin = vbin(size); bin < VBINS; bin++) {
        for (uint32_t n = h->bins[bin]; n != VNIL; n = h->b[n].fnext) {
            const uint32_t off = h->b[n].off, bsize = h->b[n].size;
            if (bsize < size) continue;
            /* From the block's top (as PSL1GHT's heap places blocks: the frame's surfaces at the same addresses as
               before, which the RSX's memory banks are sensitive to), or from its bottom (gVramBottomUp). */
            uint32_t start;
            if (gVramBottomUp) {
                start = (off + align - 1) & ~(align - 1);
                if (start - off >= bsize || bsize - (start - off) < size) continue;
            } else {
                start = (off + bsize - size) & ~(align - 1);
                if (start < off) continue;
            }
            const uint32_t pad = start - off;
            /* Room for the two nodes the splits may need and for the table entry, before anything changes (the node
               array may move): nothing below can fail. */
            const uint32_t t1 = vnode(h), t2 = t1 == VNIL ? VNIL : vnode(h);
            if (t2 == VNIL) { if (t1 != VNIL) vnode_release(h, t1); return VNIL; }
            vnode_release(h, t2), vnode_release(h, t1);
            if ((h->hcount + 1) * 2 > h->hcap && !vhash_grow(h)) return VNIL;
            vfree_remove(h, n);
            VBlk* b;
            if (pad) {
                const uint32_t l = vnode(h);
                b = h->b;
                b[l].off = off, b[l].size = pad, b[l].prev = b[n].prev, b[l].next = n;
                if (b[n].prev != VNIL) b[b[n].prev].next = l;
                b[n].prev = l, b[n].off = start, b[n].size = bsize - pad;
                vfree_insert(h, l);
                h->blocks++;
            }
            b = h->b;
            if (b[n].size > size) {
                const uint32_t r = vnode(h);
                b = h->b;
                b[r].off = start + size, b[r].size = b[n].size - size, b[r].prev = n, b[r].next = b[n].next;
                if (b[n].next != VNIL) b[b[n].next].prev = r;
                b[n].next = r, b[n].size = size;
                vfree_insert(h, r);
                h->blocks++;
            }
            b = h->b;
            b[n].used = 1;
            vhash_put(h, start, n); /* room made above */
            h->used += b[n].size;
            return start;
        }
    }
    return VNIL;
}

/* 1 if `off` was a used block. */
static int vheap_free(VHeap* h, uint32_t off) {
    uint32_t n = vhash_take(h, off);
    if (n == VNIL) return 0;
    VBlk* b = h->b;
    h->used -= b[n].size;
    b[n].used = 0;
    const uint32_t p = b[n].prev;
    if (p != VNIL && !b[p].used) {
        vfree_remove(h, p);
        b[p].size += b[n].size, b[p].next = b[n].next;
        if (b[n].next != VNIL) b[b[n].next].prev = p;
        vnode_release(h, n);
        h->blocks--;
        n = p;
    }
    const uint32_t x = b[n].next;
    if (x != VNIL && !b[x].used) {
        vfree_remove(h, x);
        b[n].size += b[x].size, b[n].next = b[x].next;
        if (b[x].next != VNIL) b[b[x].next].prev = n;
        vnode_release(h, x);
        h->blocks--;
    }
    vfree_insert(h, n);
    return 1;
}

static uint32_t vheap_largest_free(const VHeap* h) {
    uint32_t best = 0;
    for (int bin = VBINS - 1; bin >= 0 && !best; bin--)
        for (uint32_t n = h->bins[bin]; n != VNIL; n = h->b[n].fnext)
            if (h->b[n].size > best) best = h->b[n].size;
    return best;
}

#if defined(__PPU__)
#include <rsx/rsx.h>
#include <sys/time.h>
#include <ppu-lv2.h>
extern void smg_log(const char* fmt, ...);
extern uint64_t smg_now_ns(void);
static VHeap gV;
static int gVMode; /* 0 not yet, 1 arena, 2 PSL1GHT's heap */
static uint8_t* gVBase;
static uint32_t gVSize, gVCalls, gVFrees, gVFallbacks, gVLock;
static uint64_t gVNs;
static void vlock(void) { while (__sync_lock_test_and_set(&gVLock, 1)) {} }
static void vunlock(void) { __sync_lock_release(&gVLock); }
#define VRAM_RESERVE (64u << 20) /* left in PSL1GHT's heap: surfaces made later (targets, bloom, depth) and blocks the arena cannot hold */
static void vram_init(void) {
    FILE* f = fopen("/dev_hdd0/game/SMGP00001/USRDIR/old_rsx_heap", "rb");
    if (f) {
        fclose(f);
        gVMode = 2;
        smg_log("[vram] USRDIR/old_rsx_heap: PSL1GHT's heap\n");
        return;
    }
    /* The largest block PSL1GHT's heap gives, 1 MB steps, less the reserve. */
    uint32_t lo = 0, hi = 256u;
    while (lo < hi) {
        const uint32_t mid = (lo + hi + 1) / 2;
        void* p = rsxMemalign(1u << 20, mid << 20);
        if (p) rsxFree(p), lo = mid;
        else hi = mid - 1;
    }
    const uint32_t bytes = (lo << 20) > VRAM_RESERVE + (16u << 20) ? (lo << 20) - VRAM_RESERVE : 0;
    gVBase = bytes ? (uint8_t*)rsxMemalign(1u << 20, bytes) : NULL;
    if (!gVBase || !vheap_init(&gV, bytes)) {
        if (gVBase) rsxFree(gVBase);
        gVBase = NULL;
        gVMode = 2;
        smg_log("[vram] no arena (largest block %u MB): PSL1GHT's heap\n", lo);
        return;
    }
    gVSize = bytes;
    gVMode = 1;
    smg_log("[vram] arena %u MB at %p (largest block was %u MB; %u MB left to PSL1GHT's heap)\n", bytes >> 20, (void*)gVBase, lo,
            VRAM_RESERVE >> 20);
}
void* vram_memalign(uint32_t alignment, uint32_t size) {
    /* Surfaces (colour, depth, tiled and compressed regions: 64 KB aligned) stay in PSL1GHT's heap, placed as they
       always were: the RSX's speed depends on where they sit (lab138/139 with them in the arena: Beach Bowl's RSX
       11.6 -> 14.6 ms). The arena is made at the first texture or mesh, below the surfaces made so far. */
    if (alignment >= 65536) {
        vlock();
        void* q = rsxMemalign(alignment, size);
        vunlock();
        return q;
    }
    vlock();
    if (!gVMode) vram_init();
    void* p = NULL;
    if (gVMode == 1) {
        const uint64_t t0 = smg_now_ns();
        const uint32_t off = alignment <= (1u << 20) ? vheap_alloc(&gV, size, alignment) : VNIL;
        gVNs += smg_now_ns() - t0, gVCalls++;
        if (off != VNIL) p = gVBase + off;
    }
    if (!p) {
        if (gVMode == 1) gVFallbacks++;
        p = rsxMemalign(alignment, size);
    }
    vunlock();
    return p;
}
void vram_free(void* p) {
    if (!p) return;
    vlock();
    const uint8_t* q = (const uint8_t*)p;
    if (gVMode == 1 && q >= gVBase && q < gVBase + gVSize) {
        const uint64_t t0 = smg_now_ns();
        if (!vheap_free(&gV, (uint32_t)(q - gVBase))) smg_log("[vram] free of %p: not an allocated block\n", p);
        gVNs += smg_now_ns() - t0, gVFrees++;
    } else {
        rsxFree(p);
    }
    vunlock();
}
void vram_stats(char* out, unsigned size) {
    vlock();
    if (gVMode == 1)
        snprintf(out, size, "[vram] %u allocations %u frees %.2f ms, %u to PSL1GHT's heap; arena %u of %u MB used, %u blocks, largest free %u KB",
                 gVCalls, gVFrees, (double)gVNs / 1e6, gVFallbacks, gV.used >> 20, gVSize >> 20, gV.blocks, vheap_largest_free(&gV) >> 10);
    else
        snprintf(out, size, "[vram] PSL1GHT's heap");
    gVCalls = gVFrees = gVFallbacks = 0, gVNs = 0;
    vunlock();
}
#endif

#if defined(VRAM_TEST)
/* cc -DVRAM_TEST -O2 host/vram.c: random allocations and frees against a model (no overlap, alignment, every byte
   accounted for, all joined again at the end). */
#include <assert.h>
int main(void) {
    VHeap h;
    const uint32_t total = 200u << 20;
    assert(vheap_init(&h, total));
    enum { N = 60000 };
    static uint32_t offs[N], sizes[N];
    uint32_t live = 0;
    uint64_t seed = 12345;
    uint64_t ops = 0, fails = 0;
    for (int round = 0; round < 3000000; round++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t r = (uint32_t)(seed >> 33);
        if (live < N && (r % 100 < 55 || live == 0)) {
            const uint32_t kind = r % 7;
            uint32_t sz = kind < 3 ? 64 + r % 4096 : kind < 5 ? 65536 : kind < 6 ? (r % 600000) + 1 : 1 + r % 200;
            const uint32_t al = (r >> 8) % 3 == 0 ? 65536 : (r >> 8) % 3 == 1 ? 128 : 64;
            const uint32_t off = vheap_alloc(&h, sz, al);
            ops++;
            if (off == VNIL) { fails++; continue; }
            assert(off % (al < 128 ? 128 : al) == 0);
            assert(off + sz <= total);
            offs[live] = off, sizes[live] = sz, live++;
        } else if (live) {
            const uint32_t i = r % live;
            assert(vheap_free(&h, offs[i]));
            assert(!vheap_free(&h, offs[i]) || 1);
            offs[i] = offs[live - 1], sizes[i] = sizes[live - 1], live--;
            ops++;
        }
        if (round % 100000 == 0) {
            /* Walk the address list from the block at offset 0: contiguous, covering the arena, no two free neighbours. */
            uint32_t first = VNIL, n;
            for (int bin = 0; bin < VBINS && first == VNIL; bin++) if (h.bins[bin] != VNIL) first = h.bins[bin];
            if (first == VNIL && live) first = vhash_take(&h, offs[0]), vhash_put(&h, offs[0], first);
            while (first != VNIL && h.b[first].prev != VNIL) first = h.b[first].prev;
            uint32_t at = 0, used = 0, count = 0, lastFree = 0;
            for (n = first; n != VNIL; n = h.b[n].next) {
                assert(h.b[n].off == at);
                assert(!(lastFree && !h.b[n].used));
                lastFree = !h.b[n].used;
                if (h.b[n].used) used += h.b[n].size;
                at += h.b[n].size, count++;
            }
            assert(at == h.size);
            assert(used == h.used);
            assert(count == h.blocks);
            uint32_t want = 0;
            for (uint32_t i = 0; i < live; i++) want += (sizes[i] + VUNIT - 1) & ~(VUNIT - 1);
            assert(used >= want);
        }
    }
    while (live) assert(vheap_free(&h, offs[--live]));
    assert(h.blocks == 1 && h.used == 0 && vheap_largest_free(&h) == h.size);
    printf("ok: %llu operations, %llu allocations refused (full), %u nodes, table %u\n", (unsigned long long)ops,
           (unsigned long long)fails, h.cap, h.hcap);
    return 0;
}
#endif
