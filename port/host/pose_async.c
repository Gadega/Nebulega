/* Clips sampled ahead of time by an SPU of their own (pose_job.h, spu/pose_spu.c). All of this side runs on the game
   thread: requests in its update step, answers taken in its animation step, the frame's room given back when the next
   update step begins. */
#include <malloc.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/spu.h>
#include <nebula_clip.h>
#include "animation_job.h"
#include "pose_job.h"
#include "spu/pose_spu_bin.h"
void smg_log(const char* fmt, ...);
uint64_t smg_now_ns(void);

#define POSE_POOL 4096u /* joints a frame */
#define POSE_HASH 2048u
static sysSpuImage gImage;
static sys_spu_group_t gGroup;
static sys_spu_thread_t gThread;
static PoseControl* gControl;
static PoseStatus* gStatus;
static PoseReq* gRing;
static AnimationPose* gPool;
static uint16_t gHash[POSE_HASH]; /* a request's place in the ring + 1 */
static uint32_t gTail, gFirst, gPoolUsed, gTicket = 1;
static int gReady;
int gPoseOff; /* debug: opt poseoff 1 (the PPU samples every clip, or the worker pool the large ones, as before) */
static uint32_t gAsked, gServed, gNotAsked, gLate, gFull, gFrames, gSignals, gBeginWaits;
static uint64_t gBeginWaitNs, gLateWaitNs;
static uint32_t gLateWaits;
int gPoseLateOwn; /* opt poselateown 1: a clip the SPU has not finished is sampled here (before 2026-12-29: timing-dependent rounding) */

int smg_pose_start(void) {
    gControl = (PoseControl*)memalign(128, sizeof(PoseControl));
    gStatus = (PoseStatus*)memalign(128, sizeof(PoseStatus));
    gRing = (PoseReq*)memalign(128, sizeof(PoseReq) * POSE_RING);
    gPool = (AnimationPose*)memalign(128, sizeof(AnimationPose) * POSE_POOL);
    if (!gControl || !gStatus || !gRing || !gPool) return 0;
    memset(gControl, 0, sizeof(*gControl)), memset(gStatus, 0, sizeof(*gStatus)), memset(gRing, 0, sizeof(PoseReq) * POSE_RING);
    (void)sysSpuInitialize(6, 0);
    if (sysSpuImageImport(&gImage, smg_pose_spu, 0)) return 0;
    sysSpuThreadGroupAttribute ga;
    memset(&ga, 0, sizeof(ga));
    ga.name = "smg-pose", ga.nsize = 9;
    if (sysSpuThreadGroupCreate(&gGroup, 1, 170, &ga)) return 0;
    sysSpuThreadAttribute ta;
    sysSpuThreadArgument args;
    memset(&ta, 0, sizeof(ta)), memset(&args, 0, sizeof(args));
    ta.name = "smg-pose", ta.nsize = 9;
    args.arg0 = (uint64_t)(uintptr_t)gControl, args.arg1 = (uint64_t)(uintptr_t)gStatus, args.arg2 = (uint64_t)(uintptr_t)gRing;
    if (sysSpuThreadInitialize(&gThread, gGroup, 0, &gImage, &ta, &args) || sysSpuThreadSetConfiguration(gThread, SPU_SIGNAL1_OR) ||
        sysSpuThreadGroupStart(gGroup)) {
        sysSpuThreadGroupDestroy(gGroup);
        return 0;
    }
    gReady = 1;
    smg_log("[pose] clips sampled ahead of time by an SPU of their own\n");
    return 1;
}
int smg_pose_spus(void) { return gReady ? 1 : 0; }

static uint32_t bits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static int regular(float x) { const uint32_t u = bits(x) & 0x7fffffffu; return u < 0x7f800000u && (!u || u >= 0x00800000u); }
static uint32_t hash_of(const NebulaClipHeader* clip, uint32_t frame) {
    uint32_t h = (uint32_t)(uintptr_t)clip * 2654435761u ^ frame * 2246822519u;
    return (h ^ h >> 15) & (POSE_HASH - 1);
}
static PoseReq* find(const NebulaClipHeader* clip, uint32_t frame, uint32_t nearest, uint32_t* slotOut) {
    uint32_t slot = hash_of(clip, frame);
    for (uint32_t probes = 0; probes < 16; probes++, slot = (slot + 1) & (POSE_HASH - 1)) {
        if (!gHash[slot]) break;
        PoseReq* r = &gRing[(gHash[slot] - 1u) % POSE_RING];
        if (r->clip == (uint32_t)(uintptr_t)clip && bits(r->frame) == frame && bits(r->nearest) == nearest) return r;
    }
    *slotOut = slot;
    return NULL;
}

/* The update step begins: last frame's answers are not read again. The SPU has long finished them; if not, wait. */
void smg_pose_begin(void) {
    if (!gReady) return;
    if (gStatus->head != gTail) {
        const uint64_t t = smg_now_ns();
        gBeginWaits++;
        for (uint32_t spins = 0; gStatus->head != gTail; spins++) {
            if (gStatus->asleep) sysSpuThreadWriteSignal(gThread, 0, 1);
            usleep(30);
            if (spins == 3000) {
                smg_log("[pose] the SPU does not answer: clips sampled by the PPU from now on\n");
                gReady = 0;
                return;
            }
        }
        gBeginWaitNs += smg_now_ns() - t;
    }
    memset(gHash, 0, sizeof(gHash));
    gFirst = gTail, gPoolUsed = 0, gFrames++;
    if (!++gTicket) gTicket = 1;
}

/* The clip will be read at this frame in the animation step to come. */
void smg_animation_ahead(const NebulaClipHeader* clip, float frame, float nearest) {
    if (!gReady || gPoseOff || !clip || clip->kind != NEBULA_CLIP_JOINTS || clip->tracks_at < sizeof(NebulaClipHeader) || clip->targets_at > clip->size ||
        clip->targets_at < clip->tracks_at || !regular(frame) || !regular(nearest))
        return;
    const uint32_t count = (clip->targets_at - clip->tracks_at) / (9 * sizeof(NebulaClipTrack));
    if (count < 2 || count > 256 || clip->values_at > clip->size || clip->value_count > (clip->size - clip->values_at) / 4) return;
    uint32_t slot = 0;
    if (find(clip, bits(frame), bits(nearest), &slot)) return;
    if (gHash[slot] || gPoolUsed + count > POSE_POOL || gTail - gFirst >= POSE_RING - 1) { gFull++; return; }
    PoseReq* r = &gRing[gTail % POSE_RING];
    r->clip = (uint32_t)(uintptr_t)clip, r->frame = frame, r->nearest = nearest, r->count = count;
    r->out = (uint32_t)(uintptr_t)(gPool + gPoolUsed), r->done = 0, r->ticket = gTicket;
    gPoolUsed += count;
    gHash[slot] = (uint16_t)(gTail % POSE_RING + 1u);
    __sync_synchronize();
    gControl->tail = ++gTail;
    __sync_synchronize();
    if (gStatus->asleep) sysSpuThreadWriteSignal(gThread, 0, 1), gSignals++;
    gAsked++;
}

/* A joint of a clip asked for ahead: its pose (1), or 0 (not asked for at this frame, not finished, or a track the
   SPU's arithmetic does not take: the caller samples it). */
const AnimationPose* smg_pose_take(const NebulaClipHeader* clip, float frame, float nearest, uint32_t joint) {
    if (!gReady || gPoseOff) return NULL;
    /* a skeleton's joints are asked one after another: the request found for the last one, without the search */
    static struct { const NebulaClipHeader* clip; uint32_t frame, nearest, ticket; const PoseReq* r; } sLast;
    const uint32_t frameBits = bits(frame), nearBits = bits(nearest);
    if (sLast.clip == clip && sLast.frame == frameBits && sLast.nearest == nearBits && sLast.ticket == gTicket && joint < sLast.r->count) {
        gServed++;
        return (const AnimationPose*)(uintptr_t)sLast.r->out + joint;
    }
    uint32_t slot = 0;
    const PoseReq* r = find(clip, frameBits, nearBits, &slot);
    if (!r) { if (joint == 0) gNotAsked++; return NULL; }
    if (r->ticket == gTicket && joint < r->count && r->done != r->ticket && !gPoseLateOwn) {
        /* Asked and not finished yet: wait for the SPU rather than sample it here. The SPU's and the PPU's rounding differ in
           the last bit, so a pose that came from either by timing made the game's next steps depend on timing (a session
           replay drifted after one such clip, Hurry-Scurry 2026-12-29). Rare: about one clip in 600 frames. */
        /* At most 20 ms of waiting a frame in all (a request the SPU never finished made every joint of every skeleton
           wait its own 20 ms before: a possible hang, 2026-12-29). */
        static uint32_t sWaitTicket;
        static uint64_t sWaitedNs;
        if (sWaitTicket != gTicket) sWaitTicket = gTicket, sWaitedNs = 0;
        const uint64_t t = smg_now_ns();
        while (*(volatile uint32_t*)&r->done != r->ticket && sWaitedNs + (smg_now_ns() - t) < 20000000ull) {
            if (gStatus->asleep) sysSpuThreadWriteSignal(gThread, 0, 1);
        }
        const uint64_t waited = smg_now_ns() - t;
        sWaitedNs += waited, gLateWaits++, gLateWaitNs += waited;
    }
    if (r->done != r->ticket || r->ticket != gTicket || joint >= r->count) { if (joint == 0) gLate++; return NULL; }
    sLast.clip = clip, sLast.frame = frameBits, sLast.nearest = nearBits, sLast.ticket = gTicket, sLast.r = r;
    gServed++;
    return (const AnimationPose*)(uintptr_t)r->out + joint;
}
/* A clip is given up (spu_jobs.c smg_animation_forget): the SPU reads the clips' memory again. The requests of this
   frame that name it are not read again either (the game does not ask a freed clip's joints). */
void smg_pose_forget(void) {
    if (gControl) gControl->clipEpoch++;
}
/* A share of the frame's shadow rays for this SPU, which has no clips to sample when they are cast (ray_async.c):
   1 when it has them (the batch's `done` becomes its ticket when they are answered). */
int smg_pose_rays(void* batch, uint32_t ticket) {
    if (!gReady) return 0;
    gControl->rayBatch = (uint32_t)(uintptr_t)batch;
    __sync_synchronize();
    gControl->rayTicket = ticket;
    __sync_synchronize();
    if (gStatus->asleep) sysSpuThreadWriteSignal(gThread, 0, 1), gSignals++;
    return 1;
}
void smg_pose_stats(void) {
    if (!gReady && !gAsked) return;
    smg_log("[pose] %u clips asked ahead over %u frames, %u joint poses taken from the SPU; clips read without being asked (at that frame) %u, "
            "not finished in time %u (waited for %u, %.3f ms), no room %u; %u wake-ups; waits at the frame's start %u, %.3f ms; %u joints sampled in all, %u refused by the SPU\n",
            gAsked, gFrames, gServed, gNotAsked, gLate, gLateWaits, (double)gLateWaitNs / 1e6, gFull, gSignals, gBeginWaits, (double)gBeginWaitNs / 1e6, gStatus->joints, gStatus->bad);
    gAsked = gServed = gNotAsked = gLate = gFull = gFrames = gSignals = gBeginWaits = 0;
    gBeginWaitNs = gLateWaitNs = 0, gLateWaits = 0;
}
