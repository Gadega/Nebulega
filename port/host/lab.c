/* The PS3 Lab link (PS3AICONTROL, client/ps3lab.h): live log lines, a 1 Hz heartbeat with the frame count, milestones and
   a command channel over TCP 40404, for automated runs on a real console. On only when the lab's runner has written
   /dev_hdd0/tmp/ps3lab/job.cfg before the launch; a player's start never opens the port. host.c calls these. */
#define PS3LAB_LINE_MAX 1400 /* the report lines are long */
#define PS3LAB_IMPLEMENTATION
#include "ps3lab.h"
#include "ps3_pad.h"

static int gLabOn;
int lab_start(void) {
    FILE* f = fopen("/dev_hdd0/tmp/ps3lab/job.cfg", "rb");
    if (!f) return 0;
    fclose(f);
    if (ps3lab_init("smg") != 0) return 0;
    { extern void host_stall_info(char* out, size_t n); g_ps3lab.stall = host_stall_info; }
    gLabOn = 1;
    ps3lab_mark("boot");
    return 1;
}
int lab_on(void) { return gLabOn; }
void lab_write(const char* line) { if (gLabOn) ps3lab_write(line); }
void lab_mark(const char* name) { if (gLabOn) ps3lab_mark(name); }
void lab_frame(void) { if (gLabOn) ps3lab_frame(); }
int lab_quit(void) { return gLabOn && ps3lab_quit_requested(); }
int lab_poll(char* out, unsigned size) { return gLabOn && ps3lab_poll_cmd(out, size); }
void lab_done(int code) { if (gLabOn) ps3lab_done(code); }
/* The script's pad over the real one: buttons added, sticks replaced while the script holds them. */
void lab_pad(Ps3Pad* pad) {
    if (!gLabOn) return;
    const uint32_t b = ps3lab_pad_buttons(0);
    static const struct { uint32_t lab, pad; } k[] = {
        {PS3LAB_BTN_SELECT, PS3_SELECT}, {PS3LAB_BTN_L3, PS3_L3}, {PS3LAB_BTN_R3, PS3_R3}, {PS3LAB_BTN_START, PS3_START},
        {PS3LAB_BTN_UP, PS3_UP}, {PS3LAB_BTN_RIGHT, PS3_RIGHT}, {PS3LAB_BTN_DOWN, PS3_DOWN}, {PS3LAB_BTN_LEFT, PS3_LEFT},
        {PS3LAB_BTN_L2, PS3_L2}, {PS3LAB_BTN_R2, PS3_R2}, {PS3LAB_BTN_L1, PS3_L1}, {PS3LAB_BTN_R1, PS3_R1},
        {PS3LAB_BTN_TRIANGLE, PS3_TRIANGLE}, {PS3LAB_BTN_CIRCLE, PS3_CIRCLE}, {PS3LAB_BTN_CROSS, PS3_CROSS}, {PS3LAB_BTN_SQUARE, PS3_SQUARE}};
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
        if (b & k[i].lab) pad->buttons |= k[i].pad;
    uint8_t s[4];
    if (ps3lab_pad_sticks(0, s)) pad->axes[0] = s[0], pad->axes[1] = s[1], pad->axes[2] = s[2], pad->axes[3] = s[3];
}
