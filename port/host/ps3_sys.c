/* PS3 system pieces built with PSL1GHT's own compiler (its pad headers): the controllers.
 *
 * ioPadGetData reports a pad only when it changed (len 0 otherwise), and each change once: the last state of each
 * port is kept, so the game's reads and the SELECT check share it (as Ship of Gadeguion's ps3 pad code does). */
#include <io/pad.h>
#include <string.h>
#include <sys/systime.h>

uint64_t ps3_timebase_frequency(void) { return sysGetTimebaseFrequency(); }

#include "ps3_pad.h"
#include "ps3_move.h"
#include <stdlib.h>
#include <math.h>

#define PORTS 7
static int gPadReady;
static padData gLast[PORTS];
static int gHave[PORTS];
static int gSensorOn[PORTS]; /* the DS3's motion sensors asked for on this port (shake to spin) */

void ps3_pad_refresh(void) {
    if (!gPadReady) {
        ioPadInit(PORTS);
        gPadReady = 1;
    }
    padInfo info;
    if (ioPadGetInfo(&info) != 0) return;
    for (u32 port = 0; port < PORTS; port++) {
        if (!info.status[port]) {
            gHave[port] = 0, gSensorOn[port] = 0;
            continue;
        }
        if (!gSensorOn[port]) gSensorOn[port] = 1, ioPadSetSensorMode(port, PAD_SENSOR_MODE_ON);
        padData data;
        memset(&data, 0, sizeof(data));
        if (ioPadGetData(port, &data) == 0 && data.len > 0) {
            gLast[port] = data;
            gHave[port] = 1;
        }
    }
}

/* The first connected pad that has reported: 1, or 0 with none. */
int ps3_pad_state(Ps3Pad* out) {
    memset(out, 0, sizeof(*out));
    int found = 0;
    for (u32 port = 0; port < PORTS; port++) {
        if (!gHave[port]) continue;
        const padData* d = &gLast[port];
        uint32_t b = 0;
        if (d->BTN_CROSS) b |= PS3_CROSS;
        if (d->BTN_CIRCLE) b |= PS3_CIRCLE;
        if (d->BTN_SQUARE) b |= PS3_SQUARE;
        if (d->BTN_TRIANGLE) b |= PS3_TRIANGLE;
        if (d->BTN_L1) b |= PS3_L1;
        if (d->BTN_R1) b |= PS3_R1;
        if (d->BTN_L2) b |= PS3_L2;
        if (d->BTN_R2) b |= PS3_R2;
        if (d->BTN_L3) b |= PS3_L3;
        if (d->BTN_R3) b |= PS3_R3;
        if (d->BTN_START) b |= PS3_START;
        if (d->BTN_SELECT) b |= PS3_SELECT;
        if (d->BTN_UP) b |= PS3_UP;
        if (d->BTN_DOWN) b |= PS3_DOWN;
        if (d->BTN_LEFT) b |= PS3_LEFT;
        if (d->BTN_RIGHT) b |= PS3_RIGHT;
        const uint8_t axes[4] = {(uint8_t)d->ANA_L_H, (uint8_t)d->ANA_L_V, (uint8_t)d->ANA_R_H, (uint8_t)d->ANA_R_V};
        if (!move_mode_active()) {
            out->buttons = b;
            memcpy(out->axes, axes, 4);
            return 1;
        }
        /* PS Move mode: every controller at once (a Navigation controller or a DualShock in any port as the Nunchuk,
           whichever port the Move itself may take): buttons together, each stick from the pad pushing it furthest. */
        if (!found) out->axes[0] = out->axes[1] = out->axes[2] = out->axes[3] = 128;
        found = 1;
        out->buttons |= b;
        for (int s = 0; s < 4; s += 2) {
            const int have = abs(out->axes[s] - 128) + abs(out->axes[s + 1] - 128), now = abs(axes[s] - 128) + abs(axes[s + 1] - 128);
            if (now > have) out->axes[s] = axes[s], out->axes[s + 1] = axes[s + 1];
        }
    }
    if (found) return 1;
    out->axes[0] = out->axes[1] = out->axes[2] = out->axes[3] = 128;
    return 0;
}

/* 1 while SELECT is held on any connected controller. */
int ps3_select_held(void) {
    for (u32 port = 0; port < PORTS; port++)
        if (gHave[port] && gLast[port].BTN_SELECT) return 1;
    return 0;
}

/* Shake to spin with the DS3's Sixaxis, as Nebula's PC port does for motion controllers (switch_controller.cpp
   SwitchMotion::feed): gravity is followed while the pad is near 1 g and removed; a shake is the remaining linear
   acceleration, averaged over two readings, past a threshold (1.5/1.2/0.95/0.75/0.6 g for sensitivity 1-5), or for the
   "twist" profile the yaw gyro past a rate; 280 ms between two. The accelerometer reads about 113 counts a g around
   512 on each axis; the gyro about 1.37 counts a degree a second around a centre learned at rest.
   profile: 0 off, 1-5 the sensitivities (1 the firmest), 6 twist (gyro). Returns 1 on the frame a shake starts. */
static float gGrav[3] = {0.0f, 1.0f, 0.0f}, gPrevLinear, gGyroCentre = 502.0f, gPrevRate;
static int gGravReady;
static uint64_t gShakeCooldownUs;
static float gLastLinear, gLastRate;
#include <sys/systime.h>
int ps3_pad_shake(int profile) {
    if (profile <= 0) return 0;
    const padData* d = NULL;
    for (u32 port = 0; port < PORTS && !d; port++)
        if (gHave[port] && gSensorOn[port]) d = &gLast[port];
    if (!d) return 0;
    const float a[3] = {((float)d->SENSOR_X - 512.0f) / 113.0f, ((float)d->SENSOR_Y - 512.0f) / 113.0f, ((float)d->SENSOR_Z - 512.0f) / 113.0f};
    const float len = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (len < 0.05f) return 0; /* no sensor data (all zero) */
    if (!gGravReady) {
        for (int i = 0; i < 3; i++) gGrav[i] = a[i] / len;
        gGravReady = 1;
    } else if (len > 0.8f && len < 1.2f) {
        for (int i = 0; i < 3; i++) gGrav[i] += (a[i] / len - gGrav[i]) * 0.03f;
        const float g = sqrtf(gGrav[0] * gGrav[0] + gGrav[1] * gGrav[1] + gGrav[2] * gGrav[2]);
        if (g > 1e-3f) for (int i = 0; i < 3; i++) gGrav[i] /= g;
    }
    float lin = 0.0f;
    for (int i = 0; i < 3; i++) lin += (a[i] - gGrav[i]) * (a[i] - gGrav[i]);
    lin = sqrtf(lin);
    const float rateRaw = (float)d->SENSOR_G;
    if (len > 0.9f && len < 1.1f && fabsf(rateRaw - gGyroCentre) < 30.0f) gGyroCentre += (rateRaw - gGyroCentre) * 0.02f;
    const float rate = fabsf(rateRaw - gGyroCentre) / 1.37f * 0.0174533f; /* rad/s */
    const float linMean = 0.5f * (lin + gPrevLinear), rateMin = rate < gPrevRate ? rate : gPrevRate;
    gPrevLinear = lin, gPrevRate = rate, gLastLinear = linMean, gLastRate = rateMin;
    static const float kAccel[5] = {1.50f, 1.20f, 0.95f, 0.75f, 0.60f};
    const int triggered = linMean >= kAccel[(profile > 5 ? 5 : profile) - 1]; /* 1 heaviest .. 5 lightest */
    const uint64_t now = (uint64_t)sysGetSystemTime();
    if (triggered && now >= gShakeCooldownUs) {
        gShakeCooldownUs = now + 280000;
        return 1;
    }
    return 0;
}
/* The last readings, for the overlay: linear g and gyro rad/s. */
void ps3_pad_shake_levels(float* linear, float* rate) { *linear = gLastLinear, *rate = gLastRate; }

/* Rumble on the DS3 (the game's NEBULA_INPUT_RUMBLE, 0-255): the large motor at that strength, the small one on for a
   strong pulse; sent only on a change (each call is a Bluetooth report). */
void ps3_pad_rumble(int strength) {
    static int sLast = -1;
    if (strength < 0) strength = 0;
    if (strength > 255) strength = 255;
    if (strength == sLast) return;
    sLast = strength;
    padActParam act;
    memset(&act, 0, sizeof(act));
    act.small_motor = strength >= 192 ? 1 : 0;
    act.large_motor = (u8)strength;
    for (u32 port = 0; port < PORTS; port++)
        if (gHave[port]) ioPadSetActDirect(port, &act);
}

/* The first connected pad's raw motion values, for the log: x y z accelerometer, g gyro, the report's length. */
void ps3_pad_sensor_raw(int* x, int* y, int* z, int* g, int* len) {
    *x = *y = *z = *g = *len = -1;
    for (u32 port = 0; port < PORTS; port++)
        if (gHave[port]) {
            *x = gLast[port].SENSOR_X, *y = gLast[port].SENSOR_Y, *z = gLast[port].SENSOR_Z, *g = gLast[port].SENSOR_G;
            *len = (int)gLast[port].len;
            return;
        }
}
