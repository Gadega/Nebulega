/* Kept draws encoded by an SPU (render_rsx.c enc_*, spu/enc_spu.c). The render thread writes one small record for a
   kept draw (RsxPlan) and goes on; the SPU works out the draw's vertex constants from where they lie, compares them and
   the textures and vertex streams with what the RSX already holds, and writes the draw's commands into a stream of
   its own that the main stream CALLs. Shared by the PPU and the SPU: fixed-size fields, addresses as 32 bits.

   A run is the kept draws that follow each other with nothing else written between them. For run k of a frame the
   PPU writes CALL tramp[k] into the main stream; tramp[k] is a jump to itself until the SPU has the run's first
   commands written, then a jump to them. The SPU's stream grows by chunks: each ends in a jump to itself, which the
   next chunk's first word replaces once the rest of that chunk is in memory, so the RSX follows as far as the commands
   are complete and no further. A run's last chunk ends in RETURN.

   What the PPU keeps for itself: the fragment program (found and patched as before; the record says what to bind),
   the three state groups, the depth range, the scissor, the vertex program's place (it follows them in stream order
   without writing them; the record says which to send). What the SPU owns inside a run: vertex constants, vertex
   streams, textures; the PPU forgets its notes of those when a run ends. */
#ifndef SMG_ENC_JOB_H
#define SMG_ENC_JOB_H
#include <stdint.h>

#define ENC_RING 1024u        /* records */
#define ENC_REGION (512u << 10) /* the IO region's spare half: two frames' trampolines, then the stream */
#define ENC_TRAMPS 256u       /* runs a frame (each frame parity has its own trampolines) */
/* The stream is a ring the SPU writes on and on (a jump takes the RSX from its end back to its start): a frame's commands
   are overwritten only by the frame after the next, when the RSX is done with them, and the PPU keeps a frame from
   taking more than the ring less the frame before it (render_rsx.c enc_room). */
#define ENC_STREAM_AT (2u * ENC_TRAMPS * 4u)
#define ENC_STREAM (ENC_REGION - ENC_STREAM_AT)
#define ENC_OUT_WORDS 8192u   /* the SPU's local buffer (a draw takes 640 words at most: enc_static_make) */
#define ENC_FLUSH_WORDS 4096u /* a chunk goes out when the buffer holds this much */
#define ENC_ROWS 460u         /* GPU_ROWS */

typedef struct EncTexture { /* TextureBinding (render_rsx.c): gcmTexture, then the sampler */
    uint8_t format, mipmap, dimension, cubemap;
    uint32_t remap;
    uint16_t width, height, depth;
    uint8_t location, pad;
    uint32_t pitch, offset;
    uint32_t wrap_s, wrap_t, min_filter, mag_filter, min_lod, max_lod, lod_bias, anisotropy;
} EncTexture; /* 56 bytes */

/* What a kept draw sends that does not change while its plan lives. 16-byte aligned, `bytes` long. */
typedef struct EncStatic {
    uint32_t bytes, maxWords;
    uint32_t vpTable, vpTableBytes;                    /* EncVp */
    uint32_t indexOffset, indexCount, indexType, vertexCount;
    uint32_t attribOffset[8];
    uint8_t attribIndex[8], attribStride[8], attribSize[8];
    uint32_t units, pad;
    EncTexture tex[8]; /* `units` of them */
} EncStatic; /* 96 + 56 * units */

/* A vertex program's constants in register order. */
typedef struct EncVpConst { uint16_t reg, src; } EncVpConst; /* src: a staged row; 0x8000 | k: value k below; 0xFFFF: zero */
typedef struct EncVp {
    uint32_t count, values;
    uint32_t valuesAt; /* byte offset of the values (16 bytes each) from the table's start */
    uint32_t pad;
    EncVpConst c[];
} EncVp;

enum {
    ENC_KIND_DRAW = 1, ENC_KIND_BEGIN = 2, ENC_KIND_END = 3, ENC_KIND_ROWS = 4,
    ENC_FP_LOAD = 1 << 0, ENC_FP_MOVE = 1 << 1, ENC_VP = 1 << 2, ENC_STATE0 = 1 << 3, ENC_STATE1 = 1 << 4, ENC_STATE2 = 1 << 5,
    ENC_ZC_INVALIDATE = 1 << 6, ENC_ZC_SET = 1 << 7, ENC_ZC_ON = 1 << 8, ENC_DEPTH = 1 << 9, ENC_SCISSOR = 1 << 10,
    ENC_FLAT = 1 << 11, ENC_WRITTEN = 1 << 12, ENC_FRAME = 1 << 13, /* BEGIN: the frame's first run (the stream starts over) */
    ENC_TEXGEN = 1 << 15, /* rc[5].y = 1: the projected texgen scaled (render_core.c gTexgenScale) */
    ENC_SKINNED = 1 << 14 /* a mesh the skinning SPU places this frame: its vertices at `vertexBase` (the block's offsets are from there), the
                             draw's matrices one (rows 18-23), and the RSX waits for label `labelIndex` to be `labelValue` first */
};
typedef struct EncRec {
    uint32_t kind, flags;
    uint32_t stat, statBytes;
    uint32_t key[3];
    uint16_t sf, df, sa, da;              /* STATE1 with blending: the factors */
    float vpScale[4], vpOffset[4];        /* DEPTH: the viewport's */
    uint16_t w, h;
    uint16_t scissor[4];
    uint32_t fp, fpOffset;                /* FP_LOAD: the program's header; FP_LOAD, FP_MOVE: where its code is */
    uint32_t vpStart, vpInput, vpOutput, vpRegs;
    uint32_t view;                        /* five rows: projection, the view's place */
    uint32_t vrows, prows, matrix, lights;
    uint16_t vrowCount, pcount, lightRows, lightAt;
    uint32_t rowCount;
    uint32_t tramp, trampOffset;          /* BEGIN */
    uint32_t arena, arenaOffset;          /* BEGIN | FRAME: this frame's stream; SKINNED: vertexBase, unused */
    uint32_t labelIndex, labelValue;      /* SKINNED */
} EncRec; /* 160 bytes */
typedef char EncRecSize[sizeof(EncRec) == 160 ? 1 : -1];
typedef char EncTextureSize[sizeof(EncTexture) == 56 ? 1 : -1];
typedef char EncStaticSize[sizeof(EncStatic) == 96 + 56 * 8 ? 1 : -1];

/* The frame's matrix rows made by the SPU (render_core.c list_rows did it on the PPU: every block's draw matrices from
   its joints, the model's envelopes and the camera, with their normal matrices; 1.2-1.7 ms a frame in Honeyhive). The
   record comes first in a frame, before any run; the SPU makes the blocks in order and says how far it is
   (EncStatus.rowsDone under rowsTicket), and the PPU waits only when it reads a block not made yet. */
#define ENC_ROWS_BLOCKS 1024u
#define ENC_ROWS_MATRICES 256u /* a block's draw matrices, and its joints, at most */
typedef struct EncRowsRec {
    uint32_t kind, ticket;
    uint32_t blocks, blockCount;       /* NebulaFrameBlock array (112 bytes each as the PPU lays them) */
    uint32_t cameras, cameraCount;     /* NebulaFrameCamera array (52 bytes each) */
    uint32_t models, modelStride, modelCount; /* each block's model file address (uint32 array, 0: none); the other two unused */
    uint32_t rows;                     /* out: the frame's rows, 16-byte aligned */
    uint32_t blockRows, blockMatrices; /* uint32 arrays: each block's first row and its matrices */
    uint32_t epoch;                    /* changes when a model was freed: what was read of the models is void */
    uint32_t pad[27];
} EncRowsRec; /* 160 bytes, in a record's place */
typedef char EncRowsRecSize[sizeof(EncRowsRec) == 160 ? 1 : -1];

typedef struct EncControl { /* the PPU's line */
    volatile uint32_t tail; /* records written */
    volatile uint32_t quit;
    uint32_t pad[30];
} EncControl;
typedef struct EncStatus { /* the SPU's line */
    volatile uint32_t head;     /* records read */
    volatile uint32_t runsDone; /* runs finished, in all */
    volatile uint32_t asleep;   /* 1 while it waits for a signal */
    volatile uint32_t error;    /* 1: the stream ran out of room (draws were left out) */
    volatile uint32_t draws, words, chunks, constRows, constSent, texSent, texSkipped, attribSent, attribSkipped, vpTables;
    volatile uint32_t rowsTicket, rowsDone; /* ROWS: blocks made of the frame with this ticket (all: 0xFFFFFFFF) */
    volatile uint32_t rowsMatrices, rowsBad;
    uint32_t pad[14];
} EncStatus;
typedef char EncLineSize[sizeof(EncControl) == 128 && sizeof(EncStatus) == 128 ? 1 : -1];
#endif
