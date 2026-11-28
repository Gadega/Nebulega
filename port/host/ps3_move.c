/* Experimental PS Move mode (see ps3_move.h). Built with PSL1GHT's compiler (its gem and SPURS headers).
 *
 * Start-up follows PSL1GHT's samples/input/gemsample: the camera and gem modules, a SPURS instance, gemGetMemorySize,
 * gemInit. It runs on a thread of its own, so a libgem that will not start without a camera cannot hold up the boot;
 * every step and return code goes to smg.log as "[move]". With no camera the code only reads gemGetInertialState
 * (the buttons, gyro and accelerometer arrive over Bluetooth, no image needed).
 *
 * The sensor axes of the Move are not documented in PSL1GHT. The guess (psmoveapi's): pointing at the screen with its
 * buttons up, x is to the right, the face normal is "up" and the shaft runs toward the player. Which of the Move's y or
 * z is the face normal is found from gravity while the Move is still in the first seconds; the menu's "Move aim" row
 * overrides it and flips the pointer's axes, and the overlay shows the raw values to settle it. */
#include <io/move.h>
#include <spurs/spurs.h>
#include <sysmodule/sysmodule.h>
#include <sys/thread.h>
#include <lv2/thread.h>
#include <lv2/systime.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps3_move.h"

void smg_log(const char* fmt, ...);
uint64_t smg_now_ns(void);

#define FLAG_PATH "/dev_hdd0/game/SMGP00001/USRDIR/move_mode"

static int gActive;         /* the flag was there at boot */
static int gNext = -1;      /* the flag now (-1: not looked yet) */
static volatile int gState; /* 0 off, 1 starting, 2 ready, -1 failed */
static volatile const char* gStep = "";
static uint64_t gStartNs;
static Spurs* gSpurs;
static void* gGemMemory;
static int gAim = -1;       /* -1: automatic until the Move has been still */
static uint8_t* gBlankFrame; /* no camera: a black 640x480 RAW8 frame for gemUpdateStart, so libgem still updates */

static inline float lane(vec_float4 v, int i) {
    union { vec_float4 v; float f[4]; } u;
    u.v = v;
    return u.f[i];
}

static void init_main(void* arg) {
    (void)arg;
    int r;
    gStep = "camera module";
    r = sysModuleLoad(SYSMODULE_CAMERA);
    smg_log("[move] load camera module: %x\n", r);
    gStep = "gem module";
    r = sysModuleLoad(SYSMODULE_GEM);
    smg_log("[move] load gem module: %x\n", r);
    if (r) goto fail;
    gStep = "spurs";
    gSpurs = (Spurs*)memalign(SPURS_ALIGN, sizeof(Spurs));
    if (!gSpurs) goto fail;
    SpursAttribute attr;
    /* One SPU at the lowest SPU priority, its handler thread below the game's. */
    r = spursAttributeInitialize(&attr, 1, 250, 1100, true);
    if (!r) r = spursAttributeSetNamePrefix(&attr, "smgmove", 7);
    if (!r) r = spursInitializeWithAttribute(gSpurs, &attr);
    smg_log("[move] SPURS with 1 SPU: %x\n", r);
    if (r) goto fail;
    gStep = "gem memory";
    r = gemGetMemorySize(1);
    smg_log("[move] libgem wants %d bytes\n", r);
    if (r <= 0) goto fail;
    gGemMemory = memalign(128, (size_t)r);
    if (!gGemMemory) goto fail;
    gStep = "gemInit";
    gemAttribute ga;
    memset(&ga, 0, sizeof(ga));
    ga.version = MOVE_VERSION;
    ga.max = 1;
    ga.memory = gGemMemory;
    ga.spurs = gSpurs;
    ga.spu_priorities[0] = 1; /* its jobs on our one SPURS SPU */
    r = gemInit(&ga);
    smg_log("[move] gemInit: %x\n", r);
    if (r) goto fail;
    /* 1st hw run: with no update at all gemGetInertialState said 7 (time out of range: nothing stored) all session. */
    r = gemPrepareCamera(128, 0.5f);
    smg_log("[move] gemPrepareCamera: %x\n", r);
    gBlankFrame = (uint8_t*)memalign(128, 640 * 480);
    if (gBlankFrame) memset(gBlankFrame, 0, 640 * 480);
    gStep = "ready";
    gState = 2;
    smg_log("[move] ready after %.1f ms; pair the Move by USB first, then press its PS button\n",
            (double)(smg_now_ns() - gStartNs) / 1e6);
    sysThreadExit(0);
    return;
fail:
    smg_log("[move] FAILED at %s; the game goes on with the DualShock alone\n", (const char*)gStep);
    gState = -1;
    sysThreadExit(0);
}

static int flag_present(void) {
    FILE* f = fopen(FLAG_PATH, "rb");
    if (f) fclose(f);
    return f != NULL;
}

void move_boot(void) {
    gActive = gNext = flag_present();
    if (!gActive) return;
    smg_log("[move] USRDIR/move_mode is there: experimental PS Move mode (worker pool one SPU smaller)\n");
    gState = 1;
    gStartNs = smg_now_ns();
    sys_ppu_thread_t t;
    if (sysThreadCreate(&t, init_main, NULL, 1200, 64 * 1024, 0, (char*)"smg-move-init") != 0) {
        smg_log("[move] init thread could not start\n");
        gState = -1;
    }
}

int move_mode_active(void) { return gActive; }
int move_next_start(void) {
    if (gNext < 0) gNext = flag_present();
    return gNext;
}
void move_set_next_start(int on) {
    if (on) {
        FILE* f = fopen(FLAG_PATH, "wb");
        if (f) fclose(f);
    } else {
        remove(FLAG_PATH);
    }
    gNext = flag_present();
    smg_log("[move] PS Move mode at the next start: %s\n", gNext ? "on" : "off");
}

static const char* const kAimNames[MOVE_AIM_MODES] = {
    "face y", "face y, flip x", "face y, flip y", "face y, flip both",
    "face z", "face z, flip x", "face z, flip y", "face z, flip both",
};
int move_aim_mode(void) { return gAim < 0 ? 0 : gAim; }
void move_set_aim_mode(int mode) {
    gAim = ((mode % MOVE_AIM_MODES) + MOVE_AIM_MODES) % MOVE_AIM_MODES;
    smg_log("[move] aim: %s\n", kAimNames[gAim]);
}
const char* move_aim_name(int mode) {
    if (gAim < 0) return "auto (hold the Move still)";
    return kAimNames[((mode % MOVE_AIM_MODES) + MOVE_AIM_MODES) % MOVE_AIM_MODES];
}

/* The latest sample, kept for the overlay. */
static float gAcc[3], gGyro[3], gBias[3], gGravity;
static int32_t gCounter, gLastErr = 1;
static uint32_t gButtons, gStillFrames, gSamples;
static float gPointer[2], gAccLow[3];
static uint64_t gLastSpinNs, gLastNs;

int move_poll(MoveInput* out) {
    memset(out, 0, sizeof(*out));
    out->roll[0] = 1.0f, out->tilt[2] = 1.0f;
    if (gState != 2) return 0;
    /* The probe (2nd build): libgem's update with a black frame, what it reports about the Move, and both reads. */
    static uint32_t sPolls;
    static int sInfoR = 99, sConnected, sStatus, sPort, sUpR = 99, sFinR = 99, sStateR = 99, sLogged[6];
    static uint64_t sLastLog;
    if (sPolls++ % 60 == 0) {
        gemInfo info;
        memset(&info, 0, sizeof(info));
        sInfoR = gemGetInfo(&info);
        sConnected = (int)info.connected, sStatus = (int)info.status[0], sPort = (int)info.port[0];
    }
    if (gBlankFrame) {
        sUpR = gemUpdateStart(gBlankFrame, sysGetSystemTime());
        sFinR = gemUpdateFinish();
    }
    gemInertialState st;
    memset(&st, 0, sizeof(st));
    const int r = gemGetInertialState(0, GEM_INERTIAL_LATEST, 0, &st);
    gemState gs;
    memset(&gs, 0, sizeof(gs));
    sStateR = gemGetState(0, STATE_CURRENT_TIME, 0, &gs);
    {
        const int now[6] = {sInfoR, sConnected, sStatus, sUpR, sFinR, r * 100 + sStateR};
        const uint64_t t = smg_now_ns();
        if (memcmp(now, sLogged, sizeof(now)) != 0 || t - sLastLog > 10000000000ull) {
            memcpy(sLogged, now, sizeof(now));
            sLastLog = t;
            smg_log("[move] probe: info %x connected %d status %d port %d; update %x finish %x; inertial %x (counter %d btn %x); "
                    "state %x (btn %x T %u quat %.2f %.2f %.2f %.2f tracking %x)\n",
                    sInfoR, sConnected, sStatus, sPort, sUpR, sFinR, r, st.counter, st.pad.buttons, sStateR,
                    gs.paddata.buttons, gs.paddata.ANA_T, lane(gs.quat, 0), lane(gs.quat, 1), lane(gs.quat, 2), lane(gs.quat, 3), gs.tracking);
        }
    }
    gLastErr = r;
    if (r) {
        /* No inertial data: the buttons from gemGetState when it has them, the pointer left where it is. */
        gButtons = gs.paddata.buttons;
        out->buttons = gButtons;
        if (gButtons & MOVE_SQUARE) gPointer[0] = gPointer[1] = 0.0f;
        out->pointer[0] = gPointer[0], out->pointer[1] = gPointer[1];
        return gButtons != 0 || sStateR == 0;
    }
    const uint64_t now = smg_now_ns();
    float dt = gLastNs ? (float)(now - gLastNs) * 1e-9f : 1.0f / 60.0f;
    if (dt > 0.1f) dt = 0.1f;
    gLastNs = now;
    gCounter = st.counter;
    gButtons = st.pad.buttons;
    for (int i = 0; i < 3; i++) gAcc[i] = lane(st.accelerometer, i), gGyro[i] = lane(st.gyro, i);
    const float am = sqrtf(gAcc[0] * gAcc[0] + gAcc[1] * gAcc[1] + gAcc[2] * gAcc[2]);
    if (gSamples++ == 0) {
        gGravity = am > 0.0f ? am : 1.0f;
        for (int i = 0; i < 3; i++) gAccLow[i] = gAcc[i];
    }
    /* Still: the gyro near its bias and the acceleration near gravity. Then gravity's size (whatever the units) and
       the gyro's bias are learned, quickly at first. */
    float spinRate = 0.0f;
    for (int i = 0; i < 3; i++) spinRate += (gGyro[i] - gBias[i]) * (gGyro[i] - gBias[i]);
    const int still = fabsf(am - gGravity) < 0.08f * gGravity && spinRate < 0.15f * 0.15f;
    gStillFrames = still ? gStillFrames + 1 : 0;
    if (still || gSamples < 30) {
        const float k = gSamples < 120 ? 0.1f : 0.01f;
        for (int i = 0; i < 3; i++) gBias[i] += (gGyro[i] - gBias[i]) * k;
        gGravity += (am - gGravity) * k;
    }
    /* Automatic aim: the face normal is the one of y and z that holds gravity once the Move has been still a second. */
    if (gAim < 0 && gStillFrames > 60) {
        gAim = fabsf(gAcc[2]) > fabsf(gAcc[1]) ? 4 : 0;
        smg_log("[move] aim found from gravity (%.2f %.2f %.2f): %s\n", gAcc[0], gAcc[1], gAcc[2], kAimNames[gAim]);
    }
    const int aim = gAim < 0 ? 0 : gAim;
    const int up = aim >= 4 ? 2 : 1, along = aim >= 4 ? 1 : 2; /* face normal; shaft axis */
    const float alongSign = aim >= 4 ? 1.0f : -1.0f;         /* face y: the shaft's z runs toward the player */
    /* The pointer: yaw (about the face normal) moves it across, pitch (about x) up and down; ~25 degrees each way. */
    const float gain = 2.3f;
    float dx = -(gGyro[up] - gBias[up]) * gain * dt, dy = -(gGyro[0] - gBias[0]) * gain * dt;
    if (aim & 1) dx = -dx;
    if (aim & 2) dy = -dy;
    if (gSamples > 30) gPointer[0] += dx, gPointer[1] += dy;
    if (gButtons & MOVE_SQUARE) gPointer[0] = gPointer[1] = 0.0f; /* re-centre */
    for (int k = 0; k < 2; k++) gPointer[k] = gPointer[k] > 1.0f ? 1.0f : gPointer[k] < -1.0f ? -1.0f : gPointer[k];
    /* A shake: the acceleration leaves its low-passed value by more than a g. */
    float dev = 0.0f;
    for (int i = 0; i < 3; i++) {
        gAccLow[i] += (gAcc[i] - gAccLow[i]) * 0.15f;
        dev += (gAcc[i] - gAccLow[i]) * (gAcc[i] - gAccLow[i]);
    }
    if (sqrtf(dev) > 1.0f * gGravity && now - gLastSpinNs > 300000000ull) out->spin = 1, gLastSpinNs = now;
    const float g = gGravity > 0.0f ? gGravity : 1.0f;
    out->tilt[0] = -gAcc[0] / g;
    out->tilt[1] = alongSign * gAcc[along] / g;
    out->tilt[2] = gAcc[up] / g;
    const float rl = sqrtf(gAcc[0] * gAcc[0] + gAcc[up] * gAcc[up]);
    if (rl > 0.3f * g) out->roll[0] = gAcc[up] / rl, out->roll[1] = gAcc[0] / rl;
    out->buttons = gButtons;
    out->pointer[0] = gPointer[0], out->pointer[1] = gPointer[1];
    return 1;
}

void move_rumble(uint8_t strength) {
    if (gState == 2) (void)gemSetRumble(0, strength);
}

int move_status_lines(char (*out)[64], int max) {
    int n = 0;
    if (!gActive || max < 1) return 0;
    if (gState == 1) {
        const double s = (double)(smg_now_ns() - gStartNs) / 1e9;
        snprintf(out[n++], 64, "PS Move: starting (%s, %.0f s)", (const char*)gStep, s);
    } else if (gState < 0) {
        snprintf(out[n++], 64, "PS Move: FAILED at %s (see smg.log)", (const char*)gStep);
    } else if (gLastErr) {
        snprintf(out[n++], 64, "PS Move: no motion data (%x), btn %02x", gLastErr, gButtons);
    } else {
        snprintf(out[n++], 64, "PS Move #%d btn %02x ptr %+.2f %+.2f", gCounter, gButtons, gPointer[0], gPointer[1]);
        if (n < max) snprintf(out[n++], 64, " acc %+.2f %+.2f %+.2f  (1 g = %.2f)", gAcc[0], gAcc[1], gAcc[2], gGravity);
        if (n < max) snprintf(out[n++], 64, " gyro %+.2f %+.2f %+.2f", gGyro[0] - gBias[0], gGyro[1] - gBias[1], gGyro[2] - gBias[2]);
    }
    return n;
}
