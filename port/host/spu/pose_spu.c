/* Clips sampled ahead of time (pose_job.h). For each request: the clip's header and tracks are read from main memory
   through a small cache of 256-byte lines, every joint's nine tracks are brought to the frame (the key search of
   spu_jobs.c animation_packet, with the divisions rounded as the PPU rounds them) and worked out by the same code the
   worker pool's pose job uses (animation_job.h). */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
#include <stdint.h>
#include <nebula_clip.h>
#include "animation_job.h"
#include "pose_job.h"

static inline float fsub(float a, float b) { return spu_extract(spu_roundtf(spu_sub(spu_extend(spu_promote(a, 0)), spu_extend(spu_promote(b, 0)))), 0); }
static float fdiv(float a, float b) {
    volatile double x = spu_extract(spu_extend(spu_promote(a, 0)), 0), y = spu_extract(spu_extend(spu_promote(b, 0)), 0);
    volatile double q = x / y;
    return spu_extract(spu_roundtf(spu_promote((double)q, 0)), 0);
}

#define LINES 192u
#define LINE_BYTES 256u
static unsigned char gLine[LINES][LINE_BYTES] __attribute__((aligned(128)));
static uint32_t gLineAt[LINES];
static const unsigned char* line_of(uint32_t ea) {
    const uint32_t base = ea & ~(LINE_BYTES - 1u), slot = (base / LINE_BYTES) % LINES;
    if (gLineAt[slot] != base + 1u) {
        mfc_get(gLine[slot], base, LINE_BYTES, 0, 0, 0);
        mfc_write_tag_mask(1);
        mfc_read_tag_status_all();
        gLineAt[slot] = base + 1u;
    }
    return gLine[slot] + (ea - base);
}
static void rd(uint32_t ea, void* out, uint32_t bytes) {
    unsigned char* o = (unsigned char*)out;
    while (bytes) {
        const uint32_t room = LINE_BYTES - (ea & (LINE_BYTES - 1u)), n = bytes < room ? bytes : room;
        const unsigned char* p = line_of(ea);
        for (uint32_t i = 0; i < n; i++) o[i] = p[i];
        o += n, ea += n, bytes -= n;
    }
}
static inline float rdf(uint32_t ea) {
    float v;
    if ((ea & (LINE_BYTES - 1u)) <= LINE_BYTES - 4u) __builtin_memcpy(&v, line_of(ea), 4);
    else rd(ea, &v, 4);
    return v;
}
/* The collision models have lines of their own, kept while the models' data is as it was (ray_job.h dataEpoch). */
#define RAY_LINES 320u
static unsigned char gRayLine[RAY_LINES][LINE_BYTES] __attribute__((aligned(128)));
static uint32_t gRayLineAt[RAY_LINES];
static const unsigned char* ray_line_of(uint32_t ea) {
    const uint32_t base = ea & ~(LINE_BYTES - 1u), slot = (base / LINE_BYTES) % RAY_LINES;
    if (gRayLineAt[slot] != base + 1u) {
        mfc_get(gRayLine[slot], base, LINE_BYTES, 0, 0, 0);
        mfc_write_tag_mask(1);
        mfc_read_tag_status_all();
        gRayLineAt[slot] = base + 1u;
    }
    return gRayLine[slot] + (ea - base);
}
static void ray_rd(uint32_t ea, void* out, uint32_t bytes) {
    unsigned char* o = (unsigned char*)out;
    while (bytes) {
        const uint32_t room = LINE_BYTES - (ea & (LINE_BYTES - 1u)), n = bytes < room ? bytes : room;
        const unsigned char* p = ray_line_of(ea);
        for (uint32_t i = 0; i < n; i++) o[i] = p[i];
        o += n, ea += n, bytes -= n;
    }
}
static inline uint32_t ray_rd32(uint32_t ea) {
    uint32_t v;
    if ((ea & (LINE_BYTES - 1u)) <= LINE_BYTES - 4u) __builtin_memcpy(&v, ray_line_of(ea), 4);
    else ray_rd(ea, &v, 4);
    return v;
}
#define rd ray_rd
#define rd32 ray_rd32
#include "ray_walk.h"
#undef rd
#undef rd32
static inline uint32_t bits(float x) { uint32_t u; __builtin_memcpy(&u, &x, 4); return u; }
static inline int regular(float x) { const uint32_t u = bits(x) & 0x7fffffffu; return u < 0x7f800000u && (!u || u >= 0x00800000u); }

/* spu_jobs.c animation_packet, the values read from the clip's file in main memory. */
static int packet(const NebulaClipHeader* clip, uint32_t valuesEa, const NebulaClipTrack* track, float frame, float nearest, float rest, AnimationTrackPacket* p) {
    __builtin_memset(p, 0, sizeof(*p));
    p->a = rest;
    if (!track->count) return 1;
    if (track->at >= clip->value_count) return 0;
    const uint32_t values = valuesEa + track->at * 4u;
    if (track->count == 1) { p->a = rdf(values); return regular(p->a); }
    const uint32_t stride = track->stride, count = track->count;
    if (stride < 1 || stride > 4 || count > (clip->value_count - track->at) / (stride <= 2 ? 1 : stride)) return 0;
    if (stride <= 2) {
        float at = frame;
        if (stride == 2 && frame >= 0) at = (float)((double)at + (double)nearest);
        if (!regular(at) || (stride == 2 && frame >= 0 && at < 0)) return 0;
        if (at < 0) p->a = rdf(values);
        else if (at >= (float)count) p->a = rdf(values + (count - 1) * 4u);
        else p->a = rdf(values + (uint32_t)at * 4u);
        return regular(p->a);
    }
    const uint32_t last = (count - 1) * stride;
    if (frame < rdf(values)) { p->a = rdf(values + 4u); return regular(p->a); }
    if (rdf(values + last * 4u) <= frame) { p->a = rdf(values + (last + 1) * 4u); return regular(p->a); }
    uint32_t span = count, index = 0;
    while (span > 1) {
        const uint32_t half = span >> 1;
        if (frame >= rdf(values + (index + half) * stride * 4u)) index += half, span -= half;
        else span = half;
    }
    if (index + 1 >= count) return 0;
    float v[8];
    rd(values + index * stride * 4u, v, (stride + 3u) * 4u);
    p->delta = fsub(frame, v[0]), p->duration = fsub(v[stride], v[0]), p->t = fdiv(p->delta, p->duration);
    p->a = v[1], p->b = v[stride + 1], p->tan_a = v[stride == 3 ? 2 : 3], p->tan_b = v[stride + 2], p->mode = track->integer_keys ? 2 : 1;
    for (unsigned i = 0; i < 7; i++)
        if (!regular(((float*)p)[i])) return 0;
    return 1;
}

static PoseControl gControl __attribute__((aligned(128)));
static PoseStatus gStatus __attribute__((aligned(128)));
static uint32_t gControlEa, gStatusEa, gRingEa;
static void sync2(void) { mfc_write_tag_mask(4); mfc_read_tag_status_all(); }
static void put_status(void) { mfc_put(&gStatus, gStatusEa, 128, 2, 0, 0); sync2(); }
static uint32_t get_tail(void) { mfc_get(&gControl, gControlEa, 128, 2, 0, 0); sync2(); return gControl.tail; }

static void sample(PoseReq* r) {
    static AnimationPose out[16] __attribute__((aligned(128)));
    NebulaClipHeader clip;
    {   /* what was read of the clips is kept until one of them is given up (pose_job.h clipEpoch) */
        static uint32_t sEpoch;
        if (gControl.clipEpoch != sEpoch) {
            for (uint32_t k = 0; k < LINES; k++) gLineAt[k] = 0;
            sEpoch = gControl.clipEpoch;
        }
    }
    rd(r->clip, &clip, sizeof(clip));
    const uint32_t tracksEa = r->clip + clip.tracks_at, valuesEa = r->clip + clip.values_at;
    for (uint32_t first = 0; first < r->count; first += 16) {
        const uint32_t n = r->count - first < 16 ? r->count - first : 16;
        for (uint32_t i = 0; i < n; i++) {
            NebulaClipTrack tracks[9];
            AnimationInput in;
            rd(tracksEa + (first + i) * 9u * sizeof(NebulaClipTrack), tracks, sizeof(tracks));
            int ok = 1;
            for (unsigned k = 0; k < 9 && ok; k++) ok = packet(&clip, valuesEa, &tracks[k], r->frame, r->nearest, k % 3 == 0 ? 1.0f : 0.0f, &in.track[k]);
            if (ok) worker_animation(&in, &out[i]);
            else __builtin_memset(&out[i], 0, sizeof(out[i])), gStatus.bad++;
        }
        mfc_put(out, r->out + first * sizeof(AnimationPose), n * sizeof(AnimationPose), 2, 0, 0);
        sync2();
        gStatus.joints += n;
    }
}

/* A share of the frame's shadow rays (ray_job.h), as ray_spu.c's main does them. */
static void rays(uint32_t ea) {
    static RayBatch batch __attribute__((aligned(128)));
    static RayJob jobs[16] __attribute__((aligned(128)));
    mfc_get(&batch, ea, sizeof(batch), 2, 0, 0);
    sync2();
    {
        static uint32_t sEpoch;
        if (batch.dataEpoch != sEpoch) {
            for (uint32_t k = 0; k < RAY_LINES; k++) gRayLineAt[k] = 0;
            sEpoch = batch.dataEpoch;
        }
    }
    const uint32_t jobsEa = (uint32_t)batch.jobs;
    for (uint32_t i = 0; i < batch.count; i += 16) {
        const uint32_t n = batch.count - i < 16 ? batch.count - i : 16;
        mfc_get(jobs, jobsEa + i * sizeof(RayJob), n * sizeof(RayJob), 2, 0, 0);
        sync2();
        for (uint32_t k = 0; k < n; k++) ray_walk(&jobs[k]);
        mfc_put(jobs, jobsEa + i * sizeof(RayJob), n * sizeof(RayJob), 2, 0, 0);
        sync2();
    }
    batch.done = batch.ticket;
    mfc_put(&batch, ea, sizeof(batch), 2, 0, 0);
    sync2();
}

int main(uint64_t controlEa, uint64_t statusEa, uint64_t ringEa) {
    static PoseReq reqs[4] __attribute__((aligned(128)));
    uint32_t rayTicket = 0;
    gControlEa = (uint32_t)controlEa, gStatusEa = (uint32_t)statusEa, gRingEa = (uint32_t)ringEa;
    for (;;) {
        uint32_t tail = get_tail();
        if (gControl.quit) break;
        if (gControl.rayTicket != rayTicket) {
            rayTicket = gControl.rayTicket;
            rays(gControl.rayBatch);
            continue;
        }
        if (tail == gStatus.head) {
            int found = 0;
            for (uint32_t spins = 0; spins < 3000 && !found; spins++) {
                for (volatile uint32_t pause = 0; pause < 40; pause++) {}
                tail = get_tail();
                found = tail != gStatus.head || gControl.quit || gControl.rayTicket != rayTicket;
            }
            if (found) continue;
            gStatus.asleep = 1;
            put_status();
            tail = get_tail();
            if (tail == gStatus.head && !gControl.quit && gControl.rayTicket == rayTicket) (void)spu_read_signal1();
            gStatus.asleep = 0;
            put_status();
            continue;
        }
        while (gStatus.head != tail) {
            const uint32_t at = gStatus.head % POSE_RING;
            PoseReq* r = &reqs[0];
            mfc_get(r, gRingEa + at * sizeof(PoseReq), sizeof(PoseReq), 2, 0, 0);
            sync2();
            sample(r);
            r->done = r->ticket;
            mfc_put(r, gRingEa + at * sizeof(PoseReq), sizeof(PoseReq), 2, 0, 0);
            sync2();
            gStatus.head++;
            put_status();
        }
    }
    spu_thread_exit(0);
    return 0;
}
