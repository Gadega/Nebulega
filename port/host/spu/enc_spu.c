/* The kept draws' encoder (enc_job.h). One long-running SPU thread: it sleeps on signal 1, reads the PPU's records
   from their ring and writes each run's commands into this frame's stream.
   The command words come from PSL1GHT's own librsx functions (spu/librsx, MIT), compiled here for the SPU as the
   Unsafe variants (no room checks: the local buffer is sized for the largest draw), so they are the words the PPU's
   library writes. After the L4D2 port's runtime/spu/rsx_spu.c. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#include <ppu-types.h>
#include <rsx/gcm_sys.h>
#include <rsx/rsx_program.h>
#include <rsx/nv40.h>
#include "librsx/rsx_internal.h"

#define __cntlzw(x) ((x) ? (u32)__builtin_clz(x) : 32u)
#define RSX_INTERNAL 1
#define RSX_MEMCPY __builtin_memcpy
static __inline__ f32 swapF32_16(f32 v) {
    ieee32 d;
    d.f = v;
    d.u = ((d.u >> 16) & 0xffff) | ((d.u & 0xffff) << 16);
    return d.f;
}
rsxProgramConst* __rsxGetConsts(const rsxProgram* prg) { return (rsxProgramConst*)(((u8*)prg) + prg->const_off); }
rsxProgramConst* rsxVertexProgramGetConsts(const rsxVertexProgram* vp) { return __rsxGetConsts((const rsxProgram*)vp); }
void rsxInlineTransferUnsafe(gcmContextData* context, u32 dstOffset, const void* srcAddress, u32 sizeInWords, u8 location);
void rsxSetTransferDataUnsafe(gcmContextData* context, u8 mode, u32 dst, u32 dstPitch, u32 src, u32 srcPitch, u32 bytesPerRow, u32 rowCount);
#define rsxSetTransferData rsxSetTransferDataUnsafe
#define RSX_UNSAFE 1
#define RSX_FUNCTION_MACROS
#include <rsx/rsx_function_macros.h>
#include "librsx/commands_impl.h"

#include "enc_job.h"

#define JUMP 0x20000000u
#define RETURN 0x00020000u

static EncControl gControl __attribute__((aligned(128)));
static EncStatus gStatus __attribute__((aligned(128)));
static uint32_t gControlEa, gStatusEa, gRingEa;

/* ---- memory ---- */
static void wait_tag(unsigned tag) {
    mfc_write_tag_mask(1u << tag);
    mfc_read_tag_status_all();
}
/* Whole 16-byte groups, both ends aligned. */
static void get16(void* ls, uint32_t ea, uint32_t bytes, unsigned tag) {
    while (bytes) {
        const uint32_t n = bytes > 16384u ? 16384u : bytes;
        mfc_get(ls, ea, n, tag, 0, 0);
        ls = (uint8_t*)ls + n, ea += n, bytes -= n;
    }
}
static void put16(const void* ls, uint32_t ea, uint32_t bytes, unsigned tag) {
    while (bytes) {
        const uint32_t n = bytes > 16384u ? 16384u : bytes;
        mfc_put((void*)ls, ea, n, tag, 0, 0);
        ls = (const uint8_t*)ls + n, ea += n, bytes -= n;
    }
}
/* One word, wherever it lies: from a place in local store with the same last four address bits. */
static void put_word(uint32_t ea, uint32_t value) {
    static uint32_t scratch[4] __attribute__((aligned(16)));
    uint32_t* p = &scratch[(ea & 15u) >> 2];
    *p = value;
    mfc_put(p, ea, 4, 1, 0, 0);
    wait_tag(1);
}
/* Sources of any 4-byte alignment: the 16-byte groups around them are fetched into this frame's scratch. */
static uint8_t gScratch[8192] __attribute__((aligned(128)));
static uint32_t gScratchUsed;
static const void* fetch(uint32_t ea, uint32_t bytes) {
    const uint32_t base = ea & ~15u, span = ((ea + bytes + 15u) & ~15u) - base;
    if (!bytes || gScratchUsed + span > sizeof(gScratch)) return NULL;
    uint8_t* at = gScratch + gScratchUsed;
    get16(at, base, span, 0);
    gScratchUsed += span;
    return at + (ea - base);
}

/* ---- what the RSX holds, as far as this run knows ---- */
static float gRegs[468][4] __attribute__((aligned(16)));
static uint8_t gRegValid[468];
static EncTexture gTex[16];
static uint8_t gTexValid[16];
static struct { uint32_t offset; uint8_t stride, size, valid; } gAttrib[16];
static void forget(void) {
    __builtin_memset(gRegValid, 0, sizeof(gRegValid));
    __builtin_memset(gTexValid, 0, sizeof(gTexValid));
    for (unsigned k = 0; k < 16; k++) gAttrib[k].valid = 0;
}

/* ---- the vertex program's constants (one table held) ---- */
static uint8_t gVpTable[8 + 16 + 468 * 4 + 128 * 16 + 32] __attribute__((aligned(128)));
static uint32_t gVpTableEa;
static float gRows[ENC_ROWS][4] __attribute__((aligned(16)));

/* ---- the stream ---- */
static uint32_t gOutStore[4 + ENC_OUT_WORDS + 8] __attribute__((aligned(128)));
#define OUT (gOutStore + 3) /* OUT[0] replaces the last chunk's closing jump: it and the address it goes to end in 0xC */
static gcmContextData gCtx;
static uint32_t gArenaEa, gArenaOffset, gCursor; /* gCursor: bytes from the arena's start of the closing jump to replace */
static uint32_t gTrampEa, gRunFirst;             /* the open run's trampoline, and 1 until its first chunk is out */
static int gRunLost;

static uint32_t out_words(void) { return (uint32_t)(gCtx.current - OUT); }
/* The buffer's words go out, closed by a jump to itself (or RETURN): everything after the first word, then the first
   word over the previous closing jump, then (a run's first chunk) the trampoline. */
static void flush(int last) {
    uint32_t n = out_words();
    if (!n && !last) return;
    while ((n & 3u) != 0) OUT[n++] = 0; /* NOPs: the closing word ends a 16-byte group */
    /* No room before the ring's end: the chunk goes to its start, and the old closing jump becomes a jump there. */
    uint32_t wrapFrom = 0;
    if (gCursor + n * 4u + 32u > ENC_STREAM) wrapFrom = gCursor, gCursor = 12u, gStatus.words += (ENC_STREAM - wrapFrom) / 4u; /* the skipped room counts as used */
    const uint32_t closeAt = gCursor + n * 4u;
    OUT[n] = last ? RETURN : ((gArenaOffset + closeAt) | JUMP);
    put16(&OUT[1], gArenaEa + gCursor + 4u, n * 4u, 1);
    wait_tag(1);
    put_word(gArenaEa + gCursor, OUT[0]);
    if (gRunFirst) put_word(gTrampEa, (gArenaOffset + gCursor) | JUMP), gRunFirst = 0;
    else if (wrapFrom) put_word(gArenaEa + wrapFrom, (gArenaOffset + gCursor) | JUMP);
    gCursor = last ? closeAt + 16u : closeAt;
    gCtx.current = OUT;
    gStatus.chunks++, gStatus.words += n + 1u + (last ? 3u : 0u);
}

static void state_groups(const EncRec* r) {
    gcmContextData* ctx = &gCtx;
    if (r->flags & ENC_STATE0) {
        const uint32_t k = r->key[0], depthTest = k & 0xffu, depthFunc = k >> 8 & 0xffu, depthWrite = k >> 16 & 0xffu;
        const uint32_t stencilTest = k >> 24 & 0xfu, stencilOp = k >> 28 & 3u;
        rsxSetDepthTestEnableUnsafe(ctx, depthTest ? GCM_TRUE : GCM_FALSE);
        if (depthTest) rsxSetDepthFuncUnsafe(ctx, GCM_NEVER + (depthFunc & 7u));
        rsxSetDepthWriteEnableUnsafe(ctx, depthTest && depthWrite ? GCM_TRUE : GCM_FALSE);
        if (r->flags & ENC_ZC_INVALIDATE) rsxSetZCullInvalidateUnsafe(ctx);
        if (r->flags & ENC_ZC_SET) rsxSetZCullEnableUnsafe(ctx, r->flags & ENC_ZC_ON ? GCM_TRUE : GCM_FALSE, GCM_FALSE);
        rsxSetStencilTestEnableUnsafe(ctx, stencilTest ? GCM_TRUE : GCM_FALSE);
        if (stencilTest) {
            static const uint32_t test[4] = {GCM_ALWAYS, GCM_ALWAYS, GCM_EQUAL, GCM_NOTEQUAL};
            static const uint32_t op[4] = {GCM_KEEP, GCM_INCR, GCM_DECR, GCM_ZERO};
            rsxSetStencilFuncUnsafe(ctx, test[stencilTest & 3], 0, 0xff);
            rsxSetStencilMaskUnsafe(ctx, 0xff);
            rsxSetStencilOpUnsafe(ctx, GCM_KEEP, GCM_KEEP, op[stencilOp & 3]);
        }
    }
    if (r->flags & ENC_STATE1) {
        const uint32_t blendOp = r->key[1] & 0xffu;
        rsxSetBlendEnableUnsafe(ctx, blendOp ? GCM_TRUE : GCM_FALSE);
        if (blendOp) {
            const uint32_t eq = blendOp == 2 ? GCM_FUNC_REVERSE_SUBTRACT : GCM_FUNC_ADD;
            rsxSetBlendEquationUnsafe(ctx, eq, eq);
            rsxSetBlendFuncUnsafe(ctx, r->sf, r->df, r->sa, r->da);
        }
    }
    if (r->flags & ENC_STATE2) {
        const uint32_t k = r->key[2], colorWrite = k & 0xffu, alphaWrite = k >> 8 & 0xffu, cull = k >> 16 & 0xfu, cullMode = k >> 20 & 0xfu;
        rsxSetColorMaskUnsafe(ctx, (colorWrite ? GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R : 0) | (alphaWrite ? GCM_COLOR_MASK_A : 0));
        if (k >> 24 & 1u) {
            rsxSetFrontFaceUnsafe(ctx, GCM_FRONTFACE_CW);
            rsxSetCullFaceUnsafe(ctx, GCM_CULL_ALL);
            rsxSetCullFaceEnableUnsafe(ctx, GCM_TRUE);
        } else if (cull == 1 || cull == 2) {
            rsxSetFrontFaceUnsafe(ctx, cullMode == 2 ? GCM_FRONTFACE_CCW : GCM_FRONTFACE_CW);
            rsxSetCullFaceUnsafe(ctx, cull == 1 ? GCM_CULL_BACK : GCM_CULL_FRONT);
            rsxSetCullFaceEnableUnsafe(ctx, GCM_TRUE);
        } else {
            rsxSetCullFaceEnableUnsafe(ctx, GCM_FALSE);
        }
    }
}

static int same16(const void* a, const void* b) {
    const uint32_t* x = (const uint32_t*)a;
    const uint32_t* y = (const uint32_t*)b;
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3])) == 0;
}

static void draw(const EncRec* r) {
    gcmContextData* ctx = &gCtx;
    static EncStatic stat __attribute__((aligned(128)));
    static rsxFragmentProgram fpHead[2] __attribute__((aligned(16)));
    static const float kZero[4] __attribute__((aligned(16)));
    /* Everything the draw reads, asked for at once. */
    gScratchUsed = 0;
    get16(&stat, r->stat, (r->statBytes + 15u) & ~15u, 0);
    const float (*view)[4] = (const float (*)[4])fetch(r->view, 128); /* 5 rows, then eye -> world (rc[457..459], vprograms5) */
    const float (*vrows)[4] = (const float (*)[4])fetch(r->vrows, 16u * r->vrowCount);
    const float (*prows)[4] = (const float (*)[4])fetch(r->prows, 16u * r->pcount);
    const int skinned = (r->flags & ENC_SKINNED) != 0;
    const float (*matrix)[4] = skinned ? NULL : (const float (*)[4])fetch(r->matrix, 96);
    const float (*lights)[4] = (const float (*)[4])fetch(r->lights, 16u * r->lightRows);
    const rsxFragmentProgram* fp = r->flags & ENC_FP_LOAD ? (const rsxFragmentProgram*)fetch(r->fp, sizeof(rsxFragmentProgram)) : NULL;
    wait_tag(0);
    if (fp) __builtin_memcpy(&fpHead[0], fp, sizeof(rsxFragmentProgram)); /* any alignment */
    if (stat.vpTable != gVpTableEa) {
        get16(gVpTable, stat.vpTable, (stat.vpTableBytes + 15u) & ~15u, 0);
        wait_tag(0);
        gVpTableEa = stat.vpTable;
        gStatus.vpTables++;
    }
    if (!view || (!matrix && !skinned) || (r->vrowCount && !vrows) || (r->pcount && !prows) || (r->lightRows && !lights)) return; /* cannot be: the PPU bounds them */

    /* The rows, as render_core.c stage_mesh_rows lays them. */
    __builtin_memcpy(gRows[0], view, 80);
    __builtin_memcpy(gRows[457], view[5], 48);
    gRows[5][0] = (float)r->lightAt, gRows[5][1] = r->flags & ENC_TEXGEN ? 1.0f : 0.0f, gRows[5][2] = gRows[5][3] = 0.0f;
    __builtin_memset(gRows[6], 0, 16 * 12);
    if (r->vrowCount) __builtin_memcpy(gRows[6], vrows, 16u * r->vrowCount);
    if (r->flags & ENC_FLAT) {
        __builtin_memset(gRows[6], 0, 32);
        if (r->pcount) __builtin_memcpy(gRows[6], prows[0], 16);
        gRows[7][0] = r->pcount ? 1.0f : 0.0f;
    }
    if (skinned) { /* placed already: the matrices one (render_core.c stage_mesh_rows, hybrid) */
        __builtin_memset(gRows[18], 0, 96);
        for (int row = 0; row < 3; ++row) gRows[18 + row][row] = gRows[21 + row][row] = 1.0f;
    } else __builtin_memcpy(gRows[18], matrix, 96);
    if (r->flags & ENC_WRITTEN) __builtin_memcpy(gRows[24], prows, 16u * r->pcount);
    if (r->lightRows) __builtin_memcpy(gRows[r->lightAt], lights, 16u * r->lightRows);

    /* In the order rsx_draw_inner's kept-draw path sends them. */
    if (skinned) rsxSetWaitLabelUnsafe(ctx, (u8)r->labelIndex, r->labelValue); /* drawn once the skinning SPU has written it */
    if (r->flags & ENC_FP_LOAD) rsxLoadFragmentProgramLocationUnsafe(ctx, &fpHead[0], r->fpOffset, GCM_LOCATION_RSX);
    else if (r->flags & ENC_FP_MOVE) rsxUpdateFragmentProgramLocationUnsafe(ctx, r->fpOffset, GCM_LOCATION_RSX);
    if (r->flags & ENC_DEPTH) rsxSetViewportUnsafe(ctx, 0, 0, r->w, r->h, 0.0f, 1.0f, r->vpScale, r->vpOffset);
    state_groups(r);
    if (r->flags & ENC_VP) {
        rsxVertexProgram sw;
        __builtin_memset(&sw, 0, sizeof(sw));
        sw.insn_start = (u16)r->vpStart, sw.num_insn = 0, sw.num_regs = (u16)r->vpRegs;
        sw.input_mask = r->vpInput, sw.output_mask = r->vpOutput;
        rsxLoadVertexProgramBlockUnsafe(ctx, &sw, gVpTable);
    }
    {
        const EncVp* t = (const EncVp*)gVpTable;
        const float (*values)[4] = (const float (*)[4])(gVpTable + t->valuesAt);
        uint32_t first = 0, count = 0;
        for (uint32_t i = 0; i < t->count; i++) {
            const uint32_t at = t->c[i].reg, src = t->c[i].src;
            const void* value = src & 0x8000u ? (src == 0xffffu ? (const void*)kZero : (const void*)values[src & 0x7fffu]) : src < r->rowCount || (src >= 457u && src < 460u) ? (const void*)gRows[src] : (const void*)kZero;
            const int changed = !gRegValid[at] || !same16(gRegs[at], value);
            if (count && (!changed || at != first + count)) {
                rsxLoadVertexProgramParameterBlockUnsafe(ctx, first, count, &gRegs[first][0]);
                gStatus.constSent += count, count = 0;
            }
            if (changed) {
                __builtin_memcpy(gRegs[at], value, 16);
                gRegValid[at] = 1;
                if (!count) first = at;
                count++;
            }
        }
        if (count) {
            rsxLoadVertexProgramParameterBlockUnsafe(ctx, first, count, &gRegs[first][0]);
            gStatus.constSent += count;
        }
        gStatus.constRows += t->count;
    }
    const uint32_t vertexBase = skinned ? r->arena : 0u;
    for (unsigned k = 0; k < 8; k++) {
        const uint32_t index = stat.attribIndex[k];
        const uint32_t offset = stat.attribSize[k] ? stat.attribOffset[k] + vertexBase : 0u;
        if (gAttrib[index].valid && gAttrib[index].offset == offset && gAttrib[index].stride == stat.attribStride[k] &&
            gAttrib[index].size == stat.attribSize[k]) {
            gStatus.attribSkipped++;
            continue;
        }
        rsxBindVertexArrayAttribUnsafe(ctx, index, 0, offset, stat.attribStride[k], stat.attribSize[k], GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        gAttrib[index].offset = offset, gAttrib[index].stride = stat.attribStride[k], gAttrib[index].size = stat.attribSize[k];
        gAttrib[index].valid = 1;
        gStatus.attribSent++;
    }
    for (uint32_t u = 0; u < stat.units && u < 8; u++) {
        const EncTexture* key = &stat.tex[u];
        if (gTexValid[u] && __builtin_memcmp(key, &gTex[u], sizeof(*key)) == 0) { gStatus.texSkipped++; continue; }
        gcmTexture image;
        __builtin_memcpy(&image, key, sizeof(image));
        rsxTextureControlUnsafe(ctx, u, GCM_TRUE, key->min_lod, key->max_lod, key->anisotropy);
        rsxLoadTextureUnsafe(ctx, u, &image);
        rsxTextureWrapModeUnsafe(ctx, u, key->wrap_s, key->wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
        rsxTextureFilterUnsafe(ctx, u, key->lod_bias, key->min_filter, key->mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        gTex[u] = *key, gTexValid[u] = 1;
        gStatus.texSent++;
    }
    if (r->flags & ENC_SCISSOR) rsxSetScissorUnsafe(ctx, r->scissor[0], r->scissor[1], r->scissor[2], r->scissor[3]);
    rsxDrawIndexArrayUnsafe(ctx, GCM_TYPE_TRIANGLES, stat.indexOffset, stat.indexCount, stat.indexType, GCM_LOCATION_RSX);
    gStatus.draws++;
}

/* ---- the frame's matrix rows (EncRowsRec; render_core.c compose_block, as the PPU made them) ---- */
#include <math.h>
static void put_status(void);
typedef struct RowsBlock { /* NebulaFrameBlock as the PPU lays it out */
    uint32_t jointsHi, joints, flagsHi, scaleFlags;
    uint32_t model, joint_count, slot, generation, flags, camera, calc_mode;
    float base[3][4];
    float normal_scale[3];
    uint32_t normals_from;
    uint32_t pad; /* the PPU's struct is a multiple of 8 */
} RowsBlock;
typedef char RowsBlockSize[sizeof(RowsBlock) == 112 ? 1 : -1];
typedef struct RowsHeader { /* NebulaModelHeader */
    uint32_t magic, version, size, flags;
    uint32_t joint_count, step_count, joint_mesh_count;
    uint32_t draw_matrix_count, full_weight_count, envelope_count, mix_count;
    uint32_t mesh_count, material_count, texture_count;
    uint32_t source_vertex_count;
    uint32_t joints_at, steps_at, joint_meshes_at;
    uint32_t draw_matrices_at, envelopes_at, mixes_at, inverse_binds_at, important_at;
} RowsHeader;
#define ROWS_BLOCK_EYE_SPACE 2u        /* NEBULA_BLOCK_EYE_SPACE */
#define ROWS_MODEL_HAS_BILLBOARD 16u   /* NEBULA_MODEL_HAS_BILLBOARD */
#define ROWS_JOINT_BYTES 96u           /* sizeof(NebulaModelJoint) */
#define ROWS_JOINT_BILLBOARD 86u       /* offsetof(NebulaModelJoint, billboard) */
/* The models' tables, read through a cache of 256-byte lines that is kept while no model was freed. */
#define MLINES 160u
static unsigned char gMLine[MLINES][256] __attribute__((aligned(128)));
static uint32_t gMLineAt[MLINES], gMEpoch;
static const unsigned char* mline(uint32_t ea) {
    const uint32_t base = ea & ~255u, slot = (base >> 8) % MLINES;
    if (gMLineAt[slot] != base + 1u) {
        mfc_get(gMLine[slot], base, 256, 0, 0, 0);
        wait_tag(0);
        gMLineAt[slot] = base + 1u;
    }
    return gMLine[slot] + (ea - base);
}
static void mread(uint32_t ea, void* out, uint32_t bytes) {
    unsigned char* o = (unsigned char*)out;
    while (bytes) {
        const uint32_t room = 256u - (ea & 255u), n = bytes < room ? bytes : room;
        __builtin_memcpy(o, mline(ea), n);
        o += n, ea += n, bytes -= n;
    }
}
static inline uint32_t mread32(uint32_t ea) { uint32_t v; mread(ea, &v, 4); return v; }
typedef float M34[3][4];
static void mul34(const float a[3][4], const float b[3][4], M34 out) {
    M34 r;
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 4; c++) r[i][c] = a[i][0] * b[0][c] + a[i][1] * b[1][c] + a[i][2] * b[2][c] + (c == 3 ? a[i][3] : 0.0f);
    __builtin_memcpy(out, r, sizeof(r));
}
static void inverse_transpose(const float (*s)[4], float (*d)[4]) {
    const float c00 = s[1][1] * s[2][2] - s[2][1] * s[1][2], c01 = s[1][2] * s[2][0] - s[2][2] * s[1][0], c02 = s[1][0] * s[2][1] - s[1][1] * s[2][0];
    const float c10 = s[2][1] * s[0][2] - s[0][1] * s[2][2], c11 = s[2][2] * s[0][0] - s[0][2] * s[2][0], c12 = s[0][1] * s[2][0] - s[0][0] * s[2][1];
    const float c20 = s[0][1] * s[1][2] - s[1][1] * s[0][2], c21 = s[0][2] * s[1][0] - s[1][2] * s[0][0], c22 = s[0][0] * s[1][1] - s[0][1] * s[1][0];
    const float det = s[0][0] * c00 + s[1][0] * c10 + s[2][0] * c20;
    if (det == 0.0f) return;
    const float k = 1.0f / det;
    d[0][0] = c00 * k, d[0][1] = c01 * k, d[0][2] = c02 * k;
    d[1][0] = c10 * k, d[1][1] = c11 * k, d[1][2] = c12 * k;
    d[2][0] = c20 * k, d[2][1] = c21 * k, d[2][2] = c22 * k;
}
static float col_len(const float (*m)[4], int c) {
    const float v = m[0][c] * m[0][c] + m[1][c] * m[1][c] + m[2][c] * m[2][c];
    return v > 0.0f ? sqrtf(v) : v;
}
static uint32_t gRowsAt[ENC_ROWS_BLOCKS], gRowsCount[ENC_ROWS_BLOCKS], gRowsFile[ENC_ROWS_BLOCKS];
static float gRowsOut[ENC_ROWS_MATRICES * 6u][4] __attribute__((aligned(128)));
static float gRowsJoints[ENC_ROWS_MATRICES * 3u + 4u][4] __attribute__((aligned(128)));
static uint32_t gRowsFlags[ENC_ROWS_MATRICES / 32u + 4u] __attribute__((aligned(16)));
static float gRowsCameras[16][13];
/* An array of any 4-byte alignment into `ls` (16-byte aligned, 16 bytes of room after it): where it begins there. */
static void* get_any(void* ls, uint32_t ea, uint32_t bytes) {
    const uint32_t base = ea & ~15u, span = ((ea + bytes + 15u) & ~15u) - base;
    get16(ls, base, span, 0);
    wait_tag(0);
    return (uint8_t*)ls + (ea - base);
}
static void rows(const EncRowsRec* q) {
    static uint8_t tmp[ENC_ROWS_BLOCKS * 4u + 32u] __attribute__((aligned(128)));
    static RowsBlock blocks[8 + 2] __attribute__((aligned(128)));
    gStatus.rowsTicket = q->ticket, gStatus.rowsDone = 0;
    put_status();
    if (q->epoch != gMEpoch) {
        for (uint32_t k = 0; k < MLINES; k++) gMLineAt[k] = 0;
        gMEpoch = q->epoch;
    }
    const uint32_t n = q->blockCount < ENC_ROWS_BLOCKS ? q->blockCount : ENC_ROWS_BLOCKS;
    __builtin_memcpy(gRowsAt, get_any(tmp, q->blockRows, n * 4u), n * 4u);
    __builtin_memcpy(gRowsCount, get_any(tmp, q->blockMatrices, n * 4u), n * 4u);
    __builtin_memcpy(gRowsFile, get_any(tmp, q->models, n * 4u), n * 4u);
    const uint32_t cams = q->cameraCount < 16 ? q->cameraCount : 16;
    if (cams) __builtin_memcpy(gRowsCameras, get_any(tmp, q->cameras, cams * 52u), cams * 52u);
    for (uint32_t first = 0; first < n; first += 8) {
        const uint32_t group = n - first < 8 ? n - first : 8;
        const RowsBlock* bs = (const RowsBlock*)get_any(blocks, q->blocks + first * 112u, group * 112u);
        for (uint32_t g = 0; g < group; g++) {
            const uint32_t bi = first + g;
            RowsBlock b;
            __builtin_memcpy(&b, &bs[g], sizeof(b));
            const uint32_t count = gRowsCount[bi];
            if (!count) continue;
            if (count > ENC_ROWS_MATRICES || b.joint_count > ENC_ROWS_MATRICES) { gStatus.rowsBad++; continue; } /* the PPU keeps such frames */
            RowsHeader h;
            const uint32_t file = gRowsFile[bi];
            if (file) mread(file, &h, sizeof(h));
            M34 vb;
            const float (*view)[4] = NULL;
            if (b.camera != 0xFFFFFFFFu && b.calc_mode != 1 && !(b.flags & ROWS_BLOCK_EYE_SPACE) && b.camera < cams) view = (const float (*)[4])gRowsCameras[b.camera];
            if (b.calc_mode == 2) {
                if (view) mul34(view, b.base, vb), view = vb;
                else view = b.base;
            }
            const float (*joints)[4] = b.joints && b.joint_count ? (const float (*)[4])get_any(gRowsJoints, b.joints, b.joint_count * 48u) : NULL;
            const uint32_t* flags = NULL;
            if (b.scaleFlags) {
                static uint32_t flagStore[ENC_ROWS_MATRICES / 32u + 8u] __attribute__((aligned(16)));
                const uint32_t words = (b.joint_count >> 5) + 1u;
                __builtin_memcpy(gRowsFlags, get_any(flagStore, b.scaleFlags, words * 4u), words * 4u);
                flags = gRowsFlags;
            }
            for (uint32_t d = 0; d < count; d++) {
                float (*place)[4] = gRowsOut + 6u * d;
                float (*normal)[4] = place + 3;
                uint32_t weighted = 0, index = d;
                if (file) weighted = mread32(file + h.draw_matrices_at + d * 8u), index = mread32(file + h.draw_matrices_at + d * 8u + 4u);
                M34 src;
                int flag = 1;
                if (weighted && index < h.envelope_count) {
                    const uint32_t firstMix = mread32(file + h.envelopes_at + index * 8u), mixCount = mread32(file + h.envelopes_at + index * 8u + 4u);
                    __builtin_memset(src, 0, sizeof(src));
                    for (uint32_t i = 0; i < mixCount; i++) {
                        struct { uint32_t joint; float weight; } mx;
                        mread(file + h.mixes_at + (firstMix + i) * 8u, &mx, 8);
                        if (mx.joint >= b.joint_count || !joints) continue;
                        M34 bind, row;
                        mread(file + h.inverse_binds_at + mx.joint * 48u, bind, 48);
                        mul34(joints + 3 * mx.joint, bind, row);
                        for (int r = 0; r < 3; r++)
                            for (int c = 0; c < 4; c++) src[r][c] += row[r][c] * mx.weight;
                        flag = flag && flags && (flags[mx.joint >> 5] >> (mx.joint & 31u) & 1u);
                    }
                } else if (!weighted && joints && index < b.joint_count) {
                    __builtin_memcpy(src, joints + 3 * index, sizeof(src));
                    flag = flags && (flags[index >> 5] >> (index & 31u) & 1u);
                } else {
                    __builtin_memset(src, 0, sizeof(src));
                    src[0][0] = src[1][1] = src[2][2] = 1.0f;
                }
                if (view) mul34(view, src, place);
                else __builtin_memcpy(place, src, sizeof(src));
                __builtin_memset(normal, 0, sizeof(M34));
                if (flag) {
                    for (int r = 0; r < 3; r++) __builtin_memcpy(normal[r], place[r], 3 * sizeof(float));
                } else {
                    inverse_transpose(place, normal);
                }
                if (!weighted && file && (h.flags & ROWS_MODEL_HAS_BILLBOARD) && index < h.joint_count) {
                    uint8_t kind;
                    mread(file + h.joints_at + index * ROWS_JOINT_BYTES + ROWS_JOINT_BILLBOARD, &kind, 1);
                    if (kind == 1) {
                        const float x = col_len(place, 0), y = col_len(place, 1), z = col_len(place, 2);
                        place[0][0] = x, place[0][1] = 0, place[0][2] = 0;
                        place[1][0] = 0, place[1][1] = y, place[1][2] = 0;
                        place[2][0] = 0, place[2][1] = 0, place[2][2] = z;
                        __builtin_memset(normal, 0, sizeof(M34));
                        normal[0][0] = 1.0f / place[0][0], normal[1][1] = 1.0f / place[1][1], normal[2][2] = 1.0f / place[2][2];
                    } else if (kind == 2) {
                        const float x = col_len(place, 0), z = col_len(place, 2);
                        float vy = -place[2][1], vz = place[1][1], r = 1.0f / sqrtf(vz * vz + vy * vy);
                        if (!(r == r) || r > 3.0e38f || r < -3.0e38f) r = 1.0f, vy = 0.0f, vz = 1.0f;
                        place[0][0] = x, place[0][2] = 0;
                        place[1][0] = 0, place[1][2] = vy * r * z;
                        place[2][0] = 0, place[2][2] = vz * r * z;
                        inverse_transpose(place, normal);
                    }
                }
                const float* ns = b.normal_scale;
                if (ns[0] != 0.0f || ns[1] != 0.0f || ns[2] != 0.0f)
                    for (int r = 0; r < 3; r++) normal[r][0] *= ns[0], normal[r][1] *= ns[1], normal[r][2] *= ns[2];
            }
            /* The normal rows of an earlier block, as list_rows copies them. */
            if (b.normals_from != 0xFFFFFFFFu && b.normals_from < bi) {
                static float fromRows[ENC_ROWS_MATRICES * 6u][4] __attribute__((aligned(128)));
                const uint32_t m = count < gRowsCount[b.normals_from] ? count : gRowsCount[b.normals_from];
                if (m && m <= ENC_ROWS_MATRICES) {
                    get16(fromRows, q->rows + gRowsAt[b.normals_from] * 16u, m * 96u, 0);
                    wait_tag(0);
                    for (uint32_t k = 0; k < m; k++) __builtin_memcpy(gRowsOut[k * 6u + 3u], fromRows[k * 6u + 3u], 48);
                }
            }
            put16(gRowsOut, q->rows + gRowsAt[bi] * 16u, count * 96u, 0);
            wait_tag(0);
            gStatus.rowsMatrices += count;
        }
        gStatus.rowsDone = first + group;
        put_status();
    }
    gStatus.rowsDone = 0xFFFFFFFFu;
    put_status();
}

static void put_status(void) {
    mfc_put(&gStatus, gStatusEa, 128, 2, 0, 0);
    wait_tag(2);
}
static uint32_t get_tail(void) {
    mfc_get(&gControl, gControlEa, 128, 2, 0, 0);
    wait_tag(2);
    return gControl.tail;
}

int main(uint64_t controlEa, uint64_t statusEa, uint64_t ringEa) {
    static EncRec recs[8] __attribute__((aligned(128)));
    gControlEa = (uint32_t)controlEa, gStatusEa = (uint32_t)statusEa, gRingEa = (uint32_t)ringEa;
    gCtx.begin = gCtx.current = OUT, gCtx.end = OUT + ENC_OUT_WORDS;
    int open = 0;
    for (;;) {
        uint32_t tail = get_tail();
        if (gControl.quit) break;
        if (tail == gStatus.head) {
            /* Nothing to read. The PPU writes a record every few microseconds while it walks a frame, and waking this
               thread costs it a system call: so look again for a few milliseconds before sleeping (the first build
               slept at once: 470 wake-ups a frame in Honeyhive, the render thread 3 ms slower than without the SPU). */
            int found = 0;
            for (uint32_t spins = 0; spins < 3000 && !found; spins++) {
                for (volatile uint32_t pause = 0; pause < 40; pause++) {}
                tail = get_tail();
                found = tail != gStatus.head || gControl.quit;
            }
            if (found) continue;
            /* Say so, look once more (a record written in between), then sleep until signalled. */
            gStatus.asleep = 1;
            put_status();
            tail = get_tail();
            if (tail == gStatus.head && !gControl.quit) (void)spu_read_signal1();
            gStatus.asleep = 0;
            put_status();
            continue;
        }
        while (gStatus.head != tail) {
            const uint32_t at = gStatus.head % ENC_RING;
            uint32_t n = tail - gStatus.head;
            if (n > 8) n = 8;
            if (at + n > ENC_RING) n = ENC_RING - at;
            get16(recs, gRingEa + at * sizeof(EncRec), n * sizeof(EncRec), 2);
            wait_tag(2);
            for (uint32_t i = 0; i < n; i++) {
                const EncRec* r = &recs[i];
                if (r->kind == ENC_KIND_BEGIN) {
                    gArenaEa = r->arena, gArenaOffset = r->arenaOffset; /* the stream ring (the same every run) */
                    if (!gCursor) gCursor = 12u;
                    gTrampEa = r->tramp, gRunFirst = 1, gRunLost = 0, open = 1;
                    gCtx.current = OUT;
                    forget();
                } else if (r->kind == ENC_KIND_END) {
                    if (open && !gRunLost) flush(1);
                    else if (open && gRunFirst) put_word(gTrampEa, RETURN);
                    open = 0;
                    gStatus.runsDone++;
                } else if (r->kind == ENC_KIND_ROWS) {
                    rows((const EncRowsRec*)r);
                } else if (r->kind == ENC_KIND_DRAW && open && !gRunLost) {
                    draw(r);
                    if (out_words() >= ENC_FLUSH_WORDS) flush(0);
                }
            }
            gStatus.head += n;
            put_status();
        }
    }
    spu_thread_exit(0);
    return 0;
}
