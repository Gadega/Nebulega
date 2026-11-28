/* The first start (the pattern of Ship of Gadeguion's setup screen, its author's): with no USRDIR/game.pak, a screen
   waits for a USB drive holding the player's game files as the splitter tool leaves them (tools/split_pak: game.pak.000,
   .001, ... of at most 2 GB each, FAT32's limit is 4, and game.pak.parts naming each piece's size and CRC-32). Every
   second it looks at /dev_usb000-007 and their folders one level down; once found it copies the pieces in order to
   USRDIR/game.pak.part, 4 MB a frame, checking each piece's CRC-32 as it goes, and names it game.pak only when all of
   it arrived and matched. The game then starts from it as on any other start.
   The screen is the debug overlay's text (setup_lines) over a plain frame. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <sys/file.h>
#include "setup_screen.h"
#ifndef NEBULEGA_VERSION
#define NEBULEGA_VERSION "" /* none until the first release */
#endif

#define USRDIR "/dev_hdd0/game/SMGP00001/USRDIR"
#define MAX_PARTS 16

void smg_log(const char* fmt, ...);
void render_blank_frame(void); /* render_core.c: a cleared frame, the overlay's text over it */
void host_frame_kick(void);    /* host.c: the watchdog counts this screen's frames (the copy takes minutes) */
int ps3_pad_cross_pressed(void); /* ps3_sys.c: Cross went down since the last call */
uint64_t smg_now_ns(void);

typedef struct Part { char name[64]; uint64_t size; uint32_t crc; } Part;
static struct {
    char folder[256];
    Part part[MAX_PARTS];
    int parts;
    uint64_t total;
} gSrc;

static char gLines[12][64];
static int gLineCount;
#define SAY(...) (gLineCount < 12 ? snprintf(gLines[gLineCount++], 64, __VA_ARGS__) : 0)
int setup_active;
int setup_lines(char (*out)[64], int max) {
    int n = 0;
    for (; n < gLineCount && n < max; n++) memcpy(out[n], gLines[n], 64);
    return n;
}

static int exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* game.pak.parts in `folder`: "SMGPAK1", then "part <name> <size> <crc32 hex>" lines. */
static int read_manifest(const char* folder) {
    char path[320];
    snprintf(path, sizeof(path), "%s/game.pak.parts", folder);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char line[256];
    int ok = fgets(line, sizeof(line), f) && !strncmp(line, "SMGPAK1", 7);
    gSrc.parts = 0, gSrc.total = 0;
    while (ok && fgets(line, sizeof(line), f)) {
        Part p;
        unsigned long long size;
        unsigned crc;
        if (sscanf(line, "part %63s %llu %x", p.name, &size, &crc) != 3) continue;
        p.size = size, p.crc = crc;
        if (gSrc.parts == MAX_PARTS) { ok = 0; break; }
        gSrc.part[gSrc.parts++] = p, gSrc.total += p.size;
    }
    fclose(f);
    if (!ok || gSrc.parts == 0) return 0;
    for (int i = 0; i < gSrc.parts; i++) {
        snprintf(path, sizeof(path), "%s/%s", folder, gSrc.part[i].name);
        if (!exists(path)) return 0;
    }
    snprintf(gSrc.folder, sizeof(gSrc.folder), "%s", folder);
    return 1;
}

static int find_source(int* drives) {
    *drives = 0;
    for (int u = 0; u < 8; u++) {
        char root[32];
        snprintf(root, sizeof(root), "/dev_usb%03d", u);
        s32 fd;
        if (sysLv2FsOpenDir(root, &fd) != 0) continue;
        (*drives)++;
        if (read_manifest(root)) { sysLv2FsCloseDir(fd); return 1; }
        sysFSDirent e;
        u64 got = 0;
        int seen = 0;
        while (seen < 64 && sysLv2FsReadDir(fd, &e, &got) == 0 && got) {
            seen++;
            if (e.d_name[0] == '.' || e.d_type != 1 /* a folder */) continue;
            char sub[300];
            snprintf(sub, sizeof(sub), "%s/%s", root, e.d_name);
            if (read_manifest(sub)) { sysLv2FsCloseDir(fd); return 1; }
        }
        sysLv2FsCloseDir(fd);
    }
    return 0;
}

void render_ui_rect(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom); /* render_rsx.c */
void render_ui_text(float x, float y, float size, uint32_t rgba, int align, const char* s);
#include "ps3_pad.h"

/* The status line's colour: what the screen says it is doing. */
enum { TONE_WAIT, TONE_WORK, TONE_ERROR, TONE_DONE };
static int gTone = TONE_WAIT;
static uint32_t gLastButtons;

static void screen(const char* status, uint64_t done, uint64_t total, double mbps) {
    gLineCount = 0; /* the overlay text is not used: the UI below is */
    /* background, title */
    render_ui_rect(0, 0, 1280, 720, 0x0B1636FFu, 0x2A1048FFu);
    render_ui_rect(0, 0, 1280, 4, 0x6FA8FFFFu, 0x6FA8FFFFu);
    render_ui_text(640, 70, 72, 0xFFFFFFFFu, 1, "NEBULEGA");
    render_ui_text(640, 150, 24, 0x9FC2FFFFu, 1, "Nebula for the PS3");
    render_ui_text(640, 180, 18, 0xC8B8F0FFu, 1, "Port by: Gadega");
    /* The port's version: only in released builds (build_ps3_host.sh: NEBULEGA_VERSION=1.0 ./build_ps3_host.sh). */
    if (NEBULEGA_VERSION[0]) {
        char v[48];
        snprintf(v, sizeof(v), "Version %s", NEBULEGA_VERSION);
        render_ui_text(1260, 690, 16, 0x8090B0FFu, 2, v);
    }
    /* the panel: what to do */
    render_ui_rect(190, 210, 1090, 470, 0x0E1C46D0u, 0x0A1232D0u);
    render_ui_rect(190, 210, 1090, 213, 0x6FA8FFFFu, 0x6FA8FFFFu);
    render_ui_text(230, 232, 26, 0xFFFFFFFFu, 0, "First start: your game files");
    render_ui_text(230, 284, 20, 0xD8E4FFFFu, 0, "1. Make them on a PC with the Nebulega converter.");
    render_ui_text(230, 316, 20, 0xD8E4FFFFu, 0, "2. FTP (fastest): send game.pak to");
    render_ui_text(254, 344, 20, 0x9FC2FFFFu, 0, "/dev_hdd0/game/SMGP00001/USRDIR/ (starts by itself).");
    render_ui_text(230, 376, 20, 0xD8E4FFFFu, 0, "   Or USB: plug in a FAT32 drive with the pieces.");
    static const uint32_t tones[4] = {0xFFD66BFFu, 0x8EC5FFFFu, 0xFF7A7AFFu, 0x8CF0A0FFu};
    render_ui_text(640, 420, 22, tones[gTone], 1, status);
    /* progress */
    if (total) {
        const float f = (float)((double)done / (double)total);
        render_ui_rect(240, 510, 1040, 548, 0x00000080u, 0x00000080u);
        render_ui_rect(244, 514, 244 + 792 * (f > 1 ? 1 : f), 544, 0x7FD0FFFFu, 0x2F78E0FFu);
        char t[96];
        snprintf(t, sizeof(t), "%d%%   %llu of %llu MB   %.1f MB/s", (int)(100 * f), (unsigned long long)(done >> 20),
                 (unsigned long long)(total >> 20), mbps);
        render_ui_text(640, 560, 20, 0xFFFFFFFFu, 1, t);
    }
    /* footer */
    render_ui_rect(0, 660, 1280, 720, 0x00000060u, 0x00000090u);
    render_ui_text(640, 680, 18, 0xB8C6E8FFu, 1, total ? "Copying... keep the USB drive plugged in"
                                                          : "TRIANGLE  search again        CIRCLE  quit to the XMB");
    render_blank_frame();
    host_frame_kick();
}

/* Triangle (a new press): look for the drive at once; Circle: leave. */
static int pad_pressed(uint32_t button) {
    ps3_pad_refresh();
    Ps3Pad pad;
    memset(&pad, 0, sizeof(pad));
    ps3_pad_state(&pad);
    const int down = (pad.buttons & button) && !(gLastButtons & button);
    gLastButtons = pad.buttons;
    return down;
}

int setup_needed(void) { return !exists(USRDIR "/game.pak"); }

void setup_run(void) {
    setup_active = 1;
    static uint8_t chunk[4u << 20];
    char status[64] = "Waiting for a USB drive...";
    uint32_t nextLook = 0;
    for (uint32_t frame = 0;; frame++) {
        int drives = 0;
        if (pad_pressed(PS3_CIRCLE)) {
            smg_log("[setup] left to the XMB\n");
            setup_active = 0;
            exit(0);
        }
        const int look = frame >= nextLook || pad_pressed(PS3_TRIANGLE);
        if (look) nextLook = frame + 60;
        static long long sFtpSize = -1;
        static int sFtpSteady;
        long long ftpSize = -1;
        if (look) {
            FILE* g = fopen(USRDIR "/game.pak", "rb");
            if (g) { fseeko(g, 0, SEEK_END); ftpSize = (long long)ftello(g); fclose(g); }
            sFtpSteady = ftpSize > 0 && ftpSize == sFtpSize ? sFtpSteady + 1 : 0;
            sFtpSize = ftpSize;
            if (ftpSize > 0 && sFtpSteady < 3) {
                char m[64];
                snprintf(m, sizeof(m), "Receiving game.pak by FTP... %lld MB", ftpSize >> 20);
                snprintf(status, sizeof(status), "%s", m);
                gTone = TONE_WORK;
            }
        }
        if (look && ftpSize > 0 && sFtpSteady >= 3) {
            /* sent by FTP while this screen waited (the recommended way), its size unchanged for three seconds: the
               upload is over, the game starts from it */
            smg_log("[setup] game.pak arrived (FTP)\n");
            gTone = TONE_DONE;
            screen("game.pak is there. Starting the game...", 0, 0, 0.0);
            break;
        }
        if (look && find_source(&drives)) {
            gTone = TONE_WORK;
            smg_log("[setup] %d pieces, %llu bytes in %s\n", gSrc.parts, (unsigned long long)gSrc.total, gSrc.folder);
            FILE* out = fopen(USRDIR "/game.pak.part", "wb");
            if (!out) {
                snprintf(status, sizeof(status), "Cannot write to the PS3's hard drive.");
                gTone = TONE_ERROR;
                continue;
            }
            uint64_t done = 0;
            const uint64_t t0 = smg_now_ns();
            int failed = 0;
            for (int i = 0; i < gSrc.parts && !failed; i++) {
                char path[320];
                snprintf(path, sizeof(path), "%s/%s", gSrc.folder, gSrc.part[i].name);
                FILE* in = fopen(path, "rb");
                uLong crc = crc32(0L, Z_NULL, 0);
                uint64_t left = gSrc.part[i].size;
                if (!in) { failed = 1; snprintf(status, sizeof(status), "Cannot open %s.", gSrc.part[i].name); break; }
                while (left) {
                    const size_t want = left < sizeof(chunk) ? (size_t)left : sizeof(chunk);
                    if (fread(chunk, 1, want, in) != want) { failed = 1; snprintf(status, sizeof(status), "The USB drive stopped answering."); break; }
                    if (fwrite(chunk, 1, want, out) != want) { failed = 1; snprintf(status, sizeof(status), "The PS3's hard drive is full."); break; }
                    crc = crc32(crc, chunk, (uInt)want);
                    left -= want, done += want;
                    const double secs = (double)(smg_now_ns() - t0) / 1e9;
                    char s[64];
                    snprintf(s, sizeof(s), "Copying %s (%d of %d)...", gSrc.part[i].name, i + 1, gSrc.parts);
                    screen(s, done, gSrc.total, secs > 0 ? (double)done / 1048576.0 / secs : 0.0);
                }
                fclose(in);
                if (!failed && (uint32_t)crc != gSrc.part[i].crc) {
                    failed = 1;
                    snprintf(status, sizeof(status), "%s is damaged (its checksum differs).", gSrc.part[i].name);
                }
            }
            const int closed = fclose(out) == 0;
            if (!failed && closed) {
                remove(USRDIR "/game.pak");
                if (rename(USRDIR "/game.pak.part", USRDIR "/game.pak") == 0) {
                    smg_log("[setup] game.pak copied and checked\n");
                    gTone = TONE_DONE;
                    screen("Done! Starting the game...", gSrc.total, gSrc.total, 0.0);
                    break;
                }
                snprintf(status, sizeof(status), "Could not name the copy game.pak.");
            }
            remove(USRDIR "/game.pak.part");
            gTone = TONE_ERROR;
            smg_log("[setup] failed: %s\n", status);
            continue;
        }
        if (look && gTone == TONE_WAIT)
            snprintf(status, sizeof(status), drives ? "A USB drive is in, but no game files on it yet..." : "Waiting for a USB drive...");
        screen(status, 0, 0, 0.0);
    }
    setup_active = 0;
}
