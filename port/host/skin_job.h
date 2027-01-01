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
    uint32_t count, matrices, value;
    uint32_t kind;    /* 0 skinning; 1 a mesh's vertices (MeshWordsPlan at `rows`); 2 a mesh's indices (MeshIndexJob at `rows`) */
    uint32_t reserved[4];
} __attribute__((aligned(16))) SkinJob; /* 64 bytes */

/* A mesh's vertices as words (2026-12-29, opt meshspu): where each word of a packed vertex comes from, the same plan the
   PPU runs (render_core.c gpu_fetch_plan / mesh_words_run). Kinds: 0 a constant (arg), 1 a word of a stream (arg: its
   byte in the vertex), 2 a colour byte through the table (arg: its byte), 3 the matrix number (stream 2). */
enum { MESH_WORDS_MAX = 22 };
typedef struct MeshWordsOp { uint8_t kind, stream, dst, pad; uint32_t arg; } MeshWordsOp;
typedef struct MeshWordsPlan {
    uint64_t base[4];  /* each stream's vertex 0 (0: none) */
    uint64_t table;    /* 256 words: the bits of b / 255.0f (16-byte aligned) */
    uint32_t stride[4];
    uint32_t count, floats, nops, usable, preskin, reserved[3];
    MeshWordsOp ops[MESH_WORDS_MAX];
} __attribute__((aligned(128))) MeshWordsPlan;
/* A mesh's indices: each one k (16 or 32 bits) becomes (k < vertices ? k : 0) + add, 16 or 32 bits. */
typedef struct MeshIndexJob {
    uint64_t input;
    uint32_t count, in_bytes, out_bytes, vertices, add, reserved[25];
} __attribute__((aligned(128))) MeshIndexJob;
typedef struct SkinControl { volatile uint32_t tail, quit, reserved[30]; } __attribute__((aligned(128))) SkinControl;
typedef struct SkinDone { volatile uint32_t head, jobs, asleep /* 1 while it waits for a signal */, reserved[29]; } __attribute__((aligned(128))) SkinDone;
#endif
