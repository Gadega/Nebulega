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

static void run(void) {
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
    for (;;) {
        dma(&control, controlEa, sizeof(control), 0);
        if (control.quit) break;
        if (control.tail == head) {
            (void)spu_read_signal1(); /* sleeps until the PPU queues more (or asks to quit) */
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
