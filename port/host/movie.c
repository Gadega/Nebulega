/* The game's movies on the PS3 (NMOV, cooked THP: crates/nebula-import/src/cook/thp.rs). The game streams the sound
   (MovieStream.cpp under NEBULA_PS3: the prologue's movie is 256 MB, more than the console's memory); the pictures are
   the host's: a thread of their own reads the movie from the store with its own file handle, frame after frame, and
   decodes the JPEG of the ones the game asks for (libjpeg, straight to Y, Cb and Cr planes, no colour conversion) into
   one of four slots in the RSX's memory; the movie material (written movie.fcg) turns them to RGB.
   THP pictures are JPEG with no byte stuffing (an 0xFF in the scan is data; ffmpeg's mjpeg decoder skips unstuffing for
   THP): it is put back before libjpeg reads them.
   The sound: movie_audio queues frames' records (PCM16 stereo, 32 kHz) for the output thread, which mixes them into each
   game frame at 48 kHz (movie_audio_mix, from audio.c); the place reached is the game's movie clock.
   Debug: Graphics 2 > "Movie pictures" off shows black (the movie still runs on its sound). */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <altivec.h>
#include <sys/file.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/systime.h>
#include <malloc.h>
#include <lv2/sysfs.h>

void smg_log(const char* fmt, ...);
uint64_t smg_now_ns(void);
int host_movie_locate(const char* name, uint64_t* position, uint32_t* length); /* host.c: the file in the store */
const char* host_pak_path(void);
/* render_rsx.c: the planes' four slots in the RSX's memory (asked here, made and freed by the render thread) */
int render_rsx_movie_planes(uint32_t width, uint32_t height); /* 1 once made; 0 while waiting; -1 failed */
void* render_rsx_movie_plane_mem(int slot, int plane, uint32_t* pitch);
void render_rsx_movie_slot_ready(int slot, int32_t frame);
int render_rsx_movie_slot_free(int slot); /* not shown in the last frames */
void render_rsx_movie_want(int32_t frame);
void render_rsx_movie_release(void);

extern int gMovieVideoOff; /* debug.c: no pictures decoded (black) */

#define SLOTS 4
#define HEADER 0x40

/* ---- the pictures ----------------------------------------------------------------------------------------------- */
static struct {
    volatile int open, quit, running;
    volatile int32_t wanted; /* the frame the game shows now */
    char name[128];
    uint64_t position;      /* the movie in the store */
    uint32_t length, frames, first, largest, width, height;
    float rate;
    s32 fd;
    sys_ppu_thread_t thread;
    uint32_t decoded, skipped, failed;
    uint64_t decodeNs, writeNs;
} gMv;

typedef struct JpegErr { struct jpeg_error_mgr mgr; jmp_buf jump; } JpegErr;
static void jpeg_fail(j_common_ptr c) { longjmp(((JpegErr*)c->err)->jump, 1); }
static void jpeg_quiet(j_common_ptr c, int level) { (void)c, (void)level; }

static int read_at(uint64_t at, void* dst, uint32_t size) {
    u64 pos = 0, got = 0;
    return sysLv2FsLSeek64(gMv.fd, gMv.position + at, 0, &pos) == 0 && sysLv2FsRead(gMv.fd, dst, size, &got) == 0 && got == size;
}

/* The scan's bytes with stuffing put back (an 0x00 after each 0xFF) when the picture has none; as it is otherwise. */
static uint32_t restuff(const uint8_t* in, uint32_t n, uint8_t* out) {
    uint32_t i = 2, o = 0;
    if (n < 4 || in[0] != 0xFF || in[1] != 0xD8) return 0;
    memcpy(out, in, 2), o = 2;
    while (i + 4 <= n) { /* the segments before the scan, as they are */
        if (in[i] != 0xFF) return 0;
        const uint8_t m = in[i + 1];
        const uint32_t len = (uint32_t)in[i + 2] << 8 | in[i + 3];
        if (i + 2 + len > n) return 0;
        memcpy(out + o, in + i, 2 + len), o += 2 + len, i += 2 + len;
        if (m == 0xDA) break;
    }
    uint32_t end = n; /* the scan runs to the last EOI */
    while (end >= i + 2 && !(in[end - 2] == 0xFF && in[end - 1] == 0xD9)) end--;
    if (end < i + 2) end = n + 2;
    const uint32_t scanEnd = end - 2;
    int stuffed = 1; /* a JPEG's own scan has only FF00 and FFD0-D7 */
    for (uint32_t k = i; k + 1 < scanEnd; k++)
        if (in[k] == 0xFF && in[k + 1] != 0x00 && (in[k + 1] < 0xD0 || in[k + 1] > 0xD7)) { stuffed = 0; break; }
    for (uint32_t k = i; k < scanEnd && k < n; k++) {
        out[o++] = in[k];
        if (!stuffed && in[k] == 0xFF) out[o++] = 0x00;
    }
    out[o++] = 0xFF, out[o++] = 0xD9;
    return o;
}

/* 8-bit plane rows to the slot's A8R8G8B8 texels (each byte in all four), 16 texels a vector step. */
static void plane_to_rsx(const uint8_t* src, uint32_t srcPitch, uint32_t w, uint32_t h, uint8_t* dst, uint32_t dstPitch) {
    const vector unsigned char p0 = {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
    const vector unsigned char p1 = {4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7};
    const vector unsigned char p2 = {8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11};
    const vector unsigned char p3 = {12, 12, 12, 12, 13, 13, 13, 13, 14, 14, 14, 14, 15, 15, 15, 15};
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* s = src + (size_t)y * srcPitch;
        vector unsigned char* d = (vector unsigned char*)(dst + (size_t)y * dstPitch);
        uint32_t x = 0;
        for (; x + 16 <= w; x += 16, s += 16, d += 4) {
            const vector unsigned char v = vec_ld(0, s); /* src rows are 16-byte aligned (pitch a multiple of 16) */
            d[0] = vec_perm(v, v, p0), d[1] = vec_perm(v, v, p1), d[2] = vec_perm(v, v, p2), d[3] = vec_perm(v, v, p3);
        }
        uint32_t* tail = (uint32_t*)d;
        for (; x < w; x++, s++) *tail++ = 0x01010101u * *s;
    }
}

static uint8_t *gIn, *gStuffed, *gPlane[3];
static uint32_t gPlanePitch[3], gPlaneRows[3];

/* One picture to the planes in main memory; 1 when decoded. */
static int decode(const uint8_t* jpeg, uint32_t n) {
    const uint32_t m = restuff(jpeg, n, gStuffed);
    if (!m) return 0;
    struct jpeg_decompress_struct c;
    JpegErr err;
    c.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = jpeg_fail;
    err.mgr.emit_message = jpeg_quiet;
    if (setjmp(err.jump)) { jpeg_destroy_decompress(&c); return 0; }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, gStuffed, m);
    if (jpeg_read_header(&c, TRUE) != JPEG_HEADER_OK || c.num_components != 3 || c.comp_info[0].h_samp_factor != 2 ||
        c.comp_info[0].v_samp_factor != 2 || c.comp_info[1].h_samp_factor != 1 || c.comp_info[1].v_samp_factor != 1 ||
        c.comp_info[2].h_samp_factor != 1 || c.comp_info[2].v_samp_factor != 1 || c.image_width > gMv.width + 15 ||
        c.image_height > gMv.height + 15) {
        jpeg_destroy_decompress(&c);
        return 0;
    }
    c.raw_data_out = TRUE, c.dct_method = JDCT_IFAST, c.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&c);
    JSAMPROW rows[3][16];
    JSAMPARRAY planes[3] = {rows[0], rows[1], rows[2]};
    while (c.output_scanline < c.output_height) {
        const uint32_t y0 = c.output_scanline;
        for (int k = 0; k < 16; k++) {
            uint32_t r = y0 + k;
            if (r >= gPlaneRows[0]) r = gPlaneRows[0] - 1;
            rows[0][k] = gPlane[0] + (size_t)r * gPlanePitch[0];
        }
        for (int p = 1; p < 3; p++)
            for (int k = 0; k < 8; k++) {
                uint32_t r = y0 / 2 + k;
                if (r >= gPlaneRows[p]) r = gPlaneRows[p] - 1;
                rows[p][k] = gPlane[p] + (size_t)r * gPlanePitch[p];
            }
        if (jpeg_read_raw_data(&c, planes, 16) == 0) break;
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    return 1;
}

static void decoder_main(void* arg) {
    (void)arg;
    uint32_t frame = 0, offset = HEADER, size = gMv.first, seq = 0;
    while (!gMv.quit) {
        const int made = render_rsx_movie_planes(gMv.width, gMv.height);
        if (made < 0) { smg_log("[movie] no RSX memory for the pictures: black\n"); break; }
        if (made == 0) { sysUsleep(2000); continue; }
        int32_t want = gMv.wanted;
        if (want < 0) { sysUsleep(2000); continue; }
        if (gMv.frames) want %= (int32_t)gMv.frames;
        /* the game went back (a loop or a restart): from the first frame again */
        if ((uint32_t)want + 2 < frame || frame >= gMv.frames) frame = 0, offset = HEADER, size = gMv.first;
        if (frame > (uint32_t)want + 1) { sysUsleep(2000); continue; } /* one frame ahead is enough */
        const int slot = (int)(seq % SLOTS);
        if (frame >= (uint32_t)want && !render_rsx_movie_slot_free(slot)) { sysUsleep(1000); continue; }
        if (size < 16 || size > gMv.largest + 64 || offset + size > gMv.length) { smg_log("[movie] frame %u: bad size %u\n", frame, size); break; }
        const int keep = frame >= (uint32_t)want; /* frames already passed are only stepped over */
        if (!read_at(offset, gIn, keep ? size : 16)) { smg_log("[movie] frame %u: the store did not answer\n", frame); break; }
        const uint32_t next = (uint32_t)gIn[0] << 24 | (uint32_t)gIn[1] << 16 | (uint32_t)gIn[2] << 8 | gIn[3];
        const uint32_t video = (uint32_t)gIn[4] << 24 | (uint32_t)gIn[5] << 16 | (uint32_t)gIn[6] << 8 | gIn[7];
        if (keep && !gMovieVideoOff) {
            const uint64_t t0 = smg_now_ns();
            const int ok = video + 16 <= size && decode(gIn + 16, video);
            const uint64_t t1 = smg_now_ns();
            if (ok) {
                for (int p = 0; p < 3; p++) {
                    uint32_t pitch = 0;
                    uint8_t* dst = (uint8_t*)render_rsx_movie_plane_mem(slot, p, &pitch);
                    const uint32_t w = p ? gMv.width / 2 : gMv.width, h = p ? gMv.height / 2 : gMv.height;
                    if (dst) plane_to_rsx(gPlane[p], gPlanePitch[p], w, h, dst, pitch);
                }
                __sync_synchronize();
                render_rsx_movie_slot_ready(slot, (int32_t)frame);
                seq++, gMv.decoded++;
            } else if (gMv.failed++ < 4) {
                smg_log("[movie] frame %u: the picture did not decode\n", frame);
            }
            gMv.decodeNs += t1 - t0, gMv.writeNs += smg_now_ns() - t1;
        } else {
            gMv.skipped++;
        }
        offset += size, size = next, frame++;
    }
    gMv.running = 0;
    sysThreadExit(0);
}

static void movie_stop(void) {
    if (!gMv.open) return;
    gMv.quit = 1;
    if (gMv.running) {
        u64 rv;
        sysThreadJoin(gMv.thread, &rv);
    }
    if (gMv.fd >= 0) sysLv2FsClose(gMv.fd);
    smg_log("[movie] %s closed: %u pictures decoded (%.1f ms each, %.1f ms to the RSX), %u stepped over, %u failed\n", gMv.name,
            gMv.decoded, gMv.decoded ? gMv.decodeNs / 1e6 / gMv.decoded : 0.0, gMv.decoded ? gMv.writeNs / 1e6 / gMv.decoded : 0.0,
            gMv.skipped, gMv.failed);
    free(gIn), free(gStuffed), free(gPlane[0]), free(gPlane[1]), free(gPlane[2]);
    gIn = gStuffed = gPlane[0] = gPlane[1] = gPlane[2] = NULL;
    render_rsx_movie_release();
    memset(&gMv, 0, sizeof(gMv));
    gMv.fd = -1;
}

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void movie_start(const char* name, float rate, uint32_t width, uint32_t height) {
    movie_stop();
    memset(&gMv, 0, sizeof(gMv));
    gMv.fd = -1, gMv.wanted = -1, gMv.rate = rate;
    snprintf(gMv.name, sizeof(gMv.name), "%s", name ? name : "?");
    uint8_t h[HEADER];
    if (!name || !host_movie_locate(name, &gMv.position, &gMv.length) ||
        sysLv2FsOpen(host_pak_path(), SYS_O_RDONLY, &gMv.fd, 0, NULL, 0) != 0 || !read_at(0, h, HEADER) || memcmp(h, "NMOV", 4)) {
        smg_log("[movie] %s: not found in the store (black pictures)\n", gMv.name);
        if (gMv.fd >= 0) sysLv2FsClose(gMv.fd);
        gMv.fd = -1;
        return;
    }
    gMv.frames = be32(h + 4), gMv.largest = be32(h + 12), gMv.first = be32(h + 16);
    gMv.width = width ? width : be32(h + 20), gMv.height = height ? height : be32(h + 24);
    const uint32_t mw = (gMv.width + 15) & ~15u, mh = (gMv.height + 15) & ~15u;
    gIn = (uint8_t*)malloc(gMv.largest + 64);
    gStuffed = (uint8_t*)malloc(2 * (size_t)gMv.largest + 64);
    gPlanePitch[0] = mw, gPlaneRows[0] = mh, gPlanePitch[1] = gPlanePitch[2] = mw / 2, gPlaneRows[1] = gPlaneRows[2] = mh / 2;
    for (int p = 0; p < 3; p++) gPlane[p] = (uint8_t*)memalign(128, (size_t)gPlanePitch[p] * gPlaneRows[p]);
    if (!gIn || !gStuffed || !gPlane[0] || !gPlane[1] || !gPlane[2]) {
        smg_log("[movie] %s: no memory for the decoder\n", gMv.name);
        free(gIn), free(gStuffed), free(gPlane[0]), free(gPlane[1]), free(gPlane[2]);
        gIn = gStuffed = gPlane[0] = gPlane[1] = gPlane[2] = NULL;
        sysLv2FsClose(gMv.fd), gMv.fd = -1;
        return;
    }
    gMv.open = 1, gMv.running = 1;
    /* below the game (1000s) and render threads: a late picture is passed over, a late game frame is not */
    if (sysThreadCreate(&gMv.thread, decoder_main, NULL, 1500, 64 * 1024, THREAD_JOINABLE, (char*)"smg-movie") != 0) gMv.running = 0;
    smg_log("[movie] %s: %u frames at %.2f fps, %ux%u, largest frame %u bytes, %u MB in the store\n", gMv.name, gMv.frames, rate,
            gMv.width, gMv.height, gMv.largest, gMv.length >> 20);
}

/* host.c's movie_frame service (the game thread) */
void movie_host_frame(const char* name, int32_t frame, float rate, uint32_t width, uint32_t height) {
    if (frame == -2 /* NEBULA_MOVIE_OPENING */) { movie_start(name, rate, width, height); return; }
    if (frame == -1 /* NEBULA_MOVIE_NONE */) { movie_stop(); return; }
    if (!gMv.open) return;
    gMv.wanted = frame;
    render_rsx_movie_want(frame);
}

/* ---- the sound -------------------------------------------------------------------------------------------------- */
#define QUEUE 20 /* NEBULA_MOVIE_AUDIO_QUEUE_FRAMES */
#define MAX_SAMPLES 4096
static struct {
    int16_t pcm[QUEUE][MAX_SAMPLES * 2];
    uint32_t count[QUEUE];
    volatile uint32_t head, tail; /* records queued by the game / used up by the output */
    volatile int open, mono, reset, resume;
    double at;                    /* place in the record at the tail, in 32 kHz samples */
    volatile double position;     /* frames heard since the open or the reset */
    float gain, target, step;     /* volume ramp */
    float fade;                   /* RESUME: 0 -> 1 over 5 ms */
    uint32_t heard;               /* records used up */
} gSnd;
static sys_lwmutex_t gSndLock;
static int gSndLockMade;
static void snd_lock(void) {
    if (!gSndLockMade) {
        sys_lwmutex_attr_t a;
        memset(&a, 0, sizeof(a));
        a.attr_protocol = 2 /* priority */, a.attr_recursive = 0x20 /* not recursive */;
        strcpy(a.name, "smgmov");
        sysLwMutexCreate(&gSndLock, &a);
        gSndLockMade = 1;
    }
    sysLwMutexLock(&gSndLock, 0);
}
static void snd_unlock(void) { sysLwMutexUnlock(&gSndLock); }

int movie_host_audio(const void* record, uint32_t size) {
    snd_lock();
    const uint32_t waiting = gSnd.head - gSnd.tail;
    int r;
    if (!record) r = (int)(QUEUE - waiting);
    else if (waiting >= QUEUE) r = 0;
    else {
        const uint8_t* b = (const uint8_t*)record;
        uint32_t n = size >= 4 ? (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3] : 0;
        if (n > MAX_SAMPLES) n = MAX_SAMPLES;
        if (4 + (size_t)n * 4 > size) n = size >= 4 ? (size - 4) / 4 : 0;
        const uint32_t at = gSnd.head % QUEUE;
        memcpy(gSnd.pcm[at], b + 4, (size_t)n * 4); /* PCM16 in the console's order (the big-endian cook) */
        gSnd.count[at] = n;
        gSnd.head++;
        r = 1;
    }
    snd_unlock();
    return r;
}

void movie_host_audio_control(uint32_t what, int32_t value, int32_t ms) {
    snd_lock();
    switch (what) {
    case 1: /* OPEN */
        gSnd.head = gSnd.tail = 0, gSnd.at = 0, gSnd.position = 0, gSnd.heard = 0, gSnd.open = 1, gSnd.mono = value == 1;
        gSnd.gain = gSnd.target = 1.0f, gSnd.step = 0, gSnd.fade = 1.0f, gSnd.resume = 0;
        break;
    case 2: gSnd.open = 0, gSnd.head = gSnd.tail = 0, gSnd.position = 0; break; /* CLOSE */
    case 3: /* RESET */
        gSnd.head = gSnd.tail = 0, gSnd.at = 0, gSnd.position = 0, gSnd.heard = 0, gSnd.gain = gSnd.target, gSnd.step = 0;
        break;
    case 4: { /* VOLUME: 0-127, the gain its square, over ms */
        const float v = (float)(value < 0 ? 0 : value > 127 ? 127 : value) / 127.0f;
        gSnd.target = v * v;
        const float samples = (float)(ms > 0 ? ms : 0) * 48.0f;
        gSnd.step = samples >= 1.0f ? (gSnd.target - gSnd.gain) / samples : 0.0f;
        if (gSnd.step == 0.0f) gSnd.gain = gSnd.target;
        break;
    }
    case 5: gSnd.resume = 1, gSnd.fade = 0.0f; break; /* RESUME: once two frames wait, a 5 ms fade in */
    }
    snd_unlock();
}

double movie_host_audio_position(void) { return gSnd.position; }

/* The output thread (audio.c, each game frame of `n` 48 kHz samples): the movie's sound added in. */
void movie_audio_mix(float* frame, uint32_t n) {
    if (!gSnd.open) return;
    snd_lock();
    if (gSnd.resume && gSnd.head - gSnd.tail < 2) { snd_unlock(); return; }
    gSnd.resume = 0;
    const double step = 32000.0 / 48000.0;
    for (uint32_t i = 0; i < n && gSnd.head != gSnd.tail; i++) {
        const uint32_t q = gSnd.tail % QUEUE, c = gSnd.count[q];
        if (c == 0 || gSnd.at >= c) { gSnd.tail++, gSnd.at -= c, gSnd.heard++; if (gSnd.at < 0) gSnd.at = 0; i--; continue; }
        const uint32_t k = (uint32_t)gSnd.at;
        const float f = (float)(gSnd.at - k);
        /* the next sample: this record's, or the next record's first */
        const int16_t* s0 = &gSnd.pcm[q][k * 2];
        const int16_t* s1 = k + 1 < c ? &gSnd.pcm[q][(k + 1) * 2]
                          : (gSnd.head - gSnd.tail > 1 ? &gSnd.pcm[(gSnd.tail + 1) % QUEUE][0] : s0);
        float l = (s0[0] + (s1[0] - s0[0]) * f) / 32768.0f, r = (s0[1] + (s1[1] - s0[1]) * f) / 32768.0f;
        if (gSnd.mono) l = r = (l + r) * 0.7071f;
        if (gSnd.step != 0.0f) {
            gSnd.gain += gSnd.step;
            if ((gSnd.step > 0 && gSnd.gain >= gSnd.target) || (gSnd.step < 0 && gSnd.gain <= gSnd.target)) gSnd.gain = gSnd.target, gSnd.step = 0;
        }
        if (gSnd.fade < 1.0f) gSnd.fade += 1.0f / 240.0f; /* 5 ms */
        const float g = gSnd.gain * (gSnd.fade < 1.0f ? gSnd.fade : 1.0f);
        frame[2 * i] += l * g, frame[2 * i + 1] += r * g;
        gSnd.at += step;
        gSnd.position = gSnd.heard + gSnd.at / (double)c;
    }
    snd_unlock();
}
