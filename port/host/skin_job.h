/* The skinning SPU's job ring (skin_async.c, spu/skin_spu.c). */
#ifndef SMG_SKIN_JOB_H
#define SMG_SKIN_JOB_H
#include <stdint.h>
enum { SKIN_RING = 256 };
typedef struct SkinJob {
    uint64_t input;   /* the mesh's inputs, 22 floats (88 bytes) a vertex, one vertex of padding after the last */
    uint64_t output;  /* RSX local memory: the placed vertices, 88 bytes each (room for one more) */
    uint64_t rows;    /* the draw's matrices, six rows (96 bytes) each */
    uint64_t label;   /* the RSX label the value goes to once the vertices are written */
    uint32_t count, matrices, value, reserved[5];
} __attribute__((aligned(16))) SkinJob; /* 64 bytes */
typedef struct SkinControl { volatile uint32_t tail, quit, reserved[30]; } __attribute__((aligned(128))) SkinControl;
typedef struct SkinDone { volatile uint32_t head, jobs, reserved[30]; } __attribute__((aligned(128))) SkinDone;
#endif
