/* The skinning SPU (skin_async.c): skinned ("hybrid") meshes placed straight into the RSX's vertex ring.
   The PPU queues jobs in a ring in main memory and signals (OR mode: signals that come while this SPU works are kept).
   Each job: the mesh's decoded inputs (22 floats a vertex), the draw's matrices (six rows each), where the placed
   vertices go (RSX local memory) and a label. Once the vertices are written the label gets the job's value: the RSX
   waits for it (rsxSetWaitLabel) before drawing, so the PPU neither places nor waits. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#include "spu_jobs.h"
#include "skin_job.h"

static SkinControl control __attribute__((aligned(128)));
static SkinDone done __attribute__((aligned(128)));
static SkinJob job __attribute__((aligned(128)));
static WorkerPoseVector vectorRows[JOB_MATRICES] __attribute__((aligned(128)));
static float rows[JOB_MATRICES * 24] __attribute__((aligned(128)));
static float input[(128 + 2) * JOB_FLOATS] __attribute__((aligned(128)));
static float output[(128 + 2) * JOB_FLOATS] __attribute__((aligned(128)));
static uint32_t label[4] __attribute__((aligned(16)));

static void dma(void* ls, uint64_t ea, unsigned bytes, int put) {
    while (bytes) {
        const unsigned n = bytes > 16384 ? 16384 : bytes;
        if (put) mfc_put(ls, ea, n, 1, 0, 0);
        else mfc_get(ls, ea, n, 1, 0, 0);
        mfc_write_tag_mask(2);
        mfc_read_tag_status_all();
        ls = (char*)ls + n, ea += n, bytes -= n;
    }
}

/* ---- mesh copies (opt meshspu, 2026-12-29): a mesh's packed vertices and its indices, written where the PPU would
   have (the staging ring or RSX memory). No label: the PPU holds the RSX's PUT back until these are done
   (skin_async.c mesh_async_fence). ---- */
enum { MW_BLOCK = 64, MW_STRIDE_MAX = 128 };
static MeshWordsPlan plan __attribute__((aligned(128)));
static MeshIndexJob indexJob __attribute__((aligned(128)));
static uint32_t table[256] __attribute__((aligned(128)));
static uint64_t tableEa;
static uint8_t streamBuf[2][4][MW_BLOCK * MW_STRIDE_MAX + 64] __attribute__((aligned(128)));
static uint32_t wordsOut[2][MW_BLOCK * MESH_WORDS_MAX + 16] __attribute__((aligned(128)));
static uint8_t indexIn[8192 + 64] __attribute__((aligned(128)));
static uint8_t indexOut[8192 + 64] __attribute__((aligned(128)));

/* `bytes` from main memory at any address: the 16-byte blocks around it (a block never crosses a page), so the data
   starts at the returned pointer. */
static const uint8_t* get_any_tag(uint8_t* ls, uint64_t ea, unsigned bytes, unsigned tag) {
    const uint64_t al = ea & ~15ull;
    const unsigned total = (unsigned)(((ea + bytes + 15) & ~15ull) - al);
    uint8_t* at = ls;
    for (unsigned done = 0; done < total;) {
        const unsigned n = total - done > 16384 ? 16384 : total - done;
        mfc_get(at + done, al + done, n, tag, 0, 0);
        done += n;
    }
    return ls + (ea - al);
}
static const uint8_t* get_any(uint8_t* ls, uint64_t ea, unsigned bytes) { return get_any_tag(ls, ea, bytes, 1); }
/* `bytes` (a multiple of 2) to a 16-byte aligned address: whole blocks, then 8, 4 and 2 bytes. */
static void put_out_tag(const uint8_t* ls, uint64_t ea, unsigned bytes, unsigned tag) {
    unsigned done = 0;
    const unsigned whole = bytes & ~15u;
    while (done < whole) {
        const unsigned n = whole - done > 16384 ? 16384 : whole - done;
        mfc_put((void*)(ls + done), ea + done, n, tag, 0, 0);
        done += n;
    }
    for (unsigned piece = 8; piece >= 2; piece >>= 1)
        if (bytes - done >= piece) mfc_put((void*)(ls + done), ea + done, piece, tag, 0, 0), done += piece;
}
static void put_out(const uint8_t* ls, uint64_t ea, unsigned bytes) { put_out_tag(ls, ea, bytes, 1); }
static void wait_tag(void) {
    mfc_write_tag_mask(2);
    mfc_read_tag_status_all();
}
static inline uint32_t ld32(const uint8_t* p) {
    const vec_uchar16* a = (const vec_uchar16*)((uintptr_t)p & ~15u);
    const int off = (int)((uintptr_t)p & 15u);
    const vec_uchar16 q = spu_or(spu_slqwbyte(a[0], off), spu_rlmaskqwbyte(a[1], off - 16));
    return spu_extract((vec_uint4)q, 0);
}
static void run_mesh_words(void) {
    dma(&plan, job.rows, sizeof(plan), 0);
    const unsigned floats = plan.floats, nops = plan.nops, count = plan.count;
    if (!count || !floats || floats > MESH_WORDS_MAX || nops > MESH_WORDS_MAX || (job.output & 15)) return;
    for (unsigned s = 0; s < 4; s++) if (plan.base[s] && plan.stride[s] > MW_STRIDE_MAX) return;
    if (plan.table != tableEa) dma(table, plan.table, sizeof(table), 0), tableEa = plan.table;
    /* the ops by kind, once: raw words and colour bytes as (stream, byte, word) */
    unsigned rawS[MESH_WORDS_MAX], rawA[MESH_WORDS_MAX], rawD[MESH_WORDS_MAX], nraw = 0;
    unsigned bytS[MESH_WORDS_MAX], bytA[MESH_WORDS_MAX], bytD[MESH_WORDS_MAX], nbyt = 0;
    unsigned cstD[MESH_WORDS_MAX], cstV[MESH_WORDS_MAX], ncst = 0, matD = 0xffffffffu;
    for (unsigned i = 0; i < nops; i++) {
        const MeshWordsOp op = plan.ops[i];
        if (op.kind == 1 && plan.base[op.stream]) rawS[nraw] = op.stream, rawA[nraw] = op.arg, rawD[nraw++] = op.dst;
        else if (op.kind == 2 && plan.base[op.stream]) bytS[nbyt] = op.stream, bytA[nbyt] = op.arg, bytD[nbyt++] = op.dst;
        else if (op.kind == 3 && plan.base[2]) matD = op.dst;
        else if (op.kind == 0) cstD[ncst] = op.dst, cstV[ncst++] = op.arg;
    }
    const unsigned preskin = plan.preskin, usable = plan.usable;
    /* Double-buffered: block i+1's streams arrive (tag 2 + its buffer) while block i is worked out and block i-1 leaves.
       Each op runs over the whole block with its numbers in registers: the vertices are independent, so the loads, shifts
       and stores of one overlap the next's (a vertex at a time each word waited on the one before: ~220 ns a vertex). */
    const uint8_t* p[2][4];
    const unsigned blocks = (count + MW_BLOCK - 1) / MW_BLOCK;
    for (unsigned b = 0; b < 2; b++) for (unsigned s = 0; s < 4; s++) p[b][s] = 0;
    for (unsigned s = 0; s < 4; s++)
        if (plan.base[s]) p[0][s] = get_any_tag(streamBuf[0][s], plan.base[s], (count > MW_BLOCK ? MW_BLOCK : count) * plan.stride[s], 2);
    for (unsigned bi = 0; bi < blocks; bi++) {
        const unsigned b = bi & 1, v0 = bi * MW_BLOCK;
        const unsigned n = count - v0 > MW_BLOCK ? MW_BLOCK : count - v0;
        if (bi + 1 < blocks) { /* the next block's streams into the other buffer, once its last words have left */
            const unsigned nb = b ^ 1, v1 = v0 + MW_BLOCK, n1 = count - v1 > MW_BLOCK ? MW_BLOCK : count - v1;
            mfc_write_tag_mask(1u << (2 + nb));
            mfc_read_tag_status_all();
            for (unsigned s = 0; s < 4; s++)
                if (plan.base[s]) p[nb][s] = get_any_tag(streamBuf[nb][s], plan.base[s] + (uint64_t)v1 * plan.stride[s], n1 * plan.stride[s], 2 + nb);
        }
        mfc_write_tag_mask(1u << (2 + b));
        mfc_read_tag_status_all();
        uint32_t* out = wordsOut[b];
        const unsigned words = n * floats;
        for (unsigned w = 0; w < (words + 3) / 4; w++) ((vec_uint4*)out)[w] = spu_splats(0u);
        for (unsigned i = 0; i < nraw; i++) {
            const uint8_t* src = p[b][rawS[i]] + rawA[i];
            const unsigned st = plan.stride[rawS[i]];
            uint32_t* o = out + rawD[i];
            unsigned k = 0;
            for (; k + 4 <= n; k += 4) { /* four loads in flight before their stores */
                const uint32_t w0 = ld32(src + k * st), w1 = ld32(src + (k + 1) * st), w2 = ld32(src + (k + 2) * st), w3 = ld32(src + (k + 3) * st);
                o[k * floats] = w0, o[(k + 1) * floats] = w1, o[(k + 2) * floats] = w2, o[(k + 3) * floats] = w3;
            }
            for (; k < n; k++) o[k * floats] = ld32(src + k * st);
        }
        for (unsigned i = 0; i < nbyt; i++) {
            const uint8_t* src = p[b][bytS[i]] + bytA[i];
            const unsigned st = plan.stride[bytS[i]];
            uint32_t* o = out + bytD[i];
            unsigned k = 0;
            for (; k + 4 <= n; k += 4) {
                const uint32_t w0 = table[src[k * st]], w1 = table[src[(k + 1) * st]], w2 = table[src[(k + 2) * st]], w3 = table[src[(k + 3) * st]];
                o[k * floats] = w0, o[(k + 1) * floats] = w1, o[(k + 2) * floats] = w2, o[(k + 3) * floats] = w3;
            }
            for (; k < n; k++) o[k * floats] = table[src[k * st]];
        }
        for (unsigned i = 0; i < ncst; i++) {
            const uint32_t value = cstV[i];
            uint32_t* o = out + cstD[i];
            if (value) for (unsigned k = 0; k < n; k++) o[k * floats] = value;
        }
        if (matD != 0xffffffffu) {
            const uint8_t* src = p[b][2];
            uint32_t* o = out + matD;
            for (unsigned k = 0; k < n; k++) {
                uint32_t dm = ld32(src + 4 * k);
                if (!preskin) {
                    if (dm >= usable) dm = 0;
                    dm = spu_extract((vec_uint4)spu_convtf(spu_promote(dm, 0), 0), 0); /* exact below 2^24 */
                }
                o[k * floats] = dm;
            }
        }
        put_out_tag((const uint8_t*)out, job.output + (uint64_t)v0 * floats * 4, words * 4, 2 + b);
    }
    mfc_write_tag_mask((1u << 2) | (1u << 3));
    mfc_read_tag_status_all();
}
/* unaligned quadword at p (16 bytes from p) */
static inline vec_uchar16 ldq(const uint8_t* p) {
    const vec_uchar16* a = (const vec_uchar16*)((uintptr_t)p & ~15u);
    const int off = (int)((uintptr_t)p & 15u);
    return spu_or(spu_slqwbyte(a[0], off), spu_rlmaskqwbyte(a[1], off - 16));
}
static void run_mesh_index(void) {
    dma(&indexJob, job.rows, sizeof(indexJob), 0);
    const unsigned inB = indexJob.in_bytes, outB = indexJob.out_bytes, count = indexJob.count;
    if (!count || (inB != 2 && inB != 4) || (outB != 2 && outB != 4) || (job.output & 15)) return;
    const unsigned block = 2048; /* 8 KB of 32-bit indices */
    const vec_uint4 vv = spu_splats(indexJob.vertices), va = spu_splats(indexJob.add);
    for (unsigned i0 = 0; i0 < count; i0 += block) {
        const unsigned n = count - i0 > block ? block : count - i0;
        const uint8_t* in = get_any(indexIn, indexJob.input + (uint64_t)i0 * inB, n * inB);
        wait_tag();
        /* four at a time as 32-bit words; whole quadwords past n only write the buffer's slack */
        for (unsigned k = 0; k < n; k += 4) {
            vec_uint4 v;
            if (inB == 4) v = (vec_uint4)ldq(in + 4 * k);
            else { /* four halfwords to the low halves of four words */
                static const vec_uchar16 widen = {0x80, 0x80, 0, 1, 0x80, 0x80, 2, 3, 0x80, 0x80, 4, 5, 0x80, 0x80, 6, 7};
                v = (vec_uint4)spu_shuffle(ldq(in + 2 * k), ldq(in + 2 * k), widen);
            }
            v = spu_add(spu_sel(spu_splats(0u), v, spu_cmpgt(vv, v)), va);
            if (outB == 4) *(vec_uint4*)(indexOut + 4 * k) = v;
            else { /* the four low halves, packed to 8 bytes */
                static const vec_uchar16 narrow = {2, 3, 6, 7, 10, 11, 14, 15, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
                const vec_uchar16 h = spu_shuffle((vec_uchar16)v, (vec_uchar16)v, narrow);
                if (k & 4) { /* the second half of a quadword */
                    vec_uchar16* q = (vec_uchar16*)(indexOut + 2 * (k & ~7u));
                    static const vec_uchar16 merge = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
                    *q = spu_shuffle(*q, h, merge);
                } else *(vec_uchar16*)(indexOut + 2 * k) = h;
            }
        }
        put_out(indexOut, job.output + (uint64_t)i0 * outB, n * outB);
        wait_tag();
    }
}

static void run(void) {
    if (job.kind == 1 || job.kind == 2) {
        const unsigned t0 = spu_read_decrementer();
        if (job.kind == 1) run_mesh_words();
        else run_mesh_index();
        done.reserved[job.kind - 1] += t0 - spu_read_decrementer(); /* the decrementer counts down at the timebase */
        mfc_sync(1);
        wait_tag();
        return;
    }
    const unsigned matrices = job.matrices;
    if (job.count && matrices && matrices <= JOB_MATRICES && !((job.input | job.output | job.rows) & 15)) {
        dma(rows, job.rows, matrices * 96, 0);
        worker_prepare_vectors(rows, vectorRows, matrices);
        for (unsigned i = 0; i < job.count; i += 128) {
            const unsigned n = job.count - i > 128 ? 128 : job.count - i;
            const unsigned even = (n + 1) & ~1u; /* 88-byte vertices: an even number is a multiple of 16 bytes */
            dma(input, job.input + (uint64_t)i * 88, even * 88, 0);
            for (unsigned k = 0; k < n; k++) worker_place_vector(input + k * 22, output + k * 22, vectorRows, matrices);
            dma(output, job.output + (uint64_t)i * 88, even * 88, 1);
        }
    }
    /* The vertices reach memory before the label does (a job that could not run still frees the RSX's wait). */
    mfc_sync(1);
    mfc_write_tag_mask(2);
    mfc_read_tag_status_all();
    const unsigned at = (unsigned)(job.label & 15) / 4;
    label[at] = job.value;
    mfc_putf(&label[at], job.label, 4, 1, 0, 0);
    mfc_write_tag_mask(2);
    mfc_read_tag_status_all();
}

int main(uint64_t controlEa, uint64_t ringEa, uint64_t doneEa, uint64_t unused) {
    (void)unused;
    uint32_t head = 0;
    spu_write_decrementer(0xffffffffu); /* started: it only counts once written */
    for (;;) {
        dma(&control, controlEa, sizeof(control), 0);
        if (control.quit) break;
        if (control.tail == head) {
            /* Waking this thread costs the PPU a system call, and it queued one for every skinned mesh (some 93 a frame
               in Honeyhive, 16 us a draw of the render thread): so look again for a few milliseconds before sleeping,
               and say when asleep (the PPU signals only then). As the draw encoder does (enc_spu.c). */
            int found = 0;
            for (uint32_t spins = 0; spins < 3000 && !found; spins++) {
                for (volatile uint32_t pause = 0; pause < 40; pause++) {}
                dma(&control, controlEa, sizeof(control), 0);
                found = control.tail != head || control.quit;
            }
            if (found) continue;
            done.asleep = 1;
            dma(&done, doneEa, sizeof(done), 1);
            dma(&control, controlEa, sizeof(control), 0);
            if (control.tail == head && !control.quit) (void)spu_read_signal1();
            done.asleep = 0;
            dma(&done, doneEa, sizeof(done), 1);
            continue;
        }
        while (head != control.tail) {
            dma(&job, ringEa + (uint64_t)(head % SKIN_RING) * sizeof(SkinJob), sizeof(SkinJob), 0);
            run();
            head++;
            done.head = head, done.jobs++;
            dma(&done, doneEa, sizeof(done), 1);
        }
    }
    spu_thread_exit(0);
    return 0;
}
