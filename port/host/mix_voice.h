/* The game's voices rendered into the mix buses: Nebula's AudioMixer (runtime/src/audio_mixer.cpp) per-voice half, in C
   for the SPU (host/spu/mixer_spu.c) and the PPU (host/audio.c, when no SPU runs it). One subframe is 1/400 s: 120
   samples at the 48 kHz output.

   The PPU copies each playing voice (NebulaVoice, whose pointers the SPU cannot hold) and its mixer state into a
   MixEntry, the SPU renders the entries into the buses and the PPU copies back what the mixer moves (the position, the
   flags, the ramped volumes). Sample data in sound files (.aw, .ast) is not in memory: their addresses are virtual
   (MIX_VBASE, the file's index above it, the byte within), and each entry carries the cache chunks of its file it may
   read this subframe (audio.c loads them from the store ahead of the voice). Everything here is plain sized types, laid
   out the same for the PPU (64-bit pointers) and the SPU (32-bit). */
#ifndef SMG_MIX_VOICE_H
#define SMG_MIX_VOICE_H
#include <stdint.h>

#define MIX_RATE 48000u
#define MIX_SUBFRAMES 400u
/* SPUs the voices are split across (audio.c): each mixes its share into its own buses, the PPU adds them. */
#ifndef MIX_SPUS
#define MIX_SPUS 2
#endif
#define MIX_N 120u            /* output samples a subframe */
#define MIX_AUTHORED 32000u   /* the rate the game's filters and delays were made at */
#define MIX_TAPS 16u
#define MIX_PHASES 128u
#define MIX_MAX_SPAN 1280u    /* source samples a subframe at most (16 per 32 kHz sample) */

/* Virtual sound files: MIX_VBASE + (file << 32) + byte. Above 4 GB, where no PS3 process memory lies. */
#define MIX_VBASE 0x0000010000000000ull
#define MIX_CHUNK_SHIFT 14u
#define MIX_CHUNK (1u << MIX_CHUNK_SHIFT) /* 16 KB */
#define MIX_WINDOW 4u

/* Buses: nebula_game_api.h's NEBULA_AUDIO_BUS_*, then the panner's two rear effect sends. */
enum {
    MIX_BUS_LEFT = 1,
    MIX_BUS_RIGHT = 2,
    MIX_BUS_EFFECT0 = 3,
    MIX_BUS_SURROUND_RIGHT = 7,
    MIX_BUS_SURROUND_LEFT = 8,
    MIX_BUS_RIGHT_INVERTED = 9,
    MIX_BUS_DISCARD = 10,
    MIX_BUS_CENTER = 11,
    MIX_BUS_PANNER_SEND_LEFT = 12,
    MIX_BUS_PANNER_SEND_RIGHT = 13,
    MIX_BUSES = 14,
};

typedef struct MixVoice {
    uint64_t wave, wave_end;            /* effective addresses (or virtual ones) */
    uint64_t win_ea[MIX_WINDOW];        /* the cached chunks of the wave's file this entry may read, 0: none */
    uint32_t win_chunk[MIX_WINDOW];
    uint32_t win_file;
    uint32_t index;                     /* the voice's place in the game's array */
    float rate;
    uint32_t restart, loop_start, end, address, left;
    uint16_t starting, paused, forced_stop, format, oscillator, loop, finished, panner;
    uint8_t fir_taps, iir_on, category, pad0;
    float fir[8], iir[4];
    uint32_t send_bus[6];
    float send_target[6], send_current[6];
    float pan, rear, panner_send, panner_volume, panner_target;
    uint32_t unresolved;                /* out: reads of samples not loaded (silence) */
    uint32_t pad1[2];
} __attribute__((aligned(16))) MixVoice;

/* The mixer's own state of a voice, kept by the PPU between subframes. */
typedef struct MixState {
    double phase, cycle;
    float history[MIX_TAPS];
    float last, noise;
    uint32_t noise_step, noise_seed;
    uint32_t loop_pending;
    uint32_t fir_mode, fir_reach;
    float fir_key[8];
    float fir_w[16];
    float fir_hist[16];
    uint32_t iir_valid;
    float iir_key[4];
    float b0, b1, b2, a1, a2, x1, x2, y1, y2;
    uint32_t pad[3];
} __attribute__((aligned(16))) MixState;

typedef struct MixEntry {
    MixVoice v;
    MixState s;
} __attribute__((aligned(16))) MixEntry;

/* One subframe's work (signal 1 carries its address). */
typedef struct MixJob {
    uint64_t entries;     /* count MixEntry, rendered in place */
    uint64_t buses;       /* out: MIX_BUSES * MIX_N floats */
    uint32_t count;
    uint32_t entry_size;  /* sizeof(MixEntry) as the PPU lays it out: the SPU checks its own */
    uint32_t status;      /* out: 1 done, 2 layouts differ */
    uint32_t unresolved;  /* out */
    uint64_t fx;          /* MixFx: the bus stage is done on the SPU too and the frame's samples written (0: the buses go back) */
    uint32_t pad[22];
} __attribute__((aligned(128))) MixJob;

/* The bus stage on the mixer SPU (audio.c audio_voices_mix did it on the PPU 400 times a second: the effect lines' delays
   and filters, the surround fold, the sends; 144 us a subframe, 58 ms of every second of the PPU, 2026-12-19). The SPU
   keeps the filters' histories, the fold and send delays and each line's place in its delay; the lines' delay memory
   stays in main memory (a subframe's window read before and written after). */
typedef struct MixFxLine {
    uint32_t on, filter, bus_a, bus_b;
    float volume_a, volume_b;
    uint32_t reach, epoch;  /* epoch: changes when the line's delay memory was made anew (the SPU starts over) */
    uint32_t length, pad;   /* the delay's floats: a multiple of MIX_N */
    uint64_t delay;         /* 16-byte aligned */
    float fir[16];
} MixFxLine; /* 112 bytes */
typedef struct MixFx {
    float gain;
    uint32_t pad0;
    uint64_t out;           /* 2 * MIX_N floats (left, right), 16-byte aligned */
    MixFxLine line[4];
    uint32_t pad[12];
} __attribute__((aligned(128))) MixFx; /* 512 bytes */

/* The renderer (mix_voice.c): mix_init once; mix_render adds each entry's voice into buses[bus][i] (bus 0 unused). */
void mix_init(void);
void mix_render(MixEntry* e, float (*buses)[MIX_N]);
/* Reads `bytes` at effective address `ea` (the platform's: SPU DMA, PPU memory). */
void mix_read(uint64_t ea, uint32_t bytes, void* dst);

/* Shared with audio.c's effect lines: weights by delay in output samples for taps at `delays` 32 kHz samples back, and the
   FIR over a block with its history (newest last, `reach` long). */
uint32_t mix_delays_to_weights(const float* coefficients, const double* delays, uint32_t count, float* weights, uint32_t room);
void mix_run_fir(const float* weights, uint32_t reach, float* history, float* samples, uint32_t count);
#endif
