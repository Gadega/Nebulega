/* Clips sampled ahead of time by an SPU (pose_async.c, spu/pose_spu.c). During the game's update step each animated
   actor says which clips it will read at which frame (smg_animation_ahead, from XanimePlayer::updateAfterMovement);
   the SPU finds every joint's keys in the clip's file and works out its transform and rotation while the update goes
   on; the animation step then takes them joint by joint (smg_animation_pose) instead of walking the keys on the PPU.
   A clip not asked for, asked for at another frame, or not finished in time is sampled by the PPU as before.
   Shared by the PPU and the SPU. */
#ifndef SMG_POSE_JOB_H
#define SMG_POSE_JOB_H
#include <stdint.h>
#define POSE_RING 1024u
typedef struct PoseReq {
    uint32_t clip;            /* NebulaClipHeader */
    float frame, nearest;
    uint32_t count;           /* joints */
    uint32_t out;             /* AnimationPose[count], 16-byte aligned */
    volatile uint32_t done;   /* the ticket once written */
    uint32_t ticket, pad;
} PoseReq; /* 32 bytes */
typedef struct PoseControl {
    volatile uint32_t tail, quit;
    volatile uint32_t rayBatch, rayTicket; /* a share of the shadow rays (ray_job.h RayBatch), new when the ticket changes */
    volatile uint32_t clipEpoch;           /* changes when a clip's memory is given up: what the SPU read of the clips is void */
    uint32_t pad[27];
} PoseControl;
typedef struct PoseStatus { volatile uint32_t head, asleep, joints, bad; uint32_t pad[28]; } PoseStatus;
#endif
