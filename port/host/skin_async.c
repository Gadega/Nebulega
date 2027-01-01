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
static uint32_t gQueued, gFull, gWaits, gSignals;
/* Mesh copies (opt meshspu): each job's plan sits in the slot of the same number as its job. */
static MeshWordsPlan* gPlans;
static MeshIndexJob* gIndexJobs;
static uint32_t gMeshTail; /* gTail after the newest mesh job */
/* The SPU's queued mesh work (vertices, an index counting 1/8), so the PPU takes a mesh itself once the SPU is that far
   behind and the two work side by side (opt meshspu 1; the bound: opt meshspuwork). */
static uint32_t gCost[SKIN_RING], gPendingCost, gCostHead;
int gMeshSpuWork = 16000; /* ~1.2 ms of the SPU (74 ns a vertex, lab186) */
uint32_t gMeshSpuBusy; /* meshes the PPU took because the SPU had enough */
int mesh_async_room(uint32_t cost) {
    if (!gReady) return 0;
    const uint32_t head = gDone->head;
    while (gCostHead != head) gPendingCost -= gCost[gCostHead % SKIN_RING], gCost[gCostHead % SKIN_RING] = 0, gCostHead++;
    if (gPendingCost && gPendingCost + cost > (uint32_t)gMeshSpuWork) { gMeshSpuBusy++; return 0; }
    return 1;
}
static void cost_note(uint32_t slot, uint32_t cost) { gCost[slot] = cost, gPendingCost += cost; }
static uint32_t gMeshJobs, gMeshVertices, gMeshIndices, gFences, gFenceWaits;
static uint64_t gFenceNs, gFenceMaxNs;
static void ring_push(SkinJob* j) {
    __sync_synchronize();
    gControl->tail = ++gTail;
    __sync_synchronize();
    if (gDone->asleep) sysSpuThreadWriteSignal(gThread, 0, 1), gSignals++;
    (void)j;
}
/* A mesh's vertices by the SPU: the plan is copied into its slot; `out` (16-byte aligned) gets plan->count vertices. */
int mesh_async_words(const MeshWordsPlan* plan, void* out) {
    if (!gReady || ((uintptr_t)out & 15) || gTail - gDone->head >= SKIN_RING) return 0;
    const uint32_t slot = gTail % SKIN_RING;
    gPlans[slot] = *plan;
    SkinJob* j = &gRing[slot];
    memset(j, 0, sizeof(*j));
    j->kind = 1, j->rows = (uint64_t)(uintptr_t)&gPlans[slot], j->output = (uint64_t)(uintptr_t)out, j->count = plan->count;
    cost_note(slot, plan->count);
    ring_push(j);
    gMeshTail = gTail, gMeshJobs++, gMeshVertices += plan->count;
    return 1;
}
int mesh_async_index(const MeshIndexJob* ij, void* out) {
    if (!gReady || ((uintptr_t)out & 15) || gTail - gDone->head >= SKIN_RING) return 0;
    const uint32_t slot = gTail % SKIN_RING;
    gIndexJobs[slot] = *ij;
    SkinJob* j = &gRing[slot];
    memset(j, 0, sizeof(*j));
    j->kind = 2, j->rows = (uint64_t)(uintptr_t)&gIndexJobs[slot], j->output = (uint64_t)(uintptr_t)out, j->count = ij->count;
    cost_note(slot, ij->count / 8);
    ring_push(j);
    gMeshTail = gTail, gMeshJobs++, gMeshIndices += ij->count;
    return 1;
}
static void index_run_ppu(const MeshIndexJob* ij, void* out) {
    for (uint32_t i = 0; i < ij->count; i++) {
        uint32_t k;
        const uint8_t* in = (const uint8_t*)(uintptr_t)ij->input;
        if (ij->in_bytes == 4) memcpy(&k, in + 4 * (size_t)i, 4);
        else { uint16_t h; memcpy(&h, in + 2 * (size_t)i, 2); k = h; }
        k = (k < ij->vertices ? k : 0) + ij->add;
        if (ij->out_bytes == 2) ((volatile uint16_t*)out)[i] = (uint16_t)k;
        else ((volatile uint32_t*)out)[i] = k;
    }
}
void mesh_words_run(const MeshWordsPlan* p, uint32_t first, uint32_t count, uint32_t* out, int prefetch);
void skin_async_stop(void);
/* Before the RSX may read further (its PUT moves): every mesh job queued so far done. If the SPU has not got there in
   50 ms the PPU does the outstanding jobs itself, frees the skinning labels, and the SPU is stopped. */
void mesh_async_fence(void) {
    if (!gReady || (int32_t)(gDone->head - gMeshTail) >= 0) return;
    gFences++;
    const uint64_t t0 = smg_now_ns();
    while ((int32_t)(gDone->head - gMeshTail) < 0) {
        if (smg_now_ns() - t0 > 50000000ull) {
            for (uint32_t h = gDone->head; h != gTail; h++) {
                SkinJob* j = &gRing[h % SKIN_RING];
                if (j->kind == 1) mesh_words_run(&gPlans[h % SKIN_RING], 0, gPlans[h % SKIN_RING].count, (uint32_t*)(uintptr_t)j->output, 0);
                else if (j->kind == 2) index_run_ppu(&gIndexJobs[h % SKIN_RING], (void*)(uintptr_t)j->output);
                else *(volatile uint32_t*)(uintptr_t)j->label = j->value;
            }
            __sync_synchronize();
            smg_log("[mesh-spu] the SPU stopped (done %u of %u): its jobs done by the PPU, skinning and mesh copies back on the PPU\n", gDone->head, gTail);
            skin_async_stop();
            return;
        }
        gFenceWaits++;
        for (volatile int pause = 0; pause < 200; pause++) {}
    }
    const uint64_t dt = smg_now_ns() - t0;
    gFenceNs += dt;
    if (dt > gFenceMaxNs) gFenceMaxNs = dt;
}

int skin_async_start(void) {
    gControl = (SkinControl*)memalign(128, sizeof(SkinControl));
    gDone = (SkinDone*)memalign(128, sizeof(SkinDone));
    gRing = (SkinJob*)memalign(128, sizeof(SkinJob) * SKIN_RING);
    gPlans = (MeshWordsPlan*)memalign(128, sizeof(MeshWordsPlan) * SKIN_RING);
    gIndexJobs = (MeshIndexJob*)memalign(128, sizeof(MeshIndexJob) * SKIN_RING);
    if (!gControl || !gDone || !gRing || !gPlans || !gIndexJobs) return 0;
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
    j->kind = 0;
    __sync_synchronize();
    gControl->tail = ++gTail;
    __sync_synchronize();
    if (gDone->asleep) sysSpuThreadWriteSignal(gThread, 0, 1), gSignals++;
    gQueued++;
    return 1;
}

void skin_async_stats(void) {
    if (!gReady) return;
    smg_log("[skin-spu] %u meshes queued, %u done in all, %u fell back (ring full), %u frame-end waits, %u wake-ups\n", gQueued, gDone->jobs, gFull, gWaits, gSignals);
    static uint32_t sTicks[2];
    const uint32_t tv = gDone->reserved[0] - sTicks[0], ti = gDone->reserved[1] - sTicks[1];
    sTicks[0] = gDone->reserved[0], sTicks[1] = gDone->reserved[1];
    smg_log("[mesh-spu] %u mesh jobs (%u vertices, %u indices); %u fences waited %.2f ms in all, longest %.2f ms; the SPU's own time: "
            "vertices %.2f ms (%.0f ns each), indices %.2f ms (%.1f ns each); %u meshes left to the PPU (SPU busy)\n", gMeshJobs, gMeshVertices, gMeshIndices, gFences, gFenceNs / 1e6,
            gFenceMaxNs / 1e6, tv / 79.8e3, gMeshVertices ? tv / 0.0798 / gMeshVertices : 0.0, ti / 79.8e3, gMeshIndices ? ti / 0.0798 / gMeshIndices : 0.0, gMeshSpuBusy);
    gMeshSpuBusy = 0;
    gQueued = gFull = gWaits = gSignals = 0;
    gMeshJobs = gMeshVertices = gMeshIndices = gFences = gFenceWaits = 0, gFenceNs = gFenceMaxNs = 0;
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
