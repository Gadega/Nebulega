/* The first start (the pattern of Ship of Gadeguion's setup screen, its author's): with no USRDIR/game.pak, a screen
   waits for a USB drive holding the player's game files as the splitter tool leaves them (tools/split_pak: game.pak.000,
   .001, ... of at most 2 GB each, FAT32's limit is 4, and game.pak.parts naming each piece's size and CRC-32). Every
   second it looks at /dev_usb000-007 and their folders one level down; once found it copies the pieces in order to
   USRDIR/game.pak.part, checking each piece's CRC-32 as it goes, and names it game.pak only when all of it arrived and
   matched. The game then starts from it as on any other start.
   The copy (fast_copy): two threads of their own, a reader (USB) and a writer (HDD + CRC), 2 MB blocks through a ring
   of 6, straight lv2 syscalls. stdio's fread/fwrite cut every 4 MB into ~1 KB syscalls (1.1 MB/s seen on hardware) and
   ran on this thread, so the screen and the XMB (PS button) froze for seconds per block. This thread now only draws
   and answers the XMB (sysUtilCheckCallback; Quit Game stops the copy and removes the half-made file). While the XMB
   is open the writer slows to about 4 MB/s so the XMB loads quickly; the screen says so.
   The look (setup_ui.c): the Webb "Cosmic Cliffs" picture and Orbitron text, shown at 1080p when the TV takes it (the
   output the game would have had, 720p unless changed in the settings, comes back before the game), laid out for 16:9 or
   4:3 without stretching. Nothing starts by itself: once the files are there START starts the game; SELECT goes back to
   the XMB on every screen (during the copy it stops it and removes the half-made file). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <zlib.h>
#include <sys/file.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <lv2/sysfs.h>
#include <sysutil/sysutil.h>
#include "setup_screen.h"
#include "setup_ui.h"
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
int host_exit_requested(void); /* host.c: XMB Quit Game (or another exit) asked for */
int host_xmb_open(void);       /* host.c: the XMB is over the screen (PS button) */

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

#include "ps3_pad.h"

int render_rsx_output_now(int index);  /* render_rsx.c: the output mode for now (0 480, 1 720, 2 1080), not saved */
int render_rsx_output_index(void);

/* ---- the screen ------------------------------------------------------------------------------------------------ */
enum { V_WAIT, V_COPY, V_DONE, V_ERROR };
typedef struct View {
    int state, xmb, ftp;
    const char* status;
    uint64_t done, total;
    double mbps, secs;
} View;

#define C_WHITE 0xFFFFFFFFu
#define C_DIM 0xC8D4F0FFu
#define C_GOLD 0xFFD66BFFu
#define C_GREEN 0x8CF0A0FFu
#define C_RED 0xFF8A8AFFu
#define C_TEAL 0x6EDCBEFFu

/* a PS3-style button: its symbol in a pill, then what it does; the next button's x */
static float chip(float x, float y, const char* glyph, const char* label, uint32_t color) {
    const float h = 44, gw = strcmp(glyph, "TRI") ? sui_text_width(SUI_BOLD, 22, glyph) + 34 : 44;
    sui_pill(x, y, x + gw, y + h, 0x0A0E20C8u, 0x0A0E20C8u);
    sui_ring(x, y, x + gw, y + h, color);
    if (!strcmp(glyph, "TRI")) sui_triangle(x + gw / 2, y + h / 2, 30, color);
    else sui_text(SUI_BOLD, 22, x + gw / 2, y + h / 2 + 1, color, SUI_MM, 0, glyph);
    sui_text(SUI_MEDIUM, 26, x + gw + 14, y + h / 2, C_WHITE, SUI_LM, 3, label);
    return x + gw + 14 + sui_text_width(SUI_MEDIUM, 26, label) + 46;
}

static void bar(float x0, float x1, float y, float f) {
    const float h = 34;
    sui_pill(x0, y, x1, y + h, 0x080A22E1u, 0x080A22E1u);
    if (f > 0) {
        float fx = x0 + (x1 - x0) * (f > 1 ? 1 : f);
        if (fx < x0 + h) fx = x0 + h;
        sui_glow(x0, y, fx, y + h, 14, 0x50A0FF90u);
        sui_pill(x0, y, fx, y + h, 0x96D2FFFFu, 0x3C78FFFFu);
    }
    sui_ring(x0, y, x1, y + h, 0x5A78C88Cu);
}

static void draw_view(const View* v) {
    gLineCount = 0; /* the debug overlay's text is not used */
    if (sui_begin()) {
        const float VW = sui_width(), L = 80, R = VW - 80, cx = VW / 2, bw = VW - 320 < 1000 ? VW - 320 : 1000, by = 735;
        sui_background();
        sui_text(SUI_MEDIUM, 92, L, 70, C_WHITE, SUI_LA, 6, "Nebulega.");
        sui_text(SUI_MEDIUM, 92, L, 176, C_WHITE, SUI_LA, 6, "Nebula for the PS3");
        char t[128];
        if (v->state == V_WAIT || v->state == V_ERROR) {
            sui_text(SUI_BOLD, 40, cx, 560, C_WHITE, SUI_MM, 6, "First start: your game files");
            const float lx = cx - bw / 2 - 60;
            sui_text(SUI_REGULAR, 27, lx, 630, C_DIM, SUI_LA, 3, "1. Make them on a PC with the Nebulega converter.");
            sui_text(SUI_REGULAR, 27, lx, 676, C_DIM, SUI_LA, 3, "2. FTP (fastest): send game.pak to /dev_hdd0/game/SMGP00001/USRDIR/");
            sui_text(SUI_REGULAR, 27, lx, 722, C_DIM, SUI_LA, 3, "    or USB: plug in a FAT32 drive with the pieces.");
            sui_text(SUI_MEDIUM, 32, cx, 820, v->state == V_ERROR ? C_RED : C_GOLD, SUI_MM, 3, v->status);
        } else {
            const int done = v->state == V_DONE;
            const float f = done ? 1.0f : v->total ? (float)((double)v->done / (double)v->total) : 0.0f;
            sui_text(SUI_MEDIUM, 34, cx, by - 52, done ? C_GREEN : v->xmb ? C_GOLD : C_WHITE, SUI_MM, 4, v->status);
            bar(cx - bw / 2, cx + bw / 2, by, f);
            if (done && v->ftp)
                snprintf(t, sizeof(t), "game.pak arrived by FTP   %llu MB", (unsigned long long)(v->done >> 20));
            else if (done)
                snprintf(t, sizeof(t), "100%%   %llu of %llu MB   finished in %d min %d s", (unsigned long long)(v->total >> 20),
                         (unsigned long long)(v->total >> 20), (int)v->secs / 60, (int)v->secs % 60);
            else {
                char eta[40] = "";
                if (v->mbps > 0.1) {
                    const double left = (double)(v->total - v->done) / 1048576.0 / v->mbps;
                    if (left < 60) snprintf(eta, sizeof(eta), "   less than a minute left");
                    else snprintf(eta, sizeof(eta), "   about %d min left", (int)(left / 60 + 0.5));
                }
                snprintf(t, sizeof(t), "%d%%   %llu of %llu MB   %.1f MB/s%s", (int)(100 * f), (unsigned long long)(v->done >> 20),
                         (unsigned long long)(v->total >> 20), v->mbps, eta);
            }
            sui_text(SUI_REGULAR, 26, cx, by + 78, C_DIM, SUI_MM, 3, t);
            const char* note = !done ? "Opening the XMB (PS button) slows the copy until you close it."
                             : v->ftp ? "Press START to play." : "You can remove the USB drive.";
            sui_text(SUI_REGULAR, 23, cx, by + 128, done ? C_GREEN : C_GOLD, SUI_MM, 3, note);
        }
        /* buttons at the bottom left, credits at the bottom right */
        const float y = 1080 - 118;
        float x = L;
        if (v->state == V_DONE) {
            x = chip(x, y, "START", "Start the game", C_GREEN);
            chip(x, y, "SELECT", "Back to the XMB", C_DIM);
        } else if (v->state == V_COPY) {
            chip(x, y, "SELECT", "Stop and go back to the XMB", C_DIM);
        } else {
            x = chip(x, y, "TRI", v->state == V_ERROR ? "Try again" : "Search again", C_TEAL);
            chip(x, y, "SELECT", "Back to the XMB", C_DIM);
        }
        sui_text(SUI_MEDIUM, 28, R, 1080 - 132, C_WHITE, SUI_RA, 3, "Port by: Gadega");
        snprintf(t, sizeof(t), "VER: %s", NEBULEGA_VERSION[0] ? NEBULEGA_VERSION : "test build");
        sui_text(SUI_REGULAR, 24, R, 1080 - 88, C_DIM, SUI_RA, 3, t);
    }
    render_blank_frame();
    host_frame_kick();
}

/* the buttons that went down since the last call (one call a frame) */
static uint32_t gLastButtons;
static uint32_t pad_poll(void) {
    ps3_pad_refresh();
    Ps3Pad pad;
    memset(&pad, 0, sizeof(pad));
    ps3_pad_state(&pad);
    const uint32_t down = pad.buttons & ~gLastButtons;
    gLastButtons = pad.buttons;
    return down;
}

/* ---- the copy: reader thread -> ring of blocks -> writer thread ------------------------------------------------- */
#define BLOCK (2u << 20)
#define SLOTS 6
static struct {
    uint8_t* buf;                 /* SLOTS * BLOCK */
    uint32_t len[SLOTS];
    int16_t part[SLOTS];          /* the piece the block belongs to; -1 = the reader is finished */
    volatile uint32_t head, tail; /* blocks filled by the reader / emptied by the writer */
    volatile uint64_t done;       /* bytes written */
    volatile int failed, finished, cancel;
    char error[64];
    s32 out;
} gCopy;

static void copy_fail(const char* fmt, const char* name) {
    if (__sync_lock_test_and_set(&gCopy.failed, 1) == 0) snprintf(gCopy.error, sizeof(gCopy.error), fmt, name);
}
static int copy_stop(void) { return gCopy.failed || gCopy.cancel; }
/* While the XMB is open (PS button) the writer slows down instead of stopping: 256 KB writes with a rest after each,
   about 4 MB/s, so the XMB's own reads from the hard drive (its icons) get the drive most of the time. The reader needs
   no limit: it reads the USB drive, and the ring fills and holds it back. */
#define XMB_STEP (256u << 10)
#define XMB_REST_US 60000
static void reader_main(void* arg) {
    (void)arg;
    for (int i = 0; i < gSrc.parts && !copy_stop(); i++) {
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", gSrc.folder, gSrc.part[i].name);
        s32 fd;
        if (sysLv2FsOpen(path, SYS_O_RDONLY, &fd, 0, NULL, 0) != 0) { copy_fail("Cannot open %s.", gSrc.part[i].name); break; }
        uint64_t left = gSrc.part[i].size;
        while (left && !copy_stop()) {
            while (gCopy.head - gCopy.tail == SLOTS && !copy_stop()) sysUsleep(1000); /* the writer is behind */
            if (copy_stop()) break;
            const uint32_t slot = gCopy.head % SLOTS;
            uint8_t* dst = gCopy.buf + (size_t)slot * BLOCK;
            const uint32_t want = left < BLOCK ? (uint32_t)left : BLOCK;
            uint32_t got = 0;
            while (got < want) {
                u64 n = 0;
                if (sysLv2FsRead(fd, dst + got, want - got, &n) != 0 || n == 0) break;
                got += (uint32_t)n;
            }
            if (got != want) { copy_fail("The USB drive stopped answering (%s).", gSrc.part[i].name); break; }
            gCopy.len[slot] = want, gCopy.part[slot] = (int16_t)i;
            __sync_synchronize();
            gCopy.head++;
            left -= want;
        }
        sysLv2FsClose(fd);
    }
    while (gCopy.head - gCopy.tail == SLOTS && !copy_stop()) sysUsleep(1000);
    if (!copy_stop()) {
        gCopy.part[gCopy.head % SLOTS] = -1;
        __sync_synchronize();
        gCopy.head++;
    }
    sysThreadExit(0);
}

static void writer_main(void* arg) {
    (void)arg;
    int part = 0;
    uint64_t partLeft = gSrc.parts ? gSrc.part[0].size : 0;
    uLong crc = crc32(0L, Z_NULL, 0);
    while (!copy_stop()) {
        if (gCopy.head == gCopy.tail) { sysUsleep(1000); continue; } /* the reader is behind (the usual case: USB) */
        __sync_synchronize();
        const uint32_t slot = gCopy.tail % SLOTS;
        if (gCopy.part[slot] < 0) { gCopy.finished = 1; break; }
        const uint8_t* src = gCopy.buf + (size_t)slot * BLOCK;
        const uint32_t len = gCopy.len[slot];
        uint32_t put = 0;
        while (put < len && !gCopy.cancel) {
            const int xmb = host_xmb_open();
            const uint32_t step = xmb && len - put > XMB_STEP ? XMB_STEP : len - put;
            u64 n = 0;
            if (sysLv2FsWrite(gCopy.out, src + put, step, &n) != 0 || n == 0) break;
            put += (uint32_t)n;
            if (xmb) sysUsleep(XMB_REST_US);
        }
        if (put != len) { copy_fail("The PS3's hard drive is full.%s", ""); break; }
        crc = crc32(crc, src, (uInt)len);
        partLeft -= len;
        gCopy.done += len;
        if (partLeft == 0) {
            if ((uint32_t)crc != gSrc.part[part].crc) { copy_fail("%s is damaged (its checksum differs).", gSrc.part[part].name); break; }
            crc = crc32(0L, Z_NULL, 0);
            if (++part < gSrc.parts) partLeft = gSrc.part[part].size;
        }
        __sync_synchronize();
        gCopy.tail++;
    }
    sysThreadExit(0);
}

/* Copies gSrc to USRDIR/game.pak.part with the screen drawn every frame. 1: all copied and checked. On Quit Game it
   stops both threads, removes the half-made file and leaves to the XMB. */
static int fast_copy(char* status, size_t statusSize, double* secsOut) {
    memset(&gCopy, 0, sizeof(gCopy));
    gCopy.buf = (uint8_t*)memalign(128, (size_t)SLOTS * BLOCK);
    if (!gCopy.buf) { snprintf(status, statusSize, "Not enough memory to copy."); return 0; }
    if (sysLv2FsOpen(USRDIR "/game.pak.part", SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &gCopy.out, 0666, NULL, 0) != 0) {
        free(gCopy.buf);
        snprintf(status, statusSize, "Cannot write to the PS3's hard drive.");
        return 0;
    }
    sys_ppu_thread_t rd, wr;
    /* below the main thread (1000 here), so drawing and the XMB come first; the copy is I/O-bound anyway */
    const int okR = sysThreadCreate(&rd, reader_main, NULL, 1400, 64 * 1024, THREAD_JOINABLE, (char*)"smg-setup-read") == 0;
    const int okW = okR && sysThreadCreate(&wr, writer_main, NULL, 1400, 64 * 1024, THREAD_JOINABLE, (char*)"smg-setup-write") == 0;
    if (!okW) {
        gCopy.cancel = 1;
        u64 rv;
        if (okR) sysThreadJoin(rd, &rv);
        sysLv2FsClose(gCopy.out);
        free(gCopy.buf);
        snprintf(status, statusSize, "Could not start the copy.");
        return 0;
    }
    const uint64_t t0 = smg_now_ns();
    uint64_t pauseStart = 0;
    uint32_t xmbFrames = 0, xmbSlowest = 0; /* frames drawn under the XMB, the longest one (us): is ours still showing? */
    int quit = 0;
    while (!gCopy.finished && !gCopy.failed) {
        const uint64_t frameStart = smg_now_ns();
        sysUtilCheckCallback(); /* the PS button / XMB stay responsive */
        if (host_exit_requested() || (pad_poll() & PS3_SELECT)) { quit = 1; gCopy.cancel = 1; break; }
        const uint64_t done = gCopy.done;
        int piece = 0;
        for (uint64_t acc = 0; piece < gSrc.parts - 1 && done >= acc + gSrc.part[piece].size; piece++) acc += gSrc.part[piece].size;
        const int xmb = host_xmb_open();
        if (xmb && !pauseStart) pauseStart = smg_now_ns(), smg_log("[setup] XMB open: copy slowed at %llu MB\n", (unsigned long long)(done >> 20));
        if (!xmb && pauseStart) {
            smg_log("[setup] XMB closed after %llu ms: %u frames drawn meanwhile, slowest %u us; copy at full speed again\n",
                    (unsigned long long)((smg_now_ns() - pauseStart) / 1000000ull), xmbFrames, xmbSlowest);
            pauseStart = 0, xmbFrames = 0, xmbSlowest = 0;
        }
        const double secs = (double)(smg_now_ns() - t0) / 1e9;
        char s[96];
        if (xmb) snprintf(s, sizeof(s), "Copying slower while the XMB is open...");
        else snprintf(s, sizeof(s), "Copying %s   (%d of %d)", gSrc.part[piece].name, piece + 1, gSrc.parts);
        View v = {V_COPY, xmb, 0, s, done, gSrc.total, secs > 0.5 ? (double)done / 1048576.0 / secs : 0.0, secs};
        draw_view(&v);
        /* at most 60 frames a second (30 under the XMB, which wants the console for itself): the rest is the copy's */
        if (xmb) {
            const uint32_t us = (uint32_t)((smg_now_ns() - frameStart) / 1000);
            xmbFrames++;
            if (us > xmbSlowest) xmbSlowest = us;
        }
        const uint64_t budget = xmb ? 33000000ull : 16000000ull, spent = smg_now_ns() - frameStart;
        if (spent < budget) sysUsleep((u32)((budget - spent) / 1000));
    }
    u64 rv;
    sysThreadJoin(rd, &rv);
    sysThreadJoin(wr, &rv);
    const double secs = (double)(smg_now_ns() - t0) / 1e9;
    *secsOut = secs;
    int ok = gCopy.finished && !gCopy.failed;
    if (ok && sysLv2FsFsync(gCopy.out) != 0) ok = 0;
    if (sysLv2FsClose(gCopy.out) != 0) ok = 0;
    free(gCopy.buf);
    smg_log("[setup] copy %s: %llu MB in %.1f s = %.1f MB/s\n", ok ? "finished" : quit ? "stopped (SELECT or Quit Game)" : "failed",
            (unsigned long long)(gCopy.done >> 20), secs, secs > 0 ? (double)gCopy.done / 1048576.0 / secs : 0.0);
    if (quit) {
        remove(USRDIR "/game.pak.part");
        setup_active = 0;
        exit(0);
    }
    if (!ok) snprintf(status, statusSize, "%s", gCopy.failed ? gCopy.error : "Could not finish writing the copy.");
    return ok;
}

int setup_needed(void) { return !exists(USRDIR "/game.pak"); }

extern int gXmbReset; /* render_rsx.c: set the RSX up again once the XMB closes */
void setup_run(void) {
    setup_active = 1;
    gXmbReset = 1;
    /* the menu at 1080p when the TV takes it; the game gets the output it would have had (720p by default) back */
    const int gameOut = render_rsx_output_index();
    if (gameOut != 2 && render_rsx_output_now(2)) smg_log("[setup] the menu at 1080p (the game gets output %d back)\n", gameOut);
    pad_poll(); /* buttons held at the start are not presses */
    int state = V_WAIT, ftp = 0;
    char status[96] = "Waiting for a USB drive...";
    uint64_t doneBytes = 0, totalBytes = 0;
    double secs = 0;
    uint32_t nextLook = 0;
    long long ftpLast = -1;
    int ftpSteady = 0;
    for (uint32_t frame = 0;; frame++) {
        sysUtilCheckCallback(); /* the PS button / XMB stay responsive, Quit Game works */
        const uint32_t pressed = pad_poll();
        if (host_exit_requested() || (pressed & PS3_SELECT)) {
            smg_log("[setup] back to the XMB\n");
            setup_active = 0;
            exit(0);
        }
        if (state == V_DONE && (pressed & PS3_START)) { smg_log("[setup] START: the game starts\n"); break; }
        if (state == V_ERROR && (pressed & PS3_TRIANGLE)) {
            state = V_WAIT, nextLook = frame;
            snprintf(status, sizeof(status), "Waiting for a USB drive...");
        }
        if (state == V_WAIT) {
            const int look = frame >= nextLook || (pressed & PS3_TRIANGLE);
            if (look) {
                nextLook = frame + 60;
                /* game.pak sent by FTP while this screen waits (the recommended way): done once its size holds for 3 s */
                long long size = -1;
                FILE* g = fopen(USRDIR "/game.pak", "rb");
                if (g) { fseeko(g, 0, SEEK_END); size = (long long)ftello(g); fclose(g); }
                ftpSteady = size > 0 && size == ftpLast ? ftpSteady + 1 : 0;
                ftpLast = size;
                int drives = 0;
                if (size > 0 && ftpSteady >= 3) {
                    smg_log("[setup] game.pak arrived (FTP), %lld bytes\n", size);
                    state = V_DONE, ftp = 1, doneBytes = totalBytes = (uint64_t)size;
                    snprintf(status, sizeof(status), "Done! The game files are ready.");
                } else if (size > 0) {
                    snprintf(status, sizeof(status), "Receiving game.pak by FTP...   %lld MB", size >> 20);
                } else if (find_source(&drives)) {
                    smg_log("[setup] %d pieces, %llu bytes in %s\n", gSrc.parts, (unsigned long long)gSrc.total, gSrc.folder);
                    int ok = fast_copy(status, sizeof(status), &secs);
                    if (ok) {
                        remove(USRDIR "/game.pak");
                        ok = rename(USRDIR "/game.pak.part", USRDIR "/game.pak") == 0;
                        if (!ok) snprintf(status, sizeof(status), "Could not name the copy game.pak.");
                    }
                    if (ok) {
                        smg_log("[setup] game.pak copied and checked\n");
                        state = V_DONE, ftp = 0, doneBytes = totalBytes = gSrc.total;
                        snprintf(status, sizeof(status), "Done! The game files are ready.");
                    } else {
                        remove(USRDIR "/game.pak.part");
                        smg_log("[setup] failed: %s\n", status);
                        state = V_ERROR;
                    }
                } else {
                    snprintf(status, sizeof(status), drives ? "A USB drive is in, but no game files on it yet..." : "Waiting for a USB drive...");
                }
            }
        }
        View v = {state, 0, ftp, status, doneBytes, totalBytes, 0.0, secs};
        draw_view(&v);
    }
    sui_free(); /* the picture and the fonts leave the RSX's memory before the game */
    if (render_rsx_output_index() != gameOut) render_rsx_output_now(gameOut);
    setup_active = 0;
    gXmbReset = 0;
}
