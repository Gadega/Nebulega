/* The voice renderer (mix_voice.h): Nebula's AudioMixer::render_voice and what it calls (runtime/src/audio_mixer.cpp),
   at 48 kHz, with fixed-size state. Built for the SPU (host/spu/mixer_spu.c) and the PPU (host/audio.c). */
#include "mix_voice.h"
#if defined(__SPU__)
#include <spu_intrinsics.h>
#include <stdint.h>
#endif

#include <math.h>
#include <string.h>

#define PI 3.14159265358979323846
static const float kUnit = 32767.0f / 32768.0f;

/* The resampling kernels, by cutoff (a step over one source sample per output takes a lower one): 16 taps, MIX_PHASES
   phases each, Kaiser beta 8. */
static float gKernel[4][MIX_PHASES][MIX_TAPS] __attribute__((aligned(16)));
static float gSine[64], gTriangle[64];
static float gRamp[MIX_N] __attribute__((aligned(16))); /* a send's volume: 0 at the subframe's start, 1 from 65 samples of 32 kHz in */

static double bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 40; ++k) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
    }
    return sum;
}

static void make_kernel(float (*table)[MIX_TAPS], double cutoff, double beta) {
    const double half = MIX_TAPS / 2.0, i0 = bessel_i0(beta);
    for (uint32_t row = 0; row < MIX_PHASES; ++row) {
        const double fraction = (row + 0.5) / MIX_PHASES;
        double w[MIX_TAPS], sum = 0.0;
        for (uint32_t k = 0; k < MIX_TAPS; ++k) {
            const double t = (double)k - (half - 1.0) - fraction;
            const double x = PI * cutoff * t;
            const double sinc = fabs(x) < 1e-12 ? 1.0 : sin(x) / x;
            const double edge = t / half;
            const double window = fabs(edge) < 1.0 ? bessel_i0(beta * sqrt(1.0 - edge * edge)) / i0 : 0.0;
            w[k] = sinc * window;
            sum += w[k];
        }
        for (uint32_t k = 0; k < MIX_TAPS; ++k) table[row][k] = (float)(w[k] / sum);
    }
}

void mix_init(void) {
    make_kernel(gKernel[0], 0.96, 8.0);
    make_kernel(gKernel[1], 0.72, 8.0);
    make_kernel(gKernel[2], 0.48, 8.0);
    make_kernel(gKernel[3], 0.24, 8.0);
    for (int i = 0; i < 64; i++) {
        gSine[i] = (float)sin(2.0 * PI * i / 64.0) * kUnit;
        const int v = i <= 16 ? i : (i <= 48 ? 32 - i : i - 64);
        gTriangle[i] = (float)v / 16.0f * kUnit;
    }
    const double per = (double)(MIX_AUTHORED / MIX_SUBFRAMES) / MIX_N;
    for (uint32_t i = 0; i < MIX_N; i++) {
        double t = (i * per - 1.0) / 64.0;
        gRamp[i] = (float)(t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t);
    }
}

static float pan_gain(float position) { return (float)sin(PI * position / 2.0); }
static float halved(float gain) { return gain < 1.0f / 32768.0f ? 0.0f : gain * 0.5f; }

uint32_t mix_delays_to_weights(const float* coefficients, const double* delays, uint32_t count, float* weights, uint32_t room) {
    const double ratio = (double)MIX_RATE / MIX_AUTHORED;
    double longest = 0.0;
    for (uint32_t k = 0; k < count; ++k)
        if (delays[k] * ratio > longest) longest = delays[k] * ratio;
    uint32_t size = (uint32_t)ceil(longest) + 2u;
    if (size > room) size = room;
    for (uint32_t k = 0; k < size; ++k) weights[k] = 0.0f;
    for (uint32_t k = 0; k < count; ++k) {
        const double at = delays[k] * ratio;
        const uint32_t whole = (uint32_t)at;
        const double fraction = at - whole;
        if (whole + 1u >= size) continue;
        weights[whole] += (float)(coefficients[k] * (1.0 - fraction));
        weights[whole + 1u] += (float)(coefficients[k] * fraction);
    }
    while (size > 1u && weights[size - 1u] == 0.0f) --size;
    return size;
}

void mix_run_fir(const float* weights, uint32_t reach, float* history, float* samples, uint32_t count) {
    float x[64 + 1024];
    if (count > 1024u || reach > 64u) return;
    memcpy(x, history, reach * sizeof(float));
    memcpy(x + reach, samples, count * sizeof(float));
    for (uint32_t n = 0; n < count; ++n) {
        float sum = 0.0f;
        const float* now = x + reach + n;
        for (uint32_t m = 0; m < reach; ++m) sum += weights[m] * now[-(int32_t)m];
        samples[n] = sum;
    }
    memcpy(history, x + count, reach * sizeof(float));
}

#if defined(__SPU__)
#include <spu_mfcio.h>
/* The mixer SPU's time by stage (decrementer ticks; it counts down): the source (read, resample or oscillator), the filters,
   the mixing into the buses; and how many voices were oscillators. mixer_spu.c reports them with each job. */
uint32_t gMixTick[5]; /* [4]: of the source, the reads (read_pcm) */
uint32_t gMixFlags; /* MixJob.pad[8] from the PPU: bit 0 the old resampler (positions in double precision) */
#define MIX_TICK() spu_read_decrementer()
#else
#define MIX_TICK() 0u
#endif

/* ---- the source ------------------------------------------------------------------------------------------------------ */

static float gSource[MIX_TAPS + MIX_MAX_SPAN + MIX_TAPS + 16] __attribute__((aligned(16)));
static int16_t gRaw[1024 + 16] __attribute__((aligned(16)));

/* `count` samples from virtual or effective address `va` into floats; what is not loaded reads as silence. */
static void read_samples(MixVoice* v, uint64_t va, uint32_t count, float* out) {
    while (count > 0) {
        uint32_t take = count > 1024u ? 1024u : count;
        uint64_t ea = va;
        if (va >= MIX_VBASE) {
            const uint32_t file = (uint32_t)((va - MIX_VBASE) >> 32), at = (uint32_t)va;
            const uint32_t chunk = at >> MIX_CHUNK_SHIFT, within = at & (MIX_CHUNK - 1u);
            const uint32_t room = (MIX_CHUNK - within) / 2u;
            if (take > room) take = room;
            ea = 0;
            for (uint32_t k = 0; k < MIX_WINDOW; k++)
                if (v->win_ea[k] && v->win_file == file && v->win_chunk[k] == chunk) ea = v->win_ea[k] + within;
        }
        if (ea == 0) {
            v->unresolved++;
            for (uint32_t k = 0; k < take; k++) out[k] = 0.0f;
        } else {
            mix_read(ea, take * 2u, gRaw);
            for (uint32_t k = 0; k < take; k++) out[k] = gRaw[k] * (1.0f / 32768.0f);
        }
        out += take, va += take * 2u, count -= take;
    }
}

static void fetch(MixVoice* v, float* out, uint32_t samples) {
    if (samples == 0) return;
    const uint64_t available = v->wave_end > v->wave ? v->wave_end - v->wave : 0;
    const uint64_t size = (uint64_t)samples * 2u;
    if (v->wave_end == 0 || v->address > available || size > available - v->address) {
        v->unresolved++;
        for (uint32_t k = 0; k < samples; k++) out[k] = 0.0f;
        return;
    }
    read_samples(v, v->wave + v->address, samples, out);
}

static void restart(MixVoice* v, MixState* s) {
    v->left = v->end - v->restart;
    v->address = v->restart * 2u;
    s->loop_pending = 0;
}

static void read_pcm(MixVoice* v, MixState* s, float* out, uint32_t count) {
    if (v->finished) {
        for (uint32_t k = 0; k < count; k++) out[k] = 0.0f;
        return;
    }
    if (v->starting) restart(v, s);
    int pending = s->loop_pending != 0;
    for (uint32_t loops = 0;; ++loops) {
        if (pending) {
            s->loop_pending = 0;
            if (v->loop == 0 || loops >= 8u) {
                for (uint32_t k = 0; k < count; k++) out[k] = 0.0f;
                v->finished = 1;
                return;
            }
            v->restart = v->loop_start;
            restart(v, s);
        }
        const uint32_t left = v->left;
        if (left < count) {
            fetch(v, out, left);
            out += left;
            count -= left;
            pending = 1;
            continue;
        }
        fetch(v, out, count);
        v->left = left - count;
        if (left == count) s->loop_pending = 1;
        v->address += count * 2u;
        return;
    }
}

static void render_oscillator(MixVoice* v, MixState* s, float* out, float (*buses)[MIX_N]) {
    const double ratio = (double)MIX_RATE / MIX_AUTHORED;
    const double per_authored = (double)v->rate / MIX_AUTHORED;
    const double step = per_authored / ratio;
    double cycle = s->cycle;
#define ADVANCE(by) (cycle += (by), cycle -= floor(cycle))
    switch (v->oscillator) {
    case 0: /* square */
        for (uint32_t i = 0; i < MIX_N; ++i) out[i] = cycle < 0.5 ? 0.5f : -0.5f, ADVANCE(step);
        break;
    case 1: /* sawtooth */
        for (uint32_t i = 0; i < MIX_N; ++i) out[i] = (float)(cycle < 0.5 ? 2.0 * cycle : 2.0 * cycle - 2.0), ADVANCE(step);
        break;
    case 2: { /* square, its rate modulated by the surround-right bus, which it consumes */
        float* m = buses[MIX_BUS_SURROUND_RIGHT];
        for (uint32_t i = 0; i < MIX_N; ++i) {
            out[i] = cycle < 0.5 ? 0.5f : -0.5f;
            const float c = m[i] < -1.0f ? -1.0f : m[i] > 1.0f ? 1.0f : m[i];
            m[i] = 0.0f;
            const double r = per_authored + c * (32767.0 / 131072.0);
            ADVANCE((r > 0.0 ? r : 0.0) / ratio);
        }
        break;
    }
    case 3: /* 25 % pulse */
        for (uint32_t i = 0; i < MIX_N; ++i) out[i] = cycle < 0.25 ? 0.5f : -0.5f, ADVANCE(step);
        break;
    case 4: /* triangle */
    case 7: /* sine */
    case 10:
        for (uint32_t i = 0; i < MIX_N; ++i) {
            const uint32_t k = (uint32_t)(cycle * 64.0) & 63u;
            out[i] = v->oscillator == 4 ? gTriangle[k] : gSine[k];
            ADVANCE(step);
        }
        break;
    case 6: /* constant */
        for (uint32_t i = 0; i < MIX_N; ++i) out[i] = v->rate;
        break;
    case 11:
    case 12: /* noise, held for each 64th of the cycle */
        for (uint32_t i = 0; i < MIX_N; ++i) {
            const uint32_t k = (uint32_t)(cycle * 64.0) & 63u;
            if (k != s->noise_step) {
                s->noise_step = k;
                s->noise_seed ^= s->noise_seed << 13u;
                s->noise_seed ^= s->noise_seed >> 17u;
                s->noise_seed ^= s->noise_seed << 5u;
                s->noise = (float)((int32_t)s->noise_seed / 2147483648.0);
            }
            out[i] = s->noise;
            ADVANCE(step);
        }
        break;
    default:
        for (uint32_t i = 0; i < MIX_N; ++i) out[i] = 0.0f;
        break;
    }
#undef ADVANCE
    s->cycle = cycle;
}

static void render_source(MixVoice* v, MixState* s, float* out, float (*buses)[MIX_N]) {
    if (v->format == 2) { /* NEBULA_AUDIO_OSCILLATOR */
        render_oscillator(v, s, out, buses);
        return;
    }
    if (v->format != 1) { /* not NEBULA_AUDIO_PCM16 */
        for (uint32_t i = 0; i < MIX_N; i++) out[i] = 0.0f;
        return;
    }
    double span = (double)v->rate / MIX_SUBFRAMES;
    if (span > MIX_MAX_SPAN) span = MIX_MAX_SPAN;
    if (span < 0.0) span = 0.0;
    const double end_position = s->phase + span;
    const uint32_t needed = (uint32_t)end_position;
    float* x = gSource;
    memcpy(x, s->history, sizeof(s->history));
#if defined(__SPU__)
    const uint32_t tr = spu_read_decrementer();
    read_pcm(v, s, x + MIX_TAPS, needed);
    gMixTick[4] += tr - spu_read_decrementer();
#else
    read_pcm(v, s, x + MIX_TAPS, needed);
#endif
    for (uint32_t k = 0; k < MIX_TAPS; k++) x[MIX_TAPS + needed + k] = 0.0f; /* the taps' reach past the end */
    const double start = s->phase, step = span / MIX_N;
    const float(*kernel)[MIX_TAPS] = gKernel[step <= 1.04 ? 0 : step <= 1.39 ? 1 : step <= 2.08 ? 2 : 3];
#if defined(__SPU__)
    if (!(gMixFlags & 1u)) {
        /* Positions in fixed point (20 fraction bits: the span is at most 1280 + the taps, under 4096), four outputs a
           step: the double-precision position, its conversions and the row's (several libgcc calls a sample on the SPU,
           which has no double-to-integer instruction) were 90 % of the mixer (Honeyhive 2026-12-29: 1.1 ms of the
           2.5 ms subframe). Rows match the double ones to 2^-20 of a sample over the subframe. */
        const uint32_t stepFx = (uint32_t)(step * 1048576.0 + 0.5);
        vector unsigned int pos = spu_add(spu_splats((uint32_t)(start * 1048576.0)), ((vector unsigned int){0u, stepFx, 2u * stepFx, 3u * stepFx}));
        const vector unsigned int step4 = spu_splats(4u * stepFx);
        static const vector unsigned char kLo = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
        static const vector unsigned char kHi = {8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31};
        static const vector unsigned char kEven = {0, 1, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 24, 25, 26, 27};
        static const vector unsigned char kOdd = {4, 5, 6, 7, 12, 13, 14, 15, 20, 21, 22, 23, 28, 29, 30, 31};
        vector float* o = (vector float*)out;
        for (uint32_t i = 0; i < MIX_N; i += 4) {
            const vector unsigned int whole = spu_rlmask(pos, -20), row = spu_and(spu_rlmask(pos, -13), 127u);
            vector float acc[4];
            for (int l = 0; l < 4; l++) {
                const float* p = x + spu_extract(whole, l);
                const vector float* q = (const vector float*)((uintptr_t)p & ~(uintptr_t)15);
                const int shift = (int)((uintptr_t)p & 15);
                const vector float* wv = (const vector float*)kernel[spu_extract(row, l)];
                const vector float q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3], q4 = q[4];
#define LINE_UP(lo, hi) ((vector float)spu_or(spu_slqwbyte((vector unsigned char)(lo), shift), spu_rlmaskqwbyte((vector unsigned char)(hi), shift - 16)))
                vector float a = spu_mul(LINE_UP(q0, q1), wv[0]);
                a = spu_madd(LINE_UP(q1, q2), wv[1], a);
                a = spu_madd(LINE_UP(q2, q3), wv[2], a);
                acc[l] = spu_madd(LINE_UP(q3, q4), wv[3], a);
#undef LINE_UP
            }
            /* the four sums side by side */
            const vector float t0 = spu_add(spu_shuffle(acc[0], acc[1], kLo), spu_shuffle(acc[0], acc[1], kHi));
            const vector float t1 = spu_add(spu_shuffle(acc[2], acc[3], kLo), spu_shuffle(acc[2], acc[3], kHi));
            o[i / 4u] = spu_add(spu_shuffle(t0, t1, kEven), spu_shuffle(t0, t1, kOdd));
            pos = spu_add(pos, step4);
        }
        s->last = out[MIX_N - 1u];
        s->phase = end_position - needed;
        memcpy(s->history, x + needed, sizeof(s->history));
        return;
    }
#endif
    for (uint32_t i = 0; i < MIX_N; ++i) {
        const double at = start + i * step;
        const uint32_t whole = (uint32_t)at;
        uint32_t row = (uint32_t)((at - whole) * MIX_PHASES);
        if (row >= MIX_PHASES) row = MIX_PHASES - 1u;
        const float* w = kernel[row];
        const float* p = x + whole;
#if defined(__SPU__)
        /* Four taps a step: the source's quadwords at p (any float offset) lined up with one shuffle-free pair of
           shifts, a fused multiply-add against the kernel row (aligned: rows of 16 floats). gSource has 16 floats of
           room past its end, so the quadword after the last tap is always inside it. */
        {
            const vector float* q = (const vector float*)((uintptr_t)p & ~(uintptr_t)15);
            const int shift = (int)((uintptr_t)p & 15);
            const vector float* wv = (const vector float*)w;
            vector float acc = spu_splats(0.0f), lo = q[0];
            for (uint32_t k = 0; k < MIX_TAPS / 4u; k++) {
                const vector float hi = q[k + 1];
                const vector float v = (vector float)spu_or(spu_slqwbyte((vector unsigned char)lo, shift),
                                                            spu_rlmaskqwbyte((vector unsigned char)hi, shift - 16));
                acc = spu_madd(v, wv[k], acc);
                lo = hi;
            }
            out[i] = spu_extract(acc, 0) + spu_extract(acc, 1) + spu_extract(acc, 2) + spu_extract(acc, 3);
        }
#else
        float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
        for (uint32_t k = 0; k < MIX_TAPS; k += 4u) {
            s0 += p[k] * w[k];
            s1 += p[k + 1] * w[k + 1];
            s2 += p[k + 2] * w[k + 2];
            s3 += p[k + 3] * w[k + 3];
        }
        out[i] = s0 + s1 + s2 + s3;
#endif
    }
    s->last = out[MIX_N - 1u];
    s->phase = end_position - needed;
    memcpy(s->history, x + needed, sizeof(s->history));
}

/* ---- filters and sends ----------------------------------------------------------------------------------------------- */

static void apply_fir(MixVoice* v, MixState* s, float* samples) {
    const uint32_t taps = v->fir_taps;
    if (taps == 0) return;
    if (s->fir_mode != taps || memcmp(s->fir_key, v->fir, sizeof(s->fir_key)) != 0 || s->fir_reach == 0) {
        float coefficients[8];
        double delays[8];
        const uint32_t used = taps < 8u ? taps : 8u;
        for (uint32_t k = 0; k < used; ++k) coefficients[k] = v->fir[k], delays[k] = (double)(taps - k);
        const uint32_t reach = mix_delays_to_weights(coefficients, delays, used, s->fir_w, 16u);
        if (reach != s->fir_reach) memset(s->fir_hist, 0, sizeof(s->fir_hist));
        s->fir_reach = reach;
        s->fir_mode = taps;
        memcpy(s->fir_key, v->fir, sizeof(s->fir_key));
    }
    mix_run_fir(s->fir_w, s->fir_reach, s->fir_hist, samples, MIX_N);
}

static void apply_iir(MixVoice* v, MixState* s, float* samples) {
    if (v->iir_on == 0) return;
    const float* key = v->iir;
    if (key[0] == kUnit && key[1] == 0.0f && key[2] == 0.0f && key[3] == 0.0f) return;
    if (!s->iir_valid || memcmp(s->iir_key, key, sizeof(s->iir_key)) != 0) {
        /* z^-1 at 32 kHz = (A + B q) / (B + A q), q = z^-1 at the output rate. */
        const double b0 = key[0], b1 = key[1], a1 = key[2], a2 = key[3];
        const double r = (double)MIX_RATE / MIX_AUTHORED, A = 1.0 - r, B = 1.0 + r;
        const double lead = b0 * B + b1 * A, trail = b0 * A + b1 * B;
        const double n0 = lead * B, n1 = lead * A + trail * B, n2 = trail * A;
        const double d0 = B * B - a1 * A * B - a2 * A * A;
        const double d1 = 2.0 * A * B - a1 * (A * A + B * B) - 2.0 * a2 * A * B;
        const double d2 = A * A - a1 * A * B - a2 * B * B;
        s->b0 = (float)(n0 / d0), s->b1 = (float)(n1 / d0), s->b2 = (float)(n2 / d0);
        s->a1 = (float)(-d1 / d0), s->a2 = (float)(-d2 / d0);
        memcpy(s->iir_key, key, sizeof(s->iir_key));
        s->iir_valid = 1;
    }
    for (uint32_t i = 0; i < MIX_N; ++i) {
        const float x0 = samples[i];
        float y0 = s->b0 * x0 + s->b1 * s->x1 + s->b2 * s->x2 + s->a1 * s->y1 + s->a2 * s->y2;
        if (y0 < -1.0f) y0 = -1.0f;
        if (y0 > kUnit) y0 = kUnit;
        s->x2 = s->x1, s->x1 = x0, s->y2 = s->y1, s->y1 = y0;
        samples[i] = y0;
    }
}

static void ramp_mix(float* destination, const float* source, float start, float delta) {
    if (start == 0.0f && delta == 0.0f) return;
#if defined(__SPU__)
    if ((((uintptr_t)destination | (uintptr_t)source) & 15) == 0) {
        /* Four samples a step (the buses' rows, the voice's samples and the ramp are 16-byte aligned; MIX_N % 4 == 0). */
        vector float* d = (vector float*)destination;
        const vector float* src = (const vector float*)source;
        const vector float* r = (const vector float*)gRamp;
        const vector float vs = spu_splats(start), vd = spu_splats(delta);
        for (uint32_t i = 0; i < MIX_N / 4u; ++i) d[i] = spu_madd(src[i], spu_madd(vd, r[i], vs), d[i]);
        return;
    }
#endif
    for (uint32_t i = 0; i < MIX_N; ++i) destination[i] += source[i] * (start + delta * gRamp[i]);
}

static float* bus_of(float (*buses)[MIX_N], uint32_t bus) { return bus != 0 && bus < MIX_BUSES ? buses[bus] : 0; }

static void mix_sends(MixVoice* v, const float* samples, float (*buses)[MIX_N]) {
    if (v->forced_stop) {
        int silent = 1;
        for (int k = 0; k < 6; k++) {
            v->send_target[k] = halved(v->send_current[k]);
            silent = silent && v->send_current[k] == 0.0f;
        }
        if (silent) v->finished = 1;
    }
    for (int k = 0; k < 6; k++) {
        float* d = bus_of(buses, v->send_bus[k]);
        if (!d) continue;
        ramp_mix(d, samples, v->send_current[k], v->send_target[k] - v->send_current[k]);
        v->send_current[k] = v->send_target[k];
    }
}

static void mix_panner(MixVoice* v, const float* samples, float (*buses)[MIX_N]) {
    if (v->forced_stop) {
        v->panner_target = halved(v->panner_volume);
        if (v->panner_volume == 0.0f) v->finished = 1;
    }
    const float left = pan_gain(1.0f - v->pan), right = pan_gain(v->pan);
    const float front = pan_gain(1.0f - v->rear), back = pan_gain(v->rear);
    const float gains[4] = {left * front, right * front, left * back, right * back};
    static const uint32_t dry[4] = {MIX_BUS_LEFT, MIX_BUS_RIGHT, MIX_BUS_SURROUND_LEFT, MIX_BUS_SURROUND_RIGHT};
    static const uint32_t wet[4] = {MIX_BUS_EFFECT0 + 2, MIX_BUS_EFFECT0 + 3, MIX_BUS_PANNER_SEND_LEFT, MIX_BUS_PANNER_SEND_RIGHT};
    const float current = v->panner_volume, delta = v->panner_target - current, send = v->panner_send;
    for (int i = 0; i < 4; i++) {
        ramp_mix(buses[dry[i]], samples, gains[i] * current, gains[i] * delta);
        ramp_mix(buses[wet[i]], samples, gains[i] * current * send, gains[i] * delta * send);
    }
    v->panner_volume = v->panner_target;
}

void mix_render(MixEntry* e, float (*buses)[MIX_N]) {
    static float out[MIX_N] __attribute__((aligned(16)));
    MixVoice* v = &e->v;
    MixState* s = &e->s;
    const uint32_t t0 = MIX_TICK();
    if (v->starting) {
        s->phase = 0.0;
        memset(s->history, 0, sizeof(s->history));
        s->last = 0.0f;
        s->cycle = 0.0;
        s->loop_pending = 0;
        memset(s->fir_hist, 0, sizeof(s->fir_hist));
        s->x1 = s->x2 = s->y1 = s->y2 = 0.0f;
    }
    if (v->paused) {
        for (uint32_t i = 0; i < MIX_N; i++) out[i] = s->last;
    } else {
        render_source(v, s, out, buses);
    }
    const uint32_t t1 = MIX_TICK();
    apply_fir(v, s, out);
    apply_iir(v, s, out);
    const uint32_t t2 = MIX_TICK();
    if (v->panner) mix_panner(v, out, buses);
    else mix_sends(v, out, buses);
    if (!v->paused) v->starting = 0;
#if defined(__SPU__)
    const uint32_t t3 = MIX_TICK();
    gMixTick[0] += t0 - t1, gMixTick[1] += t1 - t2, gMixTick[2] += t2 - t3, gMixTick[3] += v->format == 2;
#else
    (void)t0, (void)t1, (void)t2;
#endif
}
