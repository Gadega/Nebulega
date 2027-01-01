/* Host for Nebula's game module on the PS3 (PSL1GHT, lv2) and in the big-endian test harness (powerpc64 Linux under
 * QEMU), with no window, GPU or sound yet.
 *
 * It fills NebulaHostServices (native/include/nebula_game_api.h), opens the store (game.pak, cooked by
 * `nebula-import import --big-endian`), and runs the game on the main thread. Drawing calls are accepted and dropped;
 * the frame clock runs at 60 Hz; input reports no controller.
 *
 *   Linux: NEBULA_PAK=<game.pak> NEBULA_SAVES=<folder> smg_nebula
 *   PS3:   /dev_hdd0/game/SMGP00001/USRDIR/{game.pak, saves/}, log in USRDIR/smg.log and on the TTY
 *
 * Written in C on purpose: the game module defines its own operator new, so the host must not use C++'s.
 *
 * Asset lookup follows runtime/src/asset_store.cpp (find_own): path parts with "." and "" dropped and ".." going up,
 * FNV-1a 64 of the lower-case parts joined by '/', binary search of the sorted hash table. */
#if !defined(__PPU__)
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdarg.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "nebula_cooked_texture.h"
#if defined(__PPU__)
#include <sys/file.h> /* sysLv2Fs*: lv2 syscalls, no module needed */
#include <sys/memory.h>
#include <sys/mutex.h>
#include <sys/process.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sys/sem.h>
#include <sysutil/sysutil.h>
#include <lv2/memory.h>
#include <lv2/sysfs.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <malloc.h>
#include <ucontext.h>
#include <unistd.h>
#endif

#include "nebula_game_api.h"
#include "render.h"
#include "spu_jobs.h"
#include "debug.h"
/* audio.c */
const void* audio_virtual_file(int32_t file);
void audio_voices_setup(NebulaVoice* voices, uint32_t count, const NebulaEffectLine* effects);
void audio_voices_mix(float gain, uint32_t used);
void audio_voices_frame(void);
int audio_clock(uint32_t what, uint32_t value);
int audio_shutdown(void);
void audio_report(char* out, unsigned size);
void audio_options(int noAudio, int noSpu);
void audio_debug(char* out, unsigned size);
#if defined(__PPU__)
void render_rsx_no_1080(void);
void render_rsx_gpu_state(char* out, unsigned size);
#endif

#if defined(__PPU__)
SYS_PROCESS_PARAM(1001, 0x100000);
#define USRDIR "/dev_hdd0/game/SMGP00001/USRDIR"
#endif

static void host_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- platform: log sink, files, memory, time ------------------------------------------------------------------- */

static FILE* gLogFile;
static int64_t gHeapLive, gPrivateLive; /* the game's heap blocks and private asset copies still held (memory report) */
void host_matrix_tick(void);
static const char* volatile gExitReason; /* set by SELECT, Quit Game or the test timer: the frame loop leaves */
static volatile uint32_t gWatchdogFrames;
static volatile uint64_t gExitStartedUs; /* independent watchdog bounds shutdown */
static char gLastStep[96];
static uint32_t gFrames; /* frames begun (frame_begun) */
/* The game's last call into the host (the watchdog prints it): any, and the last that is not the clock, heap or log. */
const char* volatile gSvcLast = "none"; /* render_rsx.c's sampler reads it */
static const char* volatile gSvcLastMain = "none";
static volatile uint32_t gSvcLastMainFrame;
#define SVC_AT(name, main) (gSvcLast = (name), (main) ? (gSvcLastMain = (name), gSvcLastMainFrame = gFrames) : 0)
/* The spike ledger (2026-11-28): what the game thread spent its time on inside each game phase, so a phase over 25 ms
   names its cause in the log ([spike]): file reads, texture and model registrations, memory commits, the render lock. */
enum { LEDGER_READ, LEDGER_TEXTURE, LEDGER_MODEL, LEDGER_COMMIT, LEDGER_LOCK, LEDGER_COUNT };
static uint64_t gLedgerNs[LEDGER_COUNT], gLedgerBytes;
static uint32_t gLedgerCalls[LEDGER_COUNT];
static sys_ppu_thread_t gLedgerThread; /* the game thread's id (set at the first phase) */
static uint64_t ledger_now(void);
static int ledger_mine(void) {
    sys_ppu_thread_t id = 0;
    sysThreadGetId(&id);
    return gLedgerThread && id == gLedgerThread;
}
#define LEDGER(cat, stmt) do { if (ledger_mine()) { const uint64_t t_ = ledger_now(); stmt; gLedgerNs[cat] += ledger_now() - t_; gLedgerCalls[cat]++; } else { stmt; } } while (0)
#include "ps3_pad.h" /* ps3_sys.c on the PS3 */
#include "ps3_move.h" /* the experimental PS Move mode */
#include "xmb_setup.h"
#include "ps3_savedata.h"
#include "setup_screen.h"
static void input_report(void); /* the [input] line (svc_input_read's counters) */


#if defined(SMG_TRACE)
/* Diagnostic builds (the game compiled with -finstrument-functions-after-inlining): the functions the game last entered,
   with the thread's TLS pointer (r13) to tell threads apart. The watchdog prints them; addr2line names them. */
#define TRACE_RING 64u
static void* volatile gTraceFn[TRACE_RING];
static volatile uint64_t gTraceTls[TRACE_RING];
static volatile uint32_t gTraceAt;
#if defined(SMG_PROFILE)
/* The profiler build (SMG_PROFILE, with SMG_TRACE's instrumented game): the game thread's call stack kept from the
   entry and exit hooks; a sampler thread reads it every millisecond and counts the function on top (exclusive) and each
   function on the stack (inclusive), per game phase. The report ([prof]) gives addresses: addr2line on the build's ELF. */
#define PROF_DEPTH 256
static volatile uint64_t gProfTls;
static void* volatile gProfStack[PROF_DEPTH];
static volatile uint32_t gProfDepth;
static volatile int gProfPhase = -1;
/* The render thread's own stack (host files built with -finstrument-functions too): the [rprof] lines. */
static volatile uint64_t gProfTlsR;
static void* volatile gProfStackR[PROF_DEPTH];
static volatile uint32_t gProfDepthR;
#endif
__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void* fn, void* site) {
    (void)site;
    uint64_t tls;
    __asm__ volatile("mr %0, 13" : "=r"(tls));
    const uint32_t i = gTraceAt++ & (TRACE_RING - 1);
    gTraceFn[i] = fn;
    gTraceTls[i] = tls;
#if defined(SMG_PROFILE)
    if (tls == gProfTls) {
        const uint32_t d = gProfDepth;
        if (d < PROF_DEPTH) gProfStack[d] = fn;
        gProfDepth = d + 1;
    } else if (tls == gProfTlsR) {
        const uint32_t d = gProfDepthR;
        if (d < PROF_DEPTH) gProfStackR[d] = fn;
        gProfDepthR = d + 1;
    }
#endif
}
__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void* fn, void* site) {
    (void)fn, (void)site;
#if defined(SMG_PROFILE)
    uint64_t tls;
    __asm__ volatile("mr %0, 13" : "=r"(tls));
    if (tls == gProfTls && gProfDepth) gProfDepth--;
    else if (tls == gProfTlsR && gProfDepthR) gProfDepthR--;
#endif
}
#endif

#if defined(__PPU__)
static char gEarlySteps[8192];
static size_t gEarlyStepsLen;
#endif
#if defined(__PPU__)
/* The log, asynchronously: lines go to a memory buffer and a writer thread puts them on the disk every 50 ms. Flushing
   each line to the hard disk as it came (the old way) cost a disk write per line in whatever thread logged: a draw
   that logged a first-seen material's dump took 60-270 ms, the stutter on entering a scene. Two buffers: the disk
   write happens outside the lock, so a thread that logs meanwhile never waits on the disk. log_flush_now() (the
   watchdog, a fatal error, the exit) writes everything at once. Before the writer starts, lines go straight out. */
#include <sys/mutex.h>
#define LOG_BUF (128u << 10) /* two of them: main memory is short (a galaxy load ran out) */
static char gLogBuf[2][LOG_BUF];
static uint32_t gLogUsed, gLogCur;
static sys_mutex_t gLogLock, gLogWriteLock;
static volatile int gLogAsync;
void log_flush_now(void) {
    if (!gLogAsync) {
        if (gLogFile) fflush(gLogFile);
        return;
    }
    if (sysMutexLock(gLogWriteLock, 500000) != 0) return; /* a writer stuck on the disk: leave it */
    sysMutexLock(gLogLock, 0);
    const uint32_t n = gLogUsed, b = gLogCur;
    gLogCur ^= 1u, gLogUsed = 0;
    sysMutexUnlock(gLogLock);
    if (n && gLogFile) fwrite(gLogBuf[b], 1, n, gLogFile);
    if (gLogFile) fflush(gLogFile);
    sysMutexUnlock(gLogWriteLock);
}
static void log_writer_main(void* arg) {
    (void)arg;
    for (;;) {
        sysUsleep(50000);
        log_flush_now();
    }
}
static void log_start_async(void) {
    sys_mutex_attr_t ma;
    sysMutexAttrInitialize(ma);
    if (sysMutexCreate(&gLogLock, &ma) != 0) return;
    sysMutexAttrInitialize(ma);
    if (sysMutexCreate(&gLogWriteLock, &ma) != 0) return;
    static sys_ppu_thread_t t;
    if (sysThreadCreate(&t, log_writer_main, NULL, 2000, 32 * 1024, 0, (char*)"smg-log") != 0) return;
    gLogAsync = 1;
}
static void log_put(const char* line) {
    const uint32_t n = (uint32_t)strlen(line);
    for (int tries = 0; tries < 2; tries++) {
        sysMutexLock(gLogLock, 0);
        if (gLogUsed + n <= LOG_BUF) {
            memcpy(gLogBuf[gLogCur] + gLogUsed, line, n);
            gLogUsed += n;
            sysMutexUnlock(gLogLock);
            return;
        }
        sysMutexUnlock(gLogLock);
        log_flush_now(); /* full: rare, written at once */
    }
    if (gLogFile) fputs(line, gLogFile);
}
#else
void log_flush_now(void) { if (gLogFile) fflush(gLogFile); }
#endif
#if defined(__PPU__)
/* The PS3 Lab link (lab.c): on only in the lab's own runs. */
int lab_start(void);
int lab_on(void);
void lab_write(const char* line);
void lab_mark(const char* name);
void lab_frame(void);
int lab_quit(void);
int lab_poll(char* out, unsigned size);
void lab_done(int code);
struct Ps3Pad;
void lab_pad(struct Ps3Pad* pad);
#endif
/* Play sessions (session.c). */
int session_boot(void);
int session_mode(void);
void session_step(void);
void session_input(NebulaInputSample* sample);
void session_save_copy(const char* name, const void* data, uint32_t size);
int session_save_read(const char* name, void* data, uint32_t cap, uint32_t* len);
static void plat_write_log(const char* line) {
#if defined(__PPU__)
    /* Draw dumps stay on the disc: thousands of lines a frame would bury the lab's link. */
    if (lab_on() && strncmp(line, "[draws]", 7) && strncmp(line, "[rsx-draw]", 10) && strncmp(line, "[dump]", 6)) lab_write(line);
    if (gLogFile && gEarlyStepsLen) { /* the steps before the log opened */
        const size_t n = gEarlyStepsLen;
        gEarlyStepsLen = 0;
        if (gLogAsync) log_put(gEarlySteps); else fwrite(gEarlySteps, 1, n, gLogFile);
    }
    if (gLogAsync) {
        log_put(line);
        return;
    }
#else
    fputs(line, stderr);
#endif
    if (gLogFile) {
        fputs(line, gLogFile);
        fflush(gLogFile); /* a crash must not lose the end of the log */
    }
}

#if defined(__PPU__)
/* Files go through lv2's own syscalls (sysLv2Fs*): PSL1GHT's sysFs* call a system module that nothing has loaded,
   and crash. */

/* Boot steps go to smg.log (flushed after every line, so the last one survives a crash or a hang): one log, no
   smg_steps.txt. Steps before the log is open wait in memory and lead the log once it is. */
static void plat_step(const char* what) {
    snprintf(gLastStep, sizeof(gLastStep), "%s", what);
    char line[256];
    snprintf(line, sizeof(line), "[step] %llu ms %s\n", (unsigned long long)(sysGetSystemTime() / 1000), what);
    if (gLogFile) {
        plat_write_log(line);
    } else {
        const size_t n = strlen(line);
        if (gEarlyStepsLen + n < sizeof(gEarlySteps)) memcpy(gEarlySteps + gEarlyStepsLen, line, n + 1), gEarlyStepsLen += n;
    }
}

static s32 gPakFile = -1;
static const char* gPakPath; /* the sound loader opens its own handle on it */
static sys_lwmutex_t gPakLock; /* seek + read is two calls */
static sys_lwmutex_t gSoundLock; /* loader chunks and stream-header peeks share a handle */

static int plat_open_store(const char* path, uint64_t* size) {
    sysFSStat st;
    plat_step("store: sysFsOpen");
    gPakPath = path;
    s32 r = sysLv2FsOpen(path, SYS_O_RDONLY, &gPakFile, 0, NULL, 0);
    if (r != 0) { char m[64]; snprintf(m, sizeof(m), "store: sysFsOpen failed 0x%x", (unsigned)r); plat_step(m); return 0; }
    plat_step("store: sysFsFstat");
    if (sysLv2FsFStat(gPakFile, &st) != 0) { plat_step("store: sysFsFstat failed"); return 0; }
    *size = st.st_size;
    { char m[64]; snprintf(m, sizeof(m), "store: %llu bytes; lwmutex", (unsigned long long)st.st_size); plat_step(m); }
    sys_lwmutex_attr_t attr = {SYS_LWMUTEX_PROTOCOL_PRIO, SYS_LWMUTEX_ATTR_RECURSIVE, ""};
    if (sysLwMutexCreate(&gPakLock, &attr) != 0 || sysLwMutexCreate(&gSoundLock, &attr) != 0) {
        plat_step("store: file mutex creation failed");
        return 0;
    }
    plat_step("store: open done");
    return 1;
}

/* The sound loader's own handle (audio.c): its small reads never wait behind the game's large ones. */
static s32 gSoundFile = -1;
static int plat_sound_read(uint64_t position, void* dst, size_t size) {
    u64 pos = 0, got = 0;
    /* Both the loader thread and game/audio header peeks use this handle.
       Keep lazy open + seek + read indivisible: a seek from another thread can
       otherwise feed PCM samples into a stream header (including channel count). */
    if (sysLwMutexLock(&gSoundLock, 0) != 0) return 0;
    int ok = gSoundFile >= 0 || (gPakPath && sysLv2FsOpen(gPakPath, SYS_O_RDONLY, &gSoundFile, 0, NULL, 0) == 0);
    if (ok) ok = sysLv2FsLSeek64(gSoundFile, position, 0, &pos) == 0 &&
                 sysLv2FsRead(gSoundFile, dst, size, &got) == 0 && got == size;
    sysLwMutexUnlock(&gSoundLock);
    return ok;
}

static int plat_read_at(uint64_t position, void* dst, size_t size) {
    u64 pos = 0, got = 0;
    sysLwMutexLock(&gPakLock, 0);
    int ok = sysLv2FsLSeek64(gPakFile, position, 0 /* SEEK_SET */, &pos) == 0 && sysLv2FsRead(gPakFile, dst, size, &got) == 0 &&
             got == size;
    sysLwMutexUnlock(&gPakLock);
    return ok;
}

/* Arenas: lv2's memory mapper. An address range is reserved in 256 MB units; committing maps 1 MB pages into it. */
#define MAPPER_UNIT (256ull << 20)
#define PAGE (1ull << 20)
typedef struct Mapped { sys_mem_addr_t addr; sys_mem_id_t id; } Mapped;
static Mapped gMapped[512]; /* committed pages; 512 MB is more than the console has */
static int gMappedCount;

/* Spans for arenas, carved from mapper ranges reserved in 256 MB units only as they are needed. A released span is
   unmapped and reused: the console has little address space for the mapper (one range per arena ran out). */
#define SPAN (64ull << 20) /* NebulaArena's cSpan on the PS3 */
typedef struct Span { uintptr_t addr; int used; } Span;
static Span gSpans[64];
static int gSpanCount, gUnits;

/* Reservations below a span (the game's lazy folders) share a mapper range of their own, in PAGE units, first fit. */
#define SMALL_PAGES (MAPPER_UNIT / PAGE)
static uintptr_t gSmallBase;
static uint8_t gSmallUsed[SMALL_PAGES];
static uint16_t gSmallRun[SMALL_PAGES]; /* at a reservation's first page: how many pages it holds */

static void* small_reserve(uint64_t size) {
    const uint32_t pages = (uint32_t)((size + PAGE - 1) / PAGE);
    if (!gSmallBase) {
        sys_mem_addr_t addr = 0;
        if (sysMMapperAllocateAddress((size_t)MAPPER_UNIT, SYS_MEMORY_PAGE_SIZE_1M, MAPPER_UNIT, &addr) != 0) return NULL;
        gSmallBase = (uintptr_t)addr;
        host_logf("small reservations at 0x%llx", (unsigned long long)addr);
    }
    for (uint32_t i = 0; i + pages <= SMALL_PAGES; i++) {
        uint32_t k = 0;
        while (k < pages && !gSmallUsed[i + k]) k++;
        if (k == pages) {
            memset(gSmallUsed + i, 1, pages);
            gSmallRun[i] = (uint16_t)pages;
            return (void*)(gSmallBase + (uintptr_t)i * PAGE);
        }
        i += k;
    }
    host_logf("memory_reserve: %llu KB: the small range is full", (unsigned long long)(size >> 10));
    return NULL;
}

static int small_release(uintptr_t start) {
    if (!gSmallBase || start < gSmallBase || start >= gSmallBase + MAPPER_UNIT) return 0;
    const uint32_t i = (uint32_t)((start - gSmallBase) / PAGE);
    memset(gSmallUsed + i, 0, gSmallRun[i]);
    gSmallRun[i] = 0;
    return 1;
}

static void* plat_reserve(uint64_t size) {
    if (size < SPAN) return small_reserve(size);
    if (size > SPAN) {
        host_logf("memory_reserve: %llu MiB asked, spans are %llu MiB", (unsigned long long)(size >> 20), SPAN >> 20);
        return NULL;
    }
    for (int i = 0; i < gSpanCount; i++) {
        if (!gSpans[i].used) {
            gSpans[i].used = 1;
            return (void*)gSpans[i].addr;
        }
    }
    sys_mem_addr_t addr = 0;
    s32 r = sysMMapperAllocateAddress((size_t)MAPPER_UNIT, SYS_MEMORY_PAGE_SIZE_1M, MAPPER_UNIT, &addr);
    if (r != 0 || gSpanCount + (int)(MAPPER_UNIT / SPAN) > (int)(sizeof(gSpans) / sizeof(gSpans[0]))) {
        host_logf("memory_reserve: no mapper range left after %d x 256 MB (0x%x)", gUnits, (unsigned)r);
        return NULL;
    }
    gUnits++;
    host_logf("mapper range %d at 0x%llx", gUnits, (unsigned long long)addr);
    for (uint64_t at = 0; at < MAPPER_UNIT; at += SPAN) {
        gSpans[gSpanCount].addr = (uintptr_t)addr + (uintptr_t)at;
        gSpans[gSpanCount++].used = 0;
    }
    return plat_reserve(size);
}

static int plat_commit(void* start, uint64_t size) {
    for (uint64_t at = 0; at < size; at += PAGE) {
        sys_mem_id_t id;
        sys_mem_addr_t addr = (sys_mem_addr_t)((uintptr_t)start + at);
        if (gMappedCount == (int)(sizeof(gMapped) / sizeof(gMapped[0])) ||
            sysMMapperAllocateMemory(PAGE, SYS_MEMORY_PAGE_SIZE_1M, &id) != 0) return 0;
        if (sysMMapperMapMemory(addr, id, SYS_MEMORY_PROT_READ_WRITE) != 0) {
            sysMMapperFreeMemory(id);
            return 0;
        }
        memset((void*)(uintptr_t)addr, 0, PAGE); /* the game expects zeroed memory */
        gMapped[gMappedCount].addr = addr;
        gMapped[gMappedCount++].id = id;
        if (gMappedCount % 16 == 0) host_logf("arenas: %d MB committed", gMappedCount);
    }
    return 1;
}

static void plat_unmap_range(uintptr_t lo, uintptr_t hi) {
    for (int i = 0; i < gMappedCount;) {
        if (gMapped[i].addr >= lo && gMapped[i].addr < hi) {
            sys_mem_id_t id;
            sysMMapperUnmapMemory(gMapped[i].addr, &id);
            sysMMapperFreeMemory(id);
            gMapped[i] = gMapped[--gMappedCount];
        } else {
            i++;
        }
    }
}

static void plat_decommit(void* start, uint64_t size) { plat_unmap_range((uintptr_t)start, (uintptr_t)start + size); }

static void plat_release(void* start, uint64_t size) {
    plat_unmap_range((uintptr_t)start, (uintptr_t)start + size);
    if (small_release((uintptr_t)start)) return;
    for (int i = 0; i < gSpanCount; i++)
        if (gSpans[i].addr == (uintptr_t)start) gSpans[i].used = 0; /* kept for the next arena */
}

/* No file mapping on lv2: the bytes are read into memory once and kept (the store's "for the process's life"). */
static uint64_t gMapBytes; /* asset_map copies held (never given back on the PS3) */
#include <lv2/syscalls.h>
#include <malloc.h>
/* Physical memory as lv2 counts it, the malloc heap, the arenas and the asset copies, in KB. */
void nebula_lazy_report(char* out, uint32_t size); /* the game's lazy folders (GameAssets.cpp) */
void nebula_arena_report(char* out, uint32_t size); /* the game's arenas (NebulaArena.cpp) */
void smg_big_report(char* out, size_t size);
static void mem_report(char* out, size_t size) {
    struct { uint32_t total, available; } info = {0, 0};
    char big[360];
    smg_big_report(big, sizeof(big));
    lv2syscall1(SYSCALL_MEMORY_GET_USER_MEMORY_SIZE, (uint64_t)(uintptr_t)&info);
    struct mallinfo mi = mallinfo();
    char r[320];
    render_mem_report(r, sizeof(r));
    snprintf(out, size, "memory: %u of %u KB free; heap %u KB from the system, %u KB in use; arenas %d MB; asset copies %llu KB; game heap %lld KB; private copies %lld KB; %s; %s",
             info.available >> 10, info.total >> 10, (unsigned)mi.arena >> 10, (unsigned)mi.uordblks >> 10, gMappedCount,
             (unsigned long long)(gMapBytes >> 10), (long long)(gHeapLive >> 10), (long long)(gPrivateLive >> 10), big, r);
}

static const void* plat_map(uint64_t position, uint64_t size) {
    void* m = malloc(size ? (size_t)size : 1);
    if (!m) {
        char r[256];
        mem_report(r, sizeof(r));
        host_logf("asset copy of %llu bytes: no memory; %s", (unsigned long long)size, r);
        return NULL;
    }
    if (size && !plat_read_at(position, m, (size_t)size)) {
        free(m);
        return NULL;
    }
    gMapBytes += size;
    return m;
}

/* Read the PPU timebase directly: profiling and game clocks must not issue an
 * LV2 syscall for every mesh. Frequency is queried once, before threads start.
 * Q32 conversion retains the OS monotonic epoch and avoids division per read. */
extern uint64_t ps3_timebase_frequency(void);
static uint64_t gClockScale, gClockTicks, gClockNs;
static inline uint64_t ppu_clock_ticks(void) {
    uint64_t ticks;
    __asm__ volatile("mftb %0" : "=r"(ticks));
    return ticks;
}
static void plat_clock_init(void) {
    uint64_t frequency = ps3_timebase_frequency();
    if (!frequency || frequency > 10000000000ull) return;
    gClockTicks = ppu_clock_ticks();
    gClockNs = (uint64_t)sysGetSystemTime() * 1000ull + 1;
    gClockScale = (1000000000ull << 32) / frequency;
}
static uint64_t plat_now_ns(void) {
    if (!gClockScale) return (uint64_t)sysGetSystemTime() * 1000ull + 1;
    uint64_t elapsed = ppu_clock_ticks() - gClockTicks;
    return gClockNs + (uint64_t)(((__uint128_t)elapsed * gClockScale) >> 32);
}

static void plat_sleep_ns(uint64_t ns) { sysUsleep((u32)(ns / 1000ull)); }

static int64_t plat_seconds_since_1970(void) {
    u64 sec = 0, nsec = 0;
    sysGetCurrentTime(&sec, &nsec);
    return (int64_t)sec; /* UTC: the console's time zone is not applied yet */
}

static void plat_mkdir(const char* path) { sysLv2FsMkdir(path, 0755); }

#else /* Linux (the QEMU harness) */
static void plat_step(const char* what) { (void)what; }

static int gPakFd = -1;

static int plat_open_store(const char* path, uint64_t* size) {
    struct stat st;
    gPakFd = open(path, O_RDONLY | O_CLOEXEC);
    if (gPakFd < 0 || fstat(gPakFd, &st) != 0) return 0;
    *size = (uint64_t)st.st_size;
    return 1;
}

static int plat_read_at(uint64_t position, void* dst, size_t size);
static int plat_sound_read(uint64_t position, void* dst, size_t size) { return plat_read_at(position, dst, size); } /* pread */

static int plat_read_at(uint64_t position, void* dst, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(gPakFd, (char*)dst + done, size - done, (off_t)(position + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static void* plat_reserve(uint64_t size) {
    void* block = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return block == MAP_FAILED ? NULL : block;
}
static int plat_commit(void* start, uint64_t size) { (void)start, (void)size; return 1; } /* pages appear on touch, zeroed */
static void plat_decommit(void* start, uint64_t size) { madvise(start, (size_t)size, MADV_DONTNEED); }
static void plat_release(void* start, uint64_t size) { munmap(start, (size_t)size); }

static const void* plat_map(uint64_t position, uint64_t size) {
    long page = sysconf(_SC_PAGESIZE);
    uint64_t start = position & ~(uint64_t)(page - 1);
    uint8_t* m = mmap(NULL, (size_t)(position + size - start), PROT_READ, MAP_PRIVATE, gPakFd, (off_t)start);
    static uint64_t sMapped, sMaps;
    sMapped += size, sMaps++;
    if (getenv("SMG_MAPLOG") && size >= (256u << 10)) host_logf("map %llu KB (total %llu KB in %llu maps)", (unsigned long long)(size >> 10), (unsigned long long)(sMapped >> 10), (unsigned long long)sMaps);
    return m == MAP_FAILED ? NULL : m + (position - start);
}

static uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + 1; /* never 0 */
}

static void plat_sleep_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    nanosleep(&ts, NULL);
}

static int64_t plat_seconds_since_1970(void) {
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    return (int64_t)timegm(&lt); /* the local wall clock */
}

static void plat_mkdir(const char* path) { mkdir(path, 0755); }
#endif

/* ---- log ---------------------------------------------------------------------------------------------------- */

static void host_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void host_logf(const char* fmt, ...) {
    char line[2560];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(line, sizeof(line), "[host] ");
    vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    plat_write_log(line);
}

/* For the renderer's backends (render.h smg_log): a line in smg.log. */
void smg_log(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    plat_write_log(line);
}

static void svc_log(void* user, const char* text) {
    SVC_AT("log", 0);
    (void)user;
    plat_write_log(text);
    plat_write_log("\n");
}

static void svc_fatal(void* user, const char* text) {
    SVC_AT("fatal", 1);
    (void)user;
    plat_step("FATAL (see smg.log)");
    plat_write_log("\n*** game fatal: ");
    plat_write_log(text);
    plat_write_log("\n");
    log_flush_now();
#if defined(__PPU__)
    sysProcessExit(1);
#else
    abort();
#endif
}

/* ---- the store (game.pak) ------------------------------------------------------------------------------------ */

#define STORE_HEADER 64
#define STORE_VERSION 18 /* runtime/include/galaxy/store_version.inc at the pinned Nebula commit */

typedef struct StoreNode {
    uint64_t position, size;
    uint32_t name, parent, flags, first, children, reserved;
} StoreNode;

typedef struct StoreHash {
    uint64_t hash;
    uint32_t node, reserved;
} StoreHash;

static uint64_t gPakSize;
static const StoreNode* gNodes;
static const StoreHash* gHashes;
static const char* gNames;
static uint32_t gCount;
static char gGameId[7] = "RMGE01";

static int store_read_at(uint64_t position, void* dst, size_t size) { int ok_; LEDGER(LEDGER_READ, ok_ = plat_read_at(position, dst, size)); if (ledger_mine()) gLedgerBytes += size; return ok_; }
int smg_sound_read(uint64_t position, void* dst, uint32_t size) { return plat_sound_read(position, dst, size); }

/* Reads the index (everything past the files) into memory. The store is written in the target's byte order, so the
 * numbers are read natively: a little-endian store on this big-endian host fails the version check. */
static int store_open(const char* path) {
    uint8_t header[STORE_HEADER];
    if (!plat_open_store(path, &gPakSize) || !store_read_at(0, header, sizeof(header))) {
        host_logf("cannot open the store %s", path);
        return 0;
    }
    uint32_t version, count;
    uint64_t nodes, hashes, names, namesSize;
    memcpy(&version, header + 8, 4);
    memcpy(&count, header + 12, 4);
    memcpy(&nodes, header + 16, 8);
    memcpy(&hashes, header + 24, 8);
    memcpy(&names, header + 32, 8);
    memcpy(&namesSize, header + 40, 8);
    plat_step("store: header read");
    if (memcmp(header, "NBSTORE", 8) != 0 || version != STORE_VERSION || count == 0) {
        host_logf("%s is not a store this host reads (version %u; a little-endian store reads as a wrong version)", path,
                  version);
        return 0;
    }
    uint64_t indexAt = nodes < hashes ? nodes : hashes;
    if (names < indexAt) indexAt = names;
    if (indexAt > gPakSize) return 0;
    plat_step("store: malloc index");
    uint8_t* index = malloc((size_t)(gPakSize - indexAt));
    plat_step(index ? "store: reading index" : "store: malloc index FAILED");
    if (!index || !store_read_at(indexAt, index, (size_t)(gPakSize - indexAt))) {
        host_logf("cannot read the store's index");
        return 0;
    }
    gNodes = (const StoreNode*)(index + (nodes - indexAt));
    gHashes = (const StoreHash*)(index + (hashes - indexAt));
    gNames = (const char*)(index + (names - indexAt));
    gCount = count;
    memcpy(gGameId, header + 48, 6);
    gGameId[6] = 0;
    (void)namesSize;
    plat_step("store: index read");
    host_logf("store %s: %u entries, game %s", path, count, gGameId);
    plat_step("store: logged");
    return 1;
}

/* ---- the Decomp Room (debug menu > Warp): the garden with test objects --------------------------------------------
 * tools/decomp_room.py writes host/decomp_room.h: tables that replace four of /StageData/PeachCastleGardenGalaxy's (its
 * layer A objects, start points, rail 0). The game mounts that folder whole (AssetFolder: one asset_map_private, the
 * files found by their place in it), so while the room is on, the folder is served longer by the new tables, laid
 * after its own bytes, and the replaced files' entries point there. Nothing of game.pak changes; the room is offered
 * only when the store's four files are the ones the tables were made from (size and CRC). */
#if __has_include("decomp_room.h") /* generated from the game's files: never published (no game data in the repo) */
#include "decomp_room.h"
#define ROOM_BUILT 1
#else
#define ROOM_BUILT 0
#define ROOM_FOLDER "/StageData/PeachCastleGardenGalaxy"
#define ROOM_FILES 1
#define ROOM_LEGEND 1
static const struct { const char* path; const unsigned char* data; unsigned size; unsigned was_size, was_crc; } kRoomFiles[1] = {{"", 0, 0, 0, 0}};
static const char* const kRoomLegend[1] = {""};
#endif
/* zlib's crc32 (the generator's zlib.crc32), bit by bit: four small tables, once per start. */
static uint32_t room_crc32(const uint8_t* p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
int host_read_asset(const char* path, uint8_t** data, uint32_t* size);
static int gRoomReady, gRoomPending, gRoomActive, gRoomEntered;
static int32_t gRoomFolder = -1, gRoomNode[ROOM_FILES];
static uint64_t gRoomFolderPos, gRoomFolderSize, gRoomAt[ROOM_FILES], gRoomExtra;

static int room_file(int32_t index) {
    if (!gRoomActive) return -1;
    for (int k = 0; k < ROOM_FILES; k++)
        if (gRoomNode[k] == index) return k;
    return -1;
}
static int room_folder(int32_t index) { return gRoomActive && index == gRoomFolder; }

static int entry_out(int32_t index, NebulaAssetEntry* out) {
    if (index < 0 || (uint32_t)index >= gCount) return 0;
    const StoreNode* n = &gNodes[index];
    memset(out, 0, sizeof(*out));
    out->index = index;
    out->folder = (n->flags & 1u) != 0;
    out->kind = (uint8_t)(n->flags >> 8);
    out->name = gNames + n->name;
    out->length = (uint32_t)n->size;
    out->position = n->position;
    out->children = out->folder ? n->children : 0;
    if (gRoomActive) {
        const int k = room_file(index);
        if (k >= 0) out->length = kRoomFiles[k].size, out->position = gRoomAt[k];
        else if (room_folder(index)) out->length = (uint32_t)(gRoomFolderSize + gRoomExtra);
    }
    return 1;
}

static int store_find(const char* path, NebulaAssetEntry* out) {
    const char* parts[16];
    size_t lens[16];
    size_t depth = 0, len = strlen(path);
    int folderOnly = len > 1 && path[len - 1] == '/';
    const char* p = path;
    while (*p) {
        const char* end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == 0) {
            depth = 0;
        } else if (n == 1 && p[0] == '.') {
        } else if (n == 2 && p[0] == '.' && p[1] == '.') {
            if (depth) depth--;
        } else {
            if (depth == 16) return 0;
            parts[depth] = p;
            lens[depth++] = n;
        }
        p += n;
        if (*p == '/') p++;
    }
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < depth; i++) {
        if (i) hash = (hash ^ (uint8_t)'/') * 0x100000001B3ull;
        for (size_t j = 0; j < lens[i]; j++) {
            char c = parts[i][j];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            hash = (hash ^ (uint8_t)c) * 0x100000001B3ull;
        }
    }
    uint32_t lo = 0, hi = gCount;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (gHashes[mid].hash < hash) lo = mid + 1;
        else hi = mid;
    }
    if (lo == gCount || gHashes[lo].hash != hash) return 0;
    uint32_t node = gHashes[lo].node;
    if (folderOnly && (gNodes[node].flags & 1u) == 0) return 0;
    return entry_out((int32_t)node, out);
}
/* The room's bytes of the folder past its own (offset from the folder's start): zeros and the new tables. */
static void room_fill(uint8_t* dst, uint64_t offset, uint64_t size) {
    memset(dst, 0, (size_t)size);
    for (int k = 0; k < ROOM_FILES; k++) {
        const uint64_t at = gRoomAt[k] - gRoomFolderPos, end = at + kRoomFiles[k].size;
        const uint64_t lo = offset > at ? offset : at, hi = offset + size < end ? offset + size : end;
        if (lo < hi) memcpy(dst + (lo - offset), kRoomFiles[k].data + (lo - at), (size_t)(hi - lo));
    }
}
/* A read of a room file or of the room's folder: the bytes read, -1 on a failure; -2 when `file` is neither. */
static int64_t room_read(int32_t file, uint64_t offset, uint64_t size, void* dst) {
    const int k = room_file(file);
    if (k >= 0) {
        if (offset > kRoomFiles[k].size) return -1;
        if (size > kRoomFiles[k].size - offset) size = kRoomFiles[k].size - offset;
        memcpy(dst, kRoomFiles[k].data + offset, (size_t)size);
        return (int64_t)size;
    }
    if (!room_folder(file)) return -2;
    const uint64_t total = gRoomFolderSize + gRoomExtra;
    if (offset > total) return -1;
    if (size > total - offset) size = total - offset;
    uint64_t own = offset < gRoomFolderSize ? gRoomFolderSize - offset : 0;
    if (own > size) own = size;
    if (own && !store_read_at(gRoomFolderPos + offset, dst, (size_t)own)) return -1;
    if (size > own) room_fill((uint8_t*)dst + own, offset + own, size - own);
    return (int64_t)size;
}
static void room_init(void) {
    NebulaAssetEntry e;
    gRoomReady = 0;
    if (!ROOM_BUILT) {
        host_logf("[room] built without host/decomp_room.h (tools/decomp_room.py): no Decomp Room");
        return;
    }
    if (!store_find(ROOM_FOLDER, &e) || !e.folder) {
        host_logf("[room] %s is not in the store: no Decomp Room", ROOM_FOLDER);
        return;
    }
    gRoomFolder = e.index, gRoomFolderPos = gNodes[e.index].position, gRoomFolderSize = gNodes[e.index].size;
    uint64_t at = (gRoomFolderSize + 31u) & ~(uint64_t)31u;
    for (int k = 0; k < ROOM_FILES; k++) {
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", ROOM_FOLDER, kRoomFiles[k].path);
        NebulaAssetEntry f;
        uint8_t* own = NULL;
        uint32_t size = 0;
        const int same = store_find(path, &f) && !f.folder && f.length == kRoomFiles[k].was_size &&
                         host_read_asset(path, &own, &size) && room_crc32(own, size) == kRoomFiles[k].was_crc;
        free(own);
        if (!same) {
            host_logf("[room] %s is not the one the room was made from: no Decomp Room", path);
            return;
        }
        gRoomNode[k] = f.index;
        gRoomAt[k] = gRoomFolderPos + at;
        at += (kRoomFiles[k].size + 31u) & ~31u;
    }
    gRoomExtra = at - gRoomFolderSize;
    gRoomReady = 1;
    host_logf("[room] Decomp Room ready: %d tables, %llu bytes after %s", ROOM_FILES, (unsigned long long)gRoomExtra, ROOM_FOLDER);
}
int debug_room_ready(void) { return gRoomReady; }

#if defined(__PPU__)
/* movie.c: where a movie lies in the store, read with a file handle of its own */
int host_movie_locate(const char* name, uint64_t* position, uint32_t* length) {
    NebulaAssetEntry e;
    if (!store_find(name, &e) || e.folder) return 0;
    *position = e.position, *length = e.length;
    return 1;
}
const char* host_pak_path(void) { return gPakPath ? gPakPath : ""; }
#endif

/* A whole file of the store by its path (malloc'd): the XMB pictures (xmb_setup.c). */
int host_read_asset(const char* path, uint8_t** data, uint32_t* size) {
    NebulaAssetEntry e;
    if (!store_find(path, &e) || e.folder || !e.length) return 0;
    uint8_t* buf = (uint8_t*)malloc(e.length);
    if (!buf) return 0;
    if (!store_read_at(e.position, buf, e.length)) { free(buf); return 0; }
    *data = buf, *size = e.length;
    return 1;
}
static int svc_asset_find(void* user, const char* path, NebulaAssetEntry* out) {
    SVC_AT("asset_find", 1);
    (void)user;
    return path ? store_find(path, out) : 0;
}

static int svc_asset_entry(void* user, int32_t index, NebulaAssetEntry* out) {
    SVC_AT("asset_entry", 1);
    (void)user;
    return entry_out(index, out);
}

static int svc_asset_child(void* user, int32_t folder, uint32_t child, NebulaAssetEntry* out) {
    SVC_AT("asset_child", 1);
    (void)user;
    if (folder < 0 || (uint32_t)folder >= gCount || (gNodes[folder].flags & 1u) == 0 || child >= gNodes[folder].children)
        return 0;
    return entry_out((int32_t)(gNodes[folder].first + child), out);
}

static int svc_asset_added_child(void* user, const char* path, uint32_t child, NebulaAssetEntry* out) {
    SVC_AT("asset_added_child", 1);
    (void)user, (void)path, (void)child, (void)out;
    return 0; /* no mods */
}

/* A store file's place and size (audio.c's sound loader, any thread: the index does not change once read). */
int smg_store_extent(int32_t file, uint64_t* position, uint64_t* size) {
    if (file < 0 || (uint32_t)file >= gCount) return 0;
    *position = gNodes[file].position, *size = gNodes[file].size;
    return 1;
}
uint32_t smg_store_count(void) { return gCount; }
const char* smg_store_name(int32_t file) { return file >= 0 && (uint32_t)file < gCount ? gNames + gNodes[file].name : ""; }

/* [slow-read]: a game-thread read of the store over 5 ms (frame, file, KB, ms): what a hitch in play waited for. */
static void slow_read_note(int32_t file, uint64_t bytes, uint64_t t0, const char* how) {
    const uint64_t dt = ledger_now() - t0;
    if (dt > 5000000ull && ledger_mine()) {
        static uint32_t sCount;
        if (sCount++ < 400)
            host_logf("[slow-read] frame %u %s %s: %llu KB in %.1f ms", gFrames, how, gNames + gNodes[file].name,
                      (unsigned long long)(bytes >> 10), dt / 1e6);
    }
}
/* Store reads off the game thread (2026-12-29): the game's lazy folders read ahead (GameAssets::prefetch), one worker
   thread, a few requests at a time. A new song's 1 MB page of JaiSeq read when the music started cost the game thread
   30-70 ms in play (Honeyhive 13 s in, after the intro). smg_async_read gives a ticket (0: none free, or the Decomp
   Room's files: the caller reads it itself); smg_async_poll answers 1 done, -1 failed, 0 not yet (done and failed free
   the ticket); smg_async_wait waits for the answer. opt asyncreadoff 1: no tickets (every page read when touched). */
int gAsyncReadOff;
int gBgmNames; /* opt bgmnames 1: SoundUtil.cpp logs each music name's sound and sequence at the next stage start ([bgm-name]) */
int gPageCheck; /* opt pagecheck 1: GameAssets.cpp compares each page read in parts with the store once it is in ([page-check]) */
int gPartialPageOff; /* opt partialpageoff 1: a lazy page not read yet is read whole where the game needs it (GameAssets.cpp ensure) */
#if defined(__PPU__)
#define ASYNC_READS 16
typedef struct AsyncRead { int32_t file; uint64_t offset; uint32_t size; void* dst; volatile int state; } AsyncRead; /* 0 free 1 queued 2 reading 3 done 4 failed */
static AsyncRead gAsync[ASYNC_READS];
static sys_sem_t gAsyncSem;
static int gAsyncReady;
static uint32_t gAsyncDone, gAsyncKB;
static void async_main(void* arg) {
    (void)arg;
    for (;;) {
        if (sysSemWait(gAsyncSem, 0) != 0) { sysUsleep(1000); continue; }
        for (int k = 0; k < ASYNC_READS; k++) {
            AsyncRead* r = &gAsync[k];
            if (r->state != 1) continue;
            r->state = 2;
            const StoreNode* n = &gNodes[r->file];
            const uint64_t t0 = plat_now_ns();
            const int ok = r->offset <= n->size && r->size <= n->size - r->offset && store_read_at(n->position + r->offset, r->dst, r->size);
            __sync_synchronize();
            r->state = ok ? 3 : 4;
            gAsyncDone++, gAsyncKB += r->size >> 10;
            host_logf("[async-read] %s: %u KB at %llu in %.1f ms%s", gNames + n->name, r->size >> 10, (unsigned long long)r->offset,
                      (plat_now_ns() - t0) / 1e6, ok ? "" : " FAILED");
        }
    }
}
int smg_async_read(int32_t file, uint64_t offset, uint32_t size, void* dst) {
    if (gAsyncReadOff || gRoomActive || file < 0 || (uint32_t)file >= gCount) return 0;
    if (!gAsyncReady) {
        sys_sem_attr_t attr = {SYS_SEM_ATTR_PROTOCOL, SYS_SEM_ATTR_PSHARED, 0, 0, 0, "smgread"};
        static sys_ppu_thread_t t;
        if (sysSemCreate(&gAsyncSem, &attr, 0, 1 << 20) != 0) return 0;
        if (sysThreadCreate(&t, async_main, NULL, 1200, 64 * 1024, 0, (char*)"smg-asyncread") != 0) return 0;
        gAsyncReady = 1;
    }
    for (int k = 0; k < ASYNC_READS; k++) {
        AsyncRead* r = &gAsync[k];
        if (r->state != 0) continue;
        r->file = file, r->offset = offset, r->size = size, r->dst = dst;
        __sync_synchronize();
        r->state = 1;
        sysSemPost(gAsyncSem, 1);
        return k + 1;
    }
    return 0;
}
int smg_async_poll(int ticket) {
    if (ticket < 1 || ticket > ASYNC_READS) return -1;
    AsyncRead* r = &gAsync[ticket - 1];
    const int st = r->state;
    if (st == 3 || st == 4) {
        __sync_synchronize();
        r->state = 0;
        return st == 3 ? 1 : -1;
    }
    return 0;
}
int smg_async_wait(int ticket) {
    int r;
    while ((r = smg_async_poll(ticket)) == 0) sysUsleep(500);
    return r;
}
#else
int smg_async_read(int32_t file, uint64_t offset, uint32_t size, void* dst) { (void)file, (void)offset, (void)size, (void)dst; return 0; }
int smg_async_poll(int ticket) { (void)ticket; return -1; }
int smg_async_wait(int ticket) { (void)ticket; return -1; }
#endif
static int32_t svc_asset_read(void* user, int32_t file, uint64_t offset, uint32_t size, void* dst) {
    SVC_AT("asset_read", 1);
    (void)user;
    if (file < 0 || (uint32_t)file >= gCount) return -1;
    if (gRoomActive) {
        const int64_t r = room_read(file, offset, size, dst);
        if (r != -2) return (int32_t)r;
    }
    const StoreNode* n = &gNodes[file];
    if (offset > n->size) return -1;
    if (size > n->size - offset) size = (uint32_t)(n->size - offset);
    const uint64_t t0 = ledger_now();
    const int ok = store_read_at(n->position + offset, dst, size);
    slow_read_note(file, size, t0, "read");
    return ok ? (int32_t)size : -1;
}

/* The file's bytes for the process's life: mapped on Linux, read into memory on the PS3. */
static const void* svc_asset_map(void* user, int32_t file) {
    SVC_AT("asset_map", 1);
    (void)user;
    if (file < 0 || (uint32_t)file >= gCount) return NULL;
    if (room_file(file) >= 0 || room_folder(file)) { /* the room's: a copy for the process's life (a few KB) */
        NebulaAssetEntry e;
        entry_out(file, &e);
        uint8_t* m = malloc(e.length ? e.length : 1);
        if (m && room_read(file, 0, e.length, m) != (int64_t)e.length) { free(m); m = NULL; }
        return m;
    }
    const StoreNode* n = &gNodes[file];
    if (n->size == 0) return gNames; /* any valid address */
    /* Sound files (.aw wave groups, 75 MB by File Select; .ast music streams, 5-9 MB each): never in memory. Their
       addresses are virtual (audio.c): the mixer reads what its voices play from the store through a chunk cache. */
    {
        const char* nm = gNames + n->name;
        const size_t len = strlen(nm);
        if ((len > 3 && strcmp(nm + len - 3, ".aw") == 0) || (len > 4 && strcmp(nm + len - 4, ".ast") == 0))
            return audio_virtual_file(file);
    }
    if (getenv("SMG_MAPLOG") && n->size >= (256u << 10)) {
        char path[512] = "";
        for (uint32_t k = (uint32_t)file; k != 0 && k < gCount; k = gNodes[k].parent) {
            char t[512];
            snprintf(t, sizeof(t), "/%s%s", gNames + gNodes[k].name, path);
            snprintf(path, sizeof(path), "%s", t);
            if (gNodes[k].parent == k) break;
        }
        host_logf("asset_map %s: %llu KB", path, (unsigned long long)(n->size >> 10));
    }
    return plat_map(n->position, n->size);
}

/* Private asset copies of 1 MB and more in their own pages from lv2 (64 KB pages), given back to the system when the
   game lets them go: from the malloc heap, a galaxy's copies (30-40 MB) stayed in the heap as holes after the galaxy
   left, and the system's free memory never saw them again. Smaller ones stay in the heap. */
/* 256 KB since 2026-11-27: after four galaxy changes the heap held 83 MB from the system with 70 MB in use, its holes (the
   smaller copies, freed between galaxies) never given back, and Freezeflame's load ran the console out (4.8 MB free). The
   64 KB rounding costs at most a quarter of a 256 KB copy. */
#define PRIVATE_PAGES_MIN (256u << 10)
#define PRIVATE_SLOTS 2048
static struct { uintptr_t addr; size_t size; } gPrivatePages[PRIVATE_SLOTS];
/* The smaller copies (under PRIVATE_PAGES_MIN) in 1 MB pages of their own, one after the other in a page, the page given
   back to the system when its last copy goes (2026-12-29): in the heap, a galaxy's small copies left holes between the
   blocks that stay, and after 18 galaxies in a row the heap held 62 MB from the system for 48 MB in use; Freezeflame
   then had 1.4 MB free and its arena's next megabyte failed (a fresh boot there: 33-41 MB free). opt zoneoff 1: the heap. */
#define ZONE_PAGE (1u << 20)
#define ZONE_PAGES 256
#define ZONE_HEAD 32u
int gZoneOff;
static struct { uintptr_t addr; uint32_t used, live; } gZone[ZONE_PAGES];
static uint32_t gZoneBytes, gZonePages, gZonePagesPeak, gZoneFallbacks;
static void* zone_alloc(size_t size) {
#if defined(__PPU__)
    const uint32_t need = (uint32_t)((size + ZONE_HEAD + 31u) & ~(size_t)31u);
    if (gZoneOff || need > ZONE_PAGE) return NULL;
    int at = -1, empty = -1;
    for (int i = 0; i < ZONE_PAGES && at < 0; i++) {
        if (gZone[i].addr && gZone[i].used + need <= ZONE_PAGE) at = i;
        else if (!gZone[i].addr && empty < 0) empty = i;
    }
    if (at < 0) {
        sys_mem_addr_t a = 0;
        if (empty < 0 || sysMemoryAllocate(ZONE_PAGE, SYS_MEMORY_PAGE_SIZE_1M, &a) != 0 || !a) { gZoneFallbacks++; return NULL; }
        at = empty, gZone[at].addr = (uintptr_t)a, gZone[at].used = 0, gZone[at].live = 0;
        if (++gZonePages > gZonePagesPeak) gZonePagesPeak = gZonePages;
    }
    uint8_t* block = (uint8_t*)(gZone[at].addr + gZone[at].used);
    ((uint32_t*)block)[0] = need;
    gZone[at].used += need, gZone[at].live++;
    gZoneBytes += need;
    return block + ZONE_HEAD;
#else
    (void)size;
    return NULL;
#endif
}
static int zone_page(const void* m) {
    const uintptr_t p = (uintptr_t)m;
    for (int i = 0; i < ZONE_PAGES; i++)
        if (gZone[i].addr && p >= gZone[i].addr && p < gZone[i].addr + ZONE_PAGE) return i;
    return -1;
}
static uint32_t zone_size(const void* m) { return ((const uint32_t*)((const uint8_t*)m - ZONE_HEAD))[0]; }
static int zone_free(void* m) {
    const int i = zone_page(m);
    if (i < 0) return 0;
    gZoneBytes -= zone_size(m);
#if defined(__PPU__)
    if (--gZone[i].live == 0) {
        sysMemoryFree((sys_mem_addr_t)gZone[i].addr);
        gZone[i].addr = 0, gZone[i].used = 0;
        gZonePages--;
    }
#endif
    return 1;
}
static void* private_alloc(uint64_t size) {
#if defined(__PPU__)
    if (size < PRIVATE_PAGES_MIN) {
        void* z = zone_alloc((size_t)(size ? size : 1));
        if (z) return z;
    }
    if (size >= PRIVATE_PAGES_MIN) {
        const size_t bytes = ((size_t)size + 0xFFFFu) & ~(size_t)0xFFFFu;
        for (int i = 0; i < PRIVATE_SLOTS; i++)
            if (!gPrivatePages[i].addr) {
                sys_mem_addr_t a = 0;
                if (sysMemoryAllocate(bytes, SYS_MEMORY_PAGE_SIZE_64K, &a) != 0 || !a) break; /* none left: the heap's */
                gPrivatePages[i].addr = (uintptr_t)a, gPrivatePages[i].size = bytes;
                return (void*)(uintptr_t)a;
            }
    }
#endif
    return malloc(size ? (size_t)size : 1);
}
static int private_slot(const void* m) {
    for (int i = 0; i < PRIVATE_SLOTS; i++)
        if (gPrivatePages[i].addr && gPrivatePages[i].addr == (uintptr_t)m) return i;
    return -1;
}
#if defined(__PPU__)
static int64_t punch_size(const void* m);
#endif
static size_t private_size(void* m) {
    if (zone_page(m) >= 0) return zone_size(m);
#if defined(__PPU__)
    { const int64_t p = punch_size(m); if (p >= 0) return (size_t)p; }
#endif
    const int i = private_slot(m);
    return i >= 0 ? gPrivatePages[i].size : malloc_usable_size(m);
}
/* Punched copies (opt texpunch 1, 2026-12-29). An ObjectData folder's private copy goes on 64 KB pages of its own,
   mapped one after another in an address range of ours, so the pages holding nothing but texture pixels can be given back
   once the renderer has the texture (it keeps its own copy from registration on: render_core.c keep_source). The cook
   keeps the disc's CMPR textures as RGBA8 records (4-8x their size on the RSX), about half of each model file: Gusty
   Garden held 81 MB of private copies when the 18-galaxy replay ran out of memory entering it (1.4 MB free). A page given
   back is mapped to one shared filler page when lv2 lets it (a stray read finds zeros, not a fault), and comes back, read
   again from the store, when anything asks for its bytes (smg_bytes_present: the texture services before they read, the
   normal-map objects' colour swap). Never punched: records of layout L8 (FurLengthMap reads them), page headers. */
int gTexPunch = 1; /* opt texpunch: on by default since lab233/238 (galaxies 0-19 with no crash, Gusty low 1.4 -> 18.5 MB; Good Egg and Gusty shots texpunch 0/1 the same, one Gusty shot a frame apart). 0: off */
#if defined(__PPU__)
#define PUNCH_PAGE (64u << 10)
#define PUNCH_PAGES 4096u /* 256 MB of addresses */
#define PUNCH_COPIES 768
static uintptr_t gPunchBase;
static int gPunchState; /* 0 untried, 1 ready, -1 refused */
static uint32_t gPunchMem[PUNCH_PAGES]; /* the memory mapped at each page: 0 none, gPunchFiller the filler */
static uint8_t gPunchUsed[PUNCH_PAGES], gPunchHole[PUNCH_PAGES];
static sys_mem_id_t gPunchFiller;
static int gPunchFillerOk = -1; /* -1 untried */
static struct { uint32_t first, pages, size; uint64_t position; } gPunchCopy[PUNCH_COPIES];
static uint32_t gPunchHoles, gPunchHolesPeak, gPunchRestored, gPunchFails, gPunchCopies;
static volatile int gPunchLock;
static void punch_lock(void) { while (__sync_lock_test_and_set(&gPunchLock, 1)) {} }
static void punch_unlock(void) { __sync_lock_release(&gPunchLock); }
static int punch_ready(void) {
    if (gPunchState) return gPunchState > 0;
    sys_mem_addr_t a = 0;
    const s32 r = sysMMapperAllocateAddress((size_t)PUNCH_PAGES * PUNCH_PAGE, SYS_MEMORY_PAGE_SIZE_64K | SYS_MEMORY_ACCESS_RIGHT_ANY, 0x10000000u, &a);
    gPunchState = r == 0 && a ? 1 : -1;
    gPunchBase = (uintptr_t)a;
    host_logf("[punch] address range at %08x (%d)", (unsigned)a, (int)r);
    return gPunchState > 0;
}
static int punch_copy_of(uintptr_t p) {
    for (int i = 0; i < PUNCH_COPIES; i++)
        if (gPunchCopy[i].pages && p >= gPunchBase + (uintptr_t)gPunchCopy[i].first * PUNCH_PAGE &&
            p < gPunchBase + (uintptr_t)(gPunchCopy[i].first + gPunchCopy[i].pages) * PUNCH_PAGE) return i;
    return -1;
}
static void punch_unmap_page(uint32_t page) {
    if (!gPunchMem[page]) return;
    sys_mem_id_t id = 0;
    sysMMapperUnmapMemory((sys_mem_addr_t)(gPunchBase + (uintptr_t)page * PUNCH_PAGE), &id);
    if (gPunchMem[page] != gPunchFiller || !gPunchHole[page]) sysMMapperFreeMemory(id);
    gPunchMem[page] = 0;
}
static int punch_map_new(uint32_t page) {
    sys_mem_id_t id = 0;
    if (sysMMapperAllocateMemory(PUNCH_PAGE, SYS_MEMORY_PAGE_SIZE_64K, &id) != 0) return 0;
    if (sysMMapperMapMemory((sys_mem_addr_t)(gPunchBase + (uintptr_t)page * PUNCH_PAGE), id, SYS_MEMORY_PROT_READ_WRITE) != 0) {
        sysMMapperFreeMemory(id);
        return 0;
    }
    gPunchMem[page] = id;
    return 1;
}
static void punch_free_pages(uint32_t first, uint32_t pages) {
    for (uint32_t k = first; k < first + pages; k++) {
        punch_unmap_page(k);
        if (gPunchHole[k]) gPunchHole[k] = 0, gPunchHoles--;
        gPunchUsed[k] = 0;
    }
}
/* size bytes on fresh pages, or NULL (the caller takes the usual way) */
static void* punch_alloc(uint64_t size, uint64_t position) {
    if (!gTexPunch || size < PRIVATE_PAGES_MIN) return NULL;
    punch_lock();
    void* out = NULL;
    if (punch_ready()) {
        const uint32_t pages = (uint32_t)((size + PUNCH_PAGE - 1) / PUNCH_PAGE);
        uint32_t run = 0, first = 0;
        for (uint32_t k = 0; k < PUNCH_PAGES && run < pages; k++) {
            if (gPunchUsed[k]) run = 0;
            else if (run++ == 0) first = k;
        }
        int slot = -1;
        for (int i = 0; i < PUNCH_COPIES && slot < 0; i++)
            if (!gPunchCopy[i].pages) slot = i;
        if (run >= pages && slot >= 0) {
            uint32_t made = 0;
            while (made < pages && punch_map_new(first + made)) gPunchUsed[first + made] = 1, made++;
            if (made == pages) {
                gPunchCopy[slot].first = first, gPunchCopy[slot].pages = pages, gPunchCopy[slot].size = (uint32_t)size;
                gPunchCopy[slot].position = position;
                gPunchCopies++;
                out = (void*)(gPunchBase + (uintptr_t)first * PUNCH_PAGE);
            } else {
                punch_free_pages(first, made);
                gPunchFails++;
            }
        }
    }
    punch_unlock();
    return out;
}
static int punch_free(void* m) {
    if (gPunchState <= 0) return 0;
    punch_lock();
    const int i = punch_copy_of((uintptr_t)m);
    if (i >= 0) {
        punch_free_pages(gPunchCopy[i].first, gPunchCopy[i].pages);
        gPunchCopy[i].pages = 0;
        gPunchCopies--;
    }
    punch_unlock();
    return i >= 0;
}
/* The bytes the copy holds (pages given back not counted). */
static int64_t punch_size(const void* m) {
    if (gPunchState <= 0) return -1;
    const int i = punch_copy_of((uintptr_t)m);
    if (i < 0) return -1;
    uint32_t holes = 0;
    for (uint32_t k = gPunchCopy[i].first; k < gPunchCopy[i].first + gPunchCopy[i].pages; k++) holes += gPunchHole[k];
    return (int64_t)(gPunchCopy[i].pages - holes) * PUNCH_PAGE;
}
/* Gives back the pages wholly inside [p, p + n) of a punched copy. */
static void punch_range(const void* p, uint32_t n) {
    if (gPunchState <= 0 || !n) return;
    const uintptr_t a = (uintptr_t)p, e = a + n;
    if (a < gPunchBase || e > gPunchBase + (uintptr_t)PUNCH_PAGES * PUNCH_PAGE) return;
    punch_lock();
    const int i = punch_copy_of(a);
    if (i >= 0) {
        const uintptr_t first = (a - gPunchBase + PUNCH_PAGE - 1) / PUNCH_PAGE, end = (e - gPunchBase) / PUNCH_PAGE;
        for (uintptr_t k = first; k < end && k < gPunchCopy[i].first + gPunchCopy[i].pages; k++) {
            if (gPunchHole[k]) continue;
            punch_unmap_page((uint32_t)k);
            if (gPunchFillerOk != 0) {
                if (!gPunchFiller && sysMMapperAllocateMemory(PUNCH_PAGE, SYS_MEMORY_PAGE_SIZE_64K, &gPunchFiller) != 0) gPunchFiller = 0, gPunchFillerOk = 0;
                if (gPunchFiller) {
                    const s32 r = sysMMapperMapMemory((sys_mem_addr_t)(gPunchBase + k * PUNCH_PAGE), gPunchFiller, SYS_MEMORY_PROT_READ_WRITE);
                    if (gPunchFillerOk < 0) host_logf("[punch] the filler page mapped twice: %d", (int)r);
                    if (r == 0) gPunchMem[k] = gPunchFiller, gPunchFillerOk = 1;
                    else if (gPunchFillerOk < 0) gPunchFillerOk = 0;
                }
            }
            gPunchHole[k] = 1, gPunchHoles++;
            gPrivateLive -= PUNCH_PAGE;
        }
        if (gPunchHoles > gPunchHolesPeak) gPunchHolesPeak = gPunchHoles;
    }
    punch_unlock();
}
#endif
/* Pages of [p, p + n) that were given back are mapped again and read again from the store. */
void smg_bytes_present(const void* p, uint32_t n) {
#if defined(__PPU__)
    if (gPunchState <= 0 || !n) return;
    const uintptr_t a = (uintptr_t)p, e = a + n;
    if (e <= gPunchBase || a >= gPunchBase + (uintptr_t)PUNCH_PAGES * PUNCH_PAGE) return;
    punch_lock();
    const int i = punch_copy_of(a);
    if (i >= 0) {
        const uintptr_t first = (a - gPunchBase) / PUNCH_PAGE, end = (e - gPunchBase + PUNCH_PAGE - 1) / PUNCH_PAGE;
        for (uintptr_t k = first; k < end && k < gPunchCopy[i].first + gPunchCopy[i].pages; k++) {
            if (!gPunchHole[k]) continue;
            punch_unmap_page((uint32_t)k);
            if (!punch_map_new((uint32_t)k)) { gPunchFails++; continue; } /* nothing mapped: a read faults (logged on the way) */
            const uint64_t at = (uint64_t)(k - gPunchCopy[i].first) * PUNCH_PAGE;
            const uint64_t want = at + PUNCH_PAGE <= gPunchCopy[i].size ? PUNCH_PAGE : gPunchCopy[i].size - at;
            store_read_at(gPunchCopy[i].position + at, (void*)(gPunchBase + k * PUNCH_PAGE), (size_t)want);
            gPunchHole[k] = 0, gPunchHoles--, gPunchRestored++;
            gPrivateLive += PUNCH_PAGE;
        }
    }
    punch_unlock();
#else
    (void)p, (void)n;
#endif
}
/* Whether p lies in a punched copy (ModelData::load hands such a model's textures over at once; opt texpunch 2: not). */
int smg_punch_owns(const void* p) {
#if defined(__PPU__)
    return gTexPunch == 1 && gPunchState > 0 && (uintptr_t)p >= gPunchBase && (uintptr_t)p < gPunchBase + (uintptr_t)PUNCH_PAGES * PUNCH_PAGE;
#else
    (void)p;
    return 0;
#endif
}
/* After the renderer took a texture: its pixels' pages go (opt texpunch). */
static void punch_texture(const NebulaTextureImage* i) {
#if defined(__PPU__)
    if (gPunchState <= 0 || !i || i->format != NEBULA_TEXTURE_IMAGE || i->size <= NEBULA_TEXTURE_HEADER) return;
    const NebulaTexture* rec = nebula_texture_record(i->bytes);
    if (!rec || rec->layout == NEBULA_TEXTURE_L8) return;
    punch_range((const uint8_t*)i->bytes + NEBULA_TEXTURE_HEADER, i->size - NEBULA_TEXTURE_HEADER);
#else
    (void)i;
#endif
}
void punch_report(char* out, unsigned size) {
#if defined(__PPU__)
    snprintf(out, size, "punched copies %u, %u KB given back (most %u KB), %u pages back again, %u refused, filler %d", gPunchCopies,
             gPunchHoles * 64u, gPunchHolesPeak * 64u, gPunchRestored, gPunchFails, gPunchFillerOk);
#else
    if (size) out[0] = 0;
#endif
}
static void private_free(void* m) {
    if (!m) return;
    if (zone_free(m)) return;
#if defined(__PPU__)
    if (punch_free(m)) return;
#endif
    const int i = private_slot(m);
#if defined(__PPU__)
    if (i >= 0) {
        sysMemoryFree((sys_mem_addr_t)gPrivatePages[i].addr);
        gPrivatePages[i].addr = 0, gPrivatePages[i].size = 0;
        return;
    }
#endif
    free(m);
}

static void* svc_asset_map_private(void* user, int32_t file) {
    SVC_AT("asset_map_private", 1);
    (void)user;
    if (file < 0 || (uint32_t)file >= gCount) return NULL;
    if (room_file(file) >= 0 || room_folder(file)) {
        NebulaAssetEntry e;
        entry_out(file, &e);
        void* m = private_alloc(e.length);
        if (m && room_read(file, 0, e.length, m) != (int64_t)e.length) { private_free(m); m = NULL; }
        if (m) gPrivateLive += (int64_t)private_size(m);
        if (room_folder(file)) host_logf("[room] %s served with the room's tables (%u bytes)", ROOM_FOLDER, e.length);
        return m;
    }
    const StoreNode* n = &gNodes[file];
    void* m = NULL;
#if defined(__PPU__)
    if (gTexPunch && n->parent < gCount && !strcmp(gNames + gNodes[n->parent].name, "ObjectData")) m = punch_alloc(n->size, n->position);
#endif
    if (!m) m = private_alloc(n->size);
    const uint64_t t0 = ledger_now();
    if (m && n->size && !store_read_at(n->position, m, (size_t)n->size)) {
        private_free(m);
        return NULL;
    }
    slow_read_note(file, n->size, t0, "map");
    if (m) gPrivateLive += (int64_t)private_size(m);
    if (n->size >= (1u << 20)) host_logf("private copy of %s: %llu KB (private copies %lld KB)", gNames + n->name, (unsigned long long)(n->size >> 10), (long long)(gPrivateLive >> 10));
    return m;
}

static void svc_asset_unmap(void* user, void* data, uint64_t size) {
    SVC_AT("asset_unmap", 1);
    (void)user, (void)size;
    if (data) gPrivateLive -= (int64_t)private_size(data);
    private_free(data); /* only asset_map_private's blocks come back here */
}

static const char* svc_game_id(void* user) {
    SVC_AT("game_id", 1);
    (void)user;
    return gGameId;
}

/* ---- memory ------------------------------------------------------------------------------------------------- */

static uint64_t gHeapAllocBytes;
/* The game's heap blocks still held (malloc_usable_size, gHeapLive), for the memory report; blocks of 1 MB or more are logged. */
static void* svc_heap_alloc(void* user, size_t size) {
    SVC_AT("heap_alloc", 0);
    gHeapAllocBytes += size;
    (void)user;
    void* m = malloc(size);
    if (m) gHeapLive += (int64_t)malloc_usable_size(m);
    static int sBig;
    if (size >= (1u << 20) && sBig < 60) sBig++, host_logf("game heap block of %zu KB (game heap %lld KB)", size >> 10, (long long)(gHeapLive >> 10));
    return m;
}
static void* svc_heap_realloc(void* user, void* data, size_t size) {
    SVC_AT("heap_realloc", 0);
    (void)user;
    if (data) gHeapLive -= (int64_t)malloc_usable_size(data);
    void* m = realloc(data, size);
    if (m) gHeapLive += (int64_t)malloc_usable_size(m);
    return m;
}
static void svc_heap_free(void* user, void* data) {
    SVC_AT("heap_free", 0);
    (void)user;
    if (data) gHeapLive -= (int64_t)malloc_usable_size(data);
    free(data);
}

/* The renderer's big passing blocks (texture records, decoded levels, upload copies; 256 KB and more) on pages of their
   own, given back to the system when freed. From the heap they left it holding 13 MB more than it used (lab209: 61.7 MB
   from the system, 48.4 in use) when the part-3 replay ran out of memory entering Freezeflame (2026-12-29): the heap
   never returns what it took. 1 MB pages from 768 KB, else 64 KB ones (the arenas take 1 MB pages); the heap when the
   system has none. opt bigheap 1: the heap, as before. smg_big_free takes the heap's blocks too. */
int gBigHeap;
#define BIG_SLOTS 1024
static struct { uintptr_t addr; uint32_t size; } gBig[BIG_SLOTS];
static uint32_t gBigLive, gBigPeak, gBigFallbacks; /* KB */
void* smg_big_alloc(size_t size) {
#if defined(__PPU__)
    if (size >= (256u << 10) && !gBigHeap) {
        const int big = size >= (768u << 10);
        const size_t unit = big ? (1u << 20) : (64u << 10), bytes = (size + unit - 1) & ~(unit - 1);
        for (int i = 0; i < BIG_SLOTS; i++)
            if (!gBig[i].addr) {
                sys_mem_addr_t a = 0;
                if (sysMemoryAllocate(bytes, big ? SYS_MEMORY_PAGE_SIZE_1M : SYS_MEMORY_PAGE_SIZE_64K, &a) != 0 || !a) { gBigFallbacks++; break; }
                gBig[i].addr = (uintptr_t)a, gBig[i].size = (uint32_t)bytes;
                gBigLive += (uint32_t)(bytes >> 10);
                if (gBigLive > gBigPeak) gBigPeak = gBigLive;
                return (void*)(uintptr_t)a;
            }
    }
#endif
    return memalign(128, size ? size : 1);
}
void smg_big_free(void* p) {
    if (!p) return;
#if defined(__PPU__)
    if (!((uintptr_t)p & 0xFFFFu))
        for (int i = 0; i < BIG_SLOTS; i++)
            if (gBig[i].addr == (uintptr_t)p) {
                sysMemoryFree((sys_mem_addr_t)gBig[i].addr);
                gBigLive -= gBig[i].size >> 10;
                gBig[i].addr = 0, gBig[i].size = 0;
                return;
            }
#endif
    free(p);
}
void smg_big_report(char* out, size_t size) {
    void punch_report(char* out, unsigned size);
    char p[128];
    punch_report(p, sizeof(p));
    snprintf(out, size, "big blocks %u KB (most %u KB), %u from the heap; small copies %u KB in %u pages (most %u), %u to the heap; %s", gBigLive, gBigPeak,
             gBigFallbacks, gZoneBytes >> 10, gZonePages, gZonePagesPeak, gZoneFallbacks, p);
}

/* render_core.c's reserved space (its texture records). */
void* smg_mem_reserve(uint64_t size) { return plat_reserve(size); }
int smg_mem_commit(void* start, uint64_t size) { return plat_commit(start, size); }
static void* svc_memory_reserve(void* user, uint64_t size) {
    SVC_AT("memory_reserve", 1);
    (void)user;
    void* block = plat_reserve(size);
    if (!block) host_logf("memory_reserve(%llu MiB) failed", (unsigned long long)(size >> 20));
    return block;
}
static int svc_memory_commit(void* user, void* start, uint64_t size) {
    SVC_AT("memory_commit", 1);
    (void)user;
    int ok;
    LEDGER(LEDGER_COMMIT, ok = plat_commit(start, size));
    if (!ok) host_logf("memory_commit(%llu KiB) failed", (unsigned long long)(size >> 10));
    return ok;
}
static void svc_memory_decommit(void* user, void* start, uint64_t size) {
    SVC_AT("memory_decommit", 1); (void)user; plat_decommit(start, size); }
static void svc_memory_release(void* user, void* start, uint64_t size) {
    SVC_AT("memory_release", 1); (void)user; plat_release(start, size); }

/* ---- time --------------------------------------------------------------------------------------------------- */

static uint64_t now_ns(void) { return plat_now_ns(); }
uint64_t smg_now_ns(void) { return plat_now_ns(); } /* render_core's timing */
enum { GAME_PHASES = 6 };
static uint64_t gPhaseStart[GAME_PHASES], gPhaseNs[GAME_PHASES], gPhaseMax[GAME_PHASES];
static uint32_t gPhaseCount[GAME_PHASES];
#if defined(SMG_PROFILE)
#define PROF_SLOTS 8192u
typedef struct ProfSlot { void* fn; uint32_t excl, incl; } ProfSlot;
static ProfSlot gProf[PROF_SLOTS], gProfR[PROF_SLOTS];
int gProfPhaseOnly = -1; /* lab command profphase <0-5>: only that phase's samples go into the game thread's table */
static uint32_t gProfSamplesR, gProfIdleR;
static ProfSlot* prof_slot_in(ProfSlot* table, void* fn) {
    uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) & (PROF_SLOTS - 1);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (table[h].fn == fn) return &table[h];
        if (!table[h].fn) { table[h].fn = fn; return &table[h]; }
    }
    return NULL;
}
static void prof_sample_render(void) {
    static void* seen[64];
    if (!gProfTlsR) return;
    gProfSamplesR++;
    uint32_t d = gProfDepthR;
    if (d == 0) { gProfIdleR++; return; }
    if (d > PROF_DEPTH) d = PROF_DEPTH;
    ProfSlot* top = prof_slot_in(gProfR, gProfStackR[d - 1]);
    if (top) top->excl++;
    uint32_t n = 0;
    for (uint32_t k = 0; k < d; k++) {
        void* fn = gProfStackR[k];
        uint32_t j = 0;
        while (j < n && seen[j] != fn) j++;
        if (j < n) continue;
        if (n < 64) seen[n++] = fn;
        ProfSlot* sl = prof_slot_in(gProfR, fn);
        if (sl) sl->incl++;
    }
}
static uint32_t gProfSamples, gProfPhaseSamples[GAME_PHASES + 1], gProfDropped;
static ProfSlot* prof_slot(void* fn) {
    uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) & (PROF_SLOTS - 1);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (gProf[h].fn == fn) return &gProf[h];
        if (!gProf[h].fn) { gProf[h].fn = fn; return &gProf[h]; }
    }
    return NULL;
}
/* The samples of the current game phase alone (its own small table, emptied when a phase begins): a phase over 25 ms
   logs its hottest functions after its [spike] line ([sprof], the same form as [prof]: tools/prof.py names them). */
#define SPROF_SLOTS 1024u
static ProfSlot gSprof[SPROF_SLOTS];
static volatile uint32_t gSprofGen, gSprofSamples;
static void sprof_add(void* fn, int top) {
    uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) & (SPROF_SLOTS - 1);
    for (uint32_t k = 0; k < 32; k++, h = (h + 1) & (SPROF_SLOTS - 1)) {
        if (gSprof[h].fn == fn || !gSprof[h].fn) {
            gSprof[h].fn = fn;
            if (top) gSprof[h].excl++;
            gSprof[h].incl++;
            return;
        }
    }
}
static void sprof_report(void) {
    smg_log("[host] stage spike-profile\n");
    smg_log("[sprof] %u samples in the phase\n", gSprofSamples);
    for (int pass = 0; pass < 2; pass++) {
        static uint8_t taken[SPROF_SLOTS];
        memset(taken, 0, sizeof(taken));
        for (int rank = 0; rank < (pass ? 24 : 12); rank++) {
            int best = -1;
            for (uint32_t k = 0; k < SPROF_SLOTS; k++) {
                const uint32_t v = pass ? gSprof[k].incl : gSprof[k].excl;
                if (gSprof[k].fn && !taken[k] && v && (best < 0 || v > (pass ? gSprof[best].incl : gSprof[best].excl))) best = (int)k;
            }
            if (best < 0) break;
            taken[best] = 1;
            smg_log("[sprof] %s %2d %p %u excl %u incl\n", pass ? "incl" : "excl", rank, gSprof[best].fn, gSprof[best].excl, gSprof[best].incl);
        }
    }
}
static void prof_main(void* arg) {
    (void)arg;
    static void* seen[64];
    static uint32_t sprofGen;
    for (;;) {
        sysUsleep(1000);
        prof_sample_render();
        if (!gProfTls) continue;
        const int phase = gProfPhase;
        gProfSamples++;
        gProfPhaseSamples[phase >= 0 && phase < GAME_PHASES ? phase : GAME_PHASES]++;
        if (phase < 0) continue; /* between phases: waiting on the frame, not the game's work */
        if (sprofGen != gSprofGen) { memset(gSprof, 0, sizeof(gSprof)); gSprofSamples = 0; sprofGen = gSprofGen; }
        {
            uint32_t sd = gProfDepth;
            if (sd > PROF_DEPTH) sd = PROF_DEPTH;
            gSprofSamples++;
            for (uint32_t k = 0; k < sd; k++) {
                uint32_t j = 0;
                while (j < k && gProfStack[j] != gProfStack[k]) j++;
                if (j == k) sprof_add(gProfStack[k], k + 1 == sd);
            }
        }
        if (gProfPhaseOnly >= 0 && phase != gProfPhaseOnly) continue; /* lab: profphase <n> */
        uint32_t d = gProfDepth;
        if (d == 0) continue;
        if (d > PROF_DEPTH) d = PROF_DEPTH;
        ProfSlot* top = prof_slot(gProfStack[d - 1]);
        if (top) top->excl++; else gProfDropped++;
        uint32_t n = 0;
        for (uint32_t k = 0; k < d; k++) {
            void* fn = gProfStack[k];
            uint32_t j = 0;
            while (j < n && seen[j] != fn) j++;
            if (j < n) continue; /* recursion: once a sample */
            if (n < 64) seen[n++] = fn;
            ProfSlot* s = prof_slot(fn);
            if (s) s->incl++;
        }
    }
}
static void prof_report(void) {
    static const char* const names[GAME_PHASES + 1] = {"update", "animation", "extra-steps", "capture", "draw-list", "frame-end", "between"};
    if (!gProfSamples) return;
    char line[256];
    int at = snprintf(line, sizeof(line), "[prof] %u samples:", gProfSamples);
    for (int i = 0; i <= GAME_PHASES; i++) at += snprintf(line + at, sizeof(line) - at, " %s %u", names[i], gProfPhaseSamples[i]);
    smg_log("%s; %u lost\n", line, gProfDropped);
    for (int pass = 0; pass < 2; pass++) {
        static uint8_t taken[PROF_SLOTS];
        memset(taken, 0, sizeof(taken));
        for (int rank = 0; rank < 90; rank++) {
            int best = -1;
            for (uint32_t k = 0; k < PROF_SLOTS; k++) {
                const uint32_t v = pass ? gProf[k].incl : gProf[k].excl;
                if (gProf[k].fn && !taken[k] && v && (best < 0 || v > (pass ? gProf[best].incl : gProf[best].excl))) best = (int)k;
            }
            if (best < 0) break;
            taken[best] = 1;
            smg_log("[prof] %s %2d %p %u excl %u incl\n", pass ? "incl" : "excl", rank, gProf[best].fn, gProf[best].excl, gProf[best].incl);
        }
    }
    memset(gProf, 0, sizeof(gProf));
    gProfSamples = gProfDropped = 0;
    memset(gProfPhaseSamples, 0, sizeof(gProfPhaseSamples));
    if (gProfSamplesR) {
        smg_log("[rprof] %u samples: %u outside the renderer's functions (waiting)\n", gProfSamplesR, gProfIdleR);
        for (int pass = 0; pass < 2; pass++) {
            static uint8_t taken[PROF_SLOTS];
            memset(taken, 0, sizeof(taken));
            for (int rank = 0; rank < 40; rank++) {
                int best = -1;
                for (uint32_t k = 0; k < PROF_SLOTS; k++) {
                    const uint32_t v = pass ? gProfR[k].incl : gProfR[k].excl;
                    if (gProfR[k].fn && !taken[k] && v && (best < 0 || v > (pass ? gProfR[best].incl : gProfR[best].excl))) best = (int)k;
                }
                if (best < 0) break;
                taken[best] = 1;
                smg_log("[rprof] %s %2d %p %u excl %u incl\n", pass ? "incl" : "excl", rank, gProfR[best].fn, gProfR[best].excl, gProfR[best].incl);
            }
        }
        memset(gProfR, 0, sizeof(gProfR));
        gProfSamplesR = gProfIdleR = 0;
    }
}
#endif
static uint64_t gLabPhaseNs[GAME_PHASES], gLabPhaseMax[GAME_PHASES]; /* the lab's 2 s windows (lab_tick) */
void nebula_ps3_game_phase(unsigned int phase, unsigned int begin) {
    if (phase >= GAME_PHASES) return;
    if (phase == 0 && begin) { extern void smg_animation_frame_begin(void); smg_animation_frame_begin(); }
    {
        /* An experiment (opt smtprio): the PPU's two hardware threads share one core; "or 1,1,1" asks the core to give the
           thread that runs it fewer dispatch slots than the other ("or 2,2,2": the usual share). 1: the render thread
           low while it draws (render_core.c); 2: the game thread low. */
        extern int gSmtPrio;
        if (gSmtPrio == 2) __asm__ volatile("or 1,1,1"); else __asm__ volatile("or 2,2,2");
    }
#if defined(SMG_PROFILE)
    if (!gProfTls) {
        uint64_t tls;
        __asm__ volatile("mr %0, 13" : "=r"(tls));
        gProfDepth = 0;
        gProfTls = tls;
        static sys_ppu_thread_t t;
        sysThreadCreate(&t, prof_main, NULL, 200, 64 * 1024, 0, (char*)"smg-prof");
    }
    gProfPhase = begin ? (int)phase : -1;
    if (begin) gSprofGen++;
#endif
    const uint64_t now = plat_now_ns();
    static uint64_t ledgerAt[LEDGER_COUNT], ledgerBytesAt;
    static uint32_t ledgerCallsAt[LEDGER_COUNT];
    if (!gLedgerThread) sysThreadGetId(&gLedgerThread);
    if (begin) {
        gPhaseStart[phase] = now;
        memcpy(ledgerAt, gLedgerNs, sizeof(ledgerAt)), memcpy(ledgerCallsAt, gLedgerCalls, sizeof(ledgerCallsAt)), ledgerBytesAt = gLedgerBytes;
    } else {
        const uint64_t dt = now - gPhaseStart[phase];
        static uint32_t sSpikes;
        if (dt > 25000000ull && sSpikes < 200) {
            static const char* const pn[GAME_PHASES] = {"update", "animation", "extra-steps", "capture", "draw-list", "frame-end"};
            sSpikes++;
            const double other = (double)dt - (double)(gLedgerNs[0] - ledgerAt[0]) - (double)(gLedgerNs[1] - ledgerAt[1]) -
                                 (double)(gLedgerNs[2] - ledgerAt[2]) - (double)(gLedgerNs[3] - ledgerAt[3]) - (double)(gLedgerNs[4] - ledgerAt[4]);
            host_logf("[spike] frame %u %s %.1f ms: file reads %.1f ms (%u, %llu KB), texture registers %.1f ms (%u), model registers "
                      "%.1f ms (%u), memory commits %.1f ms (%u), render lock %.1f ms, the rest %.1f ms", gFrames, pn[phase], dt / 1e6,
                      (gLedgerNs[0] - ledgerAt[0]) / 1e6, gLedgerCalls[0] - ledgerCallsAt[0], (unsigned long long)((gLedgerBytes - ledgerBytesAt) >> 10),
                      (gLedgerNs[1] - ledgerAt[1]) / 1e6, gLedgerCalls[1] - ledgerCallsAt[1], (gLedgerNs[2] - ledgerAt[2]) / 1e6,
                      gLedgerCalls[2] - ledgerCallsAt[2], (gLedgerNs[3] - ledgerAt[3]) / 1e6, gLedgerCalls[3] - ledgerCallsAt[3],
                      (gLedgerNs[4] - ledgerAt[4]) / 1e6, other / 1e6);
#if defined(SMG_PROFILE)
            sprof_report();
#endif
        }
        gLabPhaseNs[phase] += dt;
        if (dt > gLabPhaseMax[phase]) gLabPhaseMax[phase] = dt;
        gPhaseNs[phase] += dt;
        if (dt > gPhaseMax[phase]) gPhaseMax[phase] = dt;
        gPhaseCount[phase]++;
    }
}
static uint64_t ledger_now(void) { return plat_now_ns(); }
static void report_game_phases(void) {
    static const char* const names[GAME_PHASES] = {"update", "animation", "extra-steps", "capture", "draw-list", "frame-end"};
#if defined(SMG_PROFILE)
    prof_report();
#endif
    for (unsigned int i = 0; i < GAME_PHASES; ++i) {
        host_logf("game-phase %s: %.2f ms mean, %.2f ms max (%u samples)", names[i],
            gPhaseCount[i] ? (double)gPhaseNs[i] / gPhaseCount[i] / 1e6 : 0.0,
            (double)gPhaseMax[i] / 1e6, gPhaseCount[i]);
        gPhaseNs[i] = gPhaseMax[i] = 0, gPhaseCount[i] = 0;
    }
}


static uint64_t svc_clock_ns(void* user) {
    SVC_AT("clock_ns", 0);
    (void)user;
    return now_ns();
}

static int64_t svc_calendar_ns(void* user) {
    SVC_AT("calendar_ns", 0);
    (void)user;
    return (plat_seconds_since_1970() - 946684800ll) * 1000000000ll; /* from 2000-01-01 00:00 */
}

#if defined(__PPU__)
/* Cleanup only after renderer command production has stopped. The watchdog
   independently terminates the process if a system cleanup call does not return. */
static int render_thread_stop(void);
static void leave_cleanly(void) {
    gExitStartedUs = sysGetSystemTime();
    host_logf("exit requested: %s (frame %u)", gExitReason, gFrames);
    plat_step("exit: stopping renderer");
    if (!render_thread_stop()) {
        plat_step("exit: renderer stop timed out; terminating process");
        sysProcessExit(0);
    }
    plat_step("exit: draining GPU");
    const int gpuDone = render_rsx_shutdown();
    host_logf("exit: GPU drain %s", gpuDone ? "complete" : "timed out");
    plat_step("exit: stopping audio");
    spu_jobs_shutdown();
    const int audioDone = audio_shutdown();
    host_logf("exit: audio stop %s", audioDone ? "complete" : "timed out");
    plat_step("exit: calling sysProcessExit");
    /* exit() invokes unrelated game/runtime destructors while worker threads
       exist. Saves and diagnostic log writes are already flushed synchronously. */
    log_flush_now();
    lab_done(0);
    sysProcessExit(0);
}
#endif

static uint64_t gNextFrameNs;
static uint32_t gFrames;
static int gSwitch[5]; /* USRDIR switches: no_render_thread, no_audio, no_spu, res720, own_ring */


#if defined(__PPU__)
/* ---- the render thread: the PPU's second thread draws frame N while the game builds frame N + 1 ------------------
   submit_frame posts the list to a mailbox and returns (the game never waits: a list still waiting when the next comes
   is released undrawn). The render thread draws one list at a time holding gRenderLock, which the game thread's
   registrations (textures, models, materials...) also take: the renderer's state changes only between frames. */
#include <sys/cond.h>
#include <sys/mutex.h>
static void tex_updates_apply(void);
static sys_mutex_t gRenderLock, gMailLock;
static sys_cond_t gMailCond;
static NebulaFrameList* volatile gMail;
static int gRenderThreaded;
#if defined(__PPU__)
static sys_ppu_thread_t* gRenderThreadId; /* render_priority_step */
#endif
static uint32_t gRenderStop, gRenderStopped;

/* What each thread is doing, and since when (the watchdog's report on a console that stalls). */
static volatile const char* gRenderState = "not started";
static volatile uint64_t gRenderSince;
static volatile const char* gGameWait = "";
static volatile uint64_t gGameWaitSince;
static volatile int gLockHolder; /* 1 the game thread, 2 the render thread */
static uint64_t state_clock(void) { return (uint64_t)sysGetSystemTime(); } /* microseconds */
#define RSTATE(what) (gRenderState = (what), gRenderSince = state_clock())
static uint64_t gLockWaitNs; /* the game thread's waits for the render lock (logged every 600 frames) */
static uint64_t lock_clock(void) { return (uint64_t)sysGetSystemTime() * 1000ull; }
static void render_lock(void) {
    if (!gRenderThreaded) return;
    if (sysMutexTryLock(gRenderLock) == 0) {
        gLockHolder = 1;
        return;
    }
    const uint64_t t = lock_clock();
    gGameWait = "the render lock", gGameWaitSince = sysGetSystemTime();
    LEDGER(LEDGER_LOCK, sysMutexLock(gRenderLock, 0));
    gGameWait = "";
    gLockHolder = 1;
    gLockWaitNs += lock_clock() - t;
}
static void render_unlock(void) {
    if (!gRenderThreaded) return;
    gLockHolder = 0;
    sysMutexUnlock(gRenderLock);
}


static void render_thread_main(void* arg) {
    (void)arg;
#if defined(SMG_PROFILE)
    { uint64_t tls; __asm__ volatile("mr %0, 13" : "=r"(tls)); gProfDepthR = 0; gProfTlsR = tls; }
#endif
    for (;;) {
        if (__atomic_load_n(&gRenderStop, __ATOMIC_ACQUIRE)) break;
        RSTATE("waiting for a frame");
        sysMutexLock(gMailLock, 0);
        while (!gMail && !__atomic_load_n(&gRenderStop, __ATOMIC_ACQUIRE)) sysCondWait(gMailCond, 0);
        if (__atomic_load_n(&gRenderStop, __ATOMIC_ACQUIRE)) {
            if (gMail) __atomic_store_n(&gMail->released, 1u, __ATOMIC_RELEASE), gMail = NULL;
            sysMutexUnlock(gMailLock);
            break;
        }
        NebulaFrameList* l = gMail;
        gMail = NULL;
        sysCondSignal(gMailCond); /* the game thread may post the next */
        sysMutexUnlock(gMailLock);
        RSTATE("waiting for the flip");
        render_rsx_wait_flip(); /* the display's refresh: without the lock, so registrations need not wait for it */
        if (__atomic_load_n(&gRenderStop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&l->released, 1u, __ATOMIC_RELEASE);
            break;
        }
        RSTATE("waiting for the render lock");
        sysMutexLock(gRenderLock, 0);
        gLockHolder = 2;
        RSTATE("drawing");
        tex_updates_apply();
        render_submit(NULL, l); /* releases the list */
        __asm__ volatile("or 2,2,2"); /* medium again (an experiment: gSmtPrio, render_core.c draw_item) */
        gLockHolder = 0;
        sysMutexUnlock(gRenderLock);
    }
    RSTATE("stopped");
    __atomic_store_n(&gRenderStopped, 1u, __ATOMIC_RELEASE);
    sysThreadExit(0);
}

static int render_thread_stop(void) {
    if (!gRenderThreaded) return 1;
    __atomic_store_n(&gRenderStop, 1u, __ATOMIC_RELEASE);
    if (sysMutexLock(gMailLock, 100000) != 0) return 0;
    if (gMail) __atomic_store_n(&gMail->released, 1u, __ATOMIC_RELEASE), gMail = NULL;
    sysCondSignal(gMailCond);
    sysMutexUnlock(gMailLock);
    const uint64_t until = sysGetSystemTime() + 500000;
    while (!__atomic_load_n(&gRenderStopped, __ATOMIC_ACQUIRE)) {
        if (sysGetSystemTime() >= until) return 0;
        sysUsleep(1000);
    }
    return 1;
}

/* Frame pacing (debug row "Frame pacing", gDbg.pacing): the game's clock is its own (svc_frame_wait, 60 steps a
   second); the renderer shows what it can. PACING_SKIP and PACING_DROP: a frame the renderer has not taken yet when
   the next comes is dropped undrawn (the newest wins), so a slow frame no longer slows the game: SMG's speed is tied
   to its steps. PACING_SKIP also lets the game leave a frame unbuilt while one still waits (nebula_ps3_frame_skip).
   A list drawing into a texture target its predecessor did not (a one-off picture) is never dropped: it waits, as
   every list did with PACING_LOCKED (one frame ahead at most, the game waiting for the renderer to take each). */
static int gMailSkippable, gNextSkippable;
static uint32_t gFramesDropped, gFramesSkipped, gSkipRun, gLabUnbuilt, gLabDropped;
/* After a camera cut (a scene's start, a cutscene's first shot) every frame is built and drawn for a while: skipping
   or dropping then left the screen on the last frame drawn before the cut (the Floating Fortress intro showed another
   place for its first frames). */
static uint32_t gNoSkipFrames;
extern int gCullOff; /* render_core.c: debug menu "Off-screen culling" */
/* The game asks whether to skip building off-screen meshes (Material.cpp, Frame::meshOffScreen). */
int nebula_ps3_game_cull(void) { return !gCullOff; }
int nebula_ps3_frame_skip(void) {
    if (gNoSkipFrames) {
        gNoSkipFrames--;
        gSkipRun = 0;
        return 0;
    }
    if (!gRenderThreaded || gDbg.pacing != PACING_SKIP || !gMail || !gMailSkippable || gSkipRun >= 3) {
        gSkipRun = 0;
        return 0;
    }
    gSkipRun++;
    gFramesSkipped++, gLabUnbuilt++;
    return 1;
}
static void threaded_submit(void* user, NebulaFrameList* l) {
    (void)user;
    if (l->flags & NEBULA_FRAME_CAMERA_CUT) gNoSkipFrames = 30;
    sysMutexLock(gMailLock, 0);
    if (gMail && gDbg.pacing != PACING_LOCKED && gMailSkippable && !gNoSkipFrames) {
        /* The renderer is behind: the waiting frame goes undrawn, its camera cut carried to this one. */
        l->flags |= gMail->flags & NEBULA_FRAME_CAMERA_CUT;
        __atomic_store_n(&gMail->released, 1u, __ATOMIC_RELEASE);
        gMail = NULL;
        gFramesDropped++, gLabDropped++;
    }
    if (gMail) gGameWait = "the renderer to take a frame", gGameWaitSince = sysGetSystemTime();
    while (gMail) sysCondWait(gMailCond, 0);
    gGameWait = "";
    gMailSkippable = gNextSkippable;
    gMail = l;
    sysCondSignal(gMailCond);
    sysMutexUnlock(gMailLock);
}

static int render_thread_start(void) {
    sys_mutex_attr_t ma;
    sysMutexAttrInitialize(ma);
    ma.attr_recursive = SYS_MUTEX_ATTR_RECURSIVE;
    if (sysMutexCreate(&gRenderLock, &ma) != 0) return 0;
    sysMutexAttrInitialize(ma);
    if (sysMutexCreate(&gMailLock, &ma) != 0) return 0;
    sys_cond_attr_t ca;
    sysCondAttrInitialize(ca);
    if (sysCondCreate(&gMailCond, gMailLock, &ca) != 0) return 0;
    gRenderThreaded = 1;
    static sys_ppu_thread_t thread;
    gRenderThreadId = &thread;
    /* The render thread's priority follows which of the two threads the frame waits for (render_priority_step). */
    const int renderPriority = 1002;
    if (sysThreadCreate(&thread, render_thread_main, NULL, renderPriority, 256 * 1024, 0, (char*)"smg-render") != 0) {
        gRenderThreaded = 0;
        return 0;
    }
    return 1;
}
/* Before the game frees what a list may name (a model, a mesh, a texture): a list still waiting goes undrawn. */
static uint32_t gFramesDroppedForFree;
static void drop_mail(void) {
    if (!gRenderThreaded) return;
    sysMutexLock(gMailLock, 0);
    if (gMail) __atomic_store_n(&gMail->released, 1u, __ATOMIC_RELEASE), gMail = NULL, gFramesDroppedForFree++;
    sysMutexUnlock(gMailLock);
}
#else
static void render_lock(void) {}
static void render_unlock(void) {}
static void drop_mail(void) {}
int nebula_ps3_frame_skip(void) { return 0; }
#endif

/* The game thread's calls into the renderer, each under the render lock. */
#define LOCKED_U32(name, params, args) \
    static uint32_t locked_##name params { render_lock(); const uint32_t result_ = render_##name args; render_unlock(); return result_; }
#define LOCKED_VOID(name, params, args) \
    static void locked_##name params { render_lock(); render_##name args; render_unlock(); }
static uint32_t locked_model_register(void* u, const void* f, uint32_t* m) {
    uint32_t r_;
    LEDGER(LEDGER_MODEL, render_lock(); r_ = render_model_register(u, f, m); render_unlock());
    return r_;
}
/* The debug menu's frame rate (gDbg.fps_mode). The game always steps 60 times a second; at 30 every other list goes
   back undrawn (the renderer's work halves), unless it draws into a texture target the list before did not: a one-off
   picture (a frame taken for a menu) must not be lost. Without vsync the flip does not wait for the display. */
static void (*gSubmit)(void* user, NebulaFrameList* list);
static uint64_t gSubmitNs;
static int list_skippable(const NebulaFrameList* l) {
    static uint32_t prev[64], prevN;
    uint32_t cur[64], curN = 0;
    int ok = 1;
    for (uint32_t i = 0; i < l->pass_count; i++) {
        const uint32_t t = l->passes[i].target;
        if (t == 0) continue;
        int seen = 0;
        for (uint32_t k = 0; k < curN; k++) seen |= cur[k] == t;
        if (seen) continue;
        if (curN < 64) cur[curN++] = t;
        int before = 0;
        for (uint32_t k = 0; k < prevN; k++) before |= prev[k] == t;
        if (!before) ok = 0;
    }
    memcpy(prev, cur, curN * sizeof(uint32_t));
    prevN = curN;
    return ok;
}
static void fps_submit(void* user, NebulaFrameList* l) {
    static uint32_t sCount;
    const int skippable = list_skippable(l);
    static int sVsync = 1;
    const int vsync = gDbg.fps_mode != FPS_60_NO_VSYNC && gDbg.fps_mode != FPS_UNCAPPED;
    if (vsync != sVsync) sVsync = vsync, render_rsx_set_vsync(vsync);
#if defined(__PPU__)
    gNextSkippable = skippable;
#endif
    if (gDbg.fps_mode == FPS_30 && (sCount++ & 1) && skippable) {
        __atomic_store_n(&l->released, 1u, __ATOMIC_RELEASE);
        return;
    }
    const uint64_t t = now_ns();
    gSubmit(user, l);
    const uint64_t done = now_ns();
    gSubmitNs += done - t; /* the game thread's time in here: the render's (one thread), or the wait for it */
    static uint64_t sLastShown;
    if (sLastShown) {
        const float ms = (float)(done - sLastShown) / 1e6f;
        gDbg.shown_ms += (ms - gDbg.shown_ms) * 0.06f;
    }
    sLastShown = done;
}

static void locked_model_free(void* u, uint32_t m) { drop_mail(); render_lock(); render_model_free(u, m); render_unlock(); }
/* The game's own meshes (written sites: the bees' fur...) are not kept by the renderer yet: registering one only
   numbers it and freeing one does nothing, so neither takes the render lock nor drops the waiting frame. Honeyhive's
   fur registered and freed them every frame: each free threw away the frame waiting to be drawn, and each call
   could wait out a whole render for the lock. Take the lock and drop_mail again once they hold renderer state. */
static uint32_t locked_mesh_register(void* u, const NebulaFrameMesh* m) { return render_mesh_register(u, m); }
static void locked_mesh_free(void* u, uint32_t m) { render_mesh_free(u, m); }
int gTexRegLock; /* opt texreglock 1: registration takes the render lock, as before */
/* Who makes a big texture while running (2026-12-29: Honeyhive's four 128x2048 LA8 records made in play): the callers'
   addresses, for addr2line on smg_nebula.elf. */
static void big_made_note(const NebulaTextureImage* i, const char* what) {
    const NebulaTexture* rec = i->format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(i->bytes) : NULL;
    const int made = rec ? rec->source_format == NEBULA_TEXTURE_MADE : (i->format >= NEBULA_TEXTURE_LINEAR_L8 && i->format <= NEBULA_TEXTURE_LINEAR_RGBA8);
    const uint32_t w = rec ? rec->width : i->width, h = rec ? rec->height : i->height;
    if (!made || (uint64_t)w * h < 128u * 1024u) return;
    host_logf("[made-texture] %s %ux%u format %u layout %d, frame %u, from %p %p %p %p", what, w, h, i->format, rec ? (int)rec->layout : -1,
              gFrames, __builtin_return_address(1), __builtin_return_address(2), __builtin_return_address(3), __builtin_return_address(4));
}
static uint32_t locked_texture_register_core(void* u, const NebulaTextureImage* i);
static uint32_t locked_texture_register(void* u, const NebulaTextureImage* i) {
    big_made_note(i, "register");
    uint32_t r_;
    if (i && i->size) smg_bytes_present(i->bytes, i->size);
    if (gTexPunch) {
        r_ = locked_texture_register_core(u, i);
        punch_texture(i);
        return r_;
    }
    return locked_texture_register_core(u, i);
}
static uint32_t locked_texture_register_core(void* u, const NebulaTextureImage* i) {
    uint32_t r_;
    extern int render_textures_stable(void);
    /* The records never move (render_core.c gTextures_add): no lock, the render thread draws on. The first registration
       (it makes the reservation) and a renderer without it take the lock. */
    if (!gTexRegLock && render_textures_stable()) {
        LEDGER(LEDGER_TEXTURE, r_ = render_texture_register(u, i));
        return r_;
    }
    LEDGER(LEDGER_TEXTURE, render_lock(); tex_updates_apply(); r_ = render_texture_register(u, i); render_unlock());
    return r_;
}
/* A texture's new bytes (the snow floors' depth maps, fur, Mario's eyes: every frame). The renderer's lock is held by the
   render thread for the whole frame it draws, so the game waited for it at each update: 3-5 ms a frame in Snow Cap
   (2026-12-19). Now the bytes are copied and queued; whoever next holds the render lock takes them in, the render
   thread before the frame it draws (so the list sent after an update is drawn with it). Switch: opt texupdlock 1. */
int gTexUpdLock;
static struct { uint32_t id, size; void* bytes; } gTexUpd[48];
static uint32_t gTexUpdCount, gTexUpdSpin, gTexUpdQueued, gTexUpdMerged;
static void tex_upd_lock(void) { while (__sync_lock_test_and_set(&gTexUpdSpin, 1)) {} }
static void tex_upd_unlock(void) { __sync_lock_release(&gTexUpdSpin); }
/* The caller holds the render lock. */
static void tex_updates_apply(void) {
    if (!gTexUpdCount) return;
    static struct { uint32_t id, size; void* bytes; } take[48];
    tex_upd_lock();
    const uint32_t n = gTexUpdCount;
    memcpy(take, gTexUpd, n * sizeof(take[0]));
    gTexUpdCount = 0;
    tex_upd_unlock();
    for (uint32_t k = 0; k < n; k++) {
        render_texture_update(NULL, take[k].id, take[k].bytes, take[k].size);
        free(take[k].bytes);
    }
}
static void locked_texture_update(void* u, uint32_t t, const void* b, uint32_t n) {
    if (b && n) smg_bytes_present(b, n);
#if defined(__PPU__)
    if (gRenderThreaded && !gTexUpdLock && n && n <= (1u << 20)) {
        void* copy = malloc(n);
        if (copy) {
            memcpy(copy, b, n);
            void* old = NULL;
            int placed = 0;
            tex_upd_lock();
            for (uint32_t k = 0; k < gTexUpdCount && !placed; k++)
                if (gTexUpd[k].id == t) old = gTexUpd[k].bytes, gTexUpd[k].bytes = copy, gTexUpd[k].size = n, placed = 1, gTexUpdMerged++;
            if (!placed && gTexUpdCount < 48) gTexUpd[gTexUpdCount].id = t, gTexUpd[gTexUpdCount].size = n, gTexUpd[gTexUpdCount].bytes = copy, gTexUpdCount++, placed = 1;
            tex_upd_unlock();
            free(old);
            if (placed) { gTexUpdQueued++; return; }
            free(copy); /* the queue is full: as before, in order */
        }
    }
#endif
    render_lock();
    tex_updates_apply();
    render_texture_update(u, t, b, n);
    render_unlock();
}
static void locked_texture_free(void* u, uint32_t t) { drop_mail(); render_lock(); tex_updates_apply(); render_texture_free(u, t); render_unlock(); }
LOCKED_U32(texture_target, (void* u), (u))
/* Tables, materials and pipelines come again and again with the same content: those are found without the render lock
   (render_core's index is the game thread's), so the game does not wait for the frame being drawn. */
#define FOUND_OR_LOCKED(name, find, params, findargs, args) \
    static uint32_t locked_##name params { \
        const uint32_t found_ = find findargs; \
        if (found_) return found_; \
        render_lock(); const uint32_t result_ = render_##name args; render_unlock(); return result_; }
FOUND_OR_LOCKED(texture_table, render_texture_table_find, (void* u, const NebulaFrameTexture* l, uint32_t n), (l, n), (u, l, n))
FOUND_OR_LOCKED(material_register, render_material_find, (void* u, const float (*r)[4], uint32_t v, uint32_t p), (r, v, p), (u, r, v, p))
FOUND_OR_LOCKED(pipeline_register, render_pipeline_find, (void* u, const NebulaPipelineDesc* d, const NebulaLayoutInput* i), (d, i), (u, d, i))

/* Frame timing for the debug overlay: busy from one frame_wait's return to the next one's call; render_submit's share. */
static uint64_t gBusyFrom, gLastWaitDone, gBusyNs;
uint64_t gRenderNs; /* render.c adds render_submit's time */
#if defined(__PPU__)
/* Which thread has the processor's favour. The game thread (the main thread) runs at priority 1001; the render thread
   was made at 1000, above it. The sound output thread (900) wakes 400 times a second and works 86 ms of every second
   ([audio-ppu]): the system takes the processor for it from the lower of the two, and the two hardware threads do not
   share the core evenly either. Measured 2026-12-19 with the render thread at 1002 instead: Honeyhive's game step
   19.8 -> 18.6 ms and its render 14.5 -> 17.8 (49.8 -> 53.3 pictures a second), Bowser 3 51.3 -> 55.1; but Heavenly
   Beach, where the render thread is the slow one, 49.9 -> 45.7. So the priority follows the slower thread: three states
   (render below, level with, above the game thread), moved one at a time when the two threads' times, averaged, are
   more than 1.3 ms apart. opt prio 0/1/2 holds a state; -1 (default) follows. */
int gPrioMode = -1;
static int gPrioState = 0; /* 0 render below the game thread (1002), 1 level (1001), 2 above (1000) */
static uint32_t gPrioMoves, gPrioFrames[3];
static void render_priority_step(float game_ms, float render_ms) {
    static float sGame, sRender;
    static uint32_t sSince;
    if (!gRenderThreadId) return;
    sGame += (game_ms - sGame) * 0.125f, sRender += (render_ms - sRender) * 0.125f;
    gPrioFrames[gPrioState]++;
    int want = gPrioState;
    if (gPrioMode >= 0 && gPrioMode <= 2) want = gPrioMode;
    else if (++sSince >= 24) {
        const float apart = sRender - sGame;
        /* Both in time: only the RSX can be late then, and it is fed by the render thread, so that one goes first again
           (the Dark Room, whose RSX needs 16.3 ms of the 16.7: 57.1 -> 53.4 pictures a second with the render thread
           left below, 2026-12-19). */
        if (sGame < 15.0f && sRender < 15.0f) want = gPrioState < 2 ? gPrioState + 1 : 2;
        else if (apart > 1.3f && gPrioState < 2) want = gPrioState + 1;
        else if (apart < -1.3f && gPrioState > 0) want = gPrioState - 1;
    }
    if (want != gPrioState) {
        static const int kPriority[3] = {1002, 1001, 1000};
        if (sysThreadSetPriority(*gRenderThreadId, kPriority[want]) == 0) gPrioState = want, gPrioMoves++;
        sSince = 0;
    }
}
void render_priority_stats(void) {
    host_logf("[prio] render thread %s the game thread now; since report %u frames below, %u level, %u above, %u moves",
              gPrioState == 0 ? "below" : gPrioState == 1 ? "level with" : "above", gPrioFrames[0], gPrioFrames[1], gPrioFrames[2], gPrioMoves);
    gPrioFrames[0] = gPrioFrames[1] = gPrioFrames[2] = 0, gPrioMoves = 0;
}
#endif
void debug_memory_report(void) {
#if defined(__PPU__)
    char mem[1024];
    mem_report(mem, sizeof(mem));
    host_logf("%s", mem);
#endif
}

#if defined(__PPU__)
static void lab_tick(void);
static void lab_step(float frame_ms, float game_ms, float render_ms, float submit_ms);
#endif
static void svc_frame_wait(void* user) {
    SVC_AT("frame_wait", 1);
    (void)user;
    {
        const uint64_t t = now_ns();
        gBusyNs = gBusyFrom ? t - gBusyFrom : 0;
#if defined(__PPU__)
        static uint32_t sMemTick;
        if (++sMemTick % 30 == 0) {
            struct { uint32_t total, available; } info = {0, 0};
            lv2syscall1(SYSCALL_MEMORY_GET_USER_MEMORY_SIZE, (uint64_t)(uintptr_t)&info);
            gDbg.mem_free_kb = info.available >> 10;
        }
        if (gDbg.quit && !gExitReason) gExitReason = "Quit (debug menu)";
#endif
    }
    const uint64_t step = 1000000000ull / NEBULA_STEPS_PER_SECOND;
    uint64_t now = now_ns();
    if (gNextFrameNs == 0 || now > gNextFrameNs + step) gNextFrameNs = now; /* a long frame starts the next at once */
    if (gDbg.fps_mode == FPS_UNCAPPED) gNextFrameNs = now; /* as fast as it goes: the game's time runs faster too */
    else if (now < gNextFrameNs) plat_sleep_ns(gNextFrameNs - now);
#if defined(__PPU__)
    sysUtilCheckCallback(); /* XMB events: Quit Game */
#endif
#if defined(SMG_TEST_SECONDS) && SMG_TEST_SECONDS > 0
    /* Test builds go back to the XMB on their own, so a run needs no Quit Game. */
    static uint64_t sStartNs;
    if (sStartNs == 0) sStartNs = now;
    if (now - sStartNs > (uint64_t)SMG_TEST_SECONDS * 1000000000ull && !gExitReason) gExitReason = "test time over";
#endif
#if defined(__PPU__)
    ps3_pad_refresh();
    /* SELECT is the HOME button now (svc_input_read); the HOME Menu's Quit leaves. */
    lab_tick();
    session_step();
    if (gExitReason) leave_cleanly();
    host_matrix_tick();
    gWatchdogFrames++;
#endif
    gNextFrameNs += step;
    {
        /* This frame's numbers: from the last return to this one, the busy part, render_submit's share of it. */
        const uint64_t t = now_ns();
        if (gLastWaitDone) {
            const float busy = (float)gBusyNs / 1e6f, render = (float)gRenderNs / 1e6f, submit = (float)gSubmitNs / 1e6f;
            debug_frame((float)(t - gLastWaitDone) / 1e6f, busy > submit ? busy - submit : 0.0f, render);
#if defined(__PPU__)
            lab_step((float)(t - gLastWaitDone) / 1e6f, busy > submit ? busy - submit : 0.0f, render, submit);
            render_priority_step(busy > submit ? busy - submit : 0.0f, render);
#endif
        }
        gRenderNs = 0, gSubmitNs = 0;
        gLastWaitDone = gBusyFrom = t;
    }
}

static int gLabReport;
static void svc_frame_begun(void* user, int black, uint32_t frames) {
    SVC_AT("frame_begun", 1);
    (void)user;
    gFrames = frames;
    if (frames % 600 == 0 || gLabReport) {
        gLabReport = 0;
#if defined(__PPU__)
        char stats[320];
        char mem[1024];
        render_lock(); /* the renderer's numbers: not while the render thread changes them */
        render_rsx_stats(stats, sizeof(stats));
        mem_report(mem, sizeof(mem));
        render_unlock();
        host_logf("frame %u%s; %s; %s", frames, black ? " (black)" : "", stats, mem);
        host_logf("game thread: %.1f ms waiting for the render lock in 600 frames; %u texture updates queued without it (%u replaced one still waiting)", (double)gLockWaitNs / 1e6, gTexUpdQueued, gTexUpdMerged);
        gTexUpdQueued = gTexUpdMerged = 0;
        input_report();
#if defined(__PPU__)
        host_logf("pacing %s: %u frames dropped undrawn, %u left unbuilt, %u dropped for a texture or model freed, in 600 game steps",
                  gDbg.pacing == PACING_SKIP ? "skip" : gDbg.pacing == PACING_DROP ? "drop" : "locked", gFramesDropped, gFramesSkipped,
                  gFramesDroppedForFree);
        gFramesDropped = gFramesSkipped = gFramesDroppedForFree = 0;
#endif
        report_game_phases();
        { char au[400]; audio_report(au, sizeof(au)); host_logf("%s", au); }
#if defined(__PPU__)
        render_priority_stats();
#endif
        { char au[400]; audio_debug(au, sizeof(au)); host_logf("%s", au); }
        gLockWaitNs = 0;
        char ar[512];
        nebula_arena_report(ar, sizeof(ar));
        host_logf("%s", ar);
#else
        struct mallinfo mi = mallinfo();
        char r[320];
        render_mem_report(r, sizeof(r));
        host_logf("frame %u%s; heap %u KB in use; %s", frames, black ? " (black)" : "", (unsigned)mi.uordblks >> 10, r);
#endif
    }
    if (frames == 1 || frames % 600 == 0) { char m[48]; snprintf(m, sizeof(m), "frame %u", frames); plat_step(m); }
}

/* ---- saves: plain files in NEBULA_SAVES, done before the call returns ------------------------------------------ */

static const char* gSaves = "saves";
int gPs3SavesOff; /* USRDIR/no_ps3_saves: the game folder's file only (as before) */

static void svc_save_request(void* user, const NebulaSaveRequest* r) {
    SVC_AT("save_request", 1);
    (void)user;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", gSaves, r->name);
    int32_t result = NEBULA_SAVE_FAILED;
    const int whole = !strcmp(r->name, "Nebula.sav"); /* the game's one save: also one PS3 save per file slot */
#if defined(__PPU__)
    if (session_mode()) {
        /* A play session: the recording reads as usual and keeps a copy; a replay reads that copy; neither writes. */
        if (r->op == NEBULA_SAVE_READ && session_mode() == 2) {
            uint32_t got = 0;
            result = session_save_read(r->name, r->buffer, r->size, &got) ? NEBULA_SAVE_DONE : NEBULA_SAVE_NO_FILE;
            if (r->length) *r->length = got;
            __atomic_store_n(r->status, result, __ATOMIC_RELEASE);
            return;
        }
        if (r->op != NEBULA_SAVE_READ) {
            host_logf("[session] save %s: not written (a play session)", r->name);
            __atomic_store_n(r->status, NEBULA_SAVE_DONE, __ATOMIC_RELEASE);
            return;
        }
    }
#endif
    if (r->op == NEBULA_SAVE_READ && whole && !gPs3SavesOff) {
        uint32_t got = 0;
        const int sr = savedata_read((uint8_t*)r->buffer, r->size, &got);
        if (sr == 1) {
            if (r->length) *r->length = got;
            if (session_mode()) session_save_copy(r->name, r->buffer, got);
            __atomic_store_n(r->status, NEBULA_SAVE_DONE, __ATOMIC_RELEASE);
            return;
        }
        host_logf("[save] %s: the copy in the game folder is read", sr == 0 ? "no PS3 saves yet" : "the PS3 saves failed");
    }
    if (r->op == NEBULA_SAVE_READ) {
        FILE* f = fopen(path, "rb");
        if (!f) {
            result = NEBULA_SAVE_NO_FILE;
        } else {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > (long)r->size) {
                result = NEBULA_SAVE_TOO_LARGE;
            } else if (fread(r->buffer, 1, (size_t)n, f) == (size_t)n) {
                if (r->length) *r->length = (uint32_t)n;
                result = NEBULA_SAVE_DONE;
#if defined(__PPU__)
                if (session_mode()) session_save_copy(r->name, r->buffer, (uint32_t)n);
#endif
            }
            fclose(f);
        }
    } else if (r->op == NEBULA_SAVE_WRITE) {
        char tmp[1040];
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE* f = fopen(tmp, "wb");
        if (f && fwrite(r->buffer, 1, r->size, f) == r->size && fclose(f) == 0 && (remove(path), rename(tmp, path) == 0))
            result = NEBULA_SAVE_DONE;
        else if (f)
            fclose(f);
        if (whole && !gPs3SavesOff) {
            /* the PS3 saves are written by their own thread (the copy above is the backup): the game goes on at once */
            savedata_write_async((const uint8_t*)r->buffer, r->size);
        }
    } else if (r->op == NEBULA_SAVE_DELETE) {
        FILE* exists = fopen(path, "rb");
        if (!exists) result = NEBULA_SAVE_NO_FILE;
        else {
            fclose(exists);
            result = remove(path) == 0 ? NEBULA_SAVE_DONE : NEBULA_SAVE_FAILED;
        }
    }
    __atomic_store_n(r->status, result, __ATOMIC_RELEASE);
}

/* ---- settings, input, sound: a quiet console with no controller ----------------------------------------------- */

static uint32_t svc_system_setting(void* user, uint32_t item) {
    SVC_AT("system_setting", 1);
    (void)user;
    switch (item) {
    case NEBULA_SETTING_LANGUAGE: return 1;   /* English */
    case NEBULA_SETTING_SOUND_MODE: return 1; /* stereo */
    case NEBULA_SETTING_WIDESCREEN: return 1;
    default: return 0;
    }
}

/* The HOME Menu (NEBULA_HOME_MENU_*): the host keeps it, the game draws it. The list's rows: return to the game, reset,
   leave; reset and leave ask "are you sure?" (no, yes). Its keys come from player 1's pad while it is open
   (svc_input_read): up and down select, Cross chooses, Circle goes back. */
static struct {
    int open, ask, sel, choice; /* ask: 0 the list, 1 leave, 2 reset; choice: -1 none yet */
} gHome = {0, 0, 0, -1};

static void home_choose(int answer) {
    if (gHome.ask == 0) {
        if (answer == 0) gHome.choice = 0, gHome.open = 0; /* back to the game */
        else gHome.ask = answer == 1 ? 2 : 1, gHome.sel = 0; /* row 1 reset, row 2 leave: are you sure? */
    } else if (answer == 1) {
        gHome.choice = gHome.ask, gHome.open = 0; /* yes */
        if (gHome.ask == 2) {
            extern void render_mark_reset(void);
            render_mark_reset(); /* the title after the reset: its draws to the log (render_core.c) */
        }
    } else {
        gHome.sel = gHome.ask == 2 ? 1 : 2, gHome.ask = 0; /* no: the list again, on that row */
    }
}

static void home_back(void) {
    if (gHome.ask) gHome.sel = gHome.ask == 2 ? 1 : 2, gHome.ask = 0;
    else gHome.choice = 0, gHome.open = 0;
}

/* Player 1: a DualShock as a Wii Remote and Nunchuk. Cross A, Circle and R2 B, Square spin, Triangle 1, L1 C, R1 and L2 Z,
   START + (no - : it opened the same menu), the D-pad the Remote's; the left stick moves, the right stick points (a cursor kept here, always on).
   SELECT is the HOME button (its menu: up, down, Cross, Circle). Off the PS3, SMG_INPUT scripts it: "frame:button+button,frame:,..." holds
   those buttons from that frame to the next entry (names: cross circle square triangle l1 r1 l2 r2 l3 r3 start up
   down left right; "rs<dir>" pushes the right stick, "ls<dir>" the left, dir one of u d l r). */
static void scripted_pad(uint32_t frame, Ps3Pad* pad) {
    memset(pad, 0, sizeof(*pad));
    pad->axes[0] = pad->axes[1] = pad->axes[2] = pad->axes[3] = 128;
#if defined(SMG_TEST_INPUT)
    const char* s = SMG_TEST_INPUT; /* test builds on the PS3: a script compiled in */
#else
    const char* s = getenv("SMG_INPUT");
#endif
    if (!s) return;
    const char* held = NULL;
    for (const char* e = s; *e;) {
        const uint32_t at = (uint32_t)strtoul(e, (char**)&e, 10);
        if (*e != ':') break;
        if (at > frame) break;
        held = ++e;
        while (*e && *e != ',') e++;
        if (*e == ',') e++;
    }
    static const struct { const char* name; uint32_t bit; } kNames[] = {
        {"cross", PS3_CROSS}, {"circle", PS3_CIRCLE}, {"square", PS3_SQUARE}, {"triangle", PS3_TRIANGLE}, {"l1", PS3_L1},
        {"r1", PS3_R1}, {"l2", PS3_L2}, {"r2", PS3_R2}, {"l3", PS3_L3}, {"r3", PS3_R3}, {"start", PS3_START}, {"select", PS3_SELECT},
        {"up", PS3_UP}, {"down", PS3_DOWN}, {"left", PS3_LEFT}, {"right", PS3_RIGHT}};
    while (held && *held && *held != ',') {
        size_t n = strcspn(held, "+,");
        if (n == 3 && (held[0] == 'r' || held[0] == 'l') && held[1] == 's') {
            uint8_t* ax = pad->axes + (held[0] == 'r' ? 2 : 0);
            if (held[2] == 'u') ax[1] = 0;
            if (held[2] == 'd') ax[1] = 255;
            if (held[2] == 'l') ax[0] = 0;
            if (held[2] == 'r') ax[0] = 255;
        }
        for (size_t k = 0; k < sizeof(kNames) / sizeof(kNames[0]); k++)
            if (strlen(kNames[k].name) == n && memcmp(kNames[k].name, held, n) == 0) pad->buttons |= kNames[k].bit;
        held += n;
        if (*held == '+') held++;
    }
}

static float stick_axis(uint8_t raw) {
    float v = ((float)raw - 128.0f) / 127.0f;
    if (v > -0.15f && v < 0.15f) return 0.0f; /* dead zone */
    return v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
}

/* Spins sent to the game by where they came from, and rumble requests (the [input] line every 600 frames). */
static uint32_t gSpinsSquare, gSpinsShake, gSpinsMove, gRumbleCalls, gInputReads;
static void input_report(void) {
#if defined(__PPU__)
    int x, y, z, g, len;
    float lin = 0.0f, rate = 0.0f;
    ps3_pad_sensor_raw(&x, &y, &z, &g, &len);
    ps3_pad_shake_levels(&lin, &rate);
    host_logf("[input] %u reads; spins sent: %u Square, %u shake (profile %d), %u Move; %u rumble requests; DS3 motion raw x %d y %d z %d g %d (report %d words), last shake %.2f g %.1f rad/s",
              gInputReads, gSpinsSquare, gSpinsShake, gDbg.shake, gSpinsMove, gRumbleCalls, x, y, z, g, len, lin, rate);
#endif
    gSpinsSquare = gSpinsShake = gSpinsMove = gRumbleCalls = gInputReads = 0;
}
static volatile int gTiltSection;
static uint32_t gStageDumpAt;
int settings_open(void);                 /* debug.c */
void settings_pad(uint32_t pressed);
void settings_tick(void);
extern int gRumbleOff;
extern int gStickSens[2]; /* debug.c */
/* Play sessions (session.c): player 1's sample recorded, or replaced by a recording, after all of the mapping below. */
static uint32_t svc_input_read_pad(void* user, uint32_t player, NebulaInputDevice* device, NebulaInputSample* sample);
static uint32_t svc_input_read(void* user, uint32_t player, NebulaInputDevice* device, NebulaInputSample* sample) {
    const uint32_t r = svc_input_read_pad(user, player, device, sample);
    if (player == 0 && sample && r) session_input(sample);
    return r;
}
static uint32_t svc_input_read_pad(void* user, uint32_t player, NebulaInputDevice* device, NebulaInputSample* sample) {
    SVC_AT("input_read", 1);
    (void)user;
    if (device) {
        memset(device, 0, sizeof(*device));
        if (player == 0) device->connected = 1, device->nunchuk = 1, device->battery = 4;
    }
    if (player != 0 || !sample) return 0;
    gInputReads++;
    Ps3Pad pad;
#if defined(__PPU__) && defined(SMG_TEST_INPUT)
    scripted_pad(gFrames, &pad);
#elif defined(__PPU__)
    ps3_pad_state(&pad);
    lab_pad(&pad);
#else
    scripted_pad(gFrames, &pad);
#endif
    static uint32_t sLast;
    static float sPointer[2];
    memset(sample, 0, sizeof(*sample));
    const uint32_t b = pad.buttons;
    uint32_t w = 0;
    if (b & PS3_CROSS) w |= NEBULA_BUTTON_A;
    if (b & (PS3_CIRCLE | PS3_R2)) w |= NEBULA_BUTTON_B;
    if (b & PS3_TRIANGLE) w |= NEBULA_BUTTON_1;
    if (b & PS3_L1) w |= NEBULA_BUTTON_C;
    if (b & (PS3_R1 | PS3_L2)) w |= NEBULA_BUTTON_Z;
    if (b & PS3_START) w |= NEBULA_BUTTON_PLUS;
    /* L3 was the Remote's - : it opens the same menu as START (+), so it is no longer mapped (2026-11-28) */
    if ((b & PS3_SELECT) && !session_mode()) w |= NEBULA_BUTTON_HOME; /* a session: no HOME Menu (its reset and leave) */
    if (b & PS3_UP) w |= NEBULA_BUTTON_UP;
    if (b & PS3_DOWN) w |= NEBULA_BUTTON_DOWN;
    if (b & PS3_LEFT) w |= NEBULA_BUTTON_LEFT;
    if (b & PS3_RIGHT) w |= NEBULA_BUTTON_RIGHT;
    /* PS Move mode: the Move is the Remote (Move and Cross A, T B, Start +, Select -, Triangle 1, Circle 2, Square
       re-centres the pointer); the DualShock keeps every button of its own and is the Nunchuk. */
    MoveInput mv;
    const int haveMove = move_mode_active() && move_poll(&mv);
    if (haveMove) {
        const uint32_t m = mv.buttons;
        if (m & (MOVE_MOVE | MOVE_CROSS)) w |= NEBULA_BUTTON_A;
        if (m & MOVE_T) w |= NEBULA_BUTTON_B;
        if (m & MOVE_START) w |= NEBULA_BUTTON_PLUS;
        if (m & MOVE_SELECT) w |= NEBULA_BUTTON_MINUS;
        if (m & MOVE_TRIANGLE) w |= NEBULA_BUTTON_1;
        if (m & MOVE_CIRCLE) w |= NEBULA_BUTTON_2;
    }
    {
        /* SELECT held for 7 seconds: back to the XMB (a short press is the HOME button). */
        static uint64_t sSelectSince;
        if (b & PS3_SELECT) {
            if (!sSelectSince) sSelectSince = smg_now_ns();
            else if (smg_now_ns() - sSelectSince >= 7000000000ull && !gDbg.quit) {
                gDbg.quit = 1;
                smg_log("[host] SELECT held 7 s: quitting to the XMB\n");
            }
        } else {
            sSelectSince = 0;
        }
    }
    if (!session_mode() && debug_input(b, b & ~sLast)) { /* a session: no debug menu */
        /* The debug menu takes the pad. */
        sample->buttons = 0;
        sample->stick[0] = sample->stick[1] = 0.0f;
        sLast = b;
        return 1;
    }
    settings_tick();
    if (gStageDumpAt && gFrames >= gStageDumpAt) gStageDumpAt = 0, gDbg.dump_draws = 2, smg_log("[debug] a stage's draws follow (from the next frame's start)\n"); /* armed: the render thread starts at a frame's first pass */
    if (settings_open()) {
        /* The game's Settings menu (the host's settings): it takes the pad, the game sees nothing. */
        settings_pad(b & ~sLast);
        sample->buttons = 0;
        sample->stick[0] = sample->stick[1] = 0.0f;
        sample->tilt[2] = sample->sub_tilt[2] = 1.0f;
        sLast = b;
        return 1;
    }
    if (gHome.open) {
        /* The menu takes the pad: the game sees no buttons while it is open. */
        const uint32_t pressed = b & ~sLast;
        const int rows = gHome.ask ? 2 : 3;
        const float sy = stick_axis(pad.axes[1]);
        static int sStickHeld;
        const int stickUp = sy < -0.5f, stickDown = sy > 0.5f;
        if ((pressed & PS3_UP) || (stickUp && !sStickHeld)) gHome.sel = (gHome.sel + rows - 1) % rows;
        if ((pressed & PS3_DOWN) || (stickDown && !sStickHeld)) gHome.sel = (gHome.sel + 1) % rows;
        sStickHeld = stickUp || stickDown;
        if (pressed & PS3_CROSS) home_choose(gHome.sel);
        if (pressed & PS3_CIRCLE) home_back();
        w &= NEBULA_BUTTON_HOME;
    }
    sample->buttons = w;
    {
        /* Settings > Controls > Sticks: 5 is the game's own response. The left stick's push is scaled (clamped to
           full); the pointer's speed scales with the right's. */
        const float ls = 0.5f + 0.1f * (float)gStickSens[0], rs = (float)gStickSens[1] / 5.0f;
        for (int k = 0; k < 2; k++) {
            float v = stick_axis(pad.axes[k]) * ls;
            v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
            sample->stick[k] = k ? -v : v;
        }
        /* The pointer: the right stick moves it, about a second across the picture at 5. */
        sPointer[0] += stick_axis(pad.axes[2]) * (2.0f / 60.0f) * rs;
        sPointer[1] += stick_axis(pad.axes[3]) * (2.0f / 60.0f) * rs;
    }
    for (int k = 0; k < 2; k++) sPointer[k] = sPointer[k] > 1.0f ? 1.0f : sPointer[k] < -1.0f ? -1.0f : sPointer[k];
    sample->pointer_on = 1;
    sample->pointer[0] = sPointer[0], sample->pointer[1] = sPointer[1];
    sample->roll[0] = 1.0f;
    sample->distance = (0.2f / 0.383864f) / 0.3125f; /* Nebula's resting distance (host_main.cpp rest_input_sample) */
    sample->tilt[2] = sample->sub_tilt[2] = 1.0f;
    {
        /* Star Ball and Ray: the Remote's tilt from the left stick (the PC port's tilt.cpp for a controller without
           motion): the stick leans an upright "up" vector (25 degrees each way on a Star Ball, 50 sideways on a Ray), which
           becomes the gravity the game reads (its getMainTilt), for a Remote held upright (Star Ball, with calcXY's
           10-degree lean) or flat at the screen (Ray). */
        const int section = gTiltSection;
        if (section == 1 || section == 2) {
            float sx = stick_axis(pad.axes[0]), sy = -stick_axis(pad.axes[1]);
            if (sx * sx + sy * sy <= 0.15f * 0.15f) sx = sy = 0.0f;
            const float kDeg = 3.14159265f / 180.0f;
            const float roll = sx * (section == 2 ? 50.0f : 25.0f) * kDeg, pitch = section == 2 ? 0.0f : sy * 25.0f * kDeg;
            const float u[3] = {-cosf(pitch) * sinf(roll), cosf(pitch) * cosf(roll), sinf(pitch)};
            float g[3];
            if (section == 1) {
                const float t[3] = {-u[0], -u[1], u[2]};
                const float c = cosf(10.0f * kDeg), sn = sinf(10.0f * kDeg);
                g[0] = t[0], g[1] = t[1] * c + t[2] * sn, g[2] = -t[1] * sn + t[2] * c;
            } else {
                g[0] = -u[0], g[1] = u[2], g[2] = u[1];
            }
            const float len = sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
            if (len > 1e-6f) for (int k = 0; k < 3; k++) sample->tilt[k] = g[k] / len;
        }
    }
    sample->spin_presses = (b & PS3_SQUARE) && !(sLast & PS3_SQUARE) ? 1 : 0;
    gSpinsSquare += sample->spin_presses;
#if defined(__PPU__) && !defined(SMG_TEST_INPUT)
    /* Shake the DS3 to spin (debug row "Shake to spin"; Square still spins). */
    if (ps3_pad_shake(gDbg.shake)) sample->spin_presses = 1, gSpinsShake++;
#endif
    if (haveMove) {
        /* The Move's aim, roll and tilt; a shake spins (Square on the DualShock still does). */
        sample->pointer[0] = mv.pointer[0], sample->pointer[1] = mv.pointer[1];
        sample->roll[0] = mv.roll[0], sample->roll[1] = mv.roll[1];
        for (int k = 0; k < 3; k++) sample->tilt[k] = mv.tilt[k];
        if (mv.spin) sample->spin_presses = 1, gSpinsMove++;
    }
    sLast = b;
    return 1;
}
static void svc_input_control(void* user, uint32_t player, uint32_t what, uint32_t value) {
    SVC_AT("input_control", 1); (void)user;
    if (player == 0 && what == NEBULA_INPUT_RUMBLE) {
        move_rumble((uint8_t)(value > 255 ? 255 : value));
#if defined(__PPU__)
        ps3_pad_rumble(gRumbleOff ? 0 : (int)value); /* the DS3's motors */
        gRumbleCalls++;
#endif
    } else if (player == 0 && (what == NEBULA_INPUT_RESET || what == NEBULA_INPUT_RELEASE)) {
        move_rumble(0);
#if defined(__PPU__)
        ps3_pad_rumble(0);
#endif
    }
}
static uint32_t svc_input_players(void* user) {
    SVC_AT("input_players", 1); (void)user; return 1; }
static void svc_speaker_samples(void* user, uint32_t player, const int16_t* s, uint32_t n) {
    SVC_AT("speaker_samples", 1); (void)user, (void)player, (void)s, (void)n; }

static void svc_voices_setup(void* user, NebulaVoice* v, uint32_t count, const NebulaEffectLine* e) {
    SVC_AT("voices_setup", 1); (void)user; audio_voices_setup(v, count, e); }
static void svc_voices_mix(void* user, float gain, uint32_t used) { (void)user; audio_voices_mix(gain, used); }
static void svc_voices_frame(void* user) { (void)user; audio_voices_frame(); }
/* The movies (movie.c): their sound queued for the output thread, their pictures decoded on a thread of their own. */
#if defined(__PPU__)
int movie_host_audio(const void* record, uint32_t size);
void movie_host_audio_control(uint32_t what, int32_t value, int32_t ms);
double movie_host_audio_position(void);
void movie_host_frame(const char* name, int32_t frame, float rate, uint32_t width, uint32_t height);
#endif
static int svc_movie_audio(void* user, const void* record, uint32_t size) {
    SVC_AT("movie_audio", 1); (void)user;
#if defined(__PPU__)
    return movie_host_audio(record, size);
#else
    (void)record, (void)size; return NEBULA_MOVIE_AUDIO_QUEUE_FRAMES;
#endif
}
static void svc_movie_audio_control(void* user, uint32_t what, int32_t v, int32_t ms) {
    SVC_AT("movie_audio_control", 1); (void)user;
#if defined(__PPU__)
    movie_host_audio_control(what, v, ms);
#else
    (void)what, (void)v, (void)ms;
#endif
}
static double svc_movie_audio_position(void* user) {
    SVC_AT("movie_audio_position", 1); (void)user;
#if defined(__PPU__)
    return movie_host_audio_position();
#else
    return 0.0;
#endif
}
/* The audio clock (NEBULA_AUDIO_START): a thread of its own that runs the game's sound ticks (nebula_game_sound_frame)
   at the rate asked, catching up after a late wake. The ticks take the game thread's sound commands (SoundRing): with no
   clock nobody reads them and the ring grows by about 14 KB a frame until an arena runs out. The SPU mixer will drive
   this from the audio port's blocks instead of the timer. */
static volatile uint32_t gAudioRate; /* ticks a second; 0 stopped */
#if defined(__PPU__)
volatile int gInSoundFrame; /* render_rsx.c's sampler reads it */
static void audio_clock_main(void* arg) {
    (void)arg;
    uint64_t next = 0, rate = 0;
    for (;;) {
        const uint32_t r = gAudioRate;
        if (r == 0) {
            next = 0;
            sysUsleep(10000);
            continue;
        }
        const uint64_t step = 1000000000ull / r, now = now_ns();
        if (r != rate || next == 0 || now > next + 50 * step) next = now, rate = r; /* started, or a long stall: no burst */
        while (now >= next) {
            gInSoundFrame = 1;
            const uint64_t s0 = now_ns();
            nebula_game_sound_frame();
            const uint64_t sd = now_ns() - s0;
            gInSoundFrame = 0;
            static uint32_t sSlow;
            if (sd > 5000000ull && sSlow < 60) sSlow++, host_logf("[spike] game sound frame %.1f ms (render frame %u)", sd / 1e6, gFrames);
            next += step;
        }
        const uint64_t wait = next + step - now; /* two ticks a wake: lv2's sleeps are coarse */
        sysUsleep((uint32_t)(wait / 1000ull));
    }
}
#endif
#if !defined(__PPU__)
#include <pthread.h>
void audio_drop_output(void);
static void* harness_clock_main(void* arg) {
    (void)arg;
    uint64_t next = 0;
    for (;;) {
        const uint32_t r = gAudioRate;
        if (r == 0) { usleep(10000); next = 0; continue; }
        const uint64_t step = 1000000000ull / r, now = now_ns();
        if (next == 0 || now > next + 50 * step) next = now;
        while (now >= next) nebula_game_sound_frame(), audio_drop_output(), next += step;
        usleep(2000);
    }
    return NULL;
}
#endif
static void svc_sound_clock(void* user, uint32_t what, uint32_t value) {
    SVC_AT("sound_clock", 1);
    (void)user;
    host_logf("sound_clock %u %u", what, value);
    if (what == NEBULA_AUDIO_STOP) {
        gAudioRate = 0;
        audio_clock(what, value);
        return;
    }
    if (audio_clock(what, value)) return; /* the audio port's thread runs the ticks */
    if (what != NEBULA_AUDIO_START || value == 0) return;
    gAudioRate = value;
#if defined(__PPU__)
    static int sStarted;
    if (!sStarted) {
        sys_ppu_thread_t thread;
        /* Above the game and render threads (a lower number is a higher priority): late ticks are late sound. */
        if (sysThreadCreate(&thread, audio_clock_main, NULL, 900, 64 * 1024, 0, (char*)"smg-audio") == 0) sStarted = 1;
        else host_logf("the audio clock's thread did not start");
    }
#else
    static int sStarted;
    pthread_t thread;
    if (!sStarted && pthread_create(&thread, NULL, harness_clock_main, NULL) == 0) sStarted = 1;
#endif
}

/* ---- the rest of the host's features: off ---------------------------------------------------------------------- */

static int svc_home_menu(void* user, uint32_t what, uint32_t value) {
    SVC_AT("home_menu", 1);
    (void)user;
    switch (what) {
    case NEBULA_HOME_MENU_OPEN: gHome.open = 1, gHome.ask = 0, gHome.sel = 0, gHome.choice = -1; return 0;
    case NEBULA_HOME_MENU_POLL: {
        const int c = gHome.choice;
        if (c >= 0) gHome.choice = -1;
        return c;
    }
    case NEBULA_HOME_MENU_CLOSE: gHome.open = 0, gHome.choice = -1; return 0;
    case NEBULA_HOME_MENU_VIEW: return gHome.open ? (gHome.ask << 8 | gHome.sel) : -1;
    case NEBULA_HOME_MENU_POINT: if (gHome.open) gHome.sel = (int)value; return 0;
    case NEBULA_HOME_MENU_CHOOSE: if (gHome.open) home_choose((int)value); return 0;
    default: return 0;
    }
}
/* The game's context (nebula_game_api.h NEBULA_CONTEXT_*): only the tilt section is used here, 1 Mario on a Star Ball,
   2 on a Ray (svc_input_read steers them with the left stick, as the PC port does with a controller that has no motion). */
static void svc_game_context(void* user, uint32_t what, int32_t value) {
    SVC_AT("game_context", 1); (void)user;
    if (what == NEBULA_CONTEXT_TILT_SECTION && gTiltSection != value) {
        gTiltSection = value;
        host_logf("tilt section %d", (int)value);
    }
}
static void svc_app_exit(void* user) {
    SVC_AT("app_exit", 1);
    (void)user;
#if defined(__PPU__)
    gExitReason = "Quit (HOME Menu)";
    leave_cleanly(); /* the XMB */
#else
    host_logf("app_exit");
    exit(0);
#endif
}
static void svc_app_restart(void* user) {
    SVC_AT("app_restart", 1); (void)user; host_logf("app_restart: not supported, exiting"); exit(0); }
static void svc_mods_start(void* user) {
    SVC_AT("mods_start", 1); (void)user; }
/* The debug menu's warp: Nebula's galaxy select table (runtime/include/galaxy/render/galaxy_select.h: by dome, then the
   rest; the stars that can be entered), the names the game gives them, and the travel the game takes each scene frame. */
typedef struct WarpStage {
    const char* id;
    uint32_t stars;
} WarpStage;
static const WarpStage kWarpStages[] = {
    {"PeachCastleGardenGalaxy", 1u}, /* the game's first stage first (the user, 2026-11-28) */
    {"AstroGalaxy", 1u},
    {"EggStarGalaxy", 5u}, {"HoneyBeeKingdomGalaxy", 5u}, {"SurfingLv1Galaxy", 1u},
    {"FlipPanelExGalaxy", 1u}, {"TriLegLv1Galaxy", 1u},
    {"StarDustGalaxy", 5u}, {"BattleShipGalaxy", 5u}, {"TamakoroExLv1Galaxy", 1u},
    {"BreakDownPlanetGalaxy", 1u}, {"KoopaBattleVs1Galaxy", 1u},
    {"HeavenlyBeachGalaxy", 5u}, {"PhantomGalaxy", 5u}, {"CubeBubbleExLv1Galaxy", 1u},
    {"OceanFloaterLandGalaxy", 1u}, {"KoopaJrShipLv1Galaxy", 1u},
    {"CosmosGardenGalaxy", 5u}, {"IceVolcanoGalaxy", 5u}, {"SandClockGalaxy", 5u},
    {"HoneyBeeExGalaxy", 1u}, {"KoopaBattleVs2Galaxy", 1u},
    {"ReverseKingdomGalaxy", 5u}, {"OceanRingGalaxy", 5u}, {"FactoryGalaxy", 5u},
    {"SkullSharkGalaxy", 1u}, {"FloaterOtaKingGalaxy", 1u},
    {"OceanPhantomCaveGalaxy", 5u}, {"CannonFleetGalaxy", 5u}, {"HellProminenceGalaxy", 5u},
    {"DarkRoomGalaxy", 1u}, {"KoopaBattleVs3Galaxy", 1u},
    {"HeavensDoorGalaxy", 2u}, {"BeltConveyerExGalaxy", 1u}, {"CocoonExGalaxy", 1u},
    {"TearDropGalaxy", 1u}, {"FishTunnelGalaxy", 1u}, {"TransformationExGalaxy", 1u},
    {"SnowCapsuleGalaxy", 1u}, {"TeresaMario2DGalaxy", 1u}, {"CubeBubbleExLv2Galaxy", 1u},
    {"TamakoroExLv2Galaxy", 1u}, {"SurfingLv2Galaxy", 1u},
};
#define WARP_COUNT (sizeof(kWarpStages) / sizeof(kWarpStages[0]))
static char gWarpNames[WARP_COUNT][8][40]; /* [galaxy][0 the galaxy, 1.. its stars] */
static int gWarpNamesWanted = 1, gWarpPending, gWarpIndex, gWarpStar;

uint32_t debug_warp_count(void) { return (uint32_t)WARP_COUNT; }
uint32_t debug_warp_stars(uint32_t i) { return i < WARP_COUNT ? kWarpStages[i].stars : 0; }
const char* debug_warp_name(uint32_t i, uint32_t star) {
    if (i >= WARP_COUNT || star > 7) return "";
    return gWarpNames[i][star][0] ? gWarpNames[i][star] : star ? "" : kWarpStages[i].id;
}
void debug_warp_go(uint32_t i, uint32_t star) {
    if (i >= WARP_COUNT) return;
    gWarpIndex = (int)i, gWarpStar = (int)(star ? star : 1), gWarpPending = 1;
    gRoomPending = 0;
    host_logf("warp to %s, star %d", kWarpStages[i].id, gWarpStar);
}
/* The Decomp Room: the garden's star 1 with the room's tables. */
void debug_room_go(void) {
    if (!gRoomReady) return;
    for (uint32_t k = 0; k < WARP_COUNT; k++)
        if (!strcmp(kWarpStages[k].id, &ROOM_FOLDER[sizeof("/StageData/") - 1])) {
            debug_warp_go(k, 1);
            gRoomPending = 1;
            host_logf("[room] warp to the Decomp Room");
            return;
        }
}

static int svc_galaxy_travel(void* user, char* s, uint32_t cap, int32_t* star) {
    SVC_AT("galaxy_travel", 1);
    (void)user;
    {
        /* SMG_WARP=<stage>:<star>: a warp asked for once, after frame 600 (the harness has no menu to ask with). */
        static int sEnvDone;
#if defined(SMG_TEST_WARP)
        const char* w = SMG_TEST_WARP; /* test builds (RPCS3): the same, built in */
#else
        const char* w = getenv("SMG_WARP");
#endif
        if (w && !sEnvDone && gFrames > 600) {
            sEnvDone = 1;
            for (uint32_t k = 0; k < WARP_COUNT; k++)
                if (!strncmp(w, kWarpStages[k].id, strlen(kWarpStages[k].id))) {
                    const char* c = strchr(w, ':');
                    debug_warp_go(k, c ? (uint32_t)atoi(c + 1) : 1);
                }
        }
    }
    if (!gWarpPending || !s || !cap) return NEBULA_GALAXY_TRAVEL_NONE;
    gWarpPending = 0;
    gRoomActive = gRoomPending && gRoomReady, gRoomEntered = 0, gRoomPending = 0;
    snprintf(s, cap, "%s", kWarpStages[gWarpIndex].id);
    if (star) *star = gWarpStar;
    return NEBULA_GALAXY_TRAVEL_STAGE;
}
static uint32_t svc_display_extent(void* user) {
    SVC_AT("display_extent", 1); (void)user; return 0; }
int render_rsx_bloom_option(void) __attribute__((weak)); /* render_rsx.c: the game's bloom is drawn */
static uint32_t svc_option(void* user, uint32_t what) {
    SVC_AT("option", 1); (void)user;
    if (what == NEBULA_OPTION_BLOOM) return render_rsx_bloom_option ? (uint32_t)render_rsx_bloom_option() : 0u;
    return 0; }
/* The test matrix (render_rsx.c): 600 frames into each stage (FileSelect: the title screen), and by L3. */
void render_rsx_capture_matrix(const char* tag);
static int gMatrixStage;
static uint32_t gMatrixStageFrames;
static char gMatrixStageName[64];
void host_matrix_tick(void) {
    if (!gMatrixStage) return;
    if (++gMatrixStageFrames == 600) {
        gMatrixStage = 0;
        render_rsx_capture_matrix(gMatrixStageName);
    }
}
#if defined(__PPU__)
static void lab_stage(const char* name);
#else
static void lab_stage(const char* name) { (void)name; }
static int lab_on(void) { return 0; }
#endif
static int gStageNamed; /* a galaxy is loaded (the lab's place command needs Mario) */
static void svc_game_stage(void* user, const char* name) {
    SVC_AT("game_stage", 1);
    (void)user;
    static char last[64];
    if (!name) name = "(none)";
    if (strncmp(last, name, sizeof(last) - 1) != 0) { /* called every frame: log changes only */
        snprintf(last, sizeof(last), "%s", name);
        host_logf("stage %s", name);
        gStageNamed = strstr(name, "Galaxy") != NULL;
        if (gRoomActive) {
            if (!strcmp(name, &ROOM_FOLDER[sizeof("/StageData/") - 1])) {
                if (!gRoomEntered) {
                    gRoomEntered = 1;
                    host_logf("[room] in the Decomp Room. What is where (x, y, z; Mario starts at the lawn's north end looking south):");
                    for (int k = 0; k < ROOM_LEGEND; k++) host_logf("[room]   %s", kRoomLegend[k]);
                }
            } else if (gRoomEntered) {
                gRoomActive = 0, gRoomEntered = 0;
                host_logf("[room] left the Decomp Room");
            }
        }
        /* no automatic test matrix any more (it rewrote smg_<stage>_*.bmp on every start, 2026-11-28): L3 only */
        render_warm_all(); /* its textures to the RSX before the first frame draws them */
#if defined(__PPU__)
        /* The stage's music read ahead while the intro plays (smg_async_read): not when it starts. */
        if (strstr(name, "Galaxy")) { extern void nebula_prefetch_stage_bgm(void); nebula_prefetch_stage_bgm(); }
#endif
        /* Five seconds into each stage, one frame's draws go to the log (a stage that draws wrong: what it sent). */
        if (strcmp(name, "FileSelect") != 0 && !lab_on()) gStageDumpAt = gFrames + 300;
        lab_stage(name);
        { void debug_warp_begin(const char*); debug_warp_begin(name); }
#if defined(__PPU__)
        char mem[1024];
        mem_report(mem, sizeof(mem));
        host_logf("%s", mem);
        char lazy[1024];
        nebula_lazy_report(lazy, sizeof(lazy));
        host_logf("lazy folders: %s", lazy);
        nebula_arena_report(lazy, sizeof(lazy));
        host_logf("%s", lazy);
#else
        if (getenv("SMG_MAPLOG")) {
            struct mallinfo2 mi = mallinfo2();
            host_logf("malloc in use %zu KB; heap_alloc asked %llu KB in all", mi.uordblks >> 10, (unsigned long long)(gHeapAllocBytes >> 10));
        }
#endif
        char m[80];
        snprintf(m, sizeof(m), "stage %s", name);
        plat_step(m);
    }
}
static void svc_movie_frame(void* user, const char* name, int32_t frame, float rate, const void* data, uint64_t size, uint32_t w, uint32_t h) {
    SVC_AT("movie_frame", 1);
    (void)user, (void)data, (void)size;
#if defined(__PPU__)
    movie_host_frame(name, frame, rate, w, h);
#else
    (void)name, (void)frame, (void)rate, (void)w, (void)h;
#endif
}
static void svc_presence(void* user, const uint16_t* g, const uint16_t* s, int32_t stars) {
    SVC_AT("presence", 1); (void)user, (void)g, (void)s, (void)stars; }
static int svc_achievement(void* user, const char* id, uint16_t* name, uint32_t cap) {
    SVC_AT("achievement", 1); (void)user, (void)id, (void)name, (void)cap; return 0; }
static int32_t svc_achievement_date(void* user, const char* id) {
    SVC_AT("achievement_date", 1); (void)user, (void)id; return 0; }
static int32_t svc_mod_achievement_count(void* user) {
    SVC_AT("mod_achievement_count", 1); (void)user; return 0; }
static int32_t svc_mod_achievement(void* user, int32_t i, const char** k, const char** n, const char** d, const char** m, int32_t* h) {
    SVC_AT("mod_achievement", 1);
    (void)user, (void)i, (void)k, (void)n, (void)d, (void)m, (void)h;
    return 0;
}
static int32_t svc_mod_achievement_unlocked(void* user) {
    SVC_AT("mod_achievement_unlocked", 1); (void)user; return -1; }
static void svc_stat_add(void* user, const char* name, uint64_t delta) {
    SVC_AT("stat_add", 1); (void)user, (void)name, (void)delta; }
static uint64_t svc_stat_get(void* user, const char* name) {
    SVC_AT("stat_get", 1); (void)user, (void)name; return 0; }
void settings_fill(NebulaSettingsView* view);       /* debug.c: the PS3 host's settings, shown by the game */
void settings_action(uint32_t action, int32_t arg);
static void svc_settings_view(void* user, NebulaSettingsView* view) {
    SVC_AT("settings_view", 1); (void)user; settings_fill(view); }
static void svc_settings_input(void* user, uint32_t action, int32_t arg) {
    SVC_AT("settings_input", 1); (void)user;
    host_logf("settings: action %u arg %d", action, (int)arg);
    settings_action(action, arg); }
static void svc_sharp_2d(void* user, uint32_t on) {
    SVC_AT("sharp_2d", 1); (void)user, (void)on; }
static void svc_button_icons(void* user, NebulaButtonIcons* icons) {
    SVC_AT("button_icons", 1); (void)user; memset(icons, 0, sizeof(*icons)); }
static uint32_t svc_layer_2d_lines(void* user) {
    SVC_AT("layer_2d_lines", 1); (void)user; return 0; }
static int32_t svc_pointer_wheel(void* user) {
    SVC_AT("pointer_wheel", 1); (void)user; return 0; }
static int svc_galaxy_select_stage(void* user, uint32_t i, char* id, uint32_t cap, uint32_t* stars) {
    SVC_AT("galaxy_select_stage", 1);
    (void)user;
    if (i >= WARP_COUNT || !id || !cap) return 0;
    snprintf(id, cap, "%s", kWarpStages[i].id);
    if (stars) *stars = kWarpStages[i].stars;
    return 1;
}
static int svc_galaxy_select_names_wanted(void* user) {
    SVC_AT("galaxy_select_names_wanted", 1);
    (void)user;
    const int wanted = gWarpNamesWanted;
    gWarpNamesWanted = 0;
    return wanted;
}
/* The game's names (UTF-16): ASCII kept, accented Latin letters as their plain letter, anything else as '?'. */
static void svc_galaxy_select_name(void* user, uint32_t i, uint32_t star, const uint16_t* name) {
    SVC_AT("galaxy_select_name", 1);
    (void)user;
    if (i >= WARP_COUNT || star > 7 || !name) return;
    char* out = gWarpNames[i][star];
    size_t n = 0;
    for (; *name && n + 1 < sizeof(gWarpNames[0][0]); name++) {
        uint16_t c = *name;
        if (c >= 0xC0 && c <= 0xFF) c = (uint16_t)"AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty"[c - 0xC0];
        else if (c == 0x2019 || c == 0x2018) c = '\'';
        else if (c < 32 || c > 126) c = '?';
        out[n++] = (char)c;
    }
    out[n] = 0;
}
static uint32_t svc_mii_count(void* user) {
    SVC_AT("mii_count", 1); (void)user; return 0; }
static int32_t svc_mii_record(void* user, uint32_t place, NebulaMii* mii) {
    SVC_AT("mii_record", 1); (void)user, (void)place, (void)mii; return 0; }
static int svc_take_pause_request(void* user) {
    SVC_AT("take_pause_request", 1); (void)user; return 0; }

/* ---- the renderer (render_core.c) ---------------------------------------------------------------------------- */

static void svc_texture_hd(void* user, uint32_t texture, const void* hd) {
    SVC_AT("texture_hd", 1); (void)user, (void)texture, (void)hd; }
static uint32_t svc_probe_results(void* user, uint32_t channel, NebulaScreenProbe* p, uint32_t cap) {
    SVC_AT("probe_results", 1); (void)user;
    return render_probe_results(channel, p, cap);
}

/* ---- crashes ---------------------------------------------------------------------------------------------------- */

#if !defined(__PPU__)
static void on_crash(int sig, siginfo_t* info, void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    unsigned long pc = 0, lr = 0;
#if defined(__powerpc64__)
    pc = uc->uc_mcontext.gp_regs[PT_NIP];
    lr = uc->uc_mcontext.gp_regs[PT_LNK];
#elif defined(__x86_64__)
    pc = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
#endif
    fprintf(stderr, "\n*** host: signal %d at pc=0x%lx lr=0x%lx addr=%p (frame %u)\ncrash-pc [0x%lx]\ncrash-lr [0x%lx]\n", sig, pc,
            lr, info->si_addr, gFrames, pc, lr);
    _exit(128 + sig);
}

#endif

/* ---- start ------------------------------------------------------------------------------------------------------ */

#if defined(__PPU__)
/* The XMB over the game (PS button): open from MENU_OPEN / DRAW_BEGIN to MENU_CLOSE / DRAW_END. The setup screen's copy
   slows down meanwhile, so the XMB's own reads from the hard drive (its icons) do not queue behind our writes. */
static volatile int gXmbMenu, gXmbDraw;
static volatile uint32_t gXmbEvents;
uint32_t host_xmb_events(void) { return gXmbEvents; }
int host_xmb_open(void) { return gXmbMenu || gXmbDraw; }
static void on_sysutil(u64 status, u64 param, void* user) {
    (void)param, (void)user;
    if (status == SYSUTIL_EXIT_GAME && !gExitReason) gExitReason = "XMB Quit Game"; /* the frame loop leaves */
    if (status == SYSUTIL_MENU_OPEN) gXmbMenu = 1;
    if (status == SYSUTIL_MENU_CLOSE) gXmbMenu = 0;
    if (status == SYSUTIL_DRAW_BEGIN) gXmbDraw = 1;
    if (status == SYSUTIL_DRAW_END) gXmbDraw = 0;
    if (status >= SYSUTIL_DRAW_BEGIN && status <= SYSUTIL_MENU_CLOSE) gXmbEvents++; /* render_rsx.c: the system drew */
    if (status >= SYSUTIL_DRAW_BEGIN && status <= SYSUTIL_MENU_CLOSE)
        smg_log("[xmb] event 0x%04llx at %llu ms\n", (unsigned long long)status, (unsigned long long)(now_ns() / 1000000ull));
}

/* ---- the lab's side of the host (lab.c holds the link) ------------------------------------------------------------
   Every 120 game steps (2 s) one "[lab] perf" line: the stage, steps and pictures a second, how long pictures stayed on the
   screen (in refreshes: the measure of an even 60), the game thread's and the render thread's time a step with the
   longest, the game's phases, the RSX's own time a frame and the render thread's wait for it. Commands from the route
   (ps3lab `send`): warp <stage> [star] | room | fps <0-3> | pacing <0-2> | res <output 0-2> <internal 0-5> | opt <name>
   <value> | opts | shot | mem | report | dump | exit. */
int debug_opt(const char* name, int value, int set); /* debug.c: a switch by name; -1 unknown */
void debug_opt_list(char* out, unsigned size);
void render_rsx_lab_take(uint32_t shown[5], uint32_t rsx[6]);
void render_rsx_video_set_next(int which, int value);
int render_rsx_video_now(int which);
static char gLabStage[48] = "(boot)";
static struct { uint32_t steps; float frame, frameMax, game, gameMax, render, renderMax, submit, submitMax; uint64_t since; uint32_t over17, over20; } gLabWin;
static void lab_stage(const char* name) {
    if (!lab_on()) return;
    snprintf(gLabStage, sizeof(gLabStage), "%s", name);
    char m[64];
    snprintf(m, sizeof(m), "stage:%s", name);
    lab_mark(m);
}
static void lab_step(float frame_ms, float game_ms, float render_ms, float submit_ms) {
    if (!lab_on()) return;
    gLabWin.steps++;
    gLabWin.frame += frame_ms, gLabWin.game += game_ms, gLabWin.render += render_ms, gLabWin.submit += submit_ms;
    if (frame_ms > gLabWin.frameMax) gLabWin.frameMax = frame_ms;
    if (game_ms > gLabWin.gameMax) gLabWin.gameMax = game_ms;
    if (render_ms > gLabWin.renderMax) gLabWin.renderMax = render_ms;
    if (submit_ms > gLabWin.submitMax) gLabWin.submitMax = submit_ms;
    gLabWin.over17 += frame_ms > 17.5f, gLabWin.over20 += frame_ms > 20.0f;
}
/* programs2.bin (tools/fp_slim.py: the pixel programs with their constants-only math on the PPU) when it is there and
   USRDIR/no_slim is not; programs.bin otherwise. Older EBOOTs never read programs2.bin. */
/* vprograms2.bin (the projected texgen's guard without condition codes, tools/hlsl_to_cg_vertex.py branchless_guard)
   when it is there and USRDIR/no_vp2 is not. */
/* vprograms3.bin (the same, with the projected texgen scaled by a constant of the draw under opt texgenscale: rc[5].y,
   tools/hlsl_to_cg_vertex.py texgen_scale; with the switch off the same values as vprograms2) when it is there and
   USRDIR/no_vp3 is not. */
/* vprograms4.bin (2026-12-30: the same programs through cgcomp with its swizzle fix: "|R2.z|" was encoded zxxx, so the
   projected texgen's guard read q itself for y: Good Egg's sea of clouds as noise) when USRDIR/vp4 is there (lab test
   switch) and the file is. */
/* Since lab287 (2026-12-31) vprograms4.bin is the default when it is there (the skies: Gusty's cloud sea, Good Egg's,
   Hurry-Scurry's swirl; 43-galaxy replays on PS3 #1); USRDIR/no_vp4 takes vprograms3.bin as before. */
/* vprograms5.bin (2026-12-31, tools/hlsl_to_cg_vertex.py VP_WORLD: world space through rc[457..459], eye -> world):
   the default since lab298 when the file is there (43-galaxy same-build A/B lab293: fps even; the seas of clouds stay
   in the world instead of following the camera); USRDIR/no_vp5 takes vprograms4.bin as before. */
static const char* host_vprograms_path(void) {
    FILE* f = fopen(USRDIR "/no_vp5", "rb");
    if (f) fclose(f);
    else {
        if ((f = fopen(USRDIR "/vprograms5.bin", "rb"))) { extern int gWorldRows; gWorldRows = 1; fclose(f); host_logf("[programs] vprograms5.bin (world rows)"); return USRDIR "/vprograms5.bin"; }
    }
    f = fopen(USRDIR "/no_vp4", "rb");
    if (f) fclose(f);
    else if ((f = fopen(USRDIR "/vprograms4.bin", "rb"))) { fclose(f); host_logf("[programs] vprograms4.bin (cgcomp swizzle fix)"); return USRDIR "/vprograms4.bin"; }
    f = fopen(USRDIR "/no_vp3", "rb");
    if (f) fclose(f);
    else if ((f = fopen(USRDIR "/vprograms3.bin", "rb"))) { fclose(f); host_logf("[programs] vprograms3.bin (texgen scale)"); return USRDIR "/vprograms3.bin"; }
    f = fopen(USRDIR "/no_vp2", "rb");
    if (f) { fclose(f); host_logf("[programs] no_vp2: vprograms.bin"); return USRDIR "/vprograms.bin"; }
    f = fopen(USRDIR "/vprograms2.bin", "rb");
    if (f) { fclose(f); host_logf("[programs] vprograms2.bin (branchless guard)"); return USRDIR "/vprograms2.bin"; }
    return USRDIR "/vprograms.bin";
}

static const char* host_programs_path(void) {
    FILE* f = fopen(USRDIR "/no_slim", "rb");
    if (f) { fclose(f); host_logf("[programs] no_slim: programs.bin"); return USRDIR "/programs.bin"; }
    f = fopen(USRDIR "/no_fold", "rb");
    if (!f) {
        f = fopen(USRDIR "/programs3.bin", "rb");
        if (f) { fclose(f); host_logf("[programs] programs3.bin (slim, constants folded)"); return USRDIR "/programs3.bin"; }
    } else fclose(f), host_logf("[programs] no_fold");
    f = fopen(USRDIR "/programs2.bin", "rb");
    if (f) { fclose(f); host_logf("[programs] programs2.bin (slim)"); return USRDIR "/programs2.bin"; }
    return USRDIR "/programs.bin";
}

static void lab_command(char* line) {
    char* arg = strchr(line, ' ');
    if (arg) *arg++ = 0; else arg = line + strlen(line);
    if (!strcmp(line, "warp")) {
        char* star = strchr(arg, ' ');
        if (star) *star++ = 0;
        for (uint32_t k = 0; k < WARP_COUNT; k++)
            if (!strcmp(arg, kWarpStages[k].id)) { debug_warp_go(k, star ? (uint32_t)atoi(star) : 1); return; }
        host_logf("[lab] warp: no stage named %s", arg);
    } else if (!strcmp(line, "room")) {
        debug_room_go();
    } else if (!strcmp(line, "place")) {
        /* place x y z [fx fz]: Mario put there facing fx/fz (game: PlayerUtil.cpp), camera behind him; only in a stage */
        extern int nebula_ps3_lab_place(float, float, float, float, float) __attribute__((weak));
        float p[5] = {0, 0, 0, 0, 0};
        const int n = sscanf(arg, "%f %f %f %f %f", &p[0], &p[1], &p[2], &p[3], &p[4]);
        const int ok = n >= 3 && gStageNamed && nebula_ps3_lab_place && nebula_ps3_lab_place(p[0], p[1], p[2], p[3], p[4]);
        host_logf("[lab] place %.0f %.0f %.0f facing %.2f %.2f: %s", p[0], p[1], p[2], p[3], p[4], ok ? "done" : "refused");
    } else if (!strcmp(line, "texinfo")) {
        extern uint64_t gTexInfoPixel; extern int gTexInfoLeft;
        gTexInfoPixel = strtoull(arg, NULL, 16), gTexInfoLeft = 2;
        host_logf("[lab] texinfo %016llx", (unsigned long long)gTexInfoPixel);
    } else if (!strcmp(line, "hidep")) {
        extern uint64_t gHidePixel;
        gHidePixel = strtoull(arg, NULL, 16);
        host_logf("[lab] hidep %016llx", (unsigned long long)gHidePixel);
    } else if (!strcmp(line, "cam")) {
        /* cam x y z tx ty tz: the game camera there, looking at the target (game: NebulaMods.cpp); cam off */
        extern void nebula_ps3_lab_camera(const float*, const float*) __attribute__((weak));
        float c[6];
        const int n = sscanf(arg, "%f %f %f %f %f %f", &c[0], &c[1], &c[2], &c[3], &c[4], &c[5]);
        if (nebula_ps3_lab_camera) nebula_ps3_lab_camera(n == 6 ? c : NULL, n == 6 ? c + 3 : NULL);
        host_logf("[lab] cam %s", n == 6 ? arg : "off");
    } else if (!strcmp(line, "view")) {
        /* view 1: the first-person camera (Mario's eyes); view 0 ends it */
        extern int nebula_ps3_lab_view(int) __attribute__((weak));
        const int ok = gStageNamed && nebula_ps3_lab_view && nebula_ps3_lab_view(atoi(arg));
        host_logf("[lab] view %d: %s", atoi(arg), ok ? "done" : "refused");
    } else if (!strcmp(line, "fps")) {
        gDbg.fps_mode = atoi(arg) % FPS_MODES;
        host_logf("[lab] fps mode %d", gDbg.fps_mode);
    } else if (!strcmp(line, "pacing")) {
        gDbg.pacing = atoi(arg) % PACING_MODES;
        host_logf("[lab] pacing %d", gDbg.pacing);
    } else if (!strcmp(line, "res")) {
        int o = -1, i = -1;
        sscanf(arg, "%d %d", &o, &i);
        if (o >= 0) render_rsx_video_set_next(0, o);
        if (i >= 0) render_rsx_video_set_next(1, i);
        host_logf("[lab] res: output %d internal %d asked", o, i);
    } else if (!strcmp(line, "opt")) {
        char* v = strchr(arg, ' ');
        if (v) *v++ = 0;
        const int r = debug_opt(arg, v ? atoi(v) : 0, v != NULL);
        host_logf(r < 0 ? "[lab] opt: no switch named %s" : v ? "[lab] opt %s = %d" : "[lab] opt %s is %d", arg, r);
    } else if (!strcmp(line, "opts")) {
        static char all[1300];
        debug_opt_list(all, sizeof(all));
        host_logf("[lab] opts: %s", all);
    } else if (!strcmp(line, "gpuprof")) {
        extern int gGpuProf;
        gGpuProf = atoi(arg) > 0 ? atoi(arg) : 16;
        host_logf("[lab] gpuprof: %d frames", gGpuProf);
    } else if (!strcmp(line, "screenreport")) { /* every draw of the next frame with its screen box, and the frame copies' readers */
        extern int gReportScreen;
        gReportScreen = 2;
        host_logf("[lab] screen report armed");
    } else if (!strcmp(line, "gpudraws")) {
        extern int gGpuDrawsWanted;
        gGpuDrawsWanted = 1;
#if defined(SMG_PROFILE)
    } else if (!strcmp(line, "profphase")) {
        gProfPhaseOnly = atoi(arg);
        host_logf("[lab] profile: phase %d only", gProfPhaseOnly);
#endif
    } else if (!strcmp(line, "shot")) {
        gDbg.screenshot = 1;
    } else if (!strcmp(line, "mem")) {
        debug_memory_report();
    } else if (!strcmp(line, "report")) {
        gLabReport = 1;
    } else if (!strcmp(line, "dump")) {
        gDbg.dump_draws = 2;
    } else if (!strcmp(line, "exit")) {
        if (!gExitReason) gExitReason = "lab: exit";
    } else {
        host_logf("[lab] unknown command: %s", line);
    }
}
static void lab_tick(void) {
    if (!lab_on()) return;
    static int first = 1;
    lab_frame();
    if (first) first = 0, lab_mark("present"), gLabWin.since = now_ns();
    if (lab_quit() && !gExitReason) gExitReason = "lab: quit";
    char line[160];
    while (lab_poll(line, sizeof(line))) {
        host_logf("[lab] command: %s", line);
        lab_command(line);
    }
    if (gLabWin.steps >= 120) {
        static const char* const pn[GAME_PHASES] = {"update", "anim", "extra", "capture", "drawlist", "frameend"};
        const uint64_t t = now_ns();
        const double secs = (double)(t - gLabWin.since) / 1e9, n = (double)gLabWin.steps;
        uint32_t shown[5], rsx[6];
        render_rsx_lab_take(shown, rsx);
        const uint32_t pics = shown[0] + shown[1] + shown[2] + shown[3];
        char ph[256];
        int at = 0;
        for (unsigned k = 0; k < GAME_PHASES; k++) {
            if (k == 2 || k == 3) { gLabPhaseNs[k] = gLabPhaseMax[k] = 0; continue; }
            at += snprintf(ph + at, sizeof(ph) - (size_t)at, " %s %.1f/%.1f", pn[k], (double)gLabPhaseNs[k] / n / 1e6, (double)gLabPhaseMax[k] / 1e6);
            gLabPhaseNs[k] = gLabPhaseMax[k] = 0;
        }
        host_logf("[lab] perf %s: %.1f steps/s, %.1f pictures/s; shown 1r %u 2r %u 3r %u more %u longest %u; step %.1f/%.1f ms over17 %u over20 %u; "
                  "game %.1f/%.1f render %.1f/%.1f submit %.1f/%.1f;%s; rsx frame %.1f/%.1f ms period %.1f/%.1f wait %.1f ms/frame; "
                  "draws %u verts %u unbuilt %u dropped %u free %u MB; res %d/%d",
                  gLabStage, n / secs, (double)pics / secs, shown[0], shown[1], shown[2], shown[3], shown[4],
                  (double)gLabWin.frame / n, (double)gLabWin.frameMax, gLabWin.over17, gLabWin.over20,
                  (double)gLabWin.game / n, (double)gLabWin.gameMax, (double)gLabWin.render / n, (double)gLabWin.renderMax,
                  (double)gLabWin.submit / n, (double)gLabWin.submitMax, ph,
                  rsx[1] / 1000.0, rsx[2] / 1000.0, rsx[4] / 1000.0, rsx[5] / 1000.0, rsx[0] ? rsx[3] / 1000.0 / rsx[0] : 0.0,
                  gDbg.draws, gDbg.vertices, gLabUnbuilt, gLabDropped, gDbg.mem_free_kb >> 10,
                  render_rsx_video_now(0), render_rsx_video_now(1));
        gLabUnbuilt = gLabDropped = 0;
        memset(&gLabWin, 0, sizeof(gLabWin));
        gLabWin.since = t;
    }
}

/* Every frame kicks it (frame_wait). No frame for 15 s (60 before the first): the game is stuck. Write where it stopped and
   leave to the XMB, so the console needs no power-off. Like Ship of Gadeguion's rsx-watchdog. */
/* A frame of something else than the game (the first start's setup screen): the watchdog sees the console alive. */
void host_frame_kick(void) { gWatchdogFrames++; }
/* The setup screen (setup_screen.c) runs before the frame loop: it asks here whether Quit Game came. */
int host_exit_requested(void) { return gExitReason != NULL; }
/* The lab heartbeat's stall line (ps3lab.h, lab.c): what each thread is in, read without any lock (the watchdog's own
   report wrote nothing in the Good Egg hangs, 2026-12-30: a lock it takes is likely held by the stuck thread). */
void host_stall_info(char* out, size_t n) {
    extern const char* volatile gRenderWhere;
    extern volatile uint32_t gRenderWhereA, gRenderWhereB, gRenderSteps;
    const uint64_t now = sysGetSystemTime();
    int at = snprintf(out, n, "[stall] frame %u; render thread %s (%llu ms), at %s %u %u, step %u; game thread %s%s (%llu ms); "
                      "last step %s; last host call %s, real one %s (frame %u); lock %d; history ",
                      gFrames, (const char*)gRenderState, (unsigned long long)((now - gRenderSince) / 1000),
                      gRenderWhere ? gRenderWhere : "?", (unsigned)gRenderWhereA, (unsigned)gRenderWhereB, (unsigned)gRenderSteps,
                      gGameWait[0] ? "waiting for " : "running ", gGameWait[0] ? (const char*)gGameWait : "(no known wait)",
                      gGameWait[0] ? (unsigned long long)((now - gGameWaitSince) / 1000) : 0ull, gLastStep, gSvcLast, gSvcLastMain,
                      gSvcLastMainFrame, gLockHolder);
    if (at > 0 && (size_t)at < n) render_where_history(out + at, (unsigned)(n - (size_t)at));
}

static void watchdog_main(void* arg) {
    (void)arg;
    uint32_t seen = gWatchdogFrames, still = 0;
    for (;;) {
        sysUsleep(1000000);
        if (gExitStartedUs) {
            /* Do not take stdio/render/audio locks here: cleanup may own one. */
            if (sysGetSystemTime() - gExitStartedUs >= 3000000) sysProcessExit(0);
            continue;
        }
        if (gWatchdogFrames != seen) {
            seen = gWatchdogFrames;
            still = 0;
            continue;
        }
        /* The PS3's save utility reading or writing (ps3_savedata.c): several seconds with the game waiting is not a
           hang (2026-11-28: five slots written in a row tripped this at 15 s). Two minutes at most. */
        if (savedata_busy() && still < 120u) { still++; continue; }
        if (++still >= (seen == 0 ? 60u : 15u)) break;
    }
    char stats[320];
    render_rsx_stats(stats, sizeof(stats));
    {
        char mem[1024];
        mem_report(mem, sizeof(mem));
        host_logf("watchdog: %s", mem);
    }
    host_logf("watchdog: no frame for %u s after frame %u; last step: %s; last host call %s, last real one %s (frame %u); %s; back to the XMB", still, gFrames, gLastStep, gSvcLast, gSvcLastMain, gSvcLastMainFrame, stats);
    {
        const uint64_t now = sysGetSystemTime();
        host_logf("watchdog: game thread %s%s%s (%llu ms); render thread %s for %llu ms; render lock held by %s",
                  gGameWait[0] ? "waiting for " : "in game code or a host call (not a wait the host knows)", (const char*)gGameWait, "",
                  gGameWait[0] ? (unsigned long long)((now - gGameWaitSince) / 1000) : 0ull, (const char*)gRenderState,
                  (unsigned long long)((now - gRenderSince) / 1000), gLockHolder == 1 ? "the game thread" : gLockHolder == 2 ? "the render thread" : "nobody");
        char au[256], gpu[160];
        audio_debug(au, sizeof(au));
        render_rsx_gpu_state(gpu, sizeof(gpu));
        host_logf("watchdog: %s", au);
        {
            static char hist[2048];
            render_where_history(hist, sizeof(hist));
            host_logf("watchdog: render steps %u, the last ones: %s", (unsigned)gRenderSteps, hist);
        }
        const uint32_t steps0 = gRenderSteps;
        sysUsleep(200000);
        char gpu2[160];
        render_rsx_gpu_state(gpu2, sizeof(gpu2));
        host_logf("watchdog: %s; 200 ms later %s; render steps 200 ms later %u (%s)", gpu, gpu2, (unsigned)gRenderSteps,
                  gRenderSteps != steps0 ? "still moving: slow, not stuck" : "not moving: stuck in one step");
    }
#if defined(SMG_TRACE)
    {
        const uint32_t end = gTraceAt;
        host_logf("watchdog: the game's last %u function entries, oldest first (address, thread tls):", TRACE_RING);
        for (uint32_t k = end - TRACE_RING; k != end; k++)
            host_logf("trace %p %llx", gTraceFn[k & (TRACE_RING - 1)], (unsigned long long)gTraceTls[k & (TRACE_RING - 1)]);
    }
#endif
    plat_step("watchdog: stuck, back to the XMB");
    log_flush_now();
    _exit(1);
}
#endif

int main(void) {
#if defined(__PPU__)
    plat_clock_init();
    plat_step("main");
    /* The last start's log is kept as smg.prev.log: a start after the one worth reading used to overwrite it. */
    remove(USRDIR "/smg.prev.log");
    rename(USRDIR "/smg.log", USRDIR "/smg.prev.log");
    gLogFile = fopen(USRDIR "/smg.log", "w");
    if (gLogFile) log_start_async();
    plat_step(gLogFile ? "log opened" : "log open FAILED");
    host_logf("host started");
    if (lab_start()) { extern int gLabStamps; gLabStamps = 1; host_logf("lab link on (TCP 40404)"); }
    plat_step("first log line written");
    sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, on_sysutil, NULL);
    plat_step("sysutil callback registered");
    {
        static sys_ppu_thread_t watchdog;
        sysThreadCreate(&watchdog, watchdog_main, NULL, 1500, 64 * 1024, 0, (char*)"smg-watchdog");
    }
    const char* pak = USRDIR "/game.pak";
    gSaves = USRDIR "/saves";
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE};
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) sigaction(sigs[i], &sa, NULL);
    const char* pak = getenv("NEBULA_PAK");
    if (getenv("NEBULA_SAVES")) gSaves = getenv("NEBULA_SAVES");
#endif
    plat_mkdir(gSaves);
#if defined(__PPU__)
    /* Switches: an empty file of the name in USRDIR turns a feature off (to find which one a console stalls in). */
    {
        static const char* const names[] = {"no_render_thread", "no_audio", "no_spu", "res720", "own_ring"};
        for (int k = 0; k < 5; k++) {
            char path[128];
            snprintf(path, sizeof(path), USRDIR "/%s", names[k]);
            FILE* f = fopen(path, "rb");
            gSwitch[k] = f != NULL;
            if (f) fclose(f), host_logf("switch: USRDIR/%s is there", names[k]);
        }
        {
            FILE* f = fopen(USRDIR "/no_ps3_saves", "rb");
            if (f) fclose(f), gPs3SavesOff = 1, host_logf("switch: USRDIR/no_ps3_saves is there: saves in the game folder only");
        }
        {
            extern int gTilePitchOff;
            FILE* f = fopen(USRDIR "/no_tile1080", "rb");
            if (f) fclose(f), gTilePitchOff = 1, host_logf("switch: USRDIR/no_tile1080 is there: frame rows at width * 4 (1080p not tiled)");
        }
        if (session_boot()) host_logf("switch: a play session (%s)", session_mode() == 1 ? "record" : "replay");
        if (gSwitch[3]) render_rsx_no_1080();
        if (gSwitch[4]) render_rsx_own_ring();
        audio_options(gSwitch[1], gSwitch[2]);
        spu_jobs_disable(gSwitch[2]);
        move_boot(); /* before any SPU group: the worker pool sizes itself around it */
    }
    {
        uint32_t w = 0, h = 0;
        plat_step("video: rsx init");
        if (render_rsx_init(&w, &h)) {
            render_init(render_rsx_backend(), w, h);
            host_logf("video: %ux%u, %d pixel programs, %d vertex programs", w, h, render_rsx_load_programs(host_programs_path()),
                      render_rsx_load_vprograms(host_vprograms_path()));
            plat_step("video: ready");
        } else {
            host_logf("video: RSX init failed");
            plat_step("video: RSX init FAILED");
        }
    }
#else
    {
        unsigned w = 854, hh = 480;
        const char* size = getenv("SMG_SOFT_SIZE");
        if (size) sscanf(size, "%ux%u", &w, &hh);
        render_init(render_soft_backend(), w, hh);
    }
#endif
    plat_step("saves folder");
#if defined(__PPU__)
    /* The first start: no game files yet. The setup screen copies them from a USB drive (setup_screen.c). */
    if (pak && !strncmp(pak, USRDIR, strlen(USRDIR)) && setup_needed()) {
        plat_step("setup screen");
        host_logf("no game.pak: the setup screen waits for the game files on a USB drive");
        setup_run();
    }
#endif
    if (!pak || !store_open(pak)) {
        host_logf("set NEBULA_PAK to a store cooked with `nebula-import import --big-endian`; starting without one");
    }
#if defined(__PPU__)
    else {
        plat_step("xmb pictures");
        xmb_setup(gGameId, gPakSize); /* ICON0, save heads, title: once per store */
        room_init();
        { extern void smg_stream_headers_warm(void); smg_stream_headers_warm(); }
    }
#endif

    static NebulaHostServices s;
    s.version = NEBULA_GAME_API_VERSION;
    s.size = sizeof(s);
    s.log = svc_log;
    s.fatal = svc_fatal;
    s.heap_alloc = svc_heap_alloc;
    s.heap_realloc = svc_heap_realloc;
    s.heap_free = svc_heap_free;
    s.asset_find = svc_asset_find;
    s.asset_find_game = svc_asset_find; /* no mods: the game's own files are all there is */
    s.asset_entry = svc_asset_entry;
    s.asset_child = svc_asset_child;
    s.asset_read = svc_asset_read;
    s.memory_reserve = svc_memory_reserve;
    s.memory_commit = svc_memory_commit;
    s.memory_decommit = svc_memory_decommit;
    s.memory_release = svc_memory_release;
    s.asset_map = svc_asset_map;
    s.asset_map_private = svc_asset_map_private;
    s.asset_unmap = svc_asset_unmap;
    s.game_id = svc_game_id;
    s.frame_wait = svc_frame_wait;
    s.frame_begun = svc_frame_begun;
    s.save_request = svc_save_request;
    s.system_setting = svc_system_setting;
    s.input_read = svc_input_read;
    s.input_control = svc_input_control;
    s.speaker_samples = svc_speaker_samples;
    s.voices_setup = svc_voices_setup;
    s.voices_mix = svc_voices_mix;
    s.voices_frame = svc_voices_frame;
    s.movie_audio = svc_movie_audio;
    s.movie_audio_control = svc_movie_audio_control;
    s.movie_audio_position = svc_movie_audio_position;
    s.sound_clock = svc_sound_clock;
    s.home_menu = svc_home_menu;
    s.game_context = svc_game_context;
    s.app_exit = svc_app_exit;
    s.app_restart = svc_app_restart;
    s.mods_start = svc_mods_start;
    s.asset_added_child = svc_asset_added_child;
    s.galaxy_travel = svc_galaxy_travel;
    s.display_extent = svc_display_extent;
    s.option = svc_option;
    s.game_stage = svc_game_stage;
    s.movie_frame = svc_movie_frame;
    s.presence = svc_presence;
    s.achievement = svc_achievement;
    s.achievement_date = svc_achievement_date;
    s.mod_achievement_count = svc_mod_achievement_count;
    s.mod_achievement = svc_mod_achievement;
    s.mod_achievement_unlocked = svc_mod_achievement_unlocked;
    s.stat_add = svc_stat_add;
    s.stat_get = svc_stat_get;
    s.settings_view = svc_settings_view;
    s.settings_input = svc_settings_input;
    s.sharp_2d = svc_sharp_2d;
    s.button_icons = svc_button_icons;
    s.layer_2d_lines = svc_layer_2d_lines;
    s.pointer_wheel = svc_pointer_wheel;
    s.galaxy_select_stage = svc_galaxy_select_stage;
    s.galaxy_select_names_wanted = svc_galaxy_select_names_wanted;
    s.galaxy_select_name = svc_galaxy_select_name;
    s.texture_hd = svc_texture_hd;
    s.mii_count = svc_mii_count;
    s.mii_record = svc_mii_record;
    s.clock_ns = svc_clock_ns;
    s.calendar_ns = svc_calendar_ns;
    s.test_frame_step = NULL; /* not deterministic mode */
    s.model_register = locked_model_register;
    s.model_free = locked_model_free;
    s.mesh_register = locked_mesh_register;
    s.mesh_free = locked_mesh_free;
    s.texture_register = locked_texture_register;
    s.texture_update = locked_texture_update;
    s.texture_free = locked_texture_free;
    s.texture_target = locked_texture_target;
    s.texture_table = locked_texture_table;
    s.material_register = locked_material_register;
    s.pipeline_register = locked_pipeline_register;
    gSubmit = render_submit;
#if defined(__PPU__) && !defined(SMG_NO_RENDER_THREAD)
    if (gSwitch[0]) host_logf("render thread off (USRDIR/no_render_thread)");
    else if (render_thread_start()) {
        gSubmit = threaded_submit;
        host_logf("render thread started (the PPU's second thread)");
    }
#endif
    s.submit_frame = fps_submit;
    s.probe_results = svc_probe_results;
    s.input_players = svc_input_players;
    s.take_pause_request = svc_take_pause_request;

    plat_step("attach");
    uint32_t v = nebula_game_attach(&s);
    if (v != NEBULA_GAME_API_VERSION) {
        host_logf("the game module refused the host (it speaks version %u, the host %u)", v, NEBULA_GAME_API_VERSION);
        return 1;
    }
    host_logf("game attached; running");
#if defined(__PPU__)
    {
        char mem[1024];
        mem_report(mem, sizeof(mem));
        host_logf("%s", mem);
    }
#endif
    plat_step("run");
    nebula_game_run();
    return 0;
}
