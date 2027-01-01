/* Shadow ray casts on the SPUs (ray_async.c, spu/ray_spu.c; the game's side is Game/Map/ShadowRaysPs3.cpp).
   One job is one ray against one collision model, already taken into the model's space and up to the first cell of its
   grid by the PPU (KCollisionServer::arrowSetup); the SPU walks the grid's cells and tests their prisms as
   KCollisionServer::checkArrow and KCHitArrow do, and answers the nearest hit. Shared by the PPU and the SPU. */
#ifndef NEBULA_PS3_RAYS_H
#define NEBULA_PS3_RAYS_H
#include <stdint.h>
typedef struct RayJob {
    float origin[3], length;      /* the ray's start in the model's space; its length there */
    float rdir[3], startT;        /* its whole span there (start to end); where along it the walk starts */
    float dir[3], worldLength;    /* its direction (unit); the ray's length in the world (a hit's depth is this times dist) */
    float hit[3];                 /* the walk's first point, in grid units from the grid's corner */
    uint32_t file;                /* the model's KCLFile (address) */
    uint32_t cell[3];             /* the first cell */
    uint32_t prism;               /* answer: the nearest hit's prism (its number in the file's list), 0 none */
    float dist, depth;            /* answer: where along rdir (0-1), and its depth */
    uint32_t steps, status;       /* answer: cells walked; 0 done, 1 gave up (bad data) */
} RayJob; /* 96 bytes */
typedef struct RayBatch {
    uint64_t jobs;                /* RayJob array (16-byte aligned) */
    uint32_t count, ticket;
    volatile uint32_t done;       /* the ticket once all are answered */
    uint32_t dataEpoch;           /* the models' data is as it was while this is as it was */
    uint32_t pad[2];
} RayBatch; /* 32 bytes, one per SPU, each 128-byte aligned */
#ifdef __cplusplus
extern "C" {
#endif
int smg_rays_ready(void);                           /* the SPUs take rays */
/* 1: taken (the array is theirs until the join). `dataEpoch` changes whenever a collision model's data was set or changed:
   while it stands still the SPUs keep what they have read of the models. */
int smg_rays_dispatch(RayJob* jobs, uint32_t count, uint32_t dataEpoch);
int smg_rays_join(void);                            /* 1: the answers are in the jobs; 0: cast them yourself */
int smg_rays_checking(void);                        /* debug: compare each answer with the PPU's own */
void smg_rays_checked(uint32_t rays, uint32_t differ);
int smg_site_cpu_on(void);                         /* 1: site meshes without an RSX vertex program (the fur layers) are drawn (by the PPU, slowly); 0: the renderer leaves them out */
int smg_shadow_ray_kept(void);                     /* 1: a shadow whose line and ground are as they were keeps its answer (ShadowController.cpp) */
void smg_rays_kept(uint32_t count);                 /* statistics: rays not cast for that */
int smg_light_kept(void);                           /* 1: an actor that stands still asks the light areas every eighth frame (ActorLightCtrl.cpp) */
int smg_shadow_gravity_kept(void);                  /* 1: a shadow that stands still keeps its drop direction (ShadowController.cpp) */
#ifdef __cplusplus
}
#endif
#endif
