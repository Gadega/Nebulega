/* Play sessions: a player's own run through every galaxy, recorded step by step, and replayed by the lab.
 *
 * USRDIR/session_record (a lab switch): ten seconds after the first game step the session warps to the first galaxy of
 * the warp table, gives the player 2 minutes of game steps there (counted from the galaxy's first scene start), then
 * warps to the next, until all are done. The overlay shows the galaxy, the time left and the countdowns. Every input
 * the game reads in a galaxy is written to USRDIR/session/input.bin (the sample exactly as the game gets it, after all
 * of the host's mapping), and its bytes also go to the log as [session-bytes] lines (the lab keeps them: a second copy).
 * USRDIR/session_replay: the same schedule, the recorded samples fed to the game in place of the pad.
 *
 * Why it replays: the game runs in whole steps, loads a scene on its own thread and seeds its random generator when a
 * scene is made; the session also sets the seed at each scene start (GameSystemSceneController::startScene ->
 * nebula_ps3_scene_started) and keys the inputs by (galaxy, scene start in it, read since). Between galaxies and before
 * the first, the game gets a still pad, recorded or not. Each second Mario's position and the generator's state are
 * written as a checkpoint; a replay compares its own against them and says where it first differs.
 * The game's saves: read as usual by the recording and copied (USRDIR/session/<name>, and [session-save] lines); a
 * replay reads that copy. Neither writes a save. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <sys/file.h>
#include <lv2/sysfs.h>
#include "nebula_game_api.h"
#include "debug.h"

void smg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t debug_warp_count(void);
const char* debug_warp_name(uint32_t i, uint32_t star);
void debug_warp_go(uint32_t i, uint32_t star);
extern int nebula_ps3_lab_player(float* pos, unsigned* seed) __attribute__((weak));

#define SESSION_DIR "/dev_hdd0/game/SMGP00001/USRDIR/session"
enum { MODE_OFF, MODE_RECORD, MODE_REPLAY };
enum { ST_COUNTDOWN, ST_LOADING, ST_PLAY, ST_DONE };
enum { WORDS = 15 };
_Static_assert(sizeof(NebulaInputSample) == WORDS * 4, "the sample is 15 words");

int gSessionMode;
int gSessionSteps = 7200;     /* opt sessionsteps: game steps a galaxy (2 minutes) */
int gSessionFirst = 0;        /* opt sessionfirst / sessionlast: the warp table's galaxies taken (last -1: to the end) */
int gSessionLast = -1;
int gSessionHud = 1;          /* opt sessionhud: the overlay's lines */
int gSessionProbeDump;        /* opt probedump 1: the probe frame's pass and draw list ([draws]) */
int gSessionProbe[2];         /* opt sessionprobe / sessionprobe2: at this galaxy step, the per-draw RSX times (gpudraws) */
int gSessionShotEvery, gSessionShotMax; /* opt sessionshotevery / sessionshotmax */
int gSessionShot[2];          /* opt sessionshot / sessionshot2: at this galaxy step, the frame saved (USRDIR/smg_shot<n>.bmp) */
int gSessionAnims;            /* opt sessionanims 1: Mario's animation changes in the log, with the galaxy step */
/* The game's own probe (Model.cpp: [poseblock] / [posedraw]): this step and the next after a wall-slide probe. */
static int gGameProbe;
int smg_game_probe(void) { return gGameProbe > 0; }
/* opt mirrorview 1: Mario's mirror mode (wall slide, wall hold on one side) keeps the view on his model's draw matrices
   (MarioAnimator::switchMirrorMode set its first flag, this port's ModelFlag_NoView: his world-space joints drawn as
   eye space, the body off the screen, 2026-12-29). The game asks (weak). On by default since the console's shots showed
   him whole on Sweet Sweet's right wall (lab237, 2026-12-29); it serves every mirrored animation (wall slide and hold,
   the left air punch, 2D brakes and turns). opt mirrorview 0: as before. */
int gMirrorView = 1;
int smg_mirror_view(void) { return gMirrorView; }
/* opt rotsign (2026-12-29): map parts that turn by a time (MapPartsRotator, MapPartsRailRotator) divide by a negative
   time as the original does, instead of turning the whole angle each step (Dark Matter Plant's second start platform). */
int gRotSign = 1; /* on since lab245: Dark Matter Plant replay A/B (lab244) put StartMoveStepB beside StartMoveStepA, mirrored, as the level has it */
int smg_rot_sign(void) { return gRotSign; }
int gSessionProbeAnim;        /* opt sessionprobeanim n: gpudraws with the nth of those shots */
int gSessionShotFrom;
int gSessionShotAnim;         /* opt sessionshotanim n: a frame saved 12 steps into each of Mario's first n wall slides (壁すべり) */
static int sShotAnimLeft = -1, sShotAnimIn;
extern int gGpuDrawsWanted, gGpuProfileSkip;   /* render_rsx.c */
int gSessionProbeSkip[2];     /* opt sessionprobeskip / sessionprobe2skip: the draws left unstamped first */
static int gState, gSlot, gLast, gOrdinal, gInSegment;
static uint32_t gStep, gGalaxyStep, gReads, gCountdown = 600;
static uint32_t gPrev[WORDS], gNeutral[WORDS];

/* ---- recording: a ring the game thread fills and a thread of its own writes ----------------------------------------- */
#define RING (64u * 1024u) /* about 1 KB a second of play: the writer drains it every 250 ms (1 MB ran Freezeflame out of memory, 2026-12-29) */
static uint8_t* gRing;
static volatile uint32_t gHead, gTail; /* bytes ever put / written */
static volatile int gCloseWanted, gClosed;
static uint32_t gLost;
static FILE* gFile;

static void put(const void* p, uint32_t n) {
    if (!gRing) return;
    if (gHead - gTail + n > RING) { gLost += n; return; }
    const uint8_t* s = (const uint8_t*)p;
    for (uint32_t i = 0; i < n; i++) gRing[(gHead + i) & (RING - 1)] = s[i];
    __sync_synchronize();
    gHead += n;
}

static void hex_line(const char* tag, const char* name, uint32_t offset, const uint8_t* p, uint32_t n) {
    static char line[1200];
    static const char kHex[] = "0123456789abcdef";
    int at = snprintf(line, sizeof(line), "[%s] %s%s%u ", tag, name ? name : "", name ? " " : "", offset);
    for (uint32_t i = 0; i < n && at + 3 < (int)sizeof(line); i++) line[at++] = kHex[p[i] >> 4], line[at++] = kHex[p[i] & 15];
    line[at++] = '\n', line[at] = 0;
    smg_log("%s", line);
}

static void writer_main(void* arg) {
    (void)arg;
    static uint8_t chunk[384]; /* a line of 768 hex digits: under smg_log's 1024 and the lab's 1400 */
    for (;;) {
        sysUsleep(250000);
        const int closing = gCloseWanted;
        __sync_synchronize();
        const uint32_t head = gHead;
        while (gTail != head) {
            uint32_t n = head - gTail;
            if (n > sizeof(chunk)) n = sizeof(chunk);
            for (uint32_t i = 0; i < n; i++) chunk[i] = gRing[(gTail + i) & (RING - 1)];
            if (gFile) fwrite(chunk, 1, n, gFile);
            hex_line("session-bytes", NULL, gTail, chunk, n);
            __sync_synchronize();
            gTail += n;
        }
        if (gFile) fflush(gFile);
        if (closing && gFile) {
            fclose(gFile), gFile = NULL;
            smg_log("[session] file closed: %u bytes in " SESSION_DIR "/input.bin (%u lost)\n", gTail, gLost);
            gClosed = 1;
        }
    }
}

/* ---- replay: the whole file in memory, its segments found once ------------------------------------------------------- */
static uint8_t* gData;
static uint32_t gDataSize, gAt, gSegCount, gChecks, gMatched, gExhausted;
static int gDiffered;
static int gInSegmentData;

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t popcount16(uint32_t m) { uint32_t n = 0; for (; m; m &= m - 1) n++; return n; }

/* An entry's length at p (0: the data ends or is broken). */
static uint32_t entry_size(const uint8_t* p, uint32_t left) {
    if (left < 1) return 0;
    uint32_t n = 0;
    switch (p[0]) {
    case 'S': n = 12; break;
    case 'i': n = left >= 3 ? 3 + 4 * popcount16((uint32_t)p[1] << 8 | p[2]) : 0; break;
    case 'P': n = 24; break;
    case 'W': n = 8; break;
    case 'E': n = 4; break;
    default: return 0;
    }
    return n <= left ? n : 0;
}

/* Replay: the file is scanned once for its scene starts (offsets only); a scene's entries are read in when it starts, so
   memory holds one scene (tens of KB), never the whole session (Freezeflame has no MB to spare). */
static FILE* gReplayFile;
static uint8_t* gSegBuf;
static uint32_t gSegCap;
typedef struct SegIndex { uint16_t slot, ordinal; uint32_t at, size; } SegIndex;
static SegIndex* gIndex;
static void replay_load(void) {
    gReplayFile = fopen(SESSION_DIR "/input.bin", "rb");
    if (!gReplayFile) { smg_log("[session] replay: no " SESSION_DIR "/input.bin\n"); return; }
    uint8_t h[64];
    if (fread(h, 1, 64, gReplayFile) != 64 || memcmp(h, "SMGSESS1", 8) != 0) { smg_log("[session] replay: input.bin unreadable\n"); fclose(gReplayFile), gReplayFile = NULL; return; }
    /* scan in 4 KB pieces, entry by entry (an entry is at most 63 bytes) */
    static uint8_t buf[4096 + 64];
    uint32_t have = 0, base = 64, cap = 0, count = 0;
    int ended = 0;
    while (!ended) {
        const size_t got = fread(buf + have, 1, 4096, gReplayFile);
        have += (uint32_t)got;
        uint32_t at = 0, sz;
        while (at < have && (sz = entry_size(buf + at, have - at)) && (got == 0 || have - at >= 64)) {
            if (buf[at] == 'S') {
                if (count == cap) cap = cap ? cap * 2 : 64, gIndex = (SegIndex*)realloc(gIndex, cap * sizeof(SegIndex));
                if (count) gIndex[count - 1].size = base + at - gIndex[count - 1].at;
                gIndex[count].slot = buf[at + 1], gIndex[count].ordinal = (uint16_t)(buf[at + 2] << 8 | buf[at + 3]);
                gIndex[count].at = base + at + 12, gIndex[count].size = 0, count++;
            }
            at += sz;
        }
        if (got == 0) { ended = 1; if (count) gIndex[count - 1].size = base + at - gIndex[count - 1].at; break; }
        memmove(buf, buf + at, have - at), have -= at, base += at;
    }
    gSegCount = count;
    for (uint32_t k = 0; k < count; k++) if (gIndex[k].size > gSegCap) gSegCap = gIndex[k].size;
    gSegBuf = (uint8_t*)malloc(gSegCap + 64);
    smg_log("[session] replay: input.bin %u scene starts, the largest %u bytes (recorded with %u steps a galaxy at boot)\n", count, gSegCap,
            (unsigned)h[12] << 24 | (unsigned)h[13] << 16 | (unsigned)h[14] << 8 | h[15]);
}
/* A scene's entries into gSegBuf (gData/gDataSize point at them): 1, or 0 with none recorded. */
static int replay_segment(int slot, int ordinal) {
    for (uint32_t k = 0; k < gSegCount; k++)
        if (gIndex[k].slot == slot && gIndex[k].ordinal == ordinal && gSegBuf) {
            fseek(gReplayFile, (long)gIndex[k].at, SEEK_SET);
            gDataSize = (uint32_t)fread(gSegBuf, 1, gIndex[k].size, gReplayFile);
            gData = gSegBuf;
            return 1;
        }
    return 0;
}

/* ---- the schedule ----------------------------------------------------------------------------------------------------- */
static const char* galaxy_name(int slot) {
    const char* n = debug_warp_name((uint32_t)slot, 0);
    return n && *n ? n : "?";
}

void heap_census_report(const char* why) __attribute__((weak)); /* heap_census.c, in diagnostic builds */
static void warp_slot(int slot) {
    if (heap_census_report && gSlot >= 0) heap_census_report(galaxy_name(gSlot));
    gSlot = slot, gState = ST_LOADING, gOrdinal = -1, gInSegment = 0, gGalaxyStep = 0;
    debug_warp_go((uint32_t)slot, 1);
    const uint8_t e[8] = {'W', (uint8_t)slot, 0, 0, (uint8_t)(gStep >> 24), (uint8_t)(gStep >> 16), (uint8_t)(gStep >> 8), (uint8_t)gStep};
    if (gSessionMode == MODE_RECORD) put(e, sizeof(e));
    smg_log("[session] galaxy %d of %d: %s (slot %d) at step %u\n", slot - gSessionFirst + 1, gLast - gSessionFirst + 1, galaxy_name(slot), slot, gStep);
}

static void finish(void) {
    gState = ST_DONE, gInSegment = 0;
    smg_log("[session] complete: galaxies %d-%d done at step %u\n", gSessionFirst, gLast, gStep);
    if (gSessionMode == MODE_RECORD) {
        const uint8_t e[4] = {'E', 0, 0, 0};
        put(e, sizeof(e));
        __sync_synchronize();
        gCloseWanted = 1;
    } else {
        smg_log("[session] replay summary: %u checkpoints, %u matched%s; %u reads past a recorded scene's end\n", gChecks, gMatched,
                gDiffered ? " (see the first DIFF line)" : "", gExhausted);
        smg_log("[session] file closed: replay\n");
    }
}

int session_boot(void) {
    FILE* f;
    if ((f = fopen("/dev_hdd0/game/SMGP00001/USRDIR/session_record", "rb"))) fclose(f), gSessionMode = MODE_RECORD;
    else if ((f = fopen("/dev_hdd0/game/SMGP00001/USRDIR/session_replay", "rb"))) fclose(f), gSessionMode = MODE_REPLAY;
    if (!gSessionMode) return 0;
    /* the still pad: no buttons, sticks centred, the pointer in the middle, the Remote upright and level */
    NebulaInputSample n;
    memset(&n, 0, sizeof(n));
    n.pointer_on = 1, n.roll[0] = 1.0f, n.distance = (0.2f / 0.383864f) / 0.3125f, n.tilt[2] = n.sub_tilt[2] = 1.0f;
    memcpy(gNeutral, &n, sizeof(n));
    sysLv2FsMkdir(SESSION_DIR, 0755);
    if (gSessionMode == MODE_RECORD) {
        remove(SESSION_DIR "/input_prev.bin");
        rename(SESSION_DIR "/input.bin", SESSION_DIR "/input_prev.bin"); /* never lose the last one */
        gFile = fopen(SESSION_DIR "/input.bin", "wb");
        gRing = (uint8_t*)malloc(RING);
        if (gFile) setvbuf(gFile, NULL, _IOFBF, 8 * 1024);
        static sys_ppu_thread_t t;
        sysThreadCreate(&t, writer_main, NULL, 2100, 32 * 1024, 0, (char*)"smg-session");
        uint8_t h[64];
        memset(h, 0, sizeof(h));
        memcpy(h, "SMGSESS1", 8);
        h[11] = 1; /* version */
        h[12] = (uint8_t)(gSessionSteps >> 24), h[13] = (uint8_t)(gSessionSteps >> 16), h[14] = (uint8_t)(gSessionSteps >> 8), h[15] = (uint8_t)gSessionSteps;
        put(h, sizeof(h));
        smg_log("[session] recording: %s\n", gFile ? SESSION_DIR "/input.bin" : "the file did not open (the log keeps a copy)");
    } else {
        replay_load();
    }
    return gSessionMode;
}
int session_mode(void) { return gSessionMode; }

/* Each game step (host.c svc_frame_wait). */
/* A scene's first 300 steps: each one over 25 ms in the log, with the DXT encoding and texture registrations it held
   (2026-12-29: the arrival drops, Ghostly's first two seconds at 21 fps with the game's update at 42 ms a frame). */
extern uint32_t gDxtEncodeUs, gTexRegistrations;
uint64_t smg_now_ns(void);
static void start_steps(void) {
    static uint64_t last;
    static uint32_t lastEnc, lastReg;
    const uint64_t now = smg_now_ns();
    if (gState == ST_PLAY && gGalaxyStep <= 300 && last) {
        const uint32_t ms = (uint32_t)((now - last) / 1000000u);
        if (gDxtEncodeUs < lastEnc) lastEnc = 0; /* the report zeroed it */
        if (ms > 25) smg_log("[session] slow start step %u of scene %d: %u ms, DXT encoding %u ms, %u textures registered\n", gGalaxyStep, gOrdinal, ms,
                             (gDxtEncodeUs - lastEnc) / 1000u, gTexRegistrations - lastReg);
    }
    last = now, lastEnc = gDxtEncodeUs, lastReg = gTexRegistrations;
}
void session_step(void) {
    if (!gSessionMode) return;
    start_steps();
    gStep++;
    const int count = (int)debug_warp_count();
    if (gState == ST_COUNTDOWN) {
        if (gStep >= gCountdown) {
            gLast = gSessionLast < 0 || gSessionLast >= count ? count - 1 : gSessionLast;
            if (gSessionFirst < 0 || gSessionFirst > gLast) gSessionFirst = 0;
            smg_log("[session] %s starts: galaxies %d-%d, %d steps each\n", gSessionMode == MODE_RECORD ? "recording" : "replay", gSessionFirst, gLast, gSessionSteps);
            warp_slot(gSessionFirst);
        }
    } else if (gState == ST_PLAY) {
        if (gGameProbe > 0) gGameProbe--;
        if (sShotAnimIn > 0 && !--sShotAnimIn) {
            gDbg.screenshot = 1;
            smg_log("[session] shot: %s galaxy step %u (wall slide)\n", galaxy_name(gSlot), gGalaxyStep + 1);
            /* opt sessionprobeanim n: the per-draw RSX dump (gpudraws) with the nth wall slide's shot */
            if (gSessionProbeAnim && gSessionShotAnim - sShotAnimLeft == gSessionProbeAnim) {
                gGpuDrawsWanted = 1, gGpuProfileSkip = 0;
                gGameProbe = 2;
                smg_log("[session] probe: the RSX's per-draw times at the wall slide's shot\n");
            }
        }
        /* opt sessionshotevery n: a shot every n galaxy steps from step n, at most sessionshotmax (10) a galaxy (what a
           scene's first seconds look like: Lava Reactor's start, 2026-12-29) */
        /* opt sessionshotfrom s: counted from step s instead (a burst there: a camera turn's frames, 2026-12-31) */
        if (gSessionShotEvery > 0 && gGalaxyStep + 1 > (uint32_t)gSessionShotFrom && (gGalaxyStep + 1 - (uint32_t)gSessionShotFrom) % (uint32_t)gSessionShotEvery == 0 &&
            (gGalaxyStep + 1 - (uint32_t)gSessionShotFrom) / (uint32_t)gSessionShotEvery <= (uint32_t)(gSessionShotMax > 0 ? gSessionShotMax : 10)) {
            gDbg.screenshot = 1;
            smg_log("[session] shot: %s galaxy step %u (every %d)\n", galaxy_name(gSlot), gGalaxyStep + 1, gSessionShotEvery);
        }
        for (int k = 0; k < 2; k++)
            if (gSessionShot[k] && gGalaxyStep + 1 == (uint32_t)gSessionShot[k]) {
                gDbg.screenshot = 1;
                smg_log("[session] shot: %s galaxy step %d\n", galaxy_name(gSlot), gSessionShot[k]);
            }
        for (int k = 0; k < 2; k++)
            if (gSessionProbe[k] && gGalaxyStep + 1 == (uint32_t)gSessionProbe[k]) {
                gGpuDrawsWanted = 1, gGpuProfileSkip = gSessionProbeSkip[k];
                gGameProbe = 2;
                if (gSessionProbeDump) gDbg.dump_draws = 2; /* opt probedump 1: that frame's passes and draws too ([draws]) */
                smg_log("[session] probe: the RSX's per-draw times at %s galaxy step %d\n", galaxy_name(gSlot), gSessionProbe[k]);
            }
        if (++gGalaxyStep >= (uint32_t)gSessionSteps) {
            smg_log("[session] galaxy %s done: %d scene starts, step %u\n", galaxy_name(gSlot), gOrdinal + 1, gStep);
            if (gSlot >= gLast) finish();
            else warp_slot(gSlot + 1);
        }
    }
}

/* The game: a scene starts (before its first step). The seed it is to use, or 0. */
unsigned nebula_ps3_scene_started(void) {
    if (!gSessionMode || (gState != ST_LOADING && gState != ST_PLAY)) return 0;
    if (gState == ST_LOADING) gState = ST_PLAY, gGalaxyStep = 0;
    gOrdinal++;
    gInSegment = 1, gReads = 0;
    memcpy(gPrev, gNeutral, sizeof(gPrev));
    const unsigned seed = (0x9E3779B9u * (unsigned)(gSlot + 1)) ^ (0x85EBCA6Bu * (unsigned)(gOrdinal + 1)) ^ 0x2545F491u;
    if (gSessionMode == MODE_RECORD) {
        const uint8_t e[12] = {'S', (uint8_t)gSlot, (uint8_t)(gOrdinal >> 8), (uint8_t)gOrdinal,
                               (uint8_t)(gStep >> 24), (uint8_t)(gStep >> 16), (uint8_t)(gStep >> 8), (uint8_t)gStep, 0, 0, 0, 0};
        put(e, sizeof(e));
    } else {
        gAt = 0, gDataSize = 0;
        if (replay_segment(gSlot, gOrdinal)) gAt = 0, gInSegmentData = 1;
        else gInSegmentData = 0;
        if (!gInSegmentData) smg_log("[session] replay: nothing recorded for %s scene start %d\n", galaxy_name(gSlot), gOrdinal);
    }
    smg_log("[session] scene start %d in %s at step %u (galaxy step %u)\n", gOrdinal, galaxy_name(gSlot), gStep, gGalaxyStep);
    return seed | 1u;
}

/* A checkpoint: Mario's position and the generator's state at this read. */
static void checkpoint(uint8_t out[24]) {
    float pos[3] = {0, 0, 0};
    unsigned seed = 0;
    const int mario = nebula_ps3_lab_player ? nebula_ps3_lab_player(pos, &seed) : 0;
    uint32_t w[3];
    memcpy(w, pos, sizeof(w));
    out[0] = 'P', out[1] = (uint8_t)mario, out[2] = out[3] = 0;
    const uint32_t v[5] = {gReads, w[0], w[1], w[2], seed};
    for (int k = 0; k < 5; k++) out[4 + k * 4] = (uint8_t)(v[k] >> 24), out[5 + k * 4] = (uint8_t)(v[k] >> 16), out[6 + k * 4] = (uint8_t)(v[k] >> 8), out[7 + k * 4] = (uint8_t)v[k];
}

/* Player 1's sample as the host made it (host.c svc_input_read): recorded, or replaced by the recording. */
void session_input(NebulaInputSample* sample) {
    if (!gSessionMode || gState == ST_DONE) return;
    if (!gInSegment) { memcpy(sample, gNeutral, sizeof(*sample)); return; }
    if (gSessionMode == MODE_RECORD) {
        if (gReads % 60 == 0) {
            uint8_t p[24];
            checkpoint(p);
            put(p, sizeof(p));
        }
        uint32_t w[WORDS], mask = 0;
        memcpy(w, sample, sizeof(w));
        uint8_t e[3 + WORDS * 4];
        uint32_t n = 3;
        for (int k = 0; k < WORDS; k++)
            if (w[k] != gPrev[k]) {
                mask |= 1u << k;
                e[n] = (uint8_t)(w[k] >> 24), e[n + 1] = (uint8_t)(w[k] >> 16), e[n + 2] = (uint8_t)(w[k] >> 8), e[n + 3] = (uint8_t)w[k];
                n += 4;
            }
        e[0] = 'i', e[1] = (uint8_t)(mask >> 8), e[2] = (uint8_t)mask;
        put(e, n);
        memcpy(gPrev, w, sizeof(w));
    } else {
        /* the checkpoints at this read, then its input */
        uint32_t s;
        while (gInSegmentData && gAt < gDataSize && (s = entry_size(gData + gAt, gDataSize - gAt)) && gData[gAt] == 'P') {
            const uint8_t* p = gData + gAt;
            if (be32(p + 4) == gReads) {
                uint8_t mine[24];
                checkpoint(mine);
                gChecks++;
                if (!memcmp(mine + 8, p + 8, 16) && mine[1] == p[1]) gMatched++;
                else if (!gDiffered) {
                    gDiffered = 1;
                    float a[3], b[3];
                    uint32_t wa[3], wb[3];
                    for (int k = 0; k < 3; k++) wa[k] = be32(mine + 8 + k * 4), wb[k] = be32(p + 8 + k * 4);
                    memcpy(a, wa, sizeof(a)), memcpy(b, wb, sizeof(b));
                    smg_log("[session] replay DIFF first at %s scene %d read %u: Mario %.2f %.2f %.2f seed %08x, recorded %.2f %.2f %.2f seed %08x\n",
                            galaxy_name(gSlot), gOrdinal, gReads, a[0], a[1], a[2], be32(mine + 20), b[0], b[1], b[2], be32(p + 20));
                }
            }
            gAt += s;
        }
        if (gInSegmentData && gAt < gDataSize && (s = entry_size(gData + gAt, gDataSize - gAt)) && gData[gAt] == 'i') {
            const uint32_t mask = (uint32_t)gData[gAt + 1] << 8 | gData[gAt + 2];
            uint32_t n = gAt + 3;
            for (int k = 0; k < WORDS; k++)
                if (mask & (1u << k)) gPrev[k] = be32(gData + n), n += 4;
            gAt += s;
        } else {
            if (gInSegmentData) gExhausted++;
            gInSegmentData = 0; /* past the recording of this scene: a still pad */
            memcpy(gPrev, gNeutral, sizeof(gPrev));
        }
        memcpy(sample, gPrev, sizeof(*sample));
    }
    gReads++;
}

/* The game's saves in a session (host.c svc_save_request). Record: the read as usual, then copied. */
void session_save_copy(const char* name, const void* data, uint32_t size) {
    if (gSessionMode != MODE_RECORD) return;
    char path[160];
    snprintf(path, sizeof(path), SESSION_DIR "/%s", name);
    FILE* f = fopen(path, "wb");
    const int ok = f && fwrite(data, 1, size, f) == size;
    if (f) fclose(f);
    smg_log("[session] save %s (%u bytes) copied%s\n", name, size, ok ? "" : ": the file failed (the log keeps it)");
    for (uint32_t at = 0; at < size; at += 384) hex_line("session-save", name, at, (const uint8_t*)data + at, size - at < 384 ? size - at : 384);
}
/* Replay: the session's copy. 1 read (*len), 0 no copy. */
int session_save_read(const char* name, void* data, uint32_t cap, uint32_t* len) {
    char path[160];
    snprintf(path, sizeof(path), SESSION_DIR "/%s", name);
    FILE* f = fopen(path, "rb");
    if (!f) { smg_log("[session] replay: no saved copy of %s\n", name); return 0; }
    const size_t n = fread(data, 1, cap, f);
    fclose(f);
    *len = (uint32_t)n;
    smg_log("[session] replay: save %s from the session (%u bytes)\n", name, (unsigned)n);
    return 1;
}

/* The overlay's lines (debug.c debug_lines). */
int session_lines(char (*out)[64], int max) {
    if (!gSessionMode || !gSessionHud || max < 2) return 0;
    const char* what = gSessionMode == MODE_RECORD ? "REC" : "REPLAY";
    const int total = (gState == ST_COUNTDOWN ? (int)debug_warp_count() - (gSessionFirst > 0 ? gSessionFirst : 0) : gLast - gSessionFirst + 1);
    const int index = gSlot - gSessionFirst + 1;
    int n = 0;
    if (gState == ST_COUNTDOWN) {
        const uint32_t left = gCountdown > gStep ? gCountdown - gStep : 0;
        snprintf(out[n++], 64, "%s: %d galaxies, %d:%02d each", gSessionMode == MODE_RECORD ? "RECORDING SESSION" : "REPLAY", total,
                 gSessionSteps / 3600, gSessionSteps / 60 % 60);
        snprintf(out[n++], 64, "First galaxy in %u...", (left + 59) / 60);
    } else if (gState == ST_LOADING) {
        snprintf(out[n++], 64, "%s  Galaxy %d of %d: %.36s", what, index, total, galaxy_name(gSlot));
        snprintf(out[n++], 64, "loading...");
    } else if (gState == ST_PLAY) {
        const uint32_t left = (uint32_t)gSessionSteps > gGalaxyStep ? (uint32_t)gSessionSteps - gGalaxyStep : 0, secs = (left + 59) / 60;
        snprintf(out[n++], 64, "%s  Galaxy %d of %d: %.36s", what, index, total, galaxy_name(gSlot));
        if (secs <= 10) snprintf(out[n++], 64, gSlot >= gLast ? "Session ends in %u..." : "Next galaxy in %u...", secs);
        else snprintf(out[n++], 64, "%u:%02u left", secs / 60, secs % 60);
    } else {
        snprintf(out[n++], 64, "Session complete: %d galaxies %s.", total, gSessionMode == MODE_RECORD ? "recorded" : "replayed");
        if (gSessionMode == MODE_RECORD) snprintf(out[n++], 64, gClosed ? "Saved. Thank you!" : "Saving...");
    }
    return n;
}

/* The game: MarioActor::drawSilhouette's way (0 drawn, else the early return), every 8th step while sessionanims is on. */
void nebula_ps3_silhouette(int reason) {
    static uint32_t sLast = 0xffffffffu;
    if (!gSessionAnims || gState != ST_PLAY || (gGalaxyStep & 7) || sLast == gGalaxyStep) return;
    sLast = gGalaxyStep;
    smg_log("[session] silhouette at galaxy step %u: %s %d\n", gGalaxyStep, reason ? "returned" : "drawn", reason);
}
/* The game: Mario's distance from the wall he holds (MarioWall::update), every 8th step while sessionanims is on. */
void nebula_ps3_wall_probe(float trans, float base, float nx, float ny, float nz) {
    if (!gSessionAnims || gState != ST_PLAY || (gGalaxyStep & 7)) return;
    smg_log("[session] wall at galaxy step %u: Mario's place %.1f from the wall, model base %.1f, wall normal %.2f %.2f %.2f\n",
            gGalaxyStep, trans, base, nx, ny, nz);
}
/* The game: Mario's animation changes (MarioAnimator::change), logged with the galaxy step when asked. */
void nebula_ps3_mario_anim(const char* name) {
    static char last[48];
    if ((!gSessionAnims && !gSessionShotAnim) || gState != ST_PLAY || !name || !strncmp(last, name, sizeof(last) - 1)) return;
    snprintf(last, sizeof(last), "%s", name);
    if (gSessionShotAnim && !strcmp(name, "\xe5\xa3\x81\xe3\x81\x99\xe3\x81\xb9\xe3\x82\x8a")) { /* 壁すべり */
        if (sShotAnimLeft < 0) sShotAnimLeft = gSessionShotAnim;
        if (sShotAnimLeft > 0) sShotAnimLeft--, sShotAnimIn = 12;
    }
    if (gSessionAnims) smg_log("[session] mario anim %s at galaxy step %u, scene %d\n", name, gGalaxyStep, gOrdinal);
}
