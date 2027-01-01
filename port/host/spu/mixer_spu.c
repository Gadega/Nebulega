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
extern uint32_t gMixTick[5], gMixFlags; /* mix_voice.c */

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

/* ---- the bus stage (audio.c effects_begin, the fold and effects_end, as the PPU did them) ---- */
typedef struct Delay {
    float ring[2 * MIX_N + 1024];
    uint32_t size, delay, read;
} Delay;
static void delay_reset(Delay* d, uint32_t delay) {
    memset(d, 0, sizeof(*d));
    d->delay = delay, d->size = delay + 1024u;
}
static void delay_process(Delay* d, const float* in, float* out, uint32_t n) {
    uint32_t r = d->read, w = (d->read + d->delay) % d->size;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = d->ring[r];
        d->ring[w] = in[i];
        if (++r == d->size) r = 0;
        if (++w == d->size) w = 0;
    }
    d->read = (d->read + n) % d->size;
}
static const float kUnit = 32767.0f / 32768.0f, kFold = 26500.0f / 32768.0f, kMatrix = 18400.0f / 32768.0f, kCenterGain = 23170.0f / 32768.0f;
static MixFx gFx __attribute__((aligned(128)));
static struct { float hist_a[64], hist_b[64]; uint32_t position, epoch, reach, started; } gLine[4];
static float gInput[4][MIX_N] __attribute__((aligned(128)));
static float gSends[4][MIX_N] __attribute__((aligned(128)));
static float gBus[MIX_BUSES][MIX_N] __attribute__((aligned(128)));
static float gOut[2 * MIX_N] __attribute__((aligned(128)));
static Delay gFoldLeft, gFoldRight, gSendLeft, gSendRight;
static int gBusReady;
static float* bus_of(uint32_t index) {
    if (index >= MIX_BUS_EFFECT0 && index < MIX_BUS_EFFECT0 + 4u) return gInput[index - MIX_BUS_EFFECT0];
    return index != 0 && index < MIX_BUSES ? gBus[index] : NULL;
}
static void bus_stage(void) {
    if (!gBusReady) {
        delay_reset(&gFoldLeft, MIX_N), delay_reset(&gFoldRight, MIX_N);
        delay_reset(&gSendLeft, MIX_N), delay_reset(&gSendRight, MIX_N / 2u);
        gBusReady = 1;
    }
    memset(gBus, 0, sizeof(gBus));
    for (int k = 0; k < 4; k++) {
        const MixFxLine* c = &gFx.line[k];
        memset(gInput[k], 0, sizeof(gInput[k]));
        if (!c->on) continue;
        if (!gLine[k].started || gLine[k].epoch != c->epoch) {
            gLine[k].started = 1, gLine[k].epoch = c->epoch, gLine[k].position = 0, gLine[k].reach = c->reach;
            memset(gLine[k].hist_a, 0, sizeof(gLine[k].hist_a)), memset(gLine[k].hist_b, 0, sizeof(gLine[k].hist_b));
        }
        if (gLine[k].reach != c->reach) {
            memset(gLine[k].hist_a, 0, sizeof(gLine[k].hist_a)), memset(gLine[k].hist_b, 0, sizeof(gLine[k].hist_b));
            gLine[k].reach = c->reach;
        }
        if (gLine[k].position + MIX_N > c->length) gLine[k].position = 0;
        get_aligned(gSends[k], c->delay + (uint64_t)gLine[k].position * 4u, MIX_N * 4u);
        if (c->filter & 1u) mix_run_fir(c->fir, c->reach, gLine[k].hist_a, gSends[k], MIX_N);
        memcpy(gInput[k], gSends[k], sizeof(gInput[k]));
        if (c->filter & 2u) mix_run_fir(c->fir, c->reach, gLine[k].hist_b, gInput[k], MIX_N);
    }
    for (int k = 0; k < 4; k++) {
        const MixFxLine* c = &gFx.line[k];
        if (!c->on) continue;
        const uint32_t targets[2] = {c->bus_a, c->bus_b};
        const float volumes[2] = {c->volume_a, c->volume_b};
        for (int t = 0; t < 2; t++) {
            float* dst = bus_of(targets[t]);
            if (!dst || volumes[t] == 0.0f) continue;
            for (uint32_t i = 0; i < MIX_N; i++) dst[i] += gSends[k][i] * volumes[t];
        }
    }
    for (uint32_t b = 1; b < MIX_BUSES; b++) {
        float* dst = bus_of(b);
        if (!dst) continue;
        for (uint32_t i = 0; i < MIX_N; i++) dst[i] += gBuses[b][i];
    }
    static float lateLeft[MIX_N], lateRight[MIX_N], ll[MIX_N], lr[MIX_N];
    delay_process(&gFoldLeft, gBus[MIX_BUS_SURROUND_LEFT], lateLeft, MIX_N);
    delay_process(&gFoldRight, gBus[MIX_BUS_SURROUND_RIGHT], lateRight, MIX_N);
    const float* left = gBus[MIX_BUS_LEFT];
    const float* right = gBus[MIX_BUS_RIGHT];
    const float* center = gBus[MIX_BUS_CENTER];
    const float* inverted = gBus[MIX_BUS_RIGHT_INVERTED];
    const float gain = gFx.gain;
    for (uint32_t i = 0; i < MIX_N; i++) {
        const float l = left[i] + kFold * (kUnit * lateLeft[i] + kMatrix * lateRight[i]) + kCenterGain * center[i];
        const float r = right[i] + kFold * (-kMatrix * lateLeft[i] - kUnit * lateRight[i]) + kCenterGain * center[i] - inverted[i];
        gOut[2 * i] = l * gain, gOut[2 * i + 1] = r * gain;
    }
    delay_process(&gSendLeft, gBus[MIX_BUS_PANNER_SEND_LEFT], ll, MIX_N);
    delay_process(&gSendRight, gBus[MIX_BUS_PANNER_SEND_RIGHT], lr, MIX_N);
    for (uint32_t i = 0; i < MIX_N; i++) {
        gInput[2][i] += kUnit * ll[i] - kMatrix * lr[i];
        gInput[3][i] += -kMatrix * ll[i] + kUnit * lr[i];
    }
    for (int k = 0; k < 4; k++) {
        const MixFxLine* c = &gFx.line[k];
        if (!c->on) continue;
        put_aligned(gInput[k], c->delay + (uint64_t)gLine[k].position * 4u, MIX_N * 4u);
        gLine[k].position += MIX_N;
        if (gLine[k].position + MIX_N > c->length) gLine[k].position = 0;
    }
    put_aligned(gOut, gFx.out, sizeof(gOut));
}

int main(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    (void)a1, (void)a2, (void)a3, (void)a4;
    mix_init();
    spu_write_decrementer(0xffffffffu); /* the stage timers (it does not count until written) */
    for (;;) {
        const uint32_t ea = spu_read_signal1();
        if (ea == 0) break;
        const uint32_t tJob = spu_read_decrementer();
        uint32_t dma = 0, bus = 0;
        gMixTick[0] = gMixTick[1] = gMixTick[2] = gMixTick[3] = gMixTick[4] = 0;
        get_aligned(&gJob, ea, sizeof(gJob));
        gMixFlags = gJob.pad[8];
        uint32_t unresolved = 0;
        if (gJob.entry_size != sizeof(MixEntry)) {
            gJob.status = 2;
        } else {
            memset(gBuses, 0, sizeof(gBuses));
            for (uint32_t done = 0; done < gJob.count;) {
                const uint32_t n = gJob.count - done > BATCH ? BATCH : gJob.count - done;
                const uint64_t at = gJob.entries + (uint64_t)done * sizeof(MixEntry);
                uint32_t td = spu_read_decrementer();
                get_aligned(gEntries, at, n * sizeof(MixEntry));
                dma += td - spu_read_decrementer();
                for (uint32_t i = 0; i < n; i++) {
                    gEntries[i].v.unresolved = 0;
                    mix_render(&gEntries[i], gBuses);
                    unresolved += gEntries[i].v.unresolved;
                }
                td = spu_read_decrementer();
                put_aligned(gEntries, at, n * sizeof(MixEntry));
                dma += td - spu_read_decrementer();
                done += n;
            }
            if (gJob.fx) {
                const uint32_t tb = spu_read_decrementer();
                get_aligned(&gFx, gJob.fx, sizeof(gFx));
                bus_stage();
                bus = tb - spu_read_decrementer();
            } else put_aligned(gBuses, gJob.buses, sizeof(gBuses));
            gJob.status = 1;
        }
        gJob.unresolved = unresolved;
        /* stage times (ticks): source, filters, mixing, oscillator voices, entries DMA, bus stage, the whole job */
        gJob.pad[0] = gMixTick[0], gJob.pad[1] = gMixTick[1], gJob.pad[2] = gMixTick[2], gJob.pad[3] = gMixTick[3];
        gJob.pad[4] = dma, gJob.pad[5] = bus, gJob.pad[7] = gMixTick[4], gJob.pad[6] = tJob - spu_read_decrementer();
        put_aligned(&gJob, ea, sizeof(gJob));
        spu_thread_send_event(SPU_PORT, gJob.count & 0xFFFFFFu, 0);
    }
    spu_thread_exit(0);
    return 0;
}
