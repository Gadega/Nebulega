/* Skinned ("hybrid") meshes placed by a dedicated SPU straight into the RSX's vertex ring (spu/skin_spu.c).
   The render thread queues a job and goes on encoding; the RSX waits on the job's label before the draw. Before this
   the PPU placed most of them itself (small meshes never reached the worker pool) and copied the rest: 4-6 ms a frame
   in Honeyhive. Started before the worker pool, so the pool takes the other four SPUs. */
#include <malloc.h>
#include <stdint.h>
#include <string.h>
#include <sys/spu.h>
#include "render.h"
#include "skin_job.h"
#include "spu/skin_spu_bin.h"

static sysSpuImage gImage;
static sys_spu_group_t gGroup;
static sys_spu_thread_t gThread;
static SkinControl* gControl;
static SkinDone* gDone;
static SkinJob* gRing;
static uint32_t gTail;
static int gReady;
static uint32_t gQueued, gFull, gWaits;

int skin_async_start(void) {
    gControl = (SkinControl*)memalign(128, sizeof(SkinControl));
    gDone = (SkinDone*)memalign(128, sizeof(SkinDone));
    gRing = (SkinJob*)memalign(128, sizeof(SkinJob) * SKIN_RING);
    if (!gControl || !gDone || !gRing) return 0;
    memset(gControl, 0, sizeof(*gControl)), memset(gDone, 0, sizeof(*gDone)), memset(gRing, 0, sizeof(SkinJob) * SKIN_RING);
    (void)sysSpuInitialize(6, 0);
    if (sysSpuImageImport(&gImage, smg_skin_spu, 0)) return 0;
    sysSpuThreadGroupAttribute ga;
    memset(&ga, 0, sizeof(ga));
    ga.name = "smg-skin", ga.nsize = 9;
    if (sysSpuThreadGroupCreate(&gGroup, 1, 150, &ga)) return 0;
    sysSpuThreadAttribute ta;
    sysSpuThreadArgument args;
    memset(&ta, 0, sizeof(ta)), memset(&args, 0, sizeof(args));
    ta.name = "smg-skin", ta.nsize = 9;
    args.arg0 = (uint64_t)(uintptr_t)gControl, args.arg1 = (uint64_t)(uintptr_t)gRing, args.arg2 = (uint64_t)(uintptr_t)gDone;
    if (sysSpuThreadInitialize(&gThread, gGroup, 0, &gImage, &ta, &args) || sysSpuThreadSetConfiguration(gThread, SPU_SIGNAL1_OR) ||
        sysSpuThreadGroupStart(gGroup)) {
        sysSpuThreadGroupDestroy(gGroup);
        return 0;
    }
    gReady = 1;
    smg_log("[skin-spu] skinned meshes placed by their own SPU, straight into the RSX's vertex ring\n");
    return 1;
}

int skin_async_ready(void) { return gReady; }

/* Queues a job: 1, or 0 (the ring is full: the caller places the mesh itself). */
int skin_async_submit(const float* inputs, void* rsxOut, const float* rows, uint32_t count, uint32_t matrices, volatile uint32_t* label,
                      uint32_t value) {
    if (!gReady) return 0;
    if (gTail - gDone->head >= SKIN_RING) {
        gFull++;
        return 0;
    }
    SkinJob* j = &gRing[gTail % SKIN_RING];
    j->input = (uint64_t)(uintptr_t)inputs, j->output = (uint64_t)(uintptr_t)rsxOut, j->rows = (uint64_t)(uintptr_t)rows;
    j->label = (uint64_t)(uintptr_t)label, j->count = count, j->matrices = matrices, j->value = value;
    __sync_synchronize();
    gControl->tail = ++gTail;
    __sync_synchronize();
    sysSpuThreadWriteSignal(gThread, 0, 1);
    gQueued++;
    return 1;
}

void skin_async_stats(void) {
    if (!gReady) return;
    smg_log("[skin-spu] %u meshes queued, %u done in all, %u fell back (ring full), %u frame-end waits\n", gQueued, gDone->jobs, gFull, gWaits);
    gQueued = gFull = gWaits = 0;
}

void skin_async_stop(void) {
    if (!gReady) return;
    gControl->quit = 1;
    __sync_synchronize();
    sysSpuThreadWriteSignal(gThread, 0, 1);
    sysSpuThreadGroupTerminate(gGroup, 0);
    gReady = 0;
}

uint32_t skin_async_tail(void) { return gTail; }

/* Every job queued before `mustBeDone` should be finished by now (a frame later): if the SPU has not got there in
   20 ms, the PPU writes the outstanding labels itself (so the RSX never waits forever) and the PPU places from then on. */
#include <sys/thread.h>
void skin_async_check(uint32_t mustBeDone) {
    if (!gReady) return;
    const uint64_t t0 = smg_now_ns();
    while ((int32_t)(gDone->head - mustBeDone) < 0) {
        if (smg_now_ns() - t0 > 20000000ull) {
            for (uint32_t h = gDone->head; h != gTail; h++) {
                SkinJob* j = &gRing[h % SKIN_RING];
                *(volatile uint32_t*)(uintptr_t)j->label = j->value;
            }
            __sync_synchronize();
            smg_log("[skin-spu] the SPU stopped (done %u of %u): labels released by the PPU, skinning back on the PPU\n", gDone->head, gTail);
            skin_async_stop();
            return;
        }
        gWaits++;
        sysThreadYield();
    }
}
