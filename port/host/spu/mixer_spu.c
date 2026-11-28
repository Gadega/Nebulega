/* The voice mixer on an SPU (host/audio.c starts it): SoG's ps3_platform/spu/oot_audio_spu.c shape. Signal 1 carries a
   MixJob's address; the voices are rendered (mix_voice.c) into the buses in local store, which go back to the job's
   buffer with the entries, and an event on SPU_PORT answers. Address 0 ends the thread. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdint.h>
#include <string.h>
#include <sys/spu_event.h>
#include <sys/spu_thread.h>

#include "../mix_voice.h"

#define SPU_PORT 13
#define TAG 1
#define BATCH 16

static MixJob gJob __attribute__((aligned(128)));
static MixEntry gEntries[BATCH] __attribute__((aligned(128)));
static float gBuses[MIX_BUSES][MIX_N] __attribute__((aligned(128)));
static uint8_t gBounce[4096 + 64] __attribute__((aligned(128)));

static void dma_wait(void) {
    mfc_write_tag_mask(1u << TAG);
    mfc_read_tag_status_all();
}

/* Large transfers in 16 KB pieces (an MFC command's most); `ls` and `ea` 16-byte aligned, `size` a multiple of 16. */
static void get_aligned(void* ls, uint64_t ea, uint32_t size) {
    uint8_t* p = (uint8_t*)ls;
    while (size > 0) {
        const uint32_t n = size > 16384u ? 16384u : size;
        mfc_get(p, ea, n, TAG, 0, 0);
        p += n, ea += n, size -= n;
    }
    dma_wait();
}

static void put_aligned(const void* ls, uint64_t ea, uint32_t size) {
    const uint8_t* p = (const uint8_t*)ls;
    while (size > 0) {
        const uint32_t n = size > 16384u ? 16384u : size;
        mfc_put((volatile void*)p, ea, n, TAG, 0, 0);
        p += n, ea += n, size -= n;
    }
    dma_wait();
}

/* mix_voice.c's reads: any address and length (at most 4 KB at a time), through an aligned bounce buffer. */
void mix_read(uint64_t ea, uint32_t bytes, void* dst) {
    while (bytes > 0) {
        const uint32_t n = bytes > 4096u ? 4096u : bytes;
        const uint64_t base = ea & ~15ull;
        const uint32_t lead = (uint32_t)(ea - base);
        get_aligned(gBounce, base, (lead + n + 15u) & ~15u);
        memcpy(dst, gBounce + lead, n);
        dst = (uint8_t*)dst + n, ea += n, bytes -= n;
    }
}

int main(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    (void)a1, (void)a2, (void)a3, (void)a4;
    mix_init();
    for (;;) {
        const uint32_t ea = spu_read_signal1();
        if (ea == 0) break;
        get_aligned(&gJob, ea, sizeof(gJob));
        uint32_t unresolved = 0;
        if (gJob.entry_size != sizeof(MixEntry)) {
            gJob.status = 2;
        } else {
            memset(gBuses, 0, sizeof(gBuses));
            for (uint32_t done = 0; done < gJob.count;) {
                const uint32_t n = gJob.count - done > BATCH ? BATCH : gJob.count - done;
                const uint64_t at = gJob.entries + (uint64_t)done * sizeof(MixEntry);
                get_aligned(gEntries, at, n * sizeof(MixEntry));
                for (uint32_t i = 0; i < n; i++) {
                    gEntries[i].v.unresolved = 0;
                    mix_render(&gEntries[i], gBuses);
                    unresolved += gEntries[i].v.unresolved;
                }
                put_aligned(gEntries, at, n * sizeof(MixEntry));
                done += n;
            }
            put_aligned(gBuses, gJob.buses, sizeof(gBuses));
            gJob.status = 1;
        }
        gJob.unresolved = unresolved;
        put_aligned(&gJob, ea, sizeof(gJob));
        spu_thread_send_event(SPU_PORT, gJob.count & 0xFFFFFFu, 0);
    }
    spu_thread_exit(0);
    return 0;
}
