/* The shadow rays' SPU program (ray_job.h). The grid walk and the prism test are KCollisionServer::checkArrow's loop and
   KCHitArrow (Game/Map/KCollision.cpp) with the same operations in the same order. An SPU's own single-precision
   arithmetic truncates where the PPU rounds, so each operation is done in double precision and rounded to single: for one
   add, subtract, multiply or divide of two singles that gives exactly the PPU's result. The model's data is read from
   main memory through a small cache of 256-byte lines. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#include "ray_job.h"

#define LINES 384u
#define LINE_BYTES 256u
static unsigned char gLine[LINES][LINE_BYTES] __attribute__((aligned(128)));
static uint32_t gLineAt[LINES]; /* the line's address + 1; 0 empty */
static const unsigned char* line_of(uint32_t ea) {
    const uint32_t base = ea & ~(LINE_BYTES - 1u), slot = (base / LINE_BYTES) % LINES;
    if (gLineAt[slot] != base + 1u) {
        mfc_get(gLine[slot], base, LINE_BYTES, 0, 0, 0);
        mfc_write_tag_mask(1);
        mfc_read_tag_status_all();
        gLineAt[slot] = base + 1u;
    }
    return gLine[slot] + (ea - base);
}
static void rd(uint32_t ea, void* out, uint32_t bytes) {
    unsigned char* o = (unsigned char*)out;
    while (bytes) {
        const uint32_t room = LINE_BYTES - (ea & (LINE_BYTES - 1u)), n = bytes < room ? bytes : room;
        const unsigned char* p = line_of(ea);
        for (uint32_t i = 0; i < n; i++) o[i] = p[i];
        o += n, ea += n, bytes -= n;
    }
}
static inline uint32_t rd32(uint32_t ea) {
    if ((ea & (LINE_BYTES - 1u)) <= LINE_BYTES - 4u) {
        const unsigned char* p = line_of(ea);
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    uint32_t v;
    rd(ea, &v, 4);
    return v;
}

#include "ray_walk.h"

static RayBatch gBatch __attribute__((aligned(128)));
static RayJob gJobs[16] __attribute__((aligned(128)));
static void dma(void* ls, uint32_t ea, uint32_t bytes, int put) {
    if (put) mfc_put(ls, ea, bytes, 1, 0, 0); else mfc_get(ls, ea, bytes, 1, 0, 0);
    mfc_write_tag_mask(2);
    mfc_read_tag_status_all();
}
int main(void) {
    for (;;) {
        const uint32_t ea = spu_read_signal1();
        if (!ea) break;
        dma(&gBatch, ea, sizeof(gBatch), 0);
        {   /* what was read of the models is kept while their data is as it was (ray_job.h dataEpoch) */
            static uint32_t sEpoch;
            if (gBatch.dataEpoch != sEpoch) {
                for (uint32_t k = 0; k < LINES; k++) gLineAt[k] = 0;
                sEpoch = gBatch.dataEpoch;
            }
        }
        const uint32_t jobs = (uint32_t)gBatch.jobs;
        for (uint32_t i = 0; i < gBatch.count; i += 16) {
            const uint32_t n = gBatch.count - i < 16 ? gBatch.count - i : 16;
            dma(gJobs, jobs + i * sizeof(RayJob), n * sizeof(RayJob), 0);
            for (uint32_t k = 0; k < n; k++) ray_walk(&gJobs[k]);
            dma(gJobs, jobs + i * sizeof(RayJob), n * sizeof(RayJob), 1);
        }
        gBatch.done = gBatch.ticket;
        dma(&gBatch, ea, sizeof(gBatch), 1);
    }
    spu_thread_exit(0);
    return 0;
}
