/* Shadow ray casts on two SPUs of their own (ray_job.h, spu/ray_spu.c). The game thread hands over a frame's rays at the
   end of its animation phase (smg_rays_dispatch) and goes on with particles, the views and the draw list; it takes the
   answers when the first shadow is read (smg_rays_join). */
#include <malloc.h>
#include <stdint.h>
#include <string.h>
#include <sys/spu.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include "ray_job.h"
#include "spu/ray_spu_bin.h"
void smg_log(const char* fmt, ...);
uint64_t smg_now_ns(void);

#define RAY_SPUS_MAX 2
static int RAY_SPUS;
static sysSpuImage gImage;
static sys_spu_group_t gGroup;
static sys_spu_thread_t gThreads[RAY_SPUS_MAX];
static RayBatch* gBatch; /* RAY_SPUS of them, 128 bytes apart */
static int gReady, gFlying, gHelped;
int gRaysAlone; /* debug: opt raysalone 1 (the ray SPUs cast every ray; the pose SPU takes none) */
static uint32_t gTicket, gBatches, gRays, gFailures, gJoins;
static uint64_t gWaitNs, gFlightNs, gSentAt;
int gRaysOff;   /* debug: the PPU casts them itself (opt raysoff 1) */
int gRayKeepOff; /* debug: opt raykeepoff 1 (every shadow's ray cast every frame) */
static uint32_t gRaysKeptCount;
int smg_shadow_ray_kept(void) { return !gRayKeepOff; }
void smg_rays_kept(uint32_t count) { gRaysKeptCount += count; }
int gLightKeepOff; /* debug: opt lightkeepoff 1 (every actor asks the light areas every frame) */
int smg_light_kept(void) { return !gLightKeepOff; }
int gShadowGravOff; /* debug: opt shadowgravoff 1 (every shadow asks the gravity field every frame) */
int smg_shadow_gravity_kept(void) { return !gShadowGravOff; }
int gRaysCheck; /* debug: every answer compared with the PPU's own (opt rayscheck 1; the [rays] line counts differences) */
static uint32_t gChecked, gDiffer;

static RayBatch* batch(int i) { return (RayBatch*)((uint8_t*)gBatch + 128 * i); }
int smg_rays_start(int spus) {
    RAY_SPUS = spus > RAY_SPUS_MAX ? RAY_SPUS_MAX : spus;
    gBatch = (RayBatch*)memalign(128, 128 * (RAY_SPUS + 1));
    if (!gBatch) return 0;
    memset(gBatch, 0, 128 * (RAY_SPUS + 1));
    (void)sysSpuInitialize(6, 0);
    if (sysSpuImageImport(&gImage, smg_ray_spu, 0)) return 0;
    sysSpuThreadGroupAttribute ga;
    memset(&ga, 0, sizeof(ga));
    ga.name = "smg-rays", ga.nsize = 9;
    if (sysSpuThreadGroupCreate(&gGroup, RAY_SPUS, 180, &ga)) { RAY_SPUS = 0; return 0; }
    for (int i = 0; i < RAY_SPUS; i++) {
        sysSpuThreadAttribute ta;
        sysSpuThreadArgument args;
        memset(&ta, 0, sizeof(ta)), memset(&args, 0, sizeof(args));
        ta.name = "smg-rays", ta.nsize = 9;
        if (sysSpuThreadInitialize(&gThreads[i], gGroup, i, &gImage, &ta, &args) || sysSpuThreadSetConfiguration(gThreads[i], SPU_SIGNAL1_OVERWRITE)) {
            sysSpuThreadGroupDestroy(gGroup);
            return 0;
        }
    }
    if (sysSpuThreadGroupStart(gGroup)) {
        sysSpuThreadGroupDestroy(gGroup);
        return 0;
    }
    gReady = 1;
    smg_log("[rays] shadow ray casts on %d SPUs of their own\n", RAY_SPUS);
    return 1;
}
int smg_rays_spus(void) { return gReady || gFailures ? RAY_SPUS : 0; }
int smg_rays_ready(void) { return gReady && !gRaysOff; }
int smg_rays_checking(void) { return gRaysCheck; }
void smg_rays_checked(uint32_t rays, uint32_t differ) { gChecked += rays, gDiffer += differ; }

/* `count` jobs (16-byte aligned array, left alone until the join): 1 when the SPUs have them. */
int smg_rays_dispatch(RayJob* jobs, uint32_t count, uint32_t dataEpoch) {
    if (!gReady || gRaysOff || gFlying || !count) return 0;
    if (!++gTicket) ++gTicket;
    /* The pose SPU (pose_async.c) is idle now and takes a share: one SPU alone kept the game thread waiting 0.75-1.2 ms
       a frame in Honeyhive (2026-12-19). */
    extern int smg_pose_rays(void* batch, uint32_t ticket);
    extern int gRaysAlone;
    const int shares = RAY_SPUS + (count >= 8 && !gRaysAlone ? 1 : 0);
    uint32_t at = 0;
    for (int i = 0; i < shares; i++) {
        RayBatch* b = batch(i);
        const uint32_t n = (count - at + (shares - i) - 1) / (shares - i);
        b->jobs = (uint64_t)(uintptr_t)(jobs + at), b->count = n, b->ticket = gTicket, b->done = 0, b->dataEpoch = dataEpoch;
        at += n;
    }
    __sync_synchronize();
    gHelped = 0;
    if (shares > RAY_SPUS) {
        if (smg_pose_rays(batch(RAY_SPUS), gTicket)) gHelped = 1;
        else batch(RAY_SPUS - 1)->count += batch(RAY_SPUS)->count; /* the last ray SPU takes that share too (it follows on) */
    }
    __sync_synchronize();
    for (int i = 0; i < RAY_SPUS; i++)
        if (sysSpuThreadWriteSignal(gThreads[i], 0, (uint32_t)(uintptr_t)batch(i))) {
            gFailures++, gReady = 0;
            smg_log("[rays] an SPU did not take its rays: cast by the PPU from now on\n");
            return 0;
        }
    gFlying = 1, gBatches++, gRays += count, gSentAt = smg_now_ns();
    return 1;
}
/* The answers: 1 when they are in the jobs; 0 when the SPUs did not finish (the caller casts the rays itself). */
int smg_rays_join(void) {
    if (!gFlying) return 0;
    gFlying = 0, gJoins++;
    const uint64_t t = smg_now_ns();
    gFlightNs += t - gSentAt;
    uint32_t polls = 0;
    for (;;) {
        __sync_synchronize();
        int done = 1;
        for (int i = 0; i < RAY_SPUS + gHelped; i++) done &= batch(i)->done == gTicket;
        if (done) break;
        if (smg_now_ns() - t > 30000000ull) {
            gFailures++, gReady = 0;
            sysSpuThreadGroupTerminate(gGroup, 0);
            smg_log("[rays] the SPUs did not answer in 30 ms: cast by the PPU from now on\n");
            return 0;
        }
        if (++polls > 4000) sysUsleep(50); /* the answers are usually microseconds away: look again at once for a while */
    }
    gWaitNs += smg_now_ns() - t;
    return 1;
}
void smg_rays_stats(void) {
    if (!gBatches && !gFailures) return;
    smg_log("[rays] %u batches %u jobs since report; the game thread went on for %.2f ms a batch before it asked, then waited %.3f ms a batch; %u failures; checked %u rays, %u differ from the PPU's; %u rays not cast (the same line over the same ground as before)\n",
            gBatches, gRays, gBatches ? (double)gFlightNs / 1e6 / gBatches : 0.0, gBatches ? (double)gWaitNs / 1e6 / gBatches : 0.0, gFailures, gChecked, gDiffer, gRaysKeptCount);
    gRaysKeptCount = 0;
    gBatches = gRays = gJoins = 0, gWaitNs = gFlightNs = 0, gChecked = gDiffer = 0;
}
void smg_rays_stop(void) {
    if (gReady) sysSpuThreadGroupTerminate(gGroup, 0);
    gReady = 0;
}
