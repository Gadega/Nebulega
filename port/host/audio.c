/* The game's sound on the PS3 (nebula_game_api.h, "Audio"): Nebula's AudioMixer (runtime/src/audio_mixer.cpp) split
   between an SPU and the PPU, played through a libaudio port.

   - Sound files stay in the store. Their maps (.aw wave groups, .ast streams) are virtual addresses (mix_voice.h
     MIX_VBASE); the game only does arithmetic with them, but for a stream's header, which nebula_ps3_sound_peek reads.
     A cache of 16 KB chunks holds what playing voices read, loaded by a thread of its own from its own handle on the
     store, ahead of each voice (the chunk it is in, the next two, its loop's start).
   - Each subframe (voices_mix, 1/400 s), the playing voices are copied with their mixer state into MixEntries; the SPU
     (host/spu/mixer_spu.c) renders them into the buses, the PPU copies back what moved and runs the bus stage: the four
     effect lines, the surround fold, the output. The PPU renders them itself when no SPU runs.
   - The output thread keeps the port's ring 8 blocks (43 ms) ahead. It is the game's audio clock: when it needs sound it
     runs a tick (nebula_game_sound_frame), which mixes one subframe and ends the frame (voices_frame).
   SoG's ps3_audio.c and ps3_spu_audio.c are the pattern (port thread, SPU thread with a signal and an event queue). */
#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mix_voice.h"
#include "nebula_game_api.h"

#if defined(__PPU__)
#include <audio/audio.h>
#include <lv2/spu.h>
#include <sys/cond.h>
#include <sys/event_queue.h>
#include <sys/mutex.h>
#include <sys/spu.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <unistd.h>
#include "spu/mixer_spu_bin.h" /* generated: smg_mixer_spu[] (build_ps3_host.sh) */
#else
#include <pthread.h>
#include <unistd.h>
#endif

void smg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t smg_now_ns(void);
/* host.c: a store file's place and size, and reads from the sound loader's own handle. */
int smg_store_extent(int32_t file, uint64_t* position, uint64_t* size);
int smg_sound_read(uint64_t position, void* dst, uint32_t size);
const char* smg_store_name(int32_t file);
uint32_t smg_store_count(void);

/* PCM16 waves the importer left little-endian. Its big-endian cook turned every other wave format to the target's order
   but still swapped the disc's PCM16 waves (big-endian already), so their samples are little-endian in the store: the
   HOME Menu's sounds (b69kawa_0.aw). NebulaData/WaveLayout.txt says where each wave lies in its cooked archive
   ("file offset length format samples new_offset new_length", format 3 PCM16): those ranges are swapped as they load. */
typedef struct SwapRange { int32_t file; uint32_t from, to; } SwapRange;
static SwapRange gSwap[64];
static uint32_t gSwapCount;
static int gSwapReady;
static int name_is(const char* a, const char* b) {
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}
static int32_t file_named(const char* name) {
    const uint32_t n = smg_store_count();
    for (uint32_t i = 0; i < n; i++)
        if (name_is(smg_store_name((int32_t)i), name)) return (int32_t)i;
    return -1;
}
static void swap_ranges_load(void) {
    gSwapReady = 1;
    const int32_t layout = file_named("WaveLayout.txt");
    uint64_t position, size;
    if (layout < 0 || !smg_store_extent(layout, &position, &size) || size == 0 || size > (4u << 20)) {
        smg_log("[audio] no WaveLayout.txt: PCM16 waves left as stored\n");
        return;
    }
    char* text = (char*)malloc((size_t)size + 1);
    if (!text) return;
    if (!smg_sound_read(position, text, (uint32_t)size)) { free(text); return; }
    text[size] = 0;
    for (char* line = text; line && *line;) {
        char* next = strchr(line, '\n');
        if (next) *next++ = 0;
        char name[128];
        unsigned long off, len, fmt, samples, at, bytes;
        if (sscanf(line, "%127s %lu %lu %lu %lu %lu %lu", name, &off, &len, &fmt, &samples, &at, &bytes) == 7 && fmt == 3 &&
            gSwapCount < sizeof(gSwap) / sizeof(gSwap[0])) {
            const int32_t file = file_named(name);
            uint64_t wp, ws;
            static int16_t probe[8192];
            const uint32_t n = bytes < sizeof(probe) ? (uint32_t)bytes & ~1u : (uint32_t)sizeof(probe);
            if (file >= 0 && n >= 64 && smg_store_extent(file, &wp, &ws) && at + n <= ws && smg_sound_read(wp + at, probe, n)) {
                /* Only a range that really reads smoother swapped (a store cooked after the importer's fix is not). */
                uint64_t asIs = 0, swapped = 0;
                int prev = 0, prevSwapped = 0;
                for (uint32_t i = 0; i < n / 2; i++) {
                    const uint16_t raw = (uint16_t)probe[i];
                    const int a = (int16_t)raw, b = (int16_t)(uint16_t)((raw >> 8) | (raw << 8));
                    if (i) asIs += (uint64_t)(a > prev ? a - prev : prev - a), swapped += (uint64_t)(b > prevSwapped ? b - prevSwapped : prevSwapped - b);
                    prev = a, prevSwapped = b;
                }
                if (swapped < asIs) {
                    gSwap[gSwapCount].file = file, gSwap[gSwapCount].from = (uint32_t)at, gSwap[gSwapCount].to = (uint32_t)(at + bytes);
                    gSwapCount++;
                }
            }
        }
        line = next;
    }
    free(text);
    smg_log("[audio] %u PCM16 waves stored little-endian: swapped as they load\n", gSwapCount);
}


static const float kUnit = 32767.0f / 32768.0f;

/* What the sound threads are doing, and since when (microseconds; audio_debug, the watchdog's report). */
volatile const char* gOutState = "not started"; /* render_rsx.c's sampler reads both */
static volatile uint64_t gOutSince;
volatile const char* gLoadState = "not started";
static volatile uint64_t gLoadSince;
static volatile uint32_t gTicks;
static const char* volatile gGameAudioStage = "not entered";
static volatile uint32_t gGameAudioA, gGameAudioB, gGameAudioSteps;
/* Game-side sound tick trace: stores only, no logging or timer syscall per op. */
void nebula_ps3_audio_trace(const char* stage, unsigned int a, unsigned int b) {
    gGameAudioStage = stage;
    gGameAudioA = a, gGameAudioB = b;
    gGameAudioSteps++;
}

static int gAudioOff, gSpuOff; /* USRDIR switches (audio_options) */
static uint64_t us_now(void) { return smg_now_ns() / 1000u; }
#define OSTATE(what) (gOutState = (what), gOutSince = us_now())
#define LSTATE(what) (gLoadState = (what), gLoadSince = us_now())
static const float kFold = 26500.0f / 32768.0f;
static const float kMatrix = 18400.0f / 32768.0f;
static const float kCenterGain = 23170.0f / 32768.0f;

/* ---- virtual sound files and the chunk cache --------------------------------------------------------------------- */

#define SLOTS 256u        /* 4 MB (8 MB until 2026-11-27: main memory ran out loading Toy Time; the loader idles most of the time) */
#define HASH 2048u
#define READY 2
#define LOADING 1

static uint8_t* gPool;
static uint32_t gSlotKey[SLOTS];
static volatile uint8_t gSlotState[SLOTS];
static uint32_t gSlotUsed[SLOTS];
static int16_t gHash[HASH];
static int gHashDirty;
static uint32_t gNow; /* subframes */
static uint32_t gLoads, gMisses, gUnresolved, gHeld, gEvictFail;

static uint32_t key_of(uint32_t file, uint32_t chunk) { return (file << 12) | chunk; }
static uint32_t hash_of(uint32_t key) { return (key * 2654435761u) >> 21; }

static void hash_rebuild(void) {
    for (uint32_t i = 0; i < HASH; i++) gHash[i] = -1;
    for (uint32_t s = 0; s < SLOTS; s++) {
        if (gSlotState[s] == 0) continue;
        uint32_t h = hash_of(gSlotKey[s]) & (HASH - 1u);
        while (gHash[h] >= 0) h = (h + 1u) & (HASH - 1u);
        gHash[h] = (int16_t)s;
    }
    gHashDirty = 0;
}

static int hash_find(uint32_t key) {
    if (gHashDirty) hash_rebuild();
    for (uint32_t h = hash_of(key) & (HASH - 1u);; h = (h + 1u) & (HASH - 1u)) {
        const int s = gHash[h];
        if (s < 0) return -1;
        if (gSlotState[s] != 0 && gSlotKey[s] == key) return s;
    }
}

static void hash_add(uint32_t key, int slot) {
    if (gHashDirty) hash_rebuild();
    uint32_t h = hash_of(key) & (HASH - 1u);
    while (gHash[h] >= 0) h = (h + 1u) & (HASH - 1u);
    gHash[h] = (int16_t)slot;
}

/* The loader's queue: slots to fill. */
static uint32_t gQueue[SLOTS];
static volatile uint32_t gQueueHead, gQueueTail;

static void load_slot(uint32_t s) {
    const uint32_t key = gSlotKey[s], file = key >> 12, chunk = key & 4095u;
    uint64_t position, size;
    uint8_t* dst = gPool + (size_t)s * MIX_CHUNK;
    uint32_t got = 0;
    if (smg_store_extent((int32_t)file, &position, &size) && (uint64_t)chunk * MIX_CHUNK < size) {
        const uint64_t rest = size - (uint64_t)chunk * MIX_CHUNK;
        got = rest < MIX_CHUNK ? (uint32_t)rest : MIX_CHUNK;
        if (!smg_sound_read(position + (uint64_t)chunk * MIX_CHUNK, dst, got)) got = 0;
    }
    if (got < MIX_CHUNK) memset(dst + got, 0, MIX_CHUNK - got);
    /* Streams (.ast) keep their samples little-endian in the big-endian store (the importer swaps the header only):
       the mixer reads host order. Their samples start at byte 32, so the pairs line up with the chunk's. */
    const char* name = smg_store_name((int32_t)file);
    const size_t len = strlen(name);
    if (len > 4 && strcmp(name + len - 4, ".ast") == 0)
        for (uint32_t i = 0; i < MIX_CHUNK; i += 2) {
            const uint8_t t = dst[i];
            dst[i] = dst[i + 1], dst[i + 1] = t;
        }
    if (!gSwapReady) swap_ranges_load();
    for (uint32_t r = 0; r < gSwapCount; r++) {
        if (gSwap[r].file != (int32_t)file) continue;
        const uint32_t base = chunk * MIX_CHUNK;
        if (gSwap[r].to <= base || gSwap[r].from >= base + MIX_CHUNK) continue;
        uint32_t from = gSwap[r].from > base ? gSwap[r].from - base : 0;
        const uint32_t to = gSwap[r].to - base < MIX_CHUNK ? gSwap[r].to - base : MIX_CHUNK;
        from &= ~1u;
        for (uint32_t i = from; i + 1 < to; i += 2) {
            const uint8_t t = dst[i];
            dst[i] = dst[i + 1], dst[i + 1] = t;
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    gSlotState[s] = READY;
    gLoads++;
}

#if defined(__PPU__)
static sys_mutex_t gQueueLock;
static sys_cond_t gQueueCond;
static void loader_main(void* arg) {
    (void)arg;
    for (;;) {
        sysMutexLock(gQueueLock, 0);
        LSTATE("idle");
        while (gQueueHead == gQueueTail) sysCondWait(gQueueCond, 0);
        const uint32_t s = gQueue[gQueueHead % SLOTS];
        gQueueHead++;
        sysMutexUnlock(gQueueLock);
        LSTATE("reading the store");
        load_slot(s);
    }
}
static int loader_start(void) {
    sys_mutex_attr_t ma;
    sys_cond_attr_t ca;
    sys_ppu_thread_t thread;
    sysMutexAttrInitialize(ma);
    sysCondAttrInitialize(ca);
    if (sysMutexCreate(&gQueueLock, &ma) != 0 || sysCondCreate(&gQueueCond, gQueueLock, &ca) != 0) return 0;
    /* Above the output thread: a late chunk is a gap in the sound. */
    return sysThreadCreate(&thread, loader_main, NULL, 800, 64 * 1024, 0, (char*)"smg-sound-load") == 0;
}
static void queue_load(uint32_t s) {
    sysMutexLock(gQueueLock, 0);
    gQueue[gQueueTail % SLOTS] = s;
    gQueueTail++;
    sysCondSignal(gQueueCond);
    sysMutexUnlock(gQueueLock);
}
#else
static int loader_start(void) { return 1; }
static void queue_load(uint32_t s) { load_slot(s); } /* the harness: at once */
#endif

/* The chunk's slot when it is loaded (-1 otherwise); asks for it when it is not there. Audio thread only. */
static int chunk_request(uint32_t file, uint32_t chunk) {
    if (chunk >= 4096u || file >= (1u << 20) || !gPool) return -1;
    const uint32_t key = key_of(file, chunk);
    int s = hash_find(key);
    if (s >= 0) {
        gSlotUsed[s] = gNow;
        return gSlotState[s] == READY ? s : -1;
    }
    gMisses++;
    /* A free slot, else the ready one longest unused (not one a voice read in the last subframes). */
    int victim = -1;
    uint32_t oldest = 0;
    for (uint32_t k = 0; k < SLOTS; k++) {
        if (gSlotState[k] == 0) {
            victim = (int)k;
            break;
        }
        if (gSlotState[k] == READY && gNow - gSlotUsed[k] > 4u && (victim < 0 || gNow - gSlotUsed[k] > oldest))
            victim = (int)k, oldest = gNow - gSlotUsed[k];
    }
    if (victim < 0) {
        gEvictFail++;
        return -1;
    }
    if (gSlotState[victim] != 0) gHashDirty = 1;
    gSlotKey[victim] = key;
    gSlotState[victim] = LOADING;
    gSlotUsed[victim] = gNow;
    if (!gHashDirty) hash_add(key, victim);
    queue_load((uint32_t)victim);
    return gSlotState[victim] == READY ? victim : -1;
}

static uint64_t slot_ea(int s) { return (uint64_t)(uintptr_t)(gPool + (size_t)s * MIX_CHUNK); }

const void* audio_virtual_file(int32_t file) { return (const void*)(uintptr_t)(MIX_VBASE + ((uint64_t)(uint32_t)file << 32)); }

/* Stream headers kept (2026-12-29): a stream's start read its header from the disk, 4 bytes on the game thread
   (StreamSound::prepareStream) and 32 for the player (StreamPlayer::prepare), each a seek behind the sound loader's
   reads: 33 ms of the game thread when Honeyhive's music started (lab147 [sprof]). A thread started with the store
   (smg_stream_headers_warm) reads the first PEEK_BYTES of every .ast once; a peek inside them is a copy. Only that thread
   adds entries (each written before the count grows); a peek it has not reached yet reads the disk as before.
   opt peekcacheoff 1: every peek from the disk. */
#define PEEK_BYTES 32u
#define PEEK_MAX 1024u
typedef struct PeekEntry { int32_t file; uint8_t bytes[PEEK_BYTES]; } PeekEntry;
static PeekEntry gPeek[PEEK_MAX];
static volatile uint32_t gPeekCount;
static uint32_t gPeekHits, gPeekMisses;
int gPeekCacheOff;
static const uint8_t* peek_find(int32_t file) {
    const uint32_t n = gPeekCount;
    __sync_synchronize();
    for (uint32_t i = 0; i < n; i++)
        if (gPeek[i].file == file) return gPeek[i].bytes;
    return NULL;
}
static void peek_warm_main(void* arg) {
    (void)arg;
    const uint32_t n = smg_store_count();
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n && gPeekCount < PEEK_MAX; i++) {
        const char* nm = smg_store_name((int32_t)i);
        const size_t len = strlen(nm);
        if (len <= 4 || strcmp(nm + len - 4, ".ast") != 0) continue;
        uint64_t position, total;
        if (!smg_store_extent((int32_t)i, &position, &total) || total < PEEK_BYTES) continue;
        PeekEntry* e = &gPeek[gPeekCount];
        e->file = (int32_t)i;
        if (!smg_sound_read(position, e->bytes, PEEK_BYTES)) continue;
        __sync_synchronize();
        gPeekCount++;
        kept++;
    }
    smg_log("[audio] %u stream headers kept (peeks no longer read the disk)\n", kept);
#if defined(__PPU__)
    sysThreadExit(0);
#endif
}
void smg_stream_headers_warm(void) {
#if defined(__PPU__)
    static sys_ppu_thread_t t;
    sysThreadCreate(&t, peek_warm_main, NULL, 1500, 64 * 1024, 0, (char*)"smg-peekwarm");
#endif
}

/* The game's reads of a sound file's header (StreamPlayer, StreamSound). */
void nebula_ps3_sound_peek(const void* data, void* dst, uint32_t size) {
    const uint64_t va = (uint64_t)(uintptr_t)data;
    if (va < MIX_VBASE) {
        memcpy(dst, data, size);
        return;
    }
    uint64_t position, total;
    const uint32_t file = (uint32_t)((va - MIX_VBASE) >> 32), at = (uint32_t)va;
    if (!gPeekCacheOff && at + size <= PEEK_BYTES) {
        const uint8_t* kept = peek_find((int32_t)file);
        if (kept) {
            memcpy(dst, kept + at, size);
            gPeekHits++;
            return;
        }
        gPeekMisses++;
    }
    memset(dst, 0, size);
    if (smg_store_extent((int32_t)file, &position, &total) && at < total) {
        if (size > total - at) size = (uint32_t)(total - at);
        smg_sound_read(position + at, dst, size);
    }
}

/* PPU reads (the PPU renderer). */
#if defined(__PPU__)
static int gSpuReady;
#endif
void mix_read(uint64_t ea, uint32_t bytes, void* dst) { memcpy(dst, (const void*)(uintptr_t)ea, bytes); }

/* ---- the voices ----------------------------------------------------------------------------------------------------- */

#define MAX_ENTRIES 256u
static NebulaVoice* gVoices;
static uint32_t gVoiceCount;
static const NebulaEffectLine* gEffects;
static MixState* gStates;
static uint8_t* gHold;
static MixEntry* gStage;
static uint16_t gStageIndex[MAX_ENTRIES];
static float (*gSpuBuses)[MIX_N];
static MixJob* gJob; /* MIX_SPUS of them */
static float (*gPartBuses)[MIX_BUSES][MIX_N]; /* each mixer SPU's buses */

void audio_voices_setup(NebulaVoice* voices, uint32_t count, const NebulaEffectLine* effects) {
    if (gAudioOff) return;
    gVoices = voices, gVoiceCount = count, gEffects = effects;
    free(gStates);
    free(gHold);
    gStates = (MixState*)memalign(128, sizeof(MixState) * count);
    gHold = (uint8_t*)calloc(count, 1);
    if (gStates) memset(gStates, 0, sizeof(MixState) * count);
    for (uint32_t i = 0; gStates && i < count; i++) gStates[i].noise_seed = 0x9E3779B9u;
    if (!gStage) gStage = (MixEntry*)memalign(128, sizeof(MixEntry) * MAX_ENTRIES);
    if (!gSpuBuses) gSpuBuses = (float(*)[MIX_N])memalign(128, sizeof(float) * MIX_BUSES * MIX_N);
    if (!gJob) gJob = (MixJob*)memalign(128, sizeof(MixJob) * MIX_SPUS);
    if (!gPartBuses) gPartBuses = (float(*)[MIX_BUSES][MIX_N])memalign(128, sizeof(float) * MIX_BUSES * MIX_N * MIX_SPUS);
    smg_log("[audio] %u voices, %u KB of mixer state\n", count, (unsigned)(sizeof(MixState) * count >> 10));
}

/* The chunks a virtual voice may read this subframe, asked for (and the two after, read ahead). 0 when its first is not
   loaded. */
static int window(MixVoice* m, const NebulaVoice* v) {
    if (m->wave < MIX_VBASE || m->format != 1) return 1;
    const uint32_t file = (uint32_t)((m->wave - MIX_VBASE) >> 32);
    const uint32_t base = (uint32_t)m->wave;
    const uint32_t at = base + (v->starting ? v->restart * 2u : v->address);
    const uint32_t c0 = at >> MIX_CHUNK_SHIFT;
    uint32_t want[MIX_WINDOW] = {c0, c0 + 1u, c0, c0};
    if (v->loop) {
        const uint32_t cl = (base + v->loop_start * 2u) >> MIX_CHUNK_SHIFT;
        want[2] = cl, want[3] = cl + 1u;
    }
    const uint32_t end = (uint32_t)(m->wave_end - MIX_VBASE); /* the end's byte within the file (the same file) */
    m->win_file = file;
    int first = 0;
    for (uint32_t k = 0; k < MIX_WINDOW; k++) {
        m->win_ea[k] = 0, m->win_chunk[k] = want[k];
        if ((uint64_t)want[k] * MIX_CHUNK >= end) continue;
        const int s = chunk_request(file, want[k]);
        if (s >= 0) m->win_ea[k] = slot_ea(s);
        if (k == 0) first = s >= 0;
    }
    for (uint32_t ahead = 2; ahead <= 3; ahead++)
        if ((uint64_t)(c0 + ahead) * MIX_CHUNK < end) chunk_request(file, c0 + ahead);
    return first;
}

/* The Settings menu's volumes (debug.c): the whole output, music, and every other sound; 0 to 1. A voice's sends are
   scaled as it is staged and scaled back as it is unstaged, so the game's own levels are kept. */
float gVolMaster = 1.0f, gVolMusic = 1.0f, gVolEffects = 1.0f;
static float gStageGain[MAX_ENTRIES];
static float category_gain(uint32_t category) {
    const float g = category == NEBULA_SOUND_MUSIC ? gVolMusic : gVolEffects;
    return g < 1e-4f ? 1e-4f : g;
}
static void stage(MixEntry* e, const NebulaVoice* v, uint32_t index) {
    MixVoice* m = &e->v;
    m->wave = (uint64_t)(uintptr_t)v->wave, m->wave_end = (uint64_t)(uintptr_t)v->wave_end;
    m->index = index;
    m->rate = v->rate;
    m->restart = v->restart, m->loop_start = v->loop_start, m->end = v->end, m->address = v->address, m->left = v->left;
    m->starting = v->starting, m->paused = v->paused, m->forced_stop = v->forced_stop, m->format = v->format;
    m->oscillator = v->oscillator, m->loop = v->loop, m->finished = v->finished, m->panner = v->panner;
    m->fir_taps = v->fir_taps, m->iir_on = v->iir_on, m->category = v->category;
    memcpy(m->fir, v->fir, sizeof(m->fir));
    memcpy(m->iir, v->iir, sizeof(m->iir));
    for (int k = 0; k < 6; k++) {
        m->send_bus[k] = v->sends[k].bus;
        m->send_target[k] = v->sends[k].target;
        m->send_current[k] = v->sends[k].current;
    }
    m->pan = v->pan, m->rear = v->rear, m->panner_send = v->panner_send;
    m->panner_volume = v->panner_volume, m->panner_target = v->panner_target;
    m->unresolved = 0;
    {
        const float g = category_gain(v->category);
        gStageGain[e - gStage] = g;
        if (g != 1.0f) {
            for (int k = 0; k < 6; k++) m->send_target[k] *= g, m->send_current[k] *= g;
            m->panner_volume *= g, m->panner_target *= g; /* the panner's dry level (most voices) */
        }
    }
    e->s = gStates[index];
}

static void unstage(const MixEntry* e, NebulaVoice* v) {
    const MixVoice* m = &e->v;
    v->restart = m->restart, v->address = m->address, v->left = m->left;
    v->starting = m->starting, v->finished = m->finished;
    const float inv = 1.0f / gStageGain[e - gStage];
    for (int k = 0; k < 6; k++) v->sends[k].target = m->send_target[k] * inv, v->sends[k].current = m->send_current[k] * inv;
    v->panner_volume = m->panner_volume * inv, v->panner_target = m->panner_target * inv;
    gStates[m->index] = e->s;
    gUnresolved += m->unresolved;
}

/* ---- the SPU ------------------------------------------------------------------------------------------------------- */

#if defined(__PPU__)
#define SPU_PORT 13
static sysSpuImage gImage;
static uint64_t gProduceNs, gSpuAllNs, gProduceSince; /* the output thread awake; of that, waiting for the mixer SPU */
static uint32_t gProduceWakes;
int gMixSpuLimit = 1; /* SPUs the mixer asks for (spu_jobs.c counts them out of the pool) */
static sys_spu_thread_t gSpuThread[MIX_SPUS];
static int gSpuThreads;
static sys_spu_group_t gSpuGroup;
static sys_event_queue_t gSpuQueue;
static uint64_t gSpuNs, gSpuMaxNs;
static uint32_t gSpuRuns;

static int spu_fail(const char* step, int r) {
    smg_log("[audio] SPU mixer: %s failed (0x%08x); the PPU mixes\n", step, (unsigned)r);
    return 0;
}

static int spu_start(void) {
    static const char groupName[] = "smg-audio", threadName[] = "smg-mixer";
    sysSpuThreadGroupAttribute groupAttr;
    sysSpuThreadAttribute threadAttr;
    sysSpuThreadArgument args;
    sys_event_queue_attr_t queueAttr = {SYS_EVENT_QUEUE_FIFO, SYS_EVENT_QUEUE_PPU, "smgmixq"};
    s32 r;
    (void)sysSpuInitialize(6, 0); /* an error only means it was done already */
    if ((r = sysSpuImageImport(&gImage, smg_mixer_spu, 0)) != 0) return spu_fail("image import", r);
    if ((r = sysEventQueueCreate(&gSpuQueue, &queueAttr, SYS_EVENT_QUEUE_KEY_LOCAL, 4 * MIX_SPUS)) != 0) return spu_fail("event queue", r);
    /* The voices split across MIX_SPUS SPUs (one group, all running at once); fewer when lv2 refuses a group that big. */
    /* One SPU by default since 2026-12-19 (the other went to the shadow rays, ray_async.c); USRDIR/mix2 gives it both. */
    { FILE* two = fopen("/dev_hdd0/game/SMGP00001/USRDIR/mix2", "rb"); if (two) fclose(two), gMixSpuLimit = MIX_SPUS; }
    for (int n = gMixSpuLimit; n >= 1; n--) {
        memset(&groupAttr, 0, sizeof(groupAttr));
        groupAttr.nsize = sizeof(groupName);
        groupAttr.name = groupName;
        if ((r = sysSpuThreadGroupCreate(&gSpuGroup, n, 100, &groupAttr)) != 0) continue;
        int ok = 1;
        for (int i = 0; i < n && ok; i++) {
            memset(&threadAttr, 0, sizeof(threadAttr));
            threadAttr.name = threadName;
            threadAttr.nsize = sizeof(threadName);
            threadAttr.option = SPU_THREAD_ATTR_NONE;
            memset(&args, 0, sizeof(args));
            ok = sysSpuThreadInitialize(&gSpuThread[i], gSpuGroup, i, &gImage, &threadAttr, &args) == 0 &&
                 sysSpuThreadSetConfiguration(gSpuThread[i], SPU_SIGNAL1_OVERWRITE | SPU_SIGNAL2_OVERWRITE) == 0 &&
                 sysSpuThreadConnectEvent(gSpuThread[i], gSpuQueue, SPU_THREAD_EVENT_USER, SPU_PORT) == 0;
        }
        if (!ok || sysSpuThreadGroupStart(gSpuGroup) != 0) {
            sysSpuThreadGroupDestroy(gSpuGroup);
            continue;
        }
        gSpuThreads = n;
        smg_log("[audio] SPU mixer running on %d SPUs\n", n);
        return 1;
    }
    return spu_fail("group create", r);
}

/* One subframe on the SPUs: the playing voices split in even shares, one to each mixer SPU, each into its own buses,
   added here; 0 when they did not answer (the PPU mixes from then on). The same mix as one SPU's, sooner: a voice's
   reads wait on memory, so the SPUs' waits overlap. */
int gMixDouble; /* opt mixdouble 1: the SPU resampler's positions in double precision again (before 2026-12-29) */
static uint64_t gSpuStage[8]; /* the SPU's own stage times, summed (mixer_spu.c: decrementer ticks, 79.8 MHz) */
static uint32_t gSpuStageMax;
static int spu_run(uint32_t count, MixFx* fx) {
    sys_event_t event;
    const uint64_t t0 = smg_now_ns();
    uint32_t parts = (count + 3u) / 4u; /* at least four voices a share */
    if (parts > (uint32_t)gSpuThreads) parts = (uint32_t)gSpuThreads;
    if (parts == 0) parts = 1;
    uint32_t at = 0;
    for (uint32_t i = 0; i < parts; i++) {
        const uint32_t take = (count - at) / (parts - i);
        MixJob* j = &gJob[i];
        memset(j, 0, sizeof(*j));
        j->entries = (uint64_t)(uintptr_t)(gStage + at);
        j->buses = (uint64_t)(uintptr_t)(parts == 1 ? gSpuBuses : gPartBuses[i]);
        j->count = take;
        j->fx = parts == 1 ? (uint64_t)(uintptr_t)fx : 0;
        j->entry_size = sizeof(MixEntry);
        j->pad[8] = gMixDouble ? 1u : 0u; /* opt mixdouble: the old resampler */
        at += take;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < parts; i++)
        if (sysSpuThreadWriteSignal(gSpuThread[i], 0, (u32)(uintptr_t)&gJob[i]) != 0) return spu_fail("signal", 0);
    OSTATE("waiting for the SPU");
    for (uint32_t i = 0; i < parts; i++)
        if (sysEventQueueReceive(gSpuQueue, &event, 200000) != 0) return spu_fail("run (no answer in 200 ms)", 0);
    OSTATE("mixing (PPU part)");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < parts; i++)
        if (gJob[i].status != 1) return spu_fail("layout check", (int)gJob[i].status);
    if (parts > 1) {
        float* dst = &gSpuBuses[0][0];
        const float* a = &gPartBuses[0][0][0];
        for (uint32_t k = 0; k < MIX_BUSES * MIX_N; k++) dst[k] = a[k];
        for (uint32_t i = 1; i < parts; i++) {
            const float* b = &gPartBuses[i][0][0];
            for (uint32_t k = 0; k < MIX_BUSES * MIX_N; k++) dst[k] += b[k];
        }
    }
    for (uint32_t i = 0; i < parts; i++) {
        for (int k = 0; k < 8; k++) gSpuStage[k] += gJob[i].pad[k];
        if (gJob[i].pad[6] > gSpuStageMax) gSpuStageMax = gJob[i].pad[6];
    }
    const uint64_t spent = smg_now_ns() - t0;
    gSpuNs += spent, gSpuRuns++, gSpuAllNs += spent;
    if (spent > gSpuMaxNs) gSpuMaxNs = spent;
    return 1;
}
#endif

/* ---- the bus stage: effect lines, surround fold, output ------------------------------------------------------------ */

typedef struct Delay {
    float ring[2 * MIX_N + 1024];
    uint32_t size, delay, read;
} Delay;

static void delay_reset(Delay* d, uint32_t delay) {
    memset(d, 0, sizeof(*d));
    d->delay = delay, d->size = delay + 1024u;
}

static void delay_process(Delay* d, const float* in, float* out, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = d->ring[(d->read + i) % d->size];
        d->ring[(d->read + d->delay + i) % d->size] = in[i];
    }
    d->read = (d->read + n) % d->size;
}

typedef struct Effect {
    uint32_t epoch; /* counts the times the delay memory was made anew (the mixer SPU starts the line over) */
    uint32_t generation, subframes, valid;
    float* delay;
    uint32_t length, position;
    float hist_a[64], hist_b[64];
    float fir[16];
    uint32_t reach;
    float fir_key[8];
    int fir_set;
    float input[MIX_N];
} Effect;

static Effect gFx[4];
static Delay gFoldLeft, gFoldRight, gSendLeft, gSendRight;
static float gBus[MIX_BUSES][MIX_N];
static int gStageReady;

/* The frame being built (voices_frame hands it over), interleaved left, right. */
static float gFrame[2 * MIX_N * 16] __attribute__((aligned(128)));
static uint32_t gFrameSamples;

static float* bus_of(uint32_t index) {
    if (index >= MIX_BUS_EFFECT0 && index < MIX_BUS_EFFECT0 + 4u) return gFx[index - MIX_BUS_EFFECT0].input;
    return index != 0 && index < MIX_BUSES ? gBus[index] : NULL;
}

int gBusPpu; /* debug: opt busppu 1 (the bus stage on the PPU, as before) */
static MixFx* gFxJob;
static float gFrameSpare[2 * MIX_N] __attribute__((aligned(128)));
/* The lines for the mixer SPU (mix_voice.h MixFx): their delay memory and filter weights kept as effects_begin keeps them. */
static MixFx* effects_for_spu(float gain, float* out) {
    if (!gFxJob) gFxJob = (MixFx*)memalign(128, sizeof(MixFx));
    if (!gFxJob) return NULL;
    memset(gFxJob, 0, sizeof(*gFxJob));
    gFxJob->gain = gain, gFxJob->out = (uint64_t)(uintptr_t)out;
    for (int line = 0; line < 4 && gEffects; line++) {
        Effect* e = &gFx[line];
        const NebulaEffectLine* c = &gEffects[line];
        if (!e->valid || c->generation != e->generation || c->subframes != e->subframes) {
            e->valid = 1;
            e->generation = c->generation, e->subframes = c->subframes;
            free(e->delay);
            e->length = c->subframes * MIX_N;
            if (e->length == 0) e->length = MIX_N;
            e->delay = (float*)memalign(128, ((size_t)e->length * sizeof(float) + 127u) & ~(size_t)127u);
            if (e->delay) memset(e->delay, 0, (size_t)e->length * sizeof(float));
            e->position = 0;
            e->epoch++;
            memset(e->hist_a, 0, sizeof(e->hist_a));
            memset(e->hist_b, 0, sizeof(e->hist_b));
        }
        if (c->filter == 0 || c->subframes == 0 || !e->delay) continue;
        if (!e->fir_set || memcmp(e->fir_key, c->fir, sizeof(e->fir_key)) != 0) {
            double delays[8];
            for (int k = 0; k < 8; k++) delays[k] = 8.0 - k;
            e->reach = mix_delays_to_weights(c->fir, delays, 8, e->fir, 16);
            memcpy(e->fir_key, c->fir, sizeof(e->fir_key));
            e->fir_set = 1;
        }
        MixFxLine* l = &gFxJob->line[line];
        l->on = 1, l->filter = c->filter, l->bus_a = c->bus_a, l->bus_b = c->bus_b, l->volume_a = c->volume_a, l->volume_b = c->volume_b;
        l->reach = e->reach, l->epoch = e->epoch, l->length = e->length, l->delay = (uint64_t)(uintptr_t)e->delay;
        memcpy(l->fir, e->fir, sizeof(l->fir));
    }
    return gFxJob;
}

static void effects_begin(void) {
    static float sends[4][MIX_N];
    for (int line = 0; line < 4; line++) {
        Effect* e = &gFx[line];
        memset(e->input, 0, sizeof(e->input));
        if (!gEffects) continue;
        const NebulaEffectLine* c = &gEffects[line];
        if (!e->valid || c->generation != e->generation || c->subframes != e->subframes) {
            e->valid = 1;
            e->generation = c->generation, e->subframes = c->subframes;
            free(e->delay);
            e->length = c->subframes * MIX_N;
            if (e->length == 0) e->length = 1;
            e->delay = (float*)memalign(128, ((size_t)e->length * sizeof(float) + 127u) & ~(size_t)127u);
            if (e->delay) memset(e->delay, 0, (size_t)e->length * sizeof(float));
            e->position = 0;
            e->epoch++;
            memset(e->hist_a, 0, sizeof(e->hist_a));
            memset(e->hist_b, 0, sizeof(e->hist_b));
        }
        if (c->filter == 0 || c->subframes == 0 || !e->delay) continue;
        if (!e->fir_set || memcmp(e->fir_key, c->fir, sizeof(e->fir_key)) != 0) {
            double delays[8];
            for (int k = 0; k < 8; k++) delays[k] = 8.0 - k;
            const uint32_t reach = mix_delays_to_weights(c->fir, delays, 8, e->fir, 16);
            if (reach != e->reach) memset(e->hist_a, 0, sizeof(e->hist_a)), memset(e->hist_b, 0, sizeof(e->hist_b));
            e->reach = reach;
            memcpy(e->fir_key, c->fir, sizeof(e->fir_key));
            e->fir_set = 1;
        }
        float* d = sends[line];
        for (uint32_t i = 0; i < MIX_N; i++) d[i] = e->delay[(e->position + i) % e->length];
        if (c->filter & 1u) mix_run_fir(e->fir, e->reach, e->hist_a, d, MIX_N);
        memcpy(e->input, d, sizeof(e->input));
        if (c->filter & 2u) mix_run_fir(e->fir, e->reach, e->hist_b, e->input, MIX_N);
    }
    for (int line = 0; line < 4 && gEffects; line++) {
        const NebulaEffectLine* c = &gEffects[line];
        if (c->filter == 0 || c->subframes == 0) continue;
        const uint32_t targets[2] = {c->bus_a, c->bus_b};
        const float volumes[2] = {c->volume_a, c->volume_b};
        for (int k = 0; k < 2; k++) {
            float* dst = bus_of(targets[k]);
            if (!dst || volumes[k] == 0.0f) continue;
            for (uint32_t i = 0; i < MIX_N; i++) dst[i] += sends[line][i] * volumes[k];
        }
    }
}

static void effects_end(void) {
    float ll[MIX_N], lr[MIX_N];
    delay_process(&gSendLeft, gBus[MIX_BUS_PANNER_SEND_LEFT], ll, MIX_N);
    delay_process(&gSendRight, gBus[MIX_BUS_PANNER_SEND_RIGHT], lr, MIX_N);
    for (uint32_t i = 0; i < MIX_N; i++) {
        gFx[2].input[i] += kUnit * ll[i] - kMatrix * lr[i];
        gFx[3].input[i] += -kMatrix * ll[i] + kUnit * lr[i];
    }
    for (int line = 0; line < 4 && gEffects; line++) {
        Effect* e = &gFx[line];
        const NebulaEffectLine* c = &gEffects[line];
        if (c->filter == 0 || c->subframes == 0 || !e->delay) continue;
        for (uint32_t i = 0; i < MIX_N; i++) e->delay[(e->position + i) % e->length] = e->input[i];
        e->position = (e->position + MIX_N) % e->length;
    }
}

static uint64_t gMixNs;
static uint32_t gMixes, gVoicesMixed, gMostVoices;

void audio_voices_mix(float gain, uint32_t used) {
    if (gAudioOff || !gVoices || !gStates || !gStage) return;
    OSTATE("preparing voices");
    const uint64_t t0 = smg_now_ns();
    if (!gStageReady) {
        delay_reset(&gFoldLeft, MIX_N), delay_reset(&gFoldRight, MIX_N);
        delay_reset(&gSendLeft, MIX_N), delay_reset(&gSendRight, MIX_N / 2u);
        gStageReady = 1;
    }
    gNow++;
    /* The playing voices. A starting voice whose first chunk is not loaded holds (with every voice starting this
       subframe, so a stream's channels stay together), at most 40 subframes. */
    const uint32_t mixed = used < gVoiceCount ? used : gVoiceCount;
    uint32_t count = 0;
    int hold = 0;
    for (uint32_t i = 0; i < mixed && count < MAX_ENTRIES; i++) {
        NebulaVoice* v = &gVoices[i];
        if (!v->active || v->finished) continue;
        MixEntry* e = &gStage[count];
        stage(e, v, i);
        if (v->starting) {
            /* SMG_VOICELOG (harness): each voice's start, its source and where its samples are. */
            static int sLog = -1;
            if (sLog < 0) sLog = getenv("SMG_VOICELOG") != NULL;
            if (sLog) {
                const uint64_t w = (uint64_t)(uintptr_t)v->wave;
                smg_log("[voice] %u start: format %u osc %u rate %.0f category %u named %u loop %u end %u %s %s\n", i, v->format, v->oscillator,
                        (double)v->rate, v->category, v->named, v->loop, v->end, w >= MIX_VBASE ? "file" : "memory",
                        w >= MIX_VBASE ? smg_store_name((int32_t)((w - MIX_VBASE) >> 32)) : "");
            }
        }
        if (!window(&e->v, v) && v->starting && gHold[i] < 40) hold = 1;
        gStageIndex[count++] = (uint16_t)i;
    }
    for (uint32_t k = 0; k < count; k++) {
        MixEntry* e = &gStage[k];
        const uint32_t i = gStageIndex[k];
        if (hold && e->v.starting) e->v.paused = 1, gHold[i]++, gHeld++;
        else if (!e->v.starting) gHold[i] = 0;
    }
    OSTATE("mixing voices");
    /* The voices into the buses. */
    int done = 0, busDone = 0;
#if defined(__PPU__)
    if (gSpuReady && gSpuThreads == 1 && !gBusPpu) {
        /* The one mixer SPU does the bus stage too and writes the subframe's samples (also with no voice playing: the
           effects' tails go on). */
        const int room = gFrameSamples + MIX_N <= sizeof(gFrame) / sizeof(gFrame[0]) / 2u;
        MixFx* fx = effects_for_spu(gain * gVolMaster, room ? gFrame + 2u * gFrameSamples : gFrameSpare);
        if (fx) {
            done = gSpuReady = spu_run(count, fx);
            if (done) {
                busDone = 1;
                if (room) gFrameSamples += MIX_N;
            }
        }
    }
    if (!done && gSpuReady && count > 0) done = gSpuReady = spu_run(count, NULL);
#endif
    if (!done) {
        memset(gSpuBuses, 0, sizeof(float) * MIX_BUSES * MIX_N);
        for (uint32_t k = 0; k < count; k++) mix_render(&gStage[k], gSpuBuses);
    }
    for (uint32_t k = 0; k < count; k++) unstage(&gStage[k], &gVoices[gStageIndex[k]]);
    gVoicesMixed += count;
    if (count > gMostVoices) gMostVoices = count;

    if (busDone) {
        gMixNs += smg_now_ns() - t0;
        gMixes++;
        OSTATE("in the game after voices_mix");
        return;
    }
    /* The bus stage. */
    memset(gBus, 0, sizeof(gBus));
    OSTATE("preparing effects");
    effects_begin();
    OSTATE("mixing buses");
    for (uint32_t b = 1; b < MIX_BUSES; b++) {
        float* dst = bus_of(b);
        if (!dst) continue;
        for (uint32_t i = 0; i < MIX_N; i++) dst[i] += gSpuBuses[b][i];
    }
    float late_left[MIX_N], late_right[MIX_N];
    delay_process(&gFoldLeft, gBus[MIX_BUS_SURROUND_LEFT], late_left, MIX_N);
    delay_process(&gFoldRight, gBus[MIX_BUS_SURROUND_RIGHT], late_right, MIX_N);
    const float* left = gBus[MIX_BUS_LEFT];
    const float* right = gBus[MIX_BUS_RIGHT];
    const float* center = gBus[MIX_BUS_CENTER];
    const float* inverted = gBus[MIX_BUS_RIGHT_INVERTED];
    if (gFrameSamples + MIX_N <= sizeof(gFrame) / sizeof(gFrame[0]) / 2u) {
        float* out = gFrame + 2u * gFrameSamples;
        for (uint32_t i = 0; i < MIX_N; i++) {
            const float l = left[i] + kFold * (kUnit * late_left[i] + kMatrix * late_right[i]) + kCenterGain * center[i];
            const float r = right[i] + kFold * (-kMatrix * late_left[i] - kUnit * late_right[i]) + kCenterGain * center[i] - inverted[i];
            out[2 * i] = l * gain * gVolMaster, out[2 * i + 1] = r * gain * gVolMaster;
        }
        gFrameSamples += MIX_N;
    }
    OSTATE("finishing effects");
    effects_end();
    gMixNs += smg_now_ns() - t0;
    gMixes++;
    OSTATE("in the game after voices_mix");
}

/* ---- the output -------------------------------------------------------------------------------------------------- */

#define FIFO_FRAMES 16384u
static float gFifo[FIFO_FRAMES * 2];
static uint32_t gFifoRead, gFifoWrite; /* frames, wrapping */
static uint32_t gUnderruns, gSilentBlocks;

#if defined(SMG_AUDIO_DUMP) && SMG_AUDIO_DUMP > 0
/* Test builds: the first SMG_AUDIO_DUMP seconds of the output to USRDIR/smg_audio.wav (16-bit stereo, 48 kHz). */
static FILE* gDump;
static uint32_t gDumped;
static void dump(const float* frames, uint32_t n) {
    if (gDumped >= (uint32_t)SMG_AUDIO_DUMP * MIX_RATE) return;
    if (!gDump) {
#if defined(__PPU__)
        gDump = fopen("/dev_hdd0/game/SMGP00001/USRDIR/smg_audio.wav", "wb");
#else
        gDump = fopen(getenv("SMG_WAV") ? getenv("SMG_WAV") : "smg_audio.wav", "wb");
#endif
        if (!gDump) return;
        uint8_t header[44] = {0};
        fwrite(header, 1, 44, gDump);
    }
    int16_t s[2 * 256];
    while (n > 0) {
        const uint32_t k = n > 256u ? 256u : n;
        for (uint32_t i = 0; i < 2 * k; i++) {
            float x = frames[i] * 32767.0f;
            x = x > 32767.0f ? 32767.0f : x < -32768.0f ? -32768.0f : x;
            const int16_t v = (int16_t)x;
            s[i] = (int16_t)(((uint16_t)v >> 8) | ((uint16_t)v << 8)); /* little-endian */
        }
        fwrite(s, 4, k, gDump);
        frames += 2 * k, n -= k, gDumped += k;
    }
    if (gDumped >= (uint32_t)SMG_AUDIO_DUMP * MIX_RATE) {
        const uint32_t data = gDumped * 4u, riff = data + 36u;
        uint8_t h[44] = {'R', 'I', 'F', 'F', (uint8_t)riff, (uint8_t)(riff >> 8), (uint8_t)(riff >> 16), (uint8_t)(riff >> 24),
                         'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0, 0x80, 0xBB, 0, 0, 0x00, 0xEE, 2, 0,
                         4, 0, 16, 0, 'd', 'a', 't', 'a', (uint8_t)data, (uint8_t)(data >> 8), (uint8_t)(data >> 16), (uint8_t)(data >> 24)};
        fseek(gDump, 0, SEEK_SET);
        fwrite(h, 1, 44, gDump);
        fclose(gDump);
        gDump = NULL;
        smg_log("[audio] wrote %u s of the output to smg_audio.wav\n", (unsigned)SMG_AUDIO_DUMP);
    }
}
#else
static void dump(const float* frames, uint32_t n) { (void)frames, (void)n; }
#endif

void movie_audio_mix(float* frame, uint32_t n) __attribute__((weak));
double gOutSquares; uint32_t gOutSamples; float gOutPeak;
void audio_voices_frame(void) {
    OSTATE("publishing mixed frame");
    const uint32_t n = gFrameSamples;
    gFrameSamples = 0;
    if (movie_audio_mix) movie_audio_mix(gFrame, n); /* movie.c: a movie's sound, with the game's */
    {   /* the level of what goes out, for the report (a check that the bus stage on the SPU sounds as the PPU's did) */
        extern double gOutSquares; extern uint32_t gOutSamples; extern float gOutPeak;
        float sum = 0.0f, peak = gOutPeak;
        for (uint32_t i = 0; i < 2u * n; i++) { const float v = gFrame[i]; sum += v * v; if (v > peak) peak = v; else if (-v > peak) peak = -v; }
        gOutSquares += sum, gOutSamples += 2u * n, gOutPeak = peak;
    }
    dump(gFrame, n);
    for (uint32_t i = 0; i < n && gFifoWrite - gFifoRead < FIFO_FRAMES; i++) {
        const uint32_t at = gFifoWrite % FIFO_FRAMES;
        gFifo[2 * at] = gFrame[2 * i], gFifo[2 * at + 1] = gFrame[2 * i + 1];
        gFifoWrite++;
    }
    OSTATE("in the game after voices_frame");
}

static volatile uint32_t gClockRate; /* the game's ticks a second; 0 stopped */

/* `frames` of output into `out` (interleaved), running the game's ticks as they are needed. */
static void produce(float* out, uint32_t frames) {
    for (int tries = 0; gFifoWrite - gFifoRead < frames && tries < 16; tries++) {
        if (gClockRate == 0) break;
        OSTATE("in the game's sound tick");
        nebula_game_sound_frame();
        gTicks++;
    }
    OSTATE("filling the port");
    uint32_t i = 0;
    for (; i < frames && gFifoRead != gFifoWrite; i++, gFifoRead++) {
        const uint32_t at = gFifoRead % FIFO_FRAMES;
        float l = gFifo[2 * at], r = gFifo[2 * at + 1];
        out[2 * i] = l > 1.0f ? 1.0f : l < -1.0f ? -1.0f : l;
        out[2 * i + 1] = r > 1.0f ? 1.0f : r < -1.0f ? -1.0f : r;
    }
    if (i < frames) {
        if (gClockRate) gUnderruns++;
        else gSilentBlocks++;
        for (; i < frames; i++) out[2 * i] = out[2 * i + 1] = 0.0f;
    }
}

#if defined(__PPU__)
static u32 gPort;
static audioPortConfig gConfig;
static volatile int gRunning;
static uint32_t gOutputStopped;
static int gPortOpen;
static volatile uint32_t gOutputLoops, gObservedRead, gObservedWrite;

static void output_main(void* arg) {
    (void)arg;
    float* const ring = (float*)(uintptr_t)gConfig.audioDataStart;
    const uint32_t blocks = (uint32_t)gConfig.numBlocks;
    const uint32_t blockFloats = (uint32_t)gConfig.channelCount * AUDIO_BLOCK_SAMPLES;
    uint32_t write = 0;
    int valid = 0;
    while (gRunning) {
        gOutputLoops++;
        OSTATE("reading audio port index");
        const uint32_t read = (uint32_t)(*(volatile uint64_t*)(uintptr_t)gConfig.readIndex % blocks);
        gObservedRead = read;
        if (!valid) write = (read + 1u) % blocks, valid = 1;
        uint32_t ahead = (write + blocks - read) % blocks;
        if (ahead == 0) { /* the hardware caught up with us */
            gUnderruns++;
            write = (read + 1u) % blocks;
            ahead = 1;
        }
        {
            const uint64_t t = smg_now_ns();
            while (ahead < 8u && gRunning) {
                produce(ring + write * blockFloats, AUDIO_BLOCK_SAMPLES);
                write = (write + 1u) % blocks;
                ahead++;
            }
            gProduceNs += smg_now_ns() - t, gProduceWakes++;
        }
        gObservedWrite = write;
        OSTATE("sleeping");
        usleep(2000);
    }
    __atomic_store_n(&gOutputStopped, 1u, __ATOMIC_RELEASE);
    sysThreadExit(0);
}

/* The port, the loader and the SPU; then the output thread, which is the audio clock from then on. 0: no port (host.c's
   timer clock runs the game's ticks instead). */
static int output_start(void) {
    audioPortParam params;
    s32 r;
    if ((r = audioInit()) != 0) {
        smg_log("[audio] audioInit failed 0x%08x\n", (unsigned)r);
        return 0;
    }
    memset(&params, 0, sizeof(params));
    params.numChannels = AUDIO_PORT_2CH;
    params.numBlocks = AUDIO_BLOCK_16;
    params.attrib = AUDIO_PORT_INITLEVEL;
    params.level = 1.0f;
    if ((r = audioPortOpen(&params, &gPort)) != 0 || (r = audioGetPortConfig(gPort, &gConfig)) != 0 || gConfig.audioDataStart == 0) {
        smg_log("[audio] the audio port did not open (0x%08x)\n", (unsigned)r);
        audioQuit();
        return 0;
    }
    memset((void*)(uintptr_t)gConfig.audioDataStart, 0, gConfig.portSize);
    if ((r = audioPortStart(gPort)) != 0) {
        smg_log("[audio] audioPortStart failed 0x%08x\n", (unsigned)r);
        audioPortClose(gPort);
        audioQuit();
        return 0;
    }
    gPortOpen = 1;
    gRunning = 1;
    sys_ppu_thread_t thread;
    /* Above the game and render threads (a lower number is a higher priority): a late block is a click. */
    if (sysThreadCreate(&thread, output_main, NULL, 900, 128 * 1024, 0, (char*)"smg-audio") != 0) {
        smg_log("[audio] the output thread did not start\n");
        gRunning = 0;
        return 0;
    }
    smg_log("[audio] port %u: %llu channels, %llu blocks, 48 kHz\n", (unsigned)gPort, (unsigned long long)gConfig.channelCount,
            (unsigned long long)gConfig.numBlocks);
    return 1;
}
#endif

void audio_options(int noAudio, int noSpu) { gAudioOff = noAudio, gSpuOff = noSpu; }

static int audio_init(void) {
    static int sDone, sOk;
    if (sDone) return sOk;
    sDone = 1;
    if (gAudioOff) {
        smg_log("[audio] off (USRDIR/no_audio): the game's ticks run on the host's timer, nothing is mixed\n");
        return 0;
    }
    mix_init();
    gPool = (uint8_t*)memalign(128, (size_t)SLOTS * MIX_CHUNK);
    gHashDirty = 1;
    if (!gPool || !loader_start()) {
        smg_log("[audio] no memory for the sound cache\n");
        free(gPool);
        gPool = NULL;
    }
#if defined(__PPU__)
    gSpuReady = gSpuOff ? (smg_log("[audio] SPU off (USRDIR/no_spu): the PPU mixes\n"), 0) : spu_start();
    sOk = output_start();
#else
    sOk = 0; /* the harness: host.c's timer clock */
#endif
    return sOk;
}

/* sound_clock: 1 when the output thread is the clock (the host's timer must not run the ticks). */
int audio_clock(uint32_t what, uint32_t value) {
    const int ok = audio_init();
    if (what == NEBULA_AUDIO_START) gClockRate = value;
    else if (what == NEBULA_AUDIO_STOP) gClockRate = 0;
    return ok;
}

/* The harness's clock: the frame goes nowhere but the dump. */
void audio_drop_output(void) { gFifoRead = gFifoWrite; }

int audio_shutdown(void) {
#if defined(__PPU__)
    if (gPortOpen) {
        gClockRate = 0;
        gRunning = 0;
        const uint64_t until = us_now() + 500000;
        while (!__atomic_load_n(&gOutputStopped, __ATOMIC_ACQUIRE)) {
            if (us_now() >= until) return 0; /* process teardown owns a blocked worker's resources */
            usleep(1000);
        }
        audioPortStop(gPort);
        audioPortClose(gPort);
        audioQuit();
        gPortOpen = 0;
    }
    if (gSpuReady) { for (int i = 0; i < gSpuThreads; i++) sysSpuThreadWriteSignal(gSpuThread[i], 0, 0); gSpuReady = 0; }
#endif
    return 1;
}

void audio_report(char* out, unsigned size) {
#if defined(__PPU__)
    if (gSpuRuns) {
        const double r = (double)gSpuRuns, us = 1e6 / 79.8e6;
        smg_log("[audio-spu] a subframe on the SPU (%s resampler): source %.0f us (reads %.0f), filters %.0f, mixing %.0f, entries DMA %.0f, bus stage %.0f; whole %.0f us avg %.0f max; %.1f oscillator voices\n",
                gMixDouble ? "double" : "fixed-point", gSpuStage[0] / r * us, gSpuStage[7] / r * us, gSpuStage[1] / r * us, gSpuStage[2] / r * us, gSpuStage[4] / r * us, gSpuStage[5] / r * us, gSpuStage[6] / r * us,
                gSpuStageMax * us, gSpuStage[3] / r);
    }
    for (int k = 0; k < 8; k++) gSpuStage[k] = 0;
    gSpuStageMax = 0;
    const double spu = gSpuRuns ? (double)gSpuNs / gSpuRuns / 1000.0 : 0.0, spuMax = (double)gSpuMaxNs / 1000.0;
    gSpuNs = gSpuMaxNs = 0, gSpuRuns = 0;
    const int onSpu = gSpuReady;
#else
    const double spu = 0.0, spuMax = 0.0;
    const int onSpu = 0;
#endif
    uint32_t ready = 0;
    for (uint32_t s = 0; s < SLOTS; s++) ready += gSlotState[s] == READY;
    {
        /* What the output thread takes of the PPU (it runs above the game and render threads): awake less the waits on the SPU. */
        const uint64_t now = smg_now_ns();
        const double seconds = gProduceSince ? (double)(now - gProduceSince) / 1e9 : 0.0;
        if (seconds > 0.5)
            smg_log("[audio-ppu] output thread: %.1f ms a second awake, %.1f ms a second of that waiting for the mixer SPU: %.1f ms a second of PPU work in %.0f wake-ups a second\n",
                    (double)gProduceNs / 1e6 / seconds, (double)gSpuAllNs / 1e6 / seconds, (double)(gProduceNs - gSpuAllNs) / 1e6 / seconds, gProduceWakes / seconds);
        {
            extern double gOutSquares; extern uint32_t gOutSamples; extern float gOutPeak; extern int gBusPpu;
            smg_log("[audio-level] output RMS %.5f peak %.4f over %u samples; bus stage on the %s\n", gOutSamples ? sqrt(gOutSquares / gOutSamples) : 0.0, (double)gOutPeak,
                    gOutSamples, gSpuReady && gSpuThreads == 1 && !gBusPpu ? "SPU" : "PPU");
            gOutSquares = 0.0, gOutSamples = 0, gOutPeak = 0.0f;
        }
        gProduceSince = now, gProduceNs = gSpuAllNs = 0, gProduceWakes = 0;
    }
    snprintf(out, size,
             "audio: %u subframes (%.0f us each, mixer on the %s %.0f us avg %.0f max), %u voices mixed (most %u); cache %u/%u chunks, "
             "%u loads, %u misses, %u unresolved reads, %u held, %u full; %u underruns, %u silent blocks",
             gMixes, gMixes ? (double)gMixNs / gMixes / 1000.0 : 0.0, onSpu ? "SPU" : "PPU", spu, spuMax, gVoicesMixed, gMostVoices,
             ready, SLOTS, gLoads, gMisses, gUnresolved, gHeld, gEvictFail, gUnderruns, gSilentBlocks);
    gMixes = 0, gMixNs = 0, gVoicesMixed = 0, gMostVoices = 0, gLoads = gMisses = gUnresolved = gHeld = gEvictFail = 0;
    gUnderruns = gSilentBlocks = 0;
}

/* The sound threads' states, for the watchdog. */
void audio_debug(char* out, unsigned size) {
    const uint64_t now = us_now();
    snprintf(out, size, "audio: output thread %s for %llu ms, loader %s for %llu ms, %u ticks run, clock %u/s, mixer on the %s",
             gOutState, (unsigned long long)((now - gOutSince) / 1000u), gLoadState, (unsigned long long)((now - gLoadSince) / 1000u),
             gTicks, gClockRate,
#if defined(__PPU__)
             gSpuReady ? "SPU" : "PPU"
#else
             "PPU"
#endif
    );
#if defined(__PPU__)
    const size_t at = strlen(out);
    if (at < size)
        snprintf(out + at, size - at, "; port loops %u read/write %u/%u, running %d, FIFO %u",
            gOutputLoops, gObservedRead, gObservedWrite, gRunning, gFifoWrite - gFifoRead);
    const size_t gameAt = strlen(out);
    if (gameAt < size)
        snprintf(out + gameAt, size - gameAt, "; game %s %08x %08x step %u",
            gGameAudioStage, gGameAudioA, gGameAudioB, gGameAudioSteps);
#endif
}
