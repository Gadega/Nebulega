/* The renderer's core: registries and the frame list's walk (render.h).
 *
 * Follows Nebula's renderer (runtime/src/render/core/draw_walker.cpp) where it decides what a draw means:
 *   - a block's draw matrix m: the joint itself for eye-space blocks (camera NEBULA_NONE32) and calc_mode 1; else the
 *     camera's view times the joint (calc_mode 0), or view * base * joint (calc_mode 2);
 *   - the view's six terms as its projection, orthographic or perspective, depth reversed (near 1, far 0);
 *   - viewports and scissors in NEBULA_FRAME_UNITS across the target.
 * Materials: each draw's vertex program on the CPU, its pixel program on the backend. Models: their meshes' streams in the
 * game's block, draw matrices composed as Nebula's compose.cpp does (joints, envelopes over inverse binds, billboards). */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nebula_cooked_texture.h"
#include "nebula_model.h"
#include "render.h"
#include "debug.h"
#include "particle_job.h"
#if defined(__PPU__)
#include "spu_jobs.h"
#endif

#define NONE32 0xFFFFFFFFu
#define UNITS NEBULA_FRAME_UNITS

static const RBackend* gB;
static uint32_t gWidth, gHeight;

/* A frame with nothing of the game in it: cleared, then shown (the backend draws the overlay's text over it). The first
   start's setup screen (setup_screen.c). */
void render_blank_frame(void) {
    static uint32_t frame;
    if (!gB) return;
    {   /* a resolution asked for meanwhile (the setup screen shows itself at 1080p) */
        uint32_t w = gWidth, h = gHeight;
        if (gB->resize && gB->resize(&w, &h)) gWidth = w, gHeight = h;
    }
    if (gB->frame_begin) gB->frame_begin();
    gB->clear(0x0A1430FFu, 1, 1);
    gB->show(++frame);
}
void render_init(const RBackend* backend, uint32_t width, uint32_t height) {
    gB = backend;
    gWidth = width;
    gHeight = height;
}

uint32_t render_probe_results(uint32_t channel, NebulaScreenProbe* out, uint32_t cap) {
    return gB && gB->probe_results ? gB->probe_results(channel, out, cap) : 0;
}

/* ---- registries: ids are indices + 1 into growing arrays -------------------------------------------------------- */

typedef struct Pipeline {
    NebulaPipelineDesc desc;
    NebulaLayoutInput* inputs;
} Pipeline;

typedef struct Table {
    NebulaFrameTexture* list;
    uint32_t count;
} Table;

#define REGISTRY(T, name)                                                                                              \
    static T* name;                                                                                                    \
    static uint32_t name##Count, name##Cap;                                                                            \
    static uint32_t name##_add(const T* v) {                                                                           \
        if (name##Count == name##Cap) {                                                                                \
            name##Cap = name##Cap ? name##Cap * 2 : 256;                                                               \
            name = (T*)realloc(name, sizeof(T) * name##Cap);                                                           \
        }                                                                                                              \
        name[name##Count] = *v;                                                                                        \
        return ++name##Count;                                                                                          \
    }

REGISTRY(Pipeline, gPipelines)
REGISTRY(Table, gTables)
REGISTRY(RTexture, gTextures)

#include "dxt_encode.h"
#define LAYOUT_DXT5 0x83u /* our own record layout: DXT5 blocks (encode_record) */
/* Level 0 of a cooked texture record as RGBA8 (nebula_cooked_texture.h); BC1 blocks are little-endian everywhere. */
static uint8_t* decode_level0(const NebulaTexture* t, const uint8_t* texels) {
    uint32_t w = t->width, h = t->height;
    uint8_t* out = (uint8_t*)malloc((size_t)w * h * 4);
    if (!out) return NULL;
    if (t->layout == LAYOUT_DXT5) {
        uint32_t bw = (w + 3) / 4;
        for (uint32_t by = 0; by < (h + 3) / 4; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* b = texels + ((size_t)by * bw + bx) * 16;
                uint64_t ab = 0;
                for (int k = 0; k < 6; k++) ab |= (uint64_t)b[2 + k] << (8 * k);
                const uint8_t* c = b + 8;
                int pal[4][3];
                dxt_exp565((uint32_t)c[0] | (uint32_t)c[1] << 8, pal[0]);
                dxt_exp565((uint32_t)c[2] | (uint32_t)c[3] << 8, pal[1]);
                for (int ch = 0; ch < 3; ch++) pal[2][ch] = (2 * pal[0][ch] + pal[1][ch]) / 3, pal[3][ch] = (pal[0][ch] + 2 * pal[1][ch]) / 3;
                const uint32_t idx = (uint32_t)c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24;
                for (uint32_t i = 0; i < 16; i++) {
                    const uint32_t px = bx * 4 + i % 4, py = by * 4 + i / 4;
                    if (px >= w || py >= h) continue;
                    uint8_t* d = out + ((size_t)py * w + px) * 4;
                    const int k = idx >> (2 * i) & 3;
                    d[0] = (uint8_t)pal[k][0], d[1] = (uint8_t)pal[k][1], d[2] = (uint8_t)pal[k][2];
                    const uint32_t a = (uint32_t)(ab >> (3 * i) & 7);
                    d[3] = a == 0 ? 255 : a == 1 ? 0 : (uint8_t)((8 - a) * 255 / 7); /* alpha0 255, alpha1 0: the 8-value form */
                }
            }
    } else if (t->layout == NEBULA_TEXTURE_BLOCK4) {
        uint32_t bw = (w + 3) / 4;
        for (uint32_t by = 0; by < (h + 3) / 4; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* b = texels + ((size_t)by * bw + bx) * 8;
                uint32_t c[2] = {(uint32_t)b[0] | (uint32_t)b[1] << 8, (uint32_t)b[2] | (uint32_t)b[3] << 8};
                uint32_t idx = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
                uint8_t pal[4][4];
                for (int i = 0; i < 2; i++) {
                    uint32_t r = c[i] >> 11 & 31, g = c[i] >> 5 & 63, bl = c[i] & 31;
                    pal[i][0] = (uint8_t)(r << 3 | r >> 2);
                    pal[i][1] = (uint8_t)(g << 2 | g >> 4);
                    pal[i][2] = (uint8_t)(bl << 3 | bl >> 2);
                    pal[i][3] = 255;
                }
                for (int ch = 0; ch < 3; ch++) {
                    if (c[0] > c[1]) {
                        pal[2][ch] = (uint8_t)((5 * pal[0][ch] + 3 * pal[1][ch]) / 8);
                        pal[3][ch] = (uint8_t)((3 * pal[0][ch] + 5 * pal[1][ch]) / 8);
                    } else {
                        pal[2][ch] = (uint8_t)((pal[0][ch] + pal[1][ch]) / 2);
                        pal[3][ch] = 0;
                    }
                }
                pal[2][3] = 255;
                pal[3][3] = c[0] > c[1] ? 255 : 0;
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 4; x++) {
                        uint32_t px = bx * 4 + x, py = by * 4 + y;
                        if (px >= w || py >= h) continue;
                        memcpy(out + ((size_t)py * w + px) * 4, pal[idx >> (2 * (4 * y + x)) & 3], 4);
                    }
                }
            }
        }
    } else {
        uint32_t bpp = nebula_texture_texel_bytes(t->layout);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const uint8_t* s = texels + i * bpp;
            uint8_t* d = out + i * 4;
            if (t->layout == NEBULA_TEXTURE_RGBA8) memcpy(d, s, 4);
            else if (t->layout == NEBULA_TEXTURE_L8) d[0] = d[1] = d[2] = d[3] = s[0];
            else { d[0] = d[1] = d[2] = s[0]; d[3] = s[1]; }
        }
    }
    return out;
}


/* Preserve authored mip images (not regenerated averages), including alpha. */
uint8_t* render_texture_decode_level(const RTexture* texture,uint32_t level) {
 if(texture && texture->source && texture->source_size>=NEBULA_TEXTURE_HEADER && nebula_texture_record(texture->source) &&
    nebula_texture_record(texture->source)->layout==LAYOUT_DXT5)return NULL; /* not used for DXT5 (its upload keeps blocks) */
 if(!texture || !texture->source || texture->source_format!=NEBULA_TEXTURE_IMAGE ||
    texture->source_size<NEBULA_TEXTURE_HEADER)return NULL;
 const NebulaTexture *rec=nebula_texture_record(texture->source);
 if(!rec || !rec->width || !rec->height || level>=rec->levels || level>=32)return NULL;
 uint32_t offset=nebula_texture_level_bytes(rec->width,rec->height,level,rec->layout);
 NebulaTexture mip=*rec;mip.width=rec->width>>level;if(!mip.width)mip.width=1;
 mip.height=rec->height>>level;if(!mip.height)mip.height=1;
 uint32_t size=nebula_texture_level_bytes(mip.width,mip.height,1,mip.layout);
 if(offset>texture->source_size-NEBULA_TEXTURE_HEADER || size>texture->source_size-NEBULA_TEXTURE_HEADER-offset)return NULL;
 return decode_level0(&mip,texture->source+NEBULA_TEXTURE_HEADER+offset);
}

static int texture_from_image(const NebulaTextureImage* image, RTexture* out) {
    memset(out, 0, sizeof(*out));
    if (image->format == NEBULA_TEXTURE_IMAGE) {
        const NebulaTexture* t = nebula_texture_record(image->bytes);
        if (!t) return 0;
        out->width = t->width;
        out->height = t->height;
        out->rgba = decode_level0(t, (const uint8_t*)image->bytes + NEBULA_TEXTURE_HEADER);
    } else {
        /* Texels the game wrote: one level, RGBA8 / LA8 / L8. */
        NebulaTexture t;
        memset(&t, 0, sizeof(t));
        t.width = image->width;
        t.height = image->height;
        t.layout = nebula_texture_linear_layout(image->format);
        out->width = t.width;
        out->height = t.height;
        out->rgba = decode_level0(&t, (const uint8_t*)image->bytes);
    }
    return out->rgba != NULL;
}

static void drop_gpu_copy(RTexture* t) {
    if (t->backend && gB && gB->texture_dropped) gB->texture_dropped(t);
    t->backend = NULL;
}

/* What the renderer holds in main memory, for the memory report (host.c). */
static uint64_t gSourceBytes, gRgbaBytes, gModelBytes;
static uint64_t gRegisteredBytes; /* all the texture bytes the game has handed over (in its archives) */
static uint32_t gSourceCount;
/* A backend that keeps its own copy (the RSX) lets the core's go. */
void render_forget_cpu_copies(RTexture* t) {
    if (t->source) gSourceBytes -= t->source_size, gSourceCount--;
    if (t->rgba && gRgbaBytes >= (uint64_t)t->width * t->height * 4) gRgbaBytes -= (uint64_t)t->width * t->height * 4;
    free(t->rgba);
    free(t->source);
    t->rgba = NULL;
    t->source = NULL;
}

static uint64_t vertex_buffers_bytes(void);
static uint32_t gMaterialsCount;
extern uint32_t gDedupHits, gDedupNew;
void render_mem_report(char* out, unsigned size) {
    snprintf(out, size, "renderer: %llu KB of textures registered; %u texture sources %llu KB, decoded %llu KB, vertex buffers %llu KB; "
             "%u tables, %u materials, %u pipelines (%u found again, %u new)",
             (unsigned long long)(gRegisteredBytes >> 10), gSourceCount,
             (unsigned long long)(gSourceBytes >> 10), (unsigned long long)(gRgbaBytes >> 10),
             (unsigned long long)(vertex_buffers_bytes() >> 10), gTablesCount, gMaterialsCount, gPipelinesCount, gDedupHits, gDedupNew);
}

/* RGBA8 records the cook made from the disc's CMPR textures, back to blocks when registered (dxt_encode.h): the cost
   falls in the galaxy's load, the copy kept until the first draw is 4-8x smaller, and the first draw only copies.
   DXT1 when every texel is opaque (layout BLOCK4, as the cook's own), DXT5 when alpha is only 0 or 255 (LAYOUT_DXT5,
   ours). Generated levels (for the enhanced-mipmaps option) are not kept. */
static uint32_t dxt_bytes(uint32_t w, uint32_t h, uint32_t levels, uint32_t block) {
    uint32_t total = 0;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        total += ((lw + 3) / 4) * ((lh + 3) / 4) * block;
    }
    return total;
}
uint32_t gDxtEncoded, gDxtEncodedKB, gDxtEncodeUs;
static uint8_t* encode_record(const NebulaTextureImage* image, uint32_t* size) {
    extern int gDxtOff;
    if (gDxtOff || image->format != NEBULA_TEXTURE_IMAGE || image->size < NEBULA_TEXTURE_HEADER) return NULL;
    const NebulaTexture* rec = nebula_texture_record(image->bytes);
    if (!rec || rec->layout != NEBULA_TEXTURE_RGBA8 || rec->source_format != 14 /* GX CMPR */) return NULL;
    const uint32_t w = rec->width, h = rec->height;
    if (w < 4 || h < 4 || (w & (w - 1)) || (h & (h - 1)) || w > 4096 || h > 4096) return NULL;
    uint32_t levels = (rec->flags & NEBULA_TEXTURE_GENERATED_LEVELS) ? 1 : rec->levels;
    if (levels < 1) levels = 1;
    while (levels > 1 && nebula_texture_level_bytes(w, h, levels, NEBULA_TEXTURE_RGBA8) > image->size - NEBULA_TEXTURE_HEADER) levels--;
    if (nebula_texture_level_bytes(w, h, levels, NEBULA_TEXTURE_RGBA8) > image->size - NEBULA_TEXTURE_HEADER) return NULL;
    const uint8_t* texels = (const uint8_t*)image->bytes + NEBULA_TEXTURE_HEADER;
    const int alpha = dxt_alpha_kind(texels, w * h);
    if (alpha == 2) return NULL;
    const uint64_t t0 = smg_now_ns();
    const uint32_t block = alpha ? 16u : 8u, bytes = dxt_bytes(w, h, levels, block);
    uint8_t* out = (uint8_t*)malloc(NEBULA_TEXTURE_HEADER + bytes);
    if (!out) return NULL;
    memcpy(out, rec, NEBULA_TEXTURE_HEADER);
    NebulaTexture* hdr = (NebulaTexture*)out;
    hdr->layout = alpha ? (uint8_t)LAYOUT_DXT5 : (uint8_t)NEBULA_TEXTURE_BLOCK4;
    hdr->levels = levels;
    hdr->flags = 0;
    hdr->size = NEBULA_TEXTURE_HEADER + bytes;
    uint8_t* o = out + NEBULA_TEXTURE_HEADER;
    const uint8_t* in = texels;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        if (l && dxt_alpha_kind(in, lw * lh) > alpha) { levels = l; hdr->levels = l; break; } /* a level the first's form can't hold */
        o += dxt_encode_level(in, lw, lh, alpha, o);
        in += (size_t)lw * lh * 4;
    }
    hdr->size = NEBULA_TEXTURE_HEADER + dxt_bytes(w, h, hdr->levels, block);
    *size = hdr->size;
    gDxtEncoded++, gDxtEncodedKB += bytes >> 10, gDxtEncodeUs += (uint32_t)((smg_now_ns() - t0) / 1000u);
    return out;
}

static void keep_source(RTexture* t, const NebulaTextureImage* image) {
    drop_gpu_copy(t);
    if (t->source) gSourceBytes -= t->source_size, gSourceCount--;
    if (t->rgba) gRgbaBytes -= (uint64_t)t->width * t->height * 4;
    free(t->source);
    free(t->rgba);
    t->rgba = NULL;
    t->backend = NULL;
    uint32_t encodedSize = 0;
    uint8_t* encoded = encode_record(image, &encodedSize);
    if (encoded) {
        t->source = encoded;
        gSourceBytes += encodedSize, gSourceCount++;
        t->source_size = encodedSize;
    } else {
        t->source = (uint8_t*)malloc(image->size ? image->size : 1);
        if (t->source) gSourceBytes += image->size, gSourceCount++;
        if (t->source) memcpy(t->source, image->bytes, image->size);
        t->source_size = image->size;
    }
    t->source_format = image->format;
    t->width = image->width;
    t->height = image->height;
    const NebulaTexture* rec = image->format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(image->bytes) : NULL;
    if (rec) {
        t->width = rec->width;
        t->height = rec->height;
    }
}

/* The disc's CMPR textures (BLOCK4: DXT1's blocks) go to a backend that samples them compressed (the RSX) without
   being decoded: 8x less memory and texture bandwidth, no PPU decode while a scene loads. Debug: off (decoded RGBA8). */
int gDxtOff;
int render_texture_block4(const RTexture* t) {
    if (gDxtOff || !t->source || t->source_format != NEBULA_TEXTURE_IMAGE || t->source_size < NEBULA_TEXTURE_HEADER) return 0;
    const NebulaTexture* rec = nebula_texture_record(t->source);
    if (!rec || (rec->layout != NEBULA_TEXTURE_BLOCK4 && rec->layout != LAYOUT_DXT5)) return 0;
    const uint32_t w = rec->width, h = rec->height;
    if (w < 4 || h < 4 || (w & (w - 1)) || (h & (h - 1)) || w > 4096 || h > 4096) return 0;
    return dxt_bytes(w, h, 1, rec->layout == LAYOUT_DXT5 ? 16u : 8u) <= t->source_size - NEBULA_TEXTURE_HEADER;
}
static int texture_ready(RTexture* t);
int render_texture_ready(RTexture* t) { return texture_ready(t); }

/* Level 0 as RGBA8, made the first time a draw samples the texture. */
static int texture_ready(RTexture* t) {
    if (t->rgba) return 1;
    if (!t->source) return 0;
    NebulaTextureImage image = {t->source, t->source_size, t->width, t->height, t->source_format, 1};
    RTexture made;
    if (!texture_from_image(&image, &made)) return 0;
    t->rgba = made.rgba;
    gRgbaBytes += (uint64_t)t->width * t->height * 4;
    if (getenv("SMG_TEXLOG")) {
        const uint8_t* rgba = t->rgba;
        const uint32_t w = t->width, h = t->height;
        const uint8_t* cc = rgba + ((size_t)(h / 2) * w + w / 2) * 4;
        smg_log("[tex] %ux%u format %u, centre rgba %u %u %u %u, corner %u %u %u %u\n", w, h, t->source_format, cc[0], cc[1], cc[2], cc[3],
                rgba[0], rgba[1], rgba[2], rgba[3]);
    }
    return 1;
}

/* Textures go to the backend before their first draw (2026-11-28: a texture made at its first draw stalled that frame,
   ~100 ms for a large one, the warp-in and appear dips): each registered texture joins a queue the render thread works
   through at each frame's start, ~3 ms of it a frame; after a stage starts (render_warm_all) the whole queue at once,
   while the screen still fades in. Debug: off (made at the first draw, as before). */
#define WARM_QUEUE 8192u
static uint32_t gWarmQueue[WARM_QUEUE], gWarmHead, gWarmTail;
static volatile int gWarmAll;
int gWarmOff;
uint32_t gWarmMade, gWarmNs;
void render_warm_all(void) { gWarmAll = 1; }
static void warm_textures(void) {
    if (gWarmOff || !gB || !gB->texture_made) { gWarmHead = gWarmTail; return; }
    const uint64_t t0 = smg_now_ns();
    const int all = gWarmAll;
    gWarmAll = 0;
    if (all) { extern int gMeshUnlimitedFrames; gMeshUnlimitedFrames = 30; } /* the stage's meshes copied while it fades in */
    while (gWarmHead != gWarmTail) {
        if (!all && smg_now_ns() - t0 > 3000000ull) break;
        const uint32_t id = gWarmQueue[gWarmHead % WARM_QUEUE];
        gWarmHead++;
        if (id == 0 || id > gTexturesCount) continue;
        RTexture* t = &gTextures[id - 1];
        if (t->backend || !t->source) continue;
        gB->texture_made(t);
        gWarmMade++; /* a failed one is tried again at its first draw */
    }
    gWarmNs += (uint32_t)((smg_now_ns() - t0) / 1000u);
}
uint32_t render_texture_register(void* user, const NebulaTextureImage* image) {
    (void)user;
    gRegisteredBytes += image->size;
    if (getenv("SMG_TEXSTATS")) {
        const NebulaTexture* rec = image->format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(image->bytes) : NULL;
        smg_log("[texreg] %u bytes format %u layout %d %ux%u levels %d\n", image->size, image->format, rec ? rec->layout : -1,
                rec ? rec->width : image->width, rec ? rec->height : image->height, rec ? rec->levels : -1);
    }
    RTexture t;
    memset(&t, 0, sizeof(t));
    keep_source(&t, image);
    {
        /* SMG_TEXDUMP=WxH[,WxH...] (harness): registered textures of those sizes as tex_<W>x<H>_<n>.rgba (level 0, RGBA8). */
        const char* want = getenv("SMG_TEXDUMP");
        RTexture made;
        if (want && texture_from_image(image, &made)) {
            char size[24];
            snprintf(size, sizeof(size), "%ux%u", made.width, made.height);
            const char* at = strstr(want, size);
            if (at && (at == want || at[-1] == ',') && (at[strlen(size)] == 0 || at[strlen(size)] == ',')) {
                static unsigned n;
                char name[64];
                snprintf(name, sizeof(name), "tex_%s_%u_layout%d.rgba", size, n++,
                         image->format == NEBULA_TEXTURE_IMAGE && nebula_texture_record(image->bytes) ? nebula_texture_record(image->bytes)->layout : -1);
                FILE* f = fopen(name, "wb");
                if (f) fwrite(made.rgba, 4, (size_t)made.width * made.height, f), fclose(f);
            }
            free(made.rgba);
        }
    }
    const uint32_t id = gTextures_add(&t);
    if (gWarmTail - gWarmHead < WARM_QUEUE) gWarmQueue[gWarmTail % WARM_QUEUE] = id, gWarmTail++;
    return id;
}

void render_texture_update(void* user, uint32_t texture, const void* bytes, uint32_t size) {
    (void)user;
    if (texture == 0 || texture > gTexturesCount) return;
    RTexture* t = &gTextures[texture - 1];
    NebulaTextureImage image = {bytes, size, t->width, t->height, nebula_texture_record(bytes) ? NEBULA_TEXTURE_IMAGE : t->source_format, 1};
    keep_source(t, &image);
}

static RTexture* target_of(uint32_t id);
RTexture* render_movie_plane(uint32_t plane) __attribute__((weak)); /* render_rsx.c */
uint32_t gTargetsFreed;
void render_texture_free(void* user, uint32_t texture) {
    (void)user;
    if (texture & 0x80000000u) {
        /* A texture target the game let go: its picture and depth in RSX memory go too. Until 2026-11-28 nothing was
           freed, and each scene's targets (1080p: 8 MB of colour and 8 of depth for a full-screen one) stayed until the
           RSX's memory ran out (fonts and textures lost). */
        RTexture* tg = target_of(texture);
        if (tg) {
            drop_gpu_copy(tg);
            memset(tg, 0, sizeof(*tg));
            gTargetsFreed++;
        }
        return;
    }
    if (texture == 0 || texture > gTexturesCount) return;
    drop_gpu_copy(&gTextures[texture - 1]);
    RTexture* tf = &gTextures[texture - 1];
    if (tf->source) gSourceBytes -= tf->source_size, gSourceCount--;
    if (tf->rgba) gRgbaBytes -= (uint64_t)tf->width * tf->height * 4;
    free(gTextures[texture - 1].rgba);
    free(gTextures[texture - 1].source);
    memset(&gTextures[texture - 1], 0, sizeof(RTexture));
}

/* Texture targets: what a target pass draws into, COPY_FRAME and TAKE_FRAME fill, and draws then sample. The backend keeps
   each one's picture (RTexture.backend); its size follows the last pass that wrote it. */
#define MAX_TARGETS 256
static RTexture gTargets[MAX_TARGETS];
uint32_t render_texture_target(void* user) {
    (void)user;
    static uint32_t next;
    return 0x80000000u | (++next % MAX_TARGETS);
}
static RTexture* target_of(uint32_t id) { return (id & 0x80000000u) ? &gTargets[id & (MAX_TARGETS - 1)] : NULL; }

typedef struct Material {
    float (*rows)[4];
    uint32_t vertex_rows, pixel_rows;
} Material;
REGISTRY(Material, gMaterials)

/* ---- the same content, the same id (as Nebula's registries.cpp): the game registers its texture tables, materials and
   pipelines again whenever it builds a draw (animated materials every frame), never freeing one. Without this each call was
   a new entry and a new block: the heap grew by kilobytes a frame until the console ran out (Good Egg, ~25 MB in 50 s).
   The index is the game thread's alone (the render thread only reads the registries), so a lookup needs no render lock:
   render_*_find answer without it, and the locked registration runs only for new content. */
typedef struct DedupKey {
    uint64_t hash;
    uint32_t id; /* 0 empty */
} DedupKey;
typedef struct Dedup {
    DedupKey* keys;
    uint32_t cap, count;
} Dedup;
static Dedup gTableIndex, gMaterialIndex, gPipelineIndex;
uint32_t gDedupHits, gDedupNew; /* the memory report's */

static uint64_t hash_mix(uint64_t h, const void* bytes, size_t n) {
    const uint8_t* b = (const uint8_t*)bytes;
    // Internal registry hash only: equality is always checked separately.
    // Four bytes per multiply: source rows promise 4-byte, not 8-byte alignment.
    while(n>=4) {
        uint32_t word;memcpy(&word,b,4);
        h=(h^word)*0x100000001b3ull;h^=h>>29;b+=4;n-=4;
    }
    while(n--)h=(h^*b++)*0x100000001b3ull;
    return h;
}
#define HASH_SEED 0xcbf29ce484222325ull

/* The ids stored for `hash`, one at a time: *at starts at 0; returns 0 when there are no more. */
static uint32_t dedup_next(const Dedup* d, uint64_t hash, uint32_t* at) {
    if (!d->cap) return 0;
    for (;;) {
        const DedupKey* k = &d->keys[(uint32_t)(hash + *at) & (d->cap - 1)];
        ++*at;
        if (!k->id) return 0;
        if (k->hash == hash) return k->id;
    }
}
static void dedup_put(Dedup* d, uint64_t hash, uint32_t id) {
    if ((d->count + 1) * 2 > d->cap) {
        Dedup grown = {(DedupKey*)calloc(d->cap ? d->cap * 2 : 1024, sizeof(DedupKey)), d->cap ? d->cap * 2 : 1024, 0};
        if (!grown.keys) return; /* not indexed: only a later duplicate costs */
        for (uint32_t i = 0; i < d->cap; i++)
            if (d->keys[i].id) dedup_put(&grown, d->keys[i].hash, d->keys[i].id);
        free(d->keys);
        *d = grown;
    }
    uint32_t i = (uint32_t)hash & (d->cap - 1);
    while (d->keys[i].id) i = (i + 1) & (d->cap - 1);
    d->keys[i].hash = hash, d->keys[i].id = id;
    d->count++;
}

/* Game-thread-owned candidate IDs, never pointers into reallocating registries.
   The hint only selects a slot: full byte/field equality is mandatory on hits. */
static uint32_t gWarmTable[256],gWarmMaterial[256],gWarmPipeline[256];
uint32_t gRegistryWarmHits;
static inline uint32_t registry_warm_hit(uint32_t id) {
    // One writer (game), render-thread diagnostics read atomically. No RMW loop.
    __atomic_store_n(&gRegistryWarmHits,__atomic_load_n(&gRegistryWarmHits,__ATOMIC_RELAXED)+1,__ATOMIC_RELAXED);
    gDedupHits++;return id;
}
static uint32_t registry_hint(const void *data,size_t bytes,uint32_t tag) {
    uint32_t a=0,b=0,c=0;
    if(bytes>=4) {
        memcpy(&a,data,4);memcpy(&b,(const uint8_t*)data+(bytes/8)*4,4);
        memcpy(&c,(const uint8_t*)data+bytes-4,4);
    }
    uint32_t h=(a*0x9e3779b1u)^(b*0x85ebca6bu)^(c*0xc2b2ae35u)^tag;
    h^=h>>16;return h&255;
}
static uint32_t pipeline_hint(const NebulaPipelineDesc *d) {
    uint64_t h=d->vertex^(d->pixel>>17)^((uint64_t)d->state<<13)^d->position_stride^((uint64_t)d->input_count<<23);
    h^=h>>32;h^=h>>16;return (uint32_t)h&255;
}

static uint64_t table_hash(const NebulaFrameTexture* list, uint32_t count) {
    return hash_mix(hash_mix(HASH_SEED, &count, 4), list, sizeof(NebulaFrameTexture) * count);
}
uint32_t render_texture_table_find(const NebulaFrameTexture* list, uint32_t count) {
    const uint32_t slot=registry_hint(list,sizeof(NebulaFrameTexture)*count,count),warm=gWarmTable[slot];
    if(warm && warm<=gTablesCount) {
        const Table *t=&gTables[warm-1];
        if(t->count==count && (!count || !memcmp(t->list,list,sizeof(NebulaFrameTexture)*count)))
            return registry_warm_hit(warm);
    }
    const uint64_t h = table_hash(list, count);
    uint32_t at = 0, id;
    while ((id = dedup_next(&gTableIndex, h, &at)) != 0) {
        const Table* t = &gTables[id - 1];
        if (t->count == count && (count == 0 || memcmp(t->list, list, sizeof(NebulaFrameTexture) * count) == 0))
            return gWarmTable[slot]=id,gDedupHits++,id;
    }
    return 0;
}

static uint64_t material_hash(const float (*rows)[4], uint32_t vertex_rows, uint32_t pixel_rows) {
    uint64_t h = hash_mix(HASH_SEED, &vertex_rows, 4);
    h = hash_mix(h, &pixel_rows, 4);
    return hash_mix(h, rows, sizeof(float[4]) * (vertex_rows + pixel_rows));
}
uint32_t render_material_find(const float (*rows)[4], uint32_t vertex_rows, uint32_t pixel_rows) {
    const size_t bytes=sizeof(float[4])*(vertex_rows+pixel_rows);
    const uint32_t slot=registry_hint(rows,bytes,vertex_rows^(pixel_rows*0x9e3779b1u)),warm=gWarmMaterial[slot];
    if(warm && warm<=gMaterialsCount) {
        const Material *m=&gMaterials[warm-1];
        if(m->vertex_rows==vertex_rows && m->pixel_rows==pixel_rows && (!bytes || !memcmp(m->rows,rows,bytes)))
            return registry_warm_hit(warm);
    }
    const uint64_t h = material_hash(rows, vertex_rows, pixel_rows);
    uint32_t at = 0, id;
    while ((id = dedup_next(&gMaterialIndex, h, &at)) != 0) {
        const Material* m = &gMaterials[id - 1];
        if (m->vertex_rows == vertex_rows && m->pixel_rows == pixel_rows &&
            memcmp(m->rows, rows, sizeof(float[4]) * (vertex_rows + pixel_rows)) == 0)
            return gWarmMaterial[slot]=id,gDedupHits++,id;
    }
    return 0;
}

/* Field by field (the desc has padding at its end; the inputs between their fields none, but compare them the same way). */
static uint64_t pipeline_hash(const NebulaPipelineDesc* d, const NebulaLayoutInput* in) {
    uint64_t h = hash_mix(HASH_SEED, &d->vertex, 8);
    h = hash_mix(h, &d->pixel, 8);
    h = hash_mix(h, &d->state, 4);
    h = hash_mix(h, &d->input_count, 4);
    h = hash_mix(h, &d->position_stride, 4);
    for (uint32_t i = 0; i < d->input_count; i++) {
        h = hash_mix(h, &in[i].semantic, 2);
        h = hash_mix(h, &in[i].stream, 1);
        h = hash_mix(h, &in[i].format, 1);
        h = hash_mix(h, &in[i].offset, 4);
        h = hash_mix(h, &in[i].stride, 4);
    }
    return h;
}
static int same_pipeline(const Pipeline* p, const NebulaPipelineDesc* d, const NebulaLayoutInput* in) {
    if (p->desc.vertex != d->vertex || p->desc.pixel != d->pixel || p->desc.state != d->state ||
        p->desc.input_count != d->input_count || p->desc.position_stride != d->position_stride)
        return 0;
    for (uint32_t i = 0; i < d->input_count; i++) {
        const NebulaLayoutInput *a = &p->inputs[i], *b = &in[i];
        if (a->semantic != b->semantic || a->stream != b->stream || a->format != b->format || a->offset != b->offset ||
            a->stride != b->stride)
            return 0;
    }
    return 1;
}
uint32_t render_pipeline_find(const NebulaPipelineDesc* desc, const NebulaLayoutInput* inputs) {
    const uint32_t slot=pipeline_hint(desc),warm=gWarmPipeline[slot];
    if(warm && warm<=gPipelinesCount && same_pipeline(&gPipelines[warm-1],desc,inputs))
        return registry_warm_hit(warm);
    const uint64_t h = pipeline_hash(desc, inputs);
    uint32_t at = 0, id;
    while ((id = dedup_next(&gPipelineIndex, h, &at)) != 0)
        if (same_pipeline(&gPipelines[id - 1], desc, inputs)) return gWarmPipeline[slot]=id,gDedupHits++,id;
    return 0;
}

uint32_t render_texture_table(void* user, const NebulaFrameTexture* list, uint32_t count) {
    (void)user;
    const uint32_t found = render_texture_table_find(list, count);
    if (found) return found;
    gDedupNew++;
    Table t = {(NebulaFrameTexture*)malloc(sizeof(NebulaFrameTexture) * (count ? count : 1)), count};
    if (count) memcpy(t.list, list, sizeof(NebulaFrameTexture) * count);
    const uint32_t id = gTables_add(&t);
    dedup_put(&gTableIndex, table_hash(list, count), id);
    gWarmTable[registry_hint(list,sizeof(NebulaFrameTexture)*count,count)]=id;
    return id;
}

uint32_t render_pipeline_register(void* user, const NebulaPipelineDesc* desc, const NebulaLayoutInput* inputs) {
    (void)user;
    const uint32_t found = render_pipeline_find(desc, inputs);
    if (found) return found;
    gDedupNew++;
    Pipeline p = {*desc, NULL};
    if (desc->input_count) {
        p.inputs = (NebulaLayoutInput*)malloc(sizeof(NebulaLayoutInput) * desc->input_count);
        memcpy(p.inputs, inputs, sizeof(NebulaLayoutInput) * desc->input_count);
    }
    const uint32_t id = gPipelines_add(&p);
    dedup_put(&gPipelineIndex, pipeline_hash(desc, inputs), id);
    gWarmPipeline[pipeline_hint(desc)]=id;
    return id;
}


uint32_t render_material_register(void* user, const float (*rows)[4], uint32_t vertex_rows, uint32_t pixel_rows) {
    (void)user;
    const uint32_t found = render_material_find(rows, vertex_rows, pixel_rows);
    if (found) return found;
    gDedupNew++;
    Material m = {(float(*)[4])malloc(sizeof(float[4]) * (vertex_rows + pixel_rows + 1)), vertex_rows, pixel_rows};
    if (vertex_rows + pixel_rows) memcpy(m.rows, rows, sizeof(float[4]) * (vertex_rows + pixel_rows));
    const uint32_t id = gMaterials_add(&m);
    dedup_put(&gMaterialIndex, material_hash(rows, vertex_rows, pixel_rows), id);
    gWarmMaterial[registry_hint(rows,sizeof(float[4])*(vertex_rows+pixel_rows),vertex_rows^(pixel_rows*0x9e3779b1u))]=id;
    return id;
}

/* Written sites' own meshes (SiteMeshData::send: Loopdeeswoop's distant water track, ...): the game lets its buffers go
   after registering, so a copy is kept; an item naming one draws as a ring draw over it (draw_item). Ids 1 .. SITE_MESHES,
   below MESH_BASE. Until 2026-11-27 this registered nothing and every such item was dropped ("mesh not registered"). */
#define SITE_MESHES 1024u
typedef struct SiteMesh { uint8_t* vertices; uint32_t* indices; uint32_t vertex_count, stride, index_count; } SiteMesh;
static SiteMesh gSiteMeshes[SITE_MESHES];
static uint32_t gSiteMeshBytes;
int gSiteMeshOff; /* debug: site meshes dropped again */
uint32_t render_mesh_register(void* user, const NebulaFrameMesh* mesh) {
    (void)user;
    if (!mesh || !mesh->stride || !mesh->vertex_bytes || !mesh->vertices) return 0;
    for (uint32_t i = 0; i < SITE_MESHES; i++) {
        SiteMesh* m = &gSiteMeshes[i];
        if (m->vertices) continue;
        m->vertices = (uint8_t*)malloc(mesh->vertex_bytes);
        m->indices = mesh->index_count ? (uint32_t*)malloc(sizeof(uint32_t) * mesh->index_count) : NULL;
        if (!m->vertices || (mesh->index_count && !m->indices)) {
            free(m->vertices), free(m->indices);
            m->vertices = NULL, m->indices = NULL;
            return 0;
        }
        memcpy(m->vertices, mesh->vertices, mesh->vertex_bytes);
        if (mesh->index_count) memcpy(m->indices, mesh->indices, sizeof(uint32_t) * mesh->index_count);
        m->stride = mesh->stride, m->vertex_count = mesh->vertex_bytes / mesh->stride, m->index_count = mesh->index_count;
        gSiteMeshBytes += mesh->vertex_bytes + mesh->index_count * 4;
        return i + 1;
    }
    return 0;
}
void render_mesh_free(void* user, uint32_t mesh) {
    (void)user;
    if (mesh == 0 || mesh > SITE_MESHES) return;
    SiteMesh* m = &gSiteMeshes[mesh - 1];
    if (!m->vertices) return;
    gSiteMeshBytes -= m->vertex_count * m->stride + m->index_count * 4;
    free(m->vertices), free(m->indices);
    memset(m, 0, sizeof(*m));
}
static const SiteMesh* site_mesh(uint32_t id) {
    return !gSiteMeshOff && id && id <= SITE_MESHES && gSiteMeshes[id - 1].vertices ? &gSiteMeshes[id - 1] : NULL;
}

/* ---- models: the game's block stays mapped while registered; each model's meshes take ids from its own run ------ */

typedef struct Model {
    const uint8_t* file; /* NULL: freed */
} Model;
REGISTRY(Model, gModels)
#define MESH_BASE 0x40000000u
#define MESH_RUN 4096u

uint32_t render_model_register(void* user, const void* file, uint32_t* first_mesh) {
    (void)user;
    const NebulaModelHeader* h = (const NebulaModelHeader*)file;
    Model m = {(const uint8_t*)file};
    if (!h || h->magic != NEBULA_MODEL_MAGIC || h->mesh_count > MESH_RUN) {
        smg_log("[render] model not taken (magic %08x, %u meshes)\n", h ? h->magic : 0u, h ? h->mesh_count : 0u);
        m.file = NULL;
    }
    const uint32_t id = gModels_add(&m);
    if (first_mesh) *first_mesh = MESH_BASE + (id - 1) * MESH_RUN;
    return id;
}
void render_model_free(void* user, uint32_t model) {
    (void)user;
    if (model && model <= gModelsCount) gModels[model - 1].file = NULL;
    if (model && gB && gB->meshes_dropped) gB->meshes_dropped(MESH_BASE + (model - 1) * MESH_RUN, MESH_RUN);
}

static const NebulaModelHeader* model_of(uint32_t id) {
    return id && id <= gModelsCount ? (const NebulaModelHeader*)gModels[id - 1].file : NULL;
}

static const NebulaModelMesh* mesh_of(uint32_t id, const uint8_t** file) {
    if (id < MESH_BASE) return NULL;
    const NebulaModelHeader* h = model_of((id - MESH_BASE) / MESH_RUN + 1);
    const uint32_t m = (id - MESH_BASE) % MESH_RUN;
    if (!h || m >= h->mesh_count) return NULL;
    *file = (const uint8_t*)h;
    return (const NebulaModelMesh*)((const uint8_t*)h + h->meshes_at) + m;
}

/* A written shader's program (NEBULA_PROGRAM_SITE | shader << 1, a small number), not a generated program: those are
   named by a 64-bit hash, whose top bit is set as often as not. */
static int is_site(uint64_t id) { return (id & NEBULA_PROGRAM_SITE) != 0 && (id & ~NEBULA_PROGRAM_SITE) < (1ull << 20); }

/* ---- the walk -------------------------------------------------------------------------------------------------- */

typedef float M34[3][4];

/* out = a * b, the last rows taken as 0 0 0 1; out may be a or b. */
static void mul34(const float a[3][4], const float b[3][4], M34 out) {
    M34 r;
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 4; c++) r[i][c] = a[i][0] * b[0][c] + a[i][1] * b[1][c] + a[i][2] * b[2][c] + (c == 3 ? a[i][3] : 0.0f);
    memcpy(out, r, sizeof(r));
}

/* The rows of a list, as Nebula's walk lays them out (draw_walker.cpp, compose.cpp): six per draw matrix of each block
   (three of place, eye from the vertex's space, and three of normal), then an empty light set, then each light set
   (a header row holding its count, four rows a light). */
#define ROWS_PER_MATRIX 6u
#define MAX_LIGHTS 8u
static float (*gRows)[4];
static uint32_t gRowsCap;
static uint32_t *gBlockRows, *gBlockMatrices, *gLightRows, gBlockCap, gLightCap, gEmptyLights;

static void inverse_transpose(const float (*s)[4], float (*d)[4]) {
    const float c00 = s[1][1] * s[2][2] - s[2][1] * s[1][2], c01 = s[1][2] * s[2][0] - s[2][2] * s[1][0], c02 = s[1][0] * s[2][1] - s[1][1] * s[2][0];
    const float c10 = s[2][1] * s[0][2] - s[0][1] * s[2][2], c11 = s[2][2] * s[0][0] - s[0][2] * s[2][0], c12 = s[0][1] * s[2][0] - s[0][0] * s[2][1];
    const float c20 = s[0][1] * s[1][2] - s[1][1] * s[0][2], c21 = s[0][2] * s[1][0] - s[1][2] * s[0][0], c22 = s[0][0] * s[1][1] - s[0][1] * s[1][0];
    const float det = s[0][0] * c00 + s[1][0] * c10 + s[2][0] * c20;
    if (det == 0.0f) return;
    const float k = 1.0f / det;
    d[0][0] = c00 * k, d[0][1] = c01 * k, d[0][2] = c02 * k;
    d[1][0] = c10 * k, d[1][1] = c11 * k, d[1][2] = c12 * k;
    d[2][0] = c20 * k, d[2][1] = c21 * k, d[2][2] = c22 * k;
}

static float col_len(const float (*m)[4], int c) {
    const float v = m[0][c] * m[0][c] + m[1][c] * m[1][c] + m[2][c] * m[2][c];
    return v > 0.0f ? sqrtf(v) : v;
}

static void billboard(float (*m)[4]) {
    const float x = col_len(m, 0), y = col_len(m, 1), z = col_len(m, 2);
    m[0][0] = x, m[0][1] = 0, m[0][2] = 0;
    m[1][0] = 0, m[1][1] = y, m[1][2] = 0;
    m[2][0] = 0, m[2][1] = 0, m[2][2] = z;
}

static void billboard_y(float (*m)[4]) {
    const float x = col_len(m, 0), z = col_len(m, 2);
    float vy = -m[2][1], vz = m[1][1], r = 1.0f / sqrtf(vz * vz + vy * vy);
    if (!isfinite(r)) r = 1.0f, vy = 0.0f, vz = 1.0f;
    m[0][0] = x, m[0][2] = 0;
    m[1][0] = 0, m[1][2] = vy * r * z;
    m[2][0] = 0, m[2][2] = vz * r * z;
}

static int scale_free(const uint32_t* flags, uint32_t j) { return flags && (flags[j >> 5] >> (j & 31u) & 1u); }

static uint32_t block_matrices(const NebulaFrameBlock* b) {
    if (!b->model) return b->joint_count;
    const NebulaModelHeader* h = model_of(b->model);
    return h ? h->draw_matrix_count : 0;
}


#if defined(__PPU__)
static int compose_palette(const NebulaFrameList *l,const NebulaFrameBlock *b,
 const NebulaModelHeader *h,uint32_t d,const float (*view)[4],float (*out)[4]) {
 if(!h)return 0;
 const uint8_t *f=(const uint8_t*)h;
 const NebulaModelDrawMatrix *dm=(const NebulaModelDrawMatrix*)(f+h->draw_matrices_at)+d;
 if(!dm->weighted && (h->flags&NEBULA_MODEL_HAS_BILLBOARD) && dm->index<h->joint_count &&
    ((const NebulaModelJoint*)(f+h->joints_at))[dm->index].billboard)return 0;
 PaletteInput a;memset(&a,0,sizeof(a));a.scale_free=1;
 if(view){memcpy(a.view,view,48);a.apply_view=1;}
 memcpy(a.normal_scale,b->normal_scale,12);
 if(dm->weighted && dm->index<h->envelope_count) {
  const NebulaModelEnvelope *e=(const NebulaModelEnvelope*)(f+h->envelopes_at)+dm->index;
  if(e->mix_count>4)return 0;
  const NebulaModelMix *mix=(const NebulaModelMix*)(f+h->mixes_at);
  const float (*bind)[4]=(const float(*)[4])(f+h->inverse_binds_at);
  a.weighted=1;
  for(uint32_t j=0;j<e->mix_count;j++) {
   const NebulaModelMix *m=&mix[e->first_mix+j];if(!b->joints||m->joint>=b->joint_count)continue;
   uint32_t k=a.mixes++;memcpy(a.joint[k],b->joints+m->joint*3,48);memcpy(a.bind[k],bind+m->joint*3,48);
   a.weight[k]=m->weight;a.scale_free=a.scale_free&&scale_free(b->scale_flags,m->joint);
  }
 } else if(!dm->weighted && b->joints && dm->index<b->joint_count) {
  memcpy(a.joint[0],b->joints+dm->index*3,48);a.scale_free=scale_free(b->scale_flags,dm->index);
 } else {a.joint[0][0]=a.joint[0][5]=a.joint[0][10]=1;}
 return spu_palette_add(&a,(float*)out);
}
#endif

static void compose_block(const NebulaFrameList* l, const NebulaFrameBlock* b, float (*out)[4]) {
    const NebulaModelHeader* h = b->model ? model_of(b->model) : NULL;
    const uint8_t* f = (const uint8_t*)h;
    const uint32_t count = block_matrices(b);
    M34 vb;
    const float(*view)[4] = NULL;
    if (b->camera != NONE32 && b->calc_mode != 1 && !(b->flags & NEBULA_BLOCK_EYE_SPACE) && b->camera < l->camera_count)
        view = l->cameras[b->camera].view;
    if (b->calc_mode == 2) {
        if (view) {
            mul34(view, b->base, vb);
            view = vb;
        } else {
            view = b->base;
        }
    }
    const NebulaModelDrawMatrix* dms = h ? (const NebulaModelDrawMatrix*)(f + h->draw_matrices_at) : NULL;
    for (uint32_t d = 0; d < count; d++) {
        float(*place)[4] = out + ROWS_PER_MATRIX * d;
        float(*normal)[4] = place + 3;
#if defined(__PPU__)
        if (compose_palette(l,b,h,d,view,place)) continue;
#endif
        const int weighted = dms && dms[d].weighted;
        const uint32_t index = dms ? dms[d].index : d;
        M34 src;
        int flag = 1;
        if (weighted && index < h->envelope_count) {
            const NebulaModelEnvelope* e = (const NebulaModelEnvelope*)(f + h->envelopes_at) + index;
            const NebulaModelMix* mixes = (const NebulaModelMix*)(f + h->mixes_at);
            const float(*binds)[4] = (const float(*)[4])(f + h->inverse_binds_at);
            memset(src, 0, sizeof(src));
            for (uint32_t i = 0; i < e->mix_count; i++) {
                const NebulaModelMix* mx = &mixes[e->first_mix + i];
                if (mx->joint >= b->joint_count || !b->joints) continue;
                M34 row;
                mul34(b->joints + 3 * mx->joint, binds + 3 * mx->joint, row);
                for (int r = 0; r < 3; r++)
                    for (int c = 0; c < 4; c++) src[r][c] += row[r][c] * mx->weight;
                flag = flag && scale_free(b->scale_flags, mx->joint);
            }
        } else if (!weighted && b->joints && index < b->joint_count) {
            memcpy(src, b->joints + 3 * index, sizeof(src));
            flag = scale_free(b->scale_flags, index);
        } else {
            memset(src, 0, sizeof(src));
            src[0][0] = src[1][1] = src[2][2] = 1.0f;
        }
        if (view) mul34(view, src, place);
        else memcpy(place, src, sizeof(src));
        memset(normal, 0, sizeof(M34));
        if (flag) {
            for (int r = 0; r < 3; r++) memcpy(normal[r], place[r], 3 * sizeof(float));
        } else {
            inverse_transpose(place, normal);
        }
        if (!weighted && h && (h->flags & NEBULA_MODEL_HAS_BILLBOARD) && index < h->joint_count) {
            const uint8_t kind = ((const NebulaModelJoint*)(f + h->joints_at))[index].billboard;
            if (kind == 1) {
                billboard(place);
                memset(normal, 0, sizeof(M34));
                normal[0][0] = 1.0f / place[0][0], normal[1][1] = 1.0f / place[1][1], normal[2][2] = 1.0f / place[2][2];
            } else if (kind == 2) {
                billboard_y(place);
                inverse_transpose(place, normal);
            }
        }
        const float* ns = b->normal_scale;
        if (ns[0] != 0.0f || ns[1] != 0.0f || ns[2] != 0.0f)
            for (int r = 0; r < 3; r++) normal[r][0] *= ns[0], normal[r][1] *= ns[1], normal[r][2] *= ns[2];
    }
}

static void grow_u32(uint32_t** p, uint32_t* cap, uint32_t n) {
    if (n > *cap) {
        *cap = n * 2;
        *p = (uint32_t*)realloc(*p, sizeof(uint32_t) * *cap);
    }
}

static void list_rows(const NebulaFrameList* l) {
    uint32_t total = 0, blockCap = gBlockCap;
    grow_u32(&gBlockRows, &gBlockCap, l->block_count);
    grow_u32(&gBlockMatrices, &blockCap, l->block_count);
    grow_u32(&gLightRows, &gLightCap, l->light_set_count);
    for (uint32_t b = 0; b < l->block_count; b++) {
        gBlockRows[b] = total;
        gBlockMatrices[b] = block_matrices(&l->blocks[b]);
        total += gBlockMatrices[b] * ROWS_PER_MATRIX;
    }
    gEmptyLights = total++;
    for (uint32_t s = 0; s < l->light_set_count; s++) {
        const uint32_t n = l->light_sets[s].count < MAX_LIGHTS ? l->light_sets[s].count : MAX_LIGHTS;
        gLightRows[s] = total;
        total += 1 + 4 * n;
    }
    if (total + 1 > gRowsCap) {
        gRowsCap = (total + 1) * 2;
        gRows = (float(*)[4])realloc(gRows, sizeof(float[4]) * gRowsCap);
    }
    for (uint32_t b = 0; b < l->block_count; b++) compose_block(l, &l->blocks[b], gRows + gBlockRows[b]);
#if defined(__PPU__)
    spu_palette_flush();
#endif
    for (uint32_t b = 0; b < l->block_count; b++) {
        const uint32_t from = l->blocks[b].normals_from;
        if (from == NONE32 || from >= l->block_count) continue;
        const uint32_t n = gBlockMatrices[b] < gBlockMatrices[from] ? gBlockMatrices[b] : gBlockMatrices[from];
        for (uint32_t m = 0; m < n; m++)
            memcpy(gRows[gBlockRows[b] + m * ROWS_PER_MATRIX + 3], gRows[gBlockRows[from] + m * ROWS_PER_MATRIX + 3], sizeof(M34));
    }
    memset(gRows[gEmptyLights], 0, sizeof(float[4]));
    for (uint32_t s = 0; s < l->light_set_count; s++) {
        const NebulaFrameLightSet* set = &l->light_sets[s];
        const uint32_t n = set->count < MAX_LIGHTS ? set->count : MAX_LIGHTS;
        float* header = gRows[gLightRows[s]];
        header[0] = (float)n, header[1] = header[2] = header[3] = 0.0f;
        if (n) memcpy(gRows[gLightRows[s] + 1], &l->lights[set->first], sizeof(NebulaFrameLight) * n);
    }
}

typedef struct Proj {
    float m[4][4];
    float vx, vy, vw, vh; /* viewport in pixels */
    int scissor[4];
} Proj;

static void projection(const NebulaFrameView* v, Proj* p) {
    const float a = v->terms[0], b = v->terms[1], c = v->terms[2], d = v->terms[3], e = v->terms[4], f = v->terms[5];
    const float far_eps = 1.0f - 1e-7f;
    memset(p->m, 0, sizeof(p->m));
    if (v->orthographic) {
        p->m[0][0] = a; p->m[0][3] = b;
        p->m[1][1] = c; p->m[1][3] = d;
        p->m[2][2] = -e * far_eps; p->m[2][3] = -f * far_eps;
        p->m[3][3] = 1.0f;
    } else {
        p->m[0][0] = a; p->m[0][2] = b;
        p->m[1][1] = c; p->m[1][2] = d;
        p->m[2][2] = -e * far_eps; p->m[2][3] = -f * far_eps;
        p->m[3][2] = -1.0f;
        static float zoom = -1.0f; /* SMG_ZOOM=<k>: a k times wider field of view, to find what is off screen (debugging) */
        if (zoom < 0.0f) zoom = getenv("SMG_ZOOM") ? (float)atof(getenv("SMG_ZOOM")) : 0.0f;
        if (zoom > 0.0f) p->m[0][0] /= zoom, p->m[1][1] /= zoom;
    }
    p->vx = v->viewport[0] / UNITS * (float)gWidth;
    p->vy = v->viewport[1] / UNITS * (float)gHeight;
    p->vw = v->viewport[2] / UNITS * (float)gWidth;
    p->vh = v->viewport[3] / UNITS * (float)gHeight;
    p->scissor[0] = (int)floorf(v->scissor[0] / UNITS * (float)gWidth);
    p->scissor[1] = (int)floorf(v->scissor[1] / UNITS * (float)gHeight);
    p->scissor[2] = (int)ceilf((v->scissor[0] + v->scissor[2]) / UNITS * (float)gWidth);
    p->scissor[3] = (int)ceilf((v->scissor[1] + v->scissor[3]) / UNITS * (float)gHeight);
    if (p->scissor[2] <= p->scissor[0] || p->scissor[3] <= p->scissor[1]) { /* no scissor given: the whole target */
        p->scissor[0] = p->scissor[1] = 0;
        p->scissor[2] = (int)gWidth;
        p->scissor[3] = (int)gHeight;
    }
}

static float rd_f32(const uint8_t* p) {
    float f;
    memcpy(&f, p, 4);
    return f;
}
static uint32_t rd_u32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static float rd_unorm8(uint8_t b) { return b / 255.0f; }

static RVertex *gVerts, *gShaded;
static uint32_t gVertCap, gShadedCap;
static uint32_t gFrame;

static void grow_verts(RVertex** p, uint32_t* cap, uint32_t n) {
    if (n > *cap) {
        *cap = n + n / 4;
        *p = (RVertex*)realloc(*p, sizeof(RVertex) * *cap);
    }
}

/* A vertex's inputs by the pipeline's layout: position from stream 0, each input from its stream at its offset
   (`streams[k]`: where this vertex's record of stream k starts, NULL when the draw has none). */
static void gather_inputs(const uint8_t* const streams[4], const Pipeline* pl, ShIn* in) {
    memset(in, 0, sizeof(*in));
    const uint8_t* v = streams[0];
    in->pos[0] = rd_f32(v), in->pos[1] = rd_f32(v + 4), in->pos[2] = rd_f32(v + 8);
    in->color0[0] = in->color0[1] = in->color0[2] = in->color0[3] = 1.0f;
    for (uint32_t i = 0; i < pl->desc.input_count; i++) {
        const NebulaLayoutInput* li = &pl->inputs[i];
        if (li->stream >= 4 || !streams[li->stream]) continue;
        const uint8_t* a = streams[li->stream] + li->offset;
        if (li->semantic == NEBULA_INPUT_NORMAL && li->format == 0) {
            in->nrm[0] = rd_f32(a), in->nrm[1] = rd_f32(a + 4), in->nrm[2] = rd_f32(a + 8);
        } else if ((li->semantic == NEBULA_INPUT_COLOR0 || li->semantic == NEBULA_INPUT_COLOR1) && li->format == 2) {
            float* c = li->semantic == NEBULA_INPUT_COLOR0 ? in->color0 : in->color1;
            c[0] = rd_unorm8(a[0]), c[1] = rd_unorm8(a[1]), c[2] = rd_unorm8(a[2]), c[3] = rd_unorm8(a[3]);
        } else if (li->semantic >= NEBULA_INPUT_COORD0 && li->semantic < NEBULA_INPUT_COORD0 + 8 && li->format == 1) {
            float* t = in->uv[li->semantic - NEBULA_INPUT_COORD0];
            t[0] = rd_f32(a), t[1] = rd_f32(a + 4);
        }
    }
}

static inline void to_pixels(const Proj* p, const float clip[4], RVertex* out) {
    float iw = clip[3] != 0.0f ? 1.0f / clip[3] : 1.0f;
    out->x = p->vx + (clip[0] * iw * 0.5f + 0.5f) * p->vw;
    out->y = p->vy + (0.5f - clip[1] * iw * 0.5f) * p->vh;
    const float z = 1.0f - clip[2] * iw; /* reversed depth: near 0 here */
    out->z = z < 0.0f ? 0.0f : z > 1.0f ? 1.0f : z; /* depth clamped: the game's skies sit just past far */
    out->w = iw;
}


/* ---- clipping: triangles that cross the near plane (or reach behind the eye) are cut there, in clip space --------
   Inside: w - z >= 0 (reversed depth puts near at z = w) and w >= W_MIN. The far plane is not clipped: depth clamps. */
#define W_MIN 1e-5f
#define VARY_FLOATS (sizeof(RVarying) / sizeof(float))
static RVertex* gClipped;
static uint32_t gClippedCap;

static float plane_dist(const RVertex* v, int plane, int near_too) {
    const float* c = v->v.pos;
    return plane == 0 ? c[3] - W_MIN : near_too ? c[3] - c[2] : 1.0f;
}

static void lerp_vertex(const RVertex* a, const RVertex* b, float t, RVertex* out) {
    const float *fa = (const float*)&a->v, *fb = (const float*)&b->v;
    float* fo = (float*)&out->v;
    for (size_t k = 0; k < VARY_FLOATS; k++) fo[k] = fa[k] + (fb[k] - fa[k]) * t;
}

/* Clip `n` vertices (whole triangles) into gClipped; returns the count, or n with nothing to do (gClipped unused). */
/* The RSX clips the CPU's triangles itself (render_rsx.c sets it: its stream carries clip-space positions, vertex_stream.h):
   no cut on the CPU, and a mesh crossing the near plane still goes indexed (each vertex packed once). Debug: off. */
int gRsxClips, gRsxClipsOff;
static uint32_t clip_triangles(const Proj* p, const RVertex* in, uint32_t n, int near_too, const RVertex** result) {
    if (gRsxClips && !gRsxClipsOff) { *result = in; return n - n % 3; }
    *result = in;
    uint32_t i;
    for (i = 0; i < n; i++)
        if (plane_dist(&in[i], 0, near_too) < 0 || plane_dist(&in[i], 1, near_too) < 0) break;
    if (i == n) return n;
    uint32_t count = 0;
    grow_verts(&gClipped, &gClippedCap, n - n % 3);
    for (uint32_t t = 0; t + 2 < n; t += 3) {
        /* Per triangle: wholly inside both planes, kept as it is (one copy); wholly outside one, dropped; only a
           triangle that crosses a plane is cut (a near particle field no longer sends every triangle the slow way). */
        {
            const float d00 = plane_dist(&in[t], 0, near_too), d01 = plane_dist(&in[t + 1], 0, near_too), d02 = plane_dist(&in[t + 2], 0, near_too);
            const float d10 = plane_dist(&in[t], 1, near_too), d11 = plane_dist(&in[t + 1], 1, near_too), d12 = plane_dist(&in[t + 2], 1, near_too);
            if (d00 >= 0 && d01 >= 0 && d02 >= 0 && d10 >= 0 && d11 >= 0 && d12 >= 0) {
                grow_verts(&gClipped, &gClippedCap, count + 3);
                memcpy(&gClipped[count], in + t, 3 * sizeof(RVertex));
                count += 3;
                continue;
            }
            if ((d00 < 0 && d01 < 0 && d02 < 0) || (d10 < 0 && d11 < 0 && d12 < 0)) continue;
        }
        RVertex poly[2][9];
        int pn = 3, cur = 0;
        memcpy(poly[0], in + t, 3 * sizeof(RVertex));
        for (int plane = 0; plane < 2 && pn >= 3; plane++) {
            const RVertex* src = poly[cur];
            RVertex* dst = poly[cur ^ 1];
            int dn = 0;
            for (int k = 0; k < pn; k++) {
                const RVertex *a = &src[k], *b = &src[(k + 1) % pn];
                const float da = plane_dist(a, plane, near_too), db = plane_dist(b, plane, near_too);
                if (da >= 0) dst[dn++] = *a;
                if ((da >= 0) != (db >= 0)) lerp_vertex(a, b, da / (da - db), &dst[dn++]);
            }
            pn = dn;
            cur ^= 1;
        }
        if (pn < 3) continue;
        grow_verts(&gClipped, &gClippedCap, count + 3 * (uint32_t)(pn - 2));
        for (int k = 0; k < pn; k++) to_pixels(p, poly[cur][k].v.pos, &poly[cur][k]);
        for (int k = 1; k + 1 < pn; k++) {
            gClipped[count++] = poly[cur][0];
            gClipped[count++] = poly[cur][k];
            gClipped[count++] = poly[cur][k + 1];
        }
    }
    *result = gClipped;
    return count;
}

static uint64_t vertex_buffers_bytes(void) {
    return ((uint64_t)gVertCap + gShadedCap + gClippedCap) * sizeof(RVertex) + (uint64_t)gRowsCap * 16;
}

/* A draw's constants: registered (slot) or this list's rows; vertex rows first, then pixel rows. */
static int item_constants(const NebulaFrameList* l, const NebulaFrameItem* it, const float (**vrows)[4], const float (**prows)[4], uint32_t* pcount) {
    static const float kNone[1][4];
    *vrows = *prows = kNone;
    *pcount = 0;
    if (it->constants >= l->constants_count) return 0;
    const NebulaFrameConstants* c = &l->constants[it->constants];
    if (c->slot != NONE32 && c->slot != 0 && c->slot <= gMaterialsCount) {
        const Material* m = &gMaterials[c->slot - 1];
        *vrows = (const float(*)[4])m->rows;
        *prows = (const float(*)[4])m->rows + m->vertex_rows;
        *pcount = m->pixel_rows;
    } else if (c->rows) {
        *vrows = c->rows;
        *prows = c->rows + c->vertex_rows;
        *pcount = c->pixel_rows;
    }
    return 1;
}

static int gProgramLog;
static uint32_t gMeshDraws, gMeshVertices, gRingDraws;
/* Shading by kind (the [perf] line): 0 glyphs, 1 particles, 2 ring vertices, 3 meshes on the CPU, 4 meshes on the RSX. */
enum { KIND_GLYPH, KIND_PARTICLE, KIND_RING, KIND_MESH_CPU, KIND_MESH_GPU, KIND_COUNT };
static uint64_t gKindNs[KIND_COUNT];
static uint32_t gKindDraws[KIND_COUNT], gKindVerts[KIND_COUNT];
static uint64_t gProgRingNs; uint32_t gProgRingVerts; /* ring vertices through a generated vertex program vs the fallback */
/* Bounded per-sampled-frame CPU mesh profile; no allocation or per-draw log I/O. */
typedef struct CpuMeshProfile {
    uint32_t mesh, pipeline, reason, draws, vertices;
    uint64_t ns;
} CpuMeshProfile;
static CpuMeshProfile gCpuProfile[256];
static uint32_t gCpuProfileCount;
static void profile_cpu_mesh(uint32_t mesh, uint32_t pipeline, uint32_t reason, uint32_t vertices, uint64_t ns) {
    if (gFrame % 600) return;
    uint32_t i;
    for (i = 0; i < gCpuProfileCount; ++i)
        if (gCpuProfile[i].mesh == mesh && gCpuProfile[i].pipeline == pipeline && gCpuProfile[i].reason == reason) break;
    if (i == gCpuProfileCount) {
        if (i == 256) return;
        gCpuProfileCount++;
        gCpuProfile[i] = (CpuMeshProfile){mesh, pipeline, reason, 0, 0, 0};
    }
    gCpuProfile[i].draws++;
    gCpuProfile[i].vertices += vertices;
    gCpuProfile[i].ns += ns;
}
static uint64_t gShadeNs, gAssembleNs, gBackendNs; /* this frame's render time by part */
static uint64_t gSetupNs, gShowNs, gWalkStart; /* frame setup (rows), the show (present, overlay, flip) */
/* Why items were not drawn this frame (SMG_STATS, or a shot frame of the software backend). */
enum { DROP_STATE, DROP_NO_MESH, DROP_MATRIX, DROP_SHAPE, DROP_KIND, DROP_TARGET, DROP_COUNT };
static uint32_t gDrops[DROP_COUNT];
const char* volatile gRenderWhere = "not started";
volatile uint32_t gRenderWhereA, gRenderWhereB;
volatile uint32_t gRenderSteps;
RenderStep gRenderHistory[32];
void render_where_history(char* out, unsigned size) {
    const uint32_t end = gRenderSteps;
    unsigned at = 0;
    out[0] = 0;
    for (uint32_t k = end > 32 ? end - 32 : 0; k < end && at + 1 < size; k++) {
        const RenderStep* r = &gRenderHistory[k & 31u];
        const int n = snprintf(out + at, size - at, "%s[%s %u %u]", at ? " " : "", r->what ? r->what : "?", r->a, r->b);
        if (n < 0) break;
        at += (unsigned)n;
    }
}
static int gStatsFrame;
static const char* const kDropNames[DROP_COUNT] = {"bad pipeline/block/view", "mesh not registered", "matrix out of range",
                                                   "too few vertices", "instances/particles/wide", "texture-target pass"};

/* One vertex through the draw's vertex program (or placed as it comes, for written shaders), to pixels. */
#include "written_vs.h"
int gWrittenOff; /* debug menu "Written materials": the old fallback (colour times the first texture) */
uint32_t gWrittenVertices; /* vertices through a written material's vertex stage (the [written] line) */
static void shade_vertex(const ShIn* in, int programmed, const Pipeline* pl, const float (*vrows)[4], const float (*prows)[4],
                         uint32_t pcount, uint32_t matrix_base, uint32_t matrices, const Proj* p, RVertex* out) {
    memset(&out->v, 0, sizeof(out->v));
    if (programmed) {
        sh_vertex(pl->desc.vertex, in, vrows, &out->v);
    } else {
        const uint32_t dm = in->draw_matrix < matrices ? in->draw_matrix : 0;
        const float(*m)[4] = gRows + matrix_base + dm * ROWS_PER_MATRIX;
        float e[3], clip[4];
        for (int r = 0; r < 3; r++) e[r] = m[r][0] * in->pos[0] + m[r][1] * in->pos[1] + m[r][2] * in->pos[2] + m[r][3];
        for (int r = 0; r < 4; r++) clip[r] = p->m[r][0] * e[0] + p->m[r][1] * e[1] + p->m[r][2] * e[2] + p->m[r][3];
        memcpy(out->v.pos, clip, sizeof(clip));
        memcpy(out->v.color, in->color0, sizeof(in->color0));
        out->v.uv[0][0] = in->uv[0][0], out->v.uv[0][1] = in->uv[0][1];
        if (pl->desc.pixel == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE << 1)) {
            memcpy(out->v.color1, in->color1, sizeof(in->color1));
            out->v.uv[0][2] = in->uv[2][0];
            out->v.uv[0][3] = 1.0f;
            out->v.uv[1][0] = in->uv[1][0];
            out->v.uv[1][1] = in->uv[1][1];
            out->v.uv[1][2] = 1.0f;
        }
        /* Written shaders the core knows: NEBULA_SHADER_FLAT_COLOR is its constant colour (rgba). */
        if (is_site(pl->desc.pixel) && (pl->desc.pixel & ~NEBULA_PROGRAM_SITE) >> 1 == NEBULA_SHADER_FLAT_COLOR && pcount > 0)
            memcpy(out->v.color, prows[0], sizeof(float[4]));
        else if (!gWrittenOff && is_site(pl->desc.pixel)) {
            /* Nebula's written materials (written_vs.cpp): their own vertex stage, from the material's rows (the whole
               block comes as the draw's pixel rows), for the RSX's written pixel stage (render_rsx.c). */
            WrittenIn wi;
            memcpy(wi.pos, in->pos, sizeof(wi.pos));
            memcpy(wi.eye, e, sizeof(wi.eye));
            memcpy(wi.nrm, in->nrm, sizeof(wi.nrm));
            float en[3], len = 0.0f;
            for (int r = 0; r < 3; r++) en[r] = m[r + 3][0] * in->nrm[0] + m[r + 3][1] * in->nrm[1] + m[r + 3][2] * in->nrm[2], len += en[r] * en[r];
            len = len > 0.0f ? 1.0f / sqrtf(len) : 0.0f;
            for (int r = 0; r < 3; r++) wi.eye_nrm[r] = en[r] * len;
            memcpy(wi.color0, in->color0, sizeof(wi.color0));
            memcpy(wi.color1, in->color1, sizeof(wi.color1));
            memcpy(wi.uv, in->uv, sizeof(wi.uv));
            WrittenOut wo;
            if (written_vertex((uint32_t)((pl->desc.pixel & ~NEBULA_PROGRAM_SITE) >> 1), &wi, prows, pcount, &wo)) {
                memcpy(out->v.color, wo.color, sizeof(wo.color));
                memcpy(out->v.color1, wo.color1, sizeof(wo.color1));
                memcpy(out->v.uv, wo.uv, sizeof(wo.uv));
                gWrittenVertices++;
                const uint32_t sh = (uint32_t)((pl->desc.pixel & ~NEBULA_PROGRAM_SITE) >> 1);
                static uint64_t sSeen;
                if (sh < 64 && !(sSeen & (1ull << sh))) {
                    /* Each written material's first vertex (its inputs and what its vertex stage made of them). */
                    sSeen |= 1ull << sh;
                    smg_log("[written] shader %u, %u rows: in nrm %.3f %.3f %.3f uv0 %.3f %.3f color0 %.2f %.2f %.2f %.2f -> color %.2f %.2f %.2f %.2f uv0 %.3f %.3f %.3f %.3f uv1 %.3f %.3f %.3f %.3f\n",
                            sh, pcount, in->nrm[0], in->nrm[1], in->nrm[2], in->uv[0][0], in->uv[0][1], in->color0[0], in->color0[1], in->color0[2],
                            in->color0[3], wo.color[0], wo.color[1], wo.color[2], wo.color[3], wo.uv[0][0], wo.uv[0][1], wo.uv[0][2], wo.uv[0][3],
                            wo.uv[1][0], wo.uv[1][1], wo.uv[1][2], wo.uv[1][3]);
                    for (uint32_t r = 0; r < pcount && r < 6; r++)
                        smg_log("[written]   m[%u] %.4g %.4g %.4g %.4g\n", r, prows[r][0], prows[r][1], prows[r][2], prows[r][3]);
                }
            }
        }
    }
    to_pixels(p, out->v.pos, out);
}

/* A mesh's vertex for a backend that transforms it (RGpuMesh.fetch): its inputs by the pipeline's layout, as the CPU's. */
typedef struct GpuFetch {
    const uint8_t* file;
    const NebulaModelMesh* mesh;
    const Pipeline* pl;
    int own_matrix;
    uint32_t usable;
    uint32_t matrix_base;
    int preskin;
} GpuFetch;

static void gpu_fetch(const void* ctx, uint32_t i, float* out) {
    const GpuFetch* f = (const GpuFetch*)ctx;
    const NebulaModelMesh* mesh = f->mesh;
    const uint8_t* streams[4] = {f->file + mesh->positions_at + (size_t)i * 12,
                                 mesh->attributes_at ? f->file + mesh->attributes_at + (size_t)i * 24 : NULL,
                                 f->own_matrix ? f->file + mesh->matrices_at + (size_t)i * 4 : NULL,
                                 mesh->further_at ? f->file + mesh->further_at + (size_t)i * mesh->further_stride : NULL};
    ShIn in;
    gather_inputs(streams, f->pl, &in);
    uint32_t dm = f->own_matrix ? rd_u32(streams[2]) : 0;
    if (!f->preskin && dm >= f->usable) dm = 0;
    memset(out, 0, sizeof(float) * GPU_VERTEX_FLOATS);
    memcpy(out, in.pos, 3 * sizeof(float));
    if (f->preskin) memcpy(out + 3, &dm, sizeof(dm)); /* integer bits: no per-vertex float conversion */
    else out[3] = (float)dm;
    memcpy(out + 4, in.nrm, 3 * sizeof(float));
    memcpy(out + 8, in.color0, 4 * sizeof(float));
    memcpy(out + 12, in.color1, 4 * sizeof(float));
    memcpy(out + 16, in.uv, 6 * sizeof(float)); /* coordinates 0-2 */
}

/* Immutable inputs are cached; matrix selection and pose stay per draw. */
static void gpu_place(const void* ctx, const float* in, float* out) {
    const GpuFetch* f = (const GpuFetch*)ctx;
    uint32_t dm;
    memcpy(&dm, in + 3, sizeof(dm));
    if (dm >= f->usable) dm = 0;
    const float(*m)[4] = gRows + f->matrix_base + dm * ROWS_PER_MATRIX;
    for (int row = 0; row < 3; ++row) {
        out[row] = m[row][0] * in[0] + m[row][1] * in[1] + m[row][2] * in[2] + m[row][3];
        out[row + 4] = m[row + 3][0] * in[4] + m[row + 3][1] * in[5] + m[row + 3][2] * in[6];
    }
    out[3] = out[7] = 0.0f;
    memcpy(out + 8, in + 8, sizeof(float) * (GPU_VERTEX_FLOATS - 8));
}

static void gpu_place_batch(const void* ctx, const float* in, uint32_t count, float* out) {
    for (uint32_t i = 0; i < count; ++i)
        gpu_place(ctx, in + (size_t)i * GPU_VERTEX_FLOATS, out + (size_t)i * GPU_VERTEX_FLOATS);
}

/* Ring draws (the game's immediate vertices) on the RSX: each vertex fetched by the layout and placed by its matrix on the
   PPU (gpu_place: ~20 multiply-adds), the draw's vertex program run by the RSX, as an animated (hybrid) mesh is. The
   CPU's generated vertex programs cost ~1.4 us a vertex; this costs a tenth of that. Indexed draws are expanded to their
   index order (sequential indices on the RSX), so nothing per-frame is cached. */
typedef struct RingFetch {
    GpuFetch g; /* first: gpu_place reads its matrix base and count */
    const uint8_t* base;
    uint32_t stride, ring_count;
    const uint32_t* indices; /* NULL: the vertices in order */
} RingFetch;
static void ring_fetch(const void* ctx, uint32_t i, float* out) {
    const RingFetch* f = (const RingFetch*)ctx;
    uint32_t index = f->indices ? f->indices[i] : i;
    if (index >= f->ring_count) index = 0;
    const uint8_t* v = f->base + (size_t)index * f->stride;
    const uint8_t* streams[4] = {v, v, NULL, v};
    ShIn in;
    gather_inputs(streams, f->g.pl, &in);
    const uint32_t dm = 0;
    memset(out, 0, sizeof(float) * GPU_VERTEX_FLOATS);
    memcpy(out, in.pos, 3 * sizeof(float));
    memcpy(out + 3, &dm, sizeof(dm));
    memcpy(out + 4, in.nrm, 3 * sizeof(float));
    memcpy(out + 8, in.color0, 4 * sizeof(float));
    memcpy(out + 12, in.color1, 4 * sizeof(float));
    memcpy(out + 16, in.uv, 6 * sizeof(float));
}
#define RING_GPU_MAX 24576u /* 6144 until 2026-11-27: site meshes (whole water track sections) are bigger */
uint32_t gSiteMeshDraws, gSiteSkipped;
int gReportScreen; /* debug.c: 2 armed, 1 this frame is reported, 0 off */
int gDepthRangeOff; /* debug: every view's depth 0 to 1 (as before 2026-11-28) */
uint32_t gReportItems, gReportCount;
static int gInSiteMesh;
int gSiteCpuOn; /* debug: site meshes without an RSX vertex program shaded by the PPU (slow) */
uint32_t gWideVertices; /* widened line and point corners placed this report */
static uint16_t gRingSeq[RING_GPU_MAX];
uint32_t gRingGpuDraws, gRingGpuVertices; /* the [perf] line */
int gRawRingOff; /* debug: ring draws' vertices fetched and placed on the PPU again */
int gRingGpuOff; /* debug: ring draws' vertex programs on the CPU again */

#include "hybrid_shaders.h"
int gHybridWorldOff; /* debug: skinned meshes whose programs read world rows back on the CPU */
static int hybrid_ok(uint64_t id) { return hybrid_shader(id) || (!gHybridWorldOff && hybrid_shader_world(id)); }
int render_rsx_written_rows(uint64_t vertex_program); /* render_rsx.c: -1 when the RSX has no vertex program for it */

#ifndef SMG_GPU_OFF
#define SMG_GPU_OFF 0
#endif
int gGpuOff = SMG_GPU_OFF; /* debug (debug.c): the CPU transforms everything */
/* debug (debug.c): the Sun, its glare and the water (the materials that look wrong on the PS3) take the CPU's vertex path, the
   rest stays on the RSX; and the first draws of each are logged (their rows and shaded vertices). */
int gSuspectCpu = 0;
static int suspect_material(uint64_t pixel) {
    return pixel == 0x99265d76e8ece1efull || pixel == 0xd21bc1528a941fb6ull || pixel == 0x3cfbd10ca5507e11ull ||
           pixel == 0xc6c870633469b505ull || pixel == 0x056bbfd4e15b15aeull ||
           /* Peach's castle lake (2026-11-28): the screen-copy bottom, its pattern layers and the shine */
           pixel == 0xfca1149b55822346ull || pixel == 0x791a8f056a059f54ull || pixel == 0x120591cfd7ba9085ull;
}
static uint32_t gGpuDraws;

/* ---- particles (particle_instances.hlsl): ten rows a particle (its matrix now and a game frame ago, coordinate rows,
   words: prm, env, coordinate mode), `verts` vertices each (a quad's two triangles; a crossed shape two quads). Corners
   and coordinates come from the quad tables, which start at the material's params.w and test.w: the same for every
   particle of a draw, so they are worked out once (particle_corners). Each particle's matrices are composed once into
   one 4x4 (projection * draw matrix * the particle's), its colours converted once. */
#define PARTICLE_CHUNK 128u /* two worker SPUs' 64 each (spu_particle_expand) */
#define PARTICLE_MAX_VERTS 48u
typedef struct PartDraw {
    const NebulaFrameList* l;
    const NebulaFrameItem* it;
    const float (*m)[4];
    const Proj* p;
    uint32_t per, verts;
    float pp[PARTICLE_MAX_VERTS][4]; /* each vertex's corner in the particle's plane */
    float st[PARTICLE_MAX_VERTS][2]; /* and its quad coordinates */
} PartDraw;
static PartDraw sPart;

static void particle_corners(PartDraw* d, uint32_t placeFirst, uint32_t coordFirst) {
    const uint32_t verts = d->verts < PARTICLE_MAX_VERTS ? d->verts : PARTICLE_MAX_VERTS;
    for (uint32_t v = 0; v < verts; v++) {
        const uint32_t quad = v / 6u, k6 = v - quad * 6u, corner = k6 < 3u ? k6 : (k6 == 3u ? 0u : k6 - 2u);
        /* quad_place: three planes of nine 50-unit quads. */
        const uint32_t pi = placeFirst + quad * 72u + corner, plane = pi / 36u < 2u ? pi / 36u : 2u, kq = (pi % 36u) / 4u, c4 = pi & 3u;
        const float u = -25.0f * (float)(kq % 3u) + ((c4 == 1u || c4 == 2u) ? 50.0f : 0.0f);
        const float vv = 25.0f * (float)(kq / 3u) - (c4 >= 2u ? 50.0f : 0.0f);
        d->pp[v][0] = plane == 0 ? u : plane == 1 ? u : 0.0f;
        d->pp[v][1] = plane == 0 ? vv : plane == 1 ? 0.0f : vv;
        d->pp[v][2] = plane == 0 ? 0.0f : plane == 1 ? -vv : u;
        d->pp[v][3] = 1.0f;
        /* quad_coord: four quads of one or two repeats each way. */
        const uint32_t ci = coordFirst + corner, sq = (ci / 4u) & 3u, cc = ci & 3u;
        d->st[v][0] = (cc == 1u || cc == 2u) ? (float)((sq & 1u) + 1u) : 0.0f;
        d->st[v][1] = cc >= 2u ? (float)((sq >> 1u) + 1u) : 0.0f;
    }
}

static const RVertex *particle_chunk(const PartDraw* d, uint32_t first, uint32_t count, RVertex* out) {
    const float(*m)[4] = d->m;
    const Proj* p = d->p;
    const uint32_t verts = d->verts < PARTICLE_MAX_VERTS ? d->verts : PARTICLE_MAX_VERTS;
    if(gB && gB->prepared_particles && d->l->items && !gGpuOff) {
        const RVertex *cached=gB->prepared_particles((uint32_t)(d->it-d->l->items)+1,first,count);
        if(cached)return cached;
    }
#if defined(__PPU__)
    _Static_assert(sizeof(RVertex)==228,"particle DMA output prefix");
    _Static_assert(offsetof(ParticleOutput,pos)==offsetof(RVertex,v.pos),"particle varying layout");
    _Static_assert(offsetof(ParticleOutput,lit_light)==offsetof(RVertex,v.lit_light),"particle varying end");
    if(count*verts>=384 && !gGpuOff) {
        ParticleContext context={0};context.verts=verts;
        memcpy(context.matrix,m,48);memcpy(context.projection,p->m,64);
        context.viewport[0]=p->vx;context.viewport[1]=p->vy;context.viewport[2]=p->vw;context.viewport[3]=p->vh;
        for(uint32_t v=0;v<verts;v++){memcpy(context.pp[v],d->pp[v],16);memcpy(context.st[v],d->st[v],8);}
        const float (*src)[4]=d->l->instance_rows+d->it->ring_at+first*d->per;
        const RVertex *packed=(const RVertex*)spu_particle_expand(&context,src,count,d->per,out,sizeof(*out));
        if(packed)return packed; /* in place in the SPUs' packed buffer: no copy */
    }
#endif
    for (uint32_t g = 0; g < count; g++) {
        const float(*r)[4] = d->l->instance_rows + d->it->ring_at + (first + g) * d->per;
        uint32_t words[4];
        memcpy(words, r[9], sizeof(words));
        /* e = m * (r * pp): A = m * r (3x4, r's fourth row 0 0 0 1); clip = p.m * A: C (4x4). */
        float A[3][4], C[4][4];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                A[i][j] = m[i][0] * r[0][j] + m[i][1] * r[1][j] + m[i][2] * r[2][j] + (j == 3 ? m[i][3] : 0.0f);
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                C[i][j] = p->m[i][0] * A[0][j] + p->m[i][1] * A[1][j] + p->m[i][2] * A[2][j] + (j == 3 ? p->m[i][3] : 0.0f);
        /* Bytes to floats by table: the PPU converts an integer through memory (a load-hit-store stall each). */
        static float sUnit[256];
        if (sUnit[255] == 0.0f)
            for (int k = 0; k < 256; k++) sUnit[k] = (float)k * (1.0f / 255.0f);
        float c0[4], c1[4];
        for (int k = 0; k < 4; k++) {
            c0[k] = sUnit[words[0] >> (24 - 8 * k) & 255u];
            c1[k] = sUnit[words[1] >> (24 - 8 * k) & 255u];
        }
        const uint32_t mode = words[2];
        for (uint32_t v = 0; v < verts; v++) {
            // The two triangles repeat corners 0 and 2 of every quad. All
            // position/UV/color inputs are identical: reuse the complete result.
            const uint32_t corner=v%6u;
            if(corner==3u || corner==4u) {
                memcpy(&out[g*verts+v],&out[g*verts+v-(corner==3u?3u:2u)],sizeof(RVertex));
                continue;
            }
            const float* pp = d->pp[v];
            const float* st = d->st[v];
            float uv[2] = {st[0], st[1]}, q = 1.0f;
            if (mode == 1u) {
                uv[0] = r[6][0] * st[0] + r[6][1] * st[1] + r[6][2] + r[6][3];
                uv[1] = r[7][0] * st[0] + r[7][1] * st[1] + r[7][2] + r[7][3];
            } else if (mode == 2u) {
                uv[0] = r[6][0] * pp[0] + r[6][1] * pp[1] + r[6][2] * pp[2] + r[6][3];
                uv[1] = r[7][0] * pp[0] + r[7][1] * pp[1] + r[7][2] * pp[2] + r[7][3];
                q = r[8][0] * pp[0] + r[8][1] * pp[1] + r[8][2] * pp[2] + r[8][3];
            }
            RVertex* o = &out[g * verts + v];
            memset(&o->v, 0, sizeof(o->v));
            /* The clip position in registers, stored once: to_pixels reads it from here, not back from the vertex. */
            const float clip[4] = {C[0][0] * pp[0] + C[0][1] * pp[1] + C[0][2] * pp[2] + C[0][3],
                                   C[1][0] * pp[0] + C[1][1] * pp[1] + C[1][2] * pp[2] + C[1][3],
                                   C[2][0] * pp[0] + C[2][1] * pp[1] + C[2][2] * pp[2] + C[2][3],
                                   C[3][0] * pp[0] + C[3][1] * pp[1] + C[3][2] * pp[2] + C[3][3]};
            to_pixels(p, clip, o);
            o->v.pos[0] = clip[0], o->v.pos[1] = clip[1], o->v.pos[2] = clip[2], o->v.pos[3] = clip[3];
            memcpy(o->v.color, c0, sizeof(c0));
            memcpy(o->v.color1, c1, sizeof(c1));
            o->v.uv[0][0] = uv[0], o->v.uv[0][1] = uv[1], o->v.uv[0][2] = q, o->v.uv[0][3] = 1.0f;
            o->v.uv[1][0] = st[0], o->v.uv[1][1] = st[1], o->v.uv[1][2] = 1.0f;
        }
    }
    return out;
}


static void prepare_particle_item(const NebulaFrameList *l,const NebulaFrameItem *it) {
 if(gGpuOff||!gB->prepare_particles||!it->pipeline||it->pipeline>gPipelinesCount||
    it->block>=l->block_count||it->view>=l->view_count||!(it->flags&NEBULA_ITEM_INSTANCES)||
    (it->flags&NEBULA_ITEM_WIDE))return;
 const Pipeline *pl=&gPipelines[it->pipeline-1];
 if(pl->desc.vertex!=(NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_PARTICLE_INSTANCES<<1)||
    (pl->desc.state>>15&3u)==NEBULA_CULL_ALL||it->matrix>=gBlockMatrices[it->block])return;
 int ortho=l->views[it->view].orthographic;
 if((ortho&&gDbg.hide_2d)||(!ortho&&gDbg.hide_3d))return;
 uint32_t per=it->mesh?it->mesh:10u,count=it->ring_count,verts=it->count?it->count:6u;
 const float (*vr)[4],(*pr)[4];uint32_t pc;item_constants(l,it,&vr,&pr,&pc);
 if(!l->instance_rows||per<10||!count||count>64||!verts||verts>48||verts%3||
    (uint64_t)it->ring_at+(uint64_t)count*per>l->instance_row_count||
    (pc<23&&pr-vr<23))return;
 const float (*mat)[4]=pc>=23?pr:vr;Proj projectionRows;projection(&l->views[it->view],&projectionRows);
 PartDraw draw={0};draw.verts=verts;particle_corners(&draw,(uint32_t)mat[21][3],(uint32_t)mat[22][3]);
 ParticleContext context={0};context.verts=verts;
 memcpy(context.matrix,gRows+gBlockRows[it->block]+it->matrix*ROWS_PER_MATRIX,48);
 memcpy(context.projection,projectionRows.m,64);
 context.viewport[0]=projectionRows.vx;context.viewport[1]=projectionRows.vy;context.viewport[2]=projectionRows.vw;context.viewport[3]=projectionRows.vh;
 for(uint32_t v=0;v<verts;v++){memcpy(context.pp[v],draw.pp[v],16);memcpy(context.st[v],draw.st[v],8);}
 gB->prepare_particles((uint32_t)(it-l->items)+1,&context,l->instance_rows+it->ring_at,count,per);
}

static void prepare_item(const NebulaFrameList *l,const NebulaFrameItem *it) {
 if(it->flags&NEBULA_ITEM_INSTANCES){prepare_particle_item(l,it);return;}
 if(gGpuOff || !gB->prepare_gpu || !gB->gpu_ready || !it->pipeline || it->pipeline>gPipelinesCount ||
    it->block>=l->block_count || it->view>=l->view_count ||
    (it->flags&(NEBULA_ITEM_RING|NEBULA_ITEM_INSTANCES|NEBULA_ITEM_ONE_MATRIX|NEBULA_ITEM_PARTICLE|NEBULA_ITEM_WIDE)))return;
 const Pipeline *pl=&gPipelines[it->pipeline-1];
 const uint64_t flatId=NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR<<1;
 const int flatSite=pl->desc.vertex==flatId && pl->desc.pixel==flatId;
 if((pl->desc.state>>15&3u)==NEBULA_CULL_ALL || (!flatSite && !hybrid_ok(pl->desc.vertex)))return;
 int ortho=l->views[it->view].orthographic;
 if((ortho&&gDbg.hide_2d)||(!ortho&&gDbg.hide_3d))return;
 const uint8_t *file=NULL;const NebulaModelMesh *m=mesh_of(it->mesh,&file);
 if(!m || m->single_matrix!=NEBULA_MODEL_NONE || !m->vertex_count || m->vertex_count>2048 ||
    m->index_count<3 || !m->positions_at || !m->indices_at)return;
 uint32_t usable=gBlockMatrices[it->block];if(!usable||usable>256)return;
 const float (*vr)[4],(*pr)[4];uint32_t pc;item_constants(l,it,&vr,&pr,&pc);
 if(pr<vr || pr-vr>12 || (!flatSite && is_site(pl->desc.pixel)) || !gB->gpu_ready(pl->desc.vertex,flatSite?0:pl->desc.pixel))return;
 GpuFetch fetch={0};fetch.file=file;fetch.mesh=m;fetch.pl=pl;fetch.own_matrix=m->matrices_at!=0;
 fetch.usable=usable;fetch.matrix_base=gBlockRows[it->block];fetch.preskin=1;
 RGpuMesh g={0};g.prepare_id=(uint32_t)(it-l->items)+1;g.key=it->mesh;g.pipeline=it->pipeline;
 g.vertex_program=pl->desc.vertex;g.vertex_count=m->vertex_count;g.indices=file+m->indices_at;
 g.index_count=m->index_count-m->index_count%3;g.index_bytes=m->index_bytes==4?4:2;
 g.fetch=gpu_fetch;g.ctx=&fetch;g.dynamic=1;g.pose_rows=(const float(*)[4])(gRows+fetch.matrix_base);g.pose_matrices=usable;
 gB->prepare_gpu(&g);
}

/* Particle corner positions already contain the current game pose. Only wide
   point/line expansion remains unsupported; ordinary particle triangles/stripes
   use the written particle material and the normal ring geometry path. */
int gWideOff; /* debug: widened lines and points dropped again (as before 2026-11-27) */
static int item_drawable(const NebulaFrameItem *it) {
    if (it->flags & NEBULA_ITEM_WIDE) return !gWideOff && (it->flags & NEBULA_ITEM_RING);
    if (!(it->flags & NEBULA_ITEM_PARTICLE)) return 1;
    return (it->flags & NEBULA_ITEM_RING) && it->pipeline && it->pipeline <= gPipelinesCount &&
        gPipelines[it->pipeline-1].desc.vertex == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE << 1) &&
        gPipelines[it->pipeline-1].desc.pixel == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE << 1);
}

/* Off-screen meshes skipped before any work (the PC renderer's RenderCore::item_culled): a rigid scene mesh whose bounds,
   placed by its matrix (eye space, as compose_block leaves it), lie wholly outside one of the view's four side planes.
   Skinned meshes, sites, 2D, masks (no colour write, stencil) and NEBULA_ITEM_NO_CULL are always drawn. */
int gCullOff;                 /* debug: draw everything */
uint32_t gCulled, gCullTested; /* this frame's */
static int item_culled(const NebulaFrameList* l, const NebulaFramePass* pass, const NebulaFrameItem* it) {
    if (gCullOff || (it->flags & (NEBULA_ITEM_NO_CULL | NEBULA_ITEM_RING | NEBULA_ITEM_INSTANCES | NEBULA_ITEM_PARTICLE)) ||
        pass->layer != NEBULA_LAYER_SCENE || pass->target != 0)
        return 0;
    if (!it->pipeline || it->pipeline > gPipelinesCount || it->block >= l->block_count || it->view >= l->view_count) return 0;
    const uint32_t state = gPipelines[it->pipeline - 1].desc.state;
    if (!(state & NEBULA_STATE_COLOR_WRITE) || (state >> 20 & 3u)) return 0;
    const NebulaFrameView* v = &l->views[it->view];
    if (v->orthographic) return 0;
    const uint8_t* file = NULL;
    const NebulaModelMesh* mesh = mesh_of(it->mesh, &file);
    if (!mesh) return 0;
    if (!(it->flags & NEBULA_ITEM_ONE_MATRIX) && mesh->single_matrix == NEBULA_MODEL_NONE) return 0;
    if (it->matrix >= gBlockMatrices[it->block]) return 0;
    gCullTested++;
    const float(*place)[4] = gRows + gBlockRows[it->block] + it->matrix * ROWS_PER_MATRIX;
    float centre[3], radius = 0.0f;
    for (int r = 0; r < 3; r++) {
        float extent = 0.0f, value = place[r][3];
        for (int c = 0; c < 3; c++) {
            value += place[r][c] * (mesh->min[c] + mesh->max[c]) * 0.5f;
            extent += fabsf(place[r][c]) * (mesh->max[c] - mesh->min[c]) * 0.5f;
        }
        centre[r] = value;
        radius += extent * extent;
    }
    radius = sqrtf(radius);
    if (!(radius < 1e30f) || !(fabsf(centre[0]) + fabsf(centre[1]) + fabsf(centre[2]) < 1e30f)) return 0;
    const float a = v->terms[0], b = v->terms[1], c = v->terms[2], d = v->terms[3];
    const float xs = fabsf(a) * 0.01f + 0.01f, ys = fabsf(c) * 0.01f + 0.01f;
#define OUTSIDE(nx, ny, nz) ((nx) * centre[0] + (ny) * centre[1] + (nz) * centre[2] < -radius * sqrtf((nx) * (nx) + (ny) * (ny) + (nz) * (nz)))
    const int out = OUTSIDE(a, 0.0f, b - 1.0f - xs) || OUTSIDE(-a, 0.0f, -b - 1.0f - xs) ||
                    OUTSIDE(0.0f, c, d - 1.0f - ys) || OUTSIDE(0.0f, -c, -d - 1.0f - ys);
#undef OUTSIDE
    if (out) gCulled++;
    return out;
}

static void bind_cpu_shader_rows(ShRows *rows,uint32_t matrix_base,uint32_t light_base,const Proj *p) {
    memset(rows,0,sizeof(*rows));rows->rows=(const float(*)[4])gRows;
    rows->matrix_base=rows->world_base=matrix_base;rows->light_base=light_base;
    memcpy(rows->projection,p->m,sizeof(p->m));sh_bind(rows);
}

/* SMG_DUMPP=<pixel program id, hex> (harness), and the suspect materials (always): a few draws' rows, maps and vertices. */
static void dump_draw(const RDraw* dp, const Pipeline* pl, const float (*vrows)[4], const float (*prows)[4]) {
    const RDraw d = *dp;
    const uint32_t vrowCount = prows >= vrows ? (uint32_t)(prows - vrows) : 0;
        static uint64_t sDumpId; static int sDumpInit, sDumped;
        if (!sDumpInit) { sDumpInit = 1; const char* e = getenv("SMG_DUMPP"); sDumpId = e ? strtoull(e, NULL, 16) : 0; }
        static uint64_t sSeen[8]; static uint32_t sSeenCount[8];
        int log = sDumpId && d.pixel_program == sDumpId && sDumped < 4 && gFrame >= 1500;
        if (log) sDumped++;
        if (!log && suspect_material(d.pixel_program)) {
            /* Each suspect material's first two draws (CPU or RSX path), and two more every 3600 frames. */
            uint32_t k = 0;
            while (k < 8 && sSeen[k] && sSeen[k] != d.pixel_program) k++;
            if (k < 8) {
                if (!sSeen[k]) sSeen[k] = d.pixel_program;
                static uint32_t sReset;
                if (gFrame / 3600 != sReset) sReset = gFrame / 3600, memset(sSeenCount, 0, sizeof(sSeenCount));
                if (sSeenCount[k] < 2) sSeenCount[k]++, log = 1;
            }
        }
        if (log) {
            smg_log("[dump] path %s, item rows: vertex %u\n", d.gpu ? "RSX" : "CPU", vrowCount);
            for (uint32_t k = 0; k < pl->desc.input_count; k++)
                smg_log("[dump]  input %u: semantic %u stream %u offset %u format %u\n", k, pl->inputs[k].semantic, pl->inputs[k].stream,
                        pl->inputs[k].offset, pl->inputs[k].format);
            if (d.vertices && d.vertex_count) {
                float lo = 1e30f, hi = -1e30f;
                for (uint32_t i = 0; i < d.vertex_count; i++) {
                    const float a = d.vertices[i].v.color[3];
                    lo = a < lo ? a : lo, hi = a > hi ? a : hi;
                }
                smg_log("[dump]  shaded colour alpha %.3f..%.3f over %u vertices\n", lo, hi, d.vertex_count);
            }
            for (uint32_t r = 0; r < vrowCount && r < 12; r++)
                smg_log("[dump]  vrow[%u] %g %g %g %g\n", r, vrows[r][0], vrows[r][1], vrows[r][2], vrows[r][3]);
            smg_log("[dump] p%016llx v%016llx frame %u: %u verts, %u maps, %u rows, blend %u/%u/%u depth %u/%u/%u\n",
                    (unsigned long long)d.pixel_program, (unsigned long long)pl->desc.vertex, gFrame, d.vertex_count, d.map_count,
                    d.pixel_row_count, d.blend.op, d.blend.src, d.blend.dst, d.depth_test, d.depth_func, d.depth_write);
            for (uint32_t k = 0; k < d.map_count; k++) {
                const RMap* mp = &d.maps[k];
                const RTexture* t = mp->texture;
                smg_log("[dump]  map %u: %s %ux%u fmt %u wrap %u/%u rgba %s\n", k, t ? "tex" : "NULL(white)", t ? t->width : 0,
                        t ? t->height : 0, t ? t->source_format : 0, mp->wrap_s, mp->wrap_t, t && t->rgba ? "yes" : "no");
                if (t && t->rgba)
                    for (uint32_t s = 0; s < 4; s++) {
                        const uint32_t x = t->width * s / 4, y = t->height * s / 4;
                        const uint8_t* p = t->rgba + ((size_t)y * t->width + x) * 4;
                        smg_log("[dump]   (%u,%u) = %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]);
                    }
            }
            for (uint32_t k = 0; k < d.pixel_row_count; k++)
                smg_log("[dump]  m[%u] %g %g %g %g\n", k, d.pixel_rows[k][0], d.pixel_rows[k][1], d.pixel_rows[k][2], d.pixel_rows[k][3]);
            if (d.gpu) {
                /* every row a texgen of the eye position can use: the projection (0-3), the view (4-5), the material's
                   (6-17) and the draw matrix (18-20) */
                for (uint32_t r = 0; r < 21 && r < d.gpu->row_count; r++)
                    smg_log("[dump]  rc[%u] %g %g %g %g\n", r, d.gpu->rows[r][0], d.gpu->rows[r][1], d.gpu->rows[r][2], d.gpu->rows[r][3]);
                for (uint32_t i = 0; i < d.gpu->vertex_count && i < 4; i++) {
                    float in[GPU_VERTEX_FLOATS];
                    d.gpu->fetch(d.gpu->ctx, i, in);
                    char line[512]; int at = snprintf(line, sizeof(line), "[dump]  in%u", i);
                    for (int f = 0; f < GPU_VERTEX_FLOATS && at < 480; f++) at += snprintf(line + at, sizeof(line) - at, " %.3f", in[f]);
                    smg_log("%s\n", line);
                }
            }
            for (uint32_t i = 0; d.vertices && i < d.vertex_count && i < 4; i++) {
                const RVarying* q = &d.vertices[i].v;
                smg_log("[dump]  v%u xyz %.1f %.1f %.4f col %.3f %.3f %.3f %.3f uv0 %.4f %.4f uv1 %.4f %.4f\n", i, d.vertices[i].x,
                        d.vertices[i].y, d.vertices[i].z, q->color[0], q->color[1], q->color[2], q->color[3], q->uv[0][0], q->uv[0][1],
                        q->uv[1][0], q->uv[1][1]);
            }
        }
    }

static void draw_item(const NebulaFrameList* l, const NebulaFrameItem* it) {
    RENDER_AT("core: item (index, flags)", (uint32_t)(it - l->items), it->flags);
    if (!(it->flags & (NEBULA_ITEM_RING | NEBULA_ITEM_INSTANCES)) && it->mesh < MESH_BASE) {
        const SiteMesh* sm = site_mesh(it->mesh);
        if (sm) {
            /* A site's own mesh: drawn as a ring draw over its kept vertices and indices. */
            NebulaFrameList sl = *l;
            NebulaFrameItem si = *it;
            sl.ring_vertices = sm->vertices;
            sl.ring_indices = sm->indices;
            si.ring_at = 0;
            si.ring_count = sm->vertex_count;
            si.mesh = sm->stride;
            si.first = sm->indices && it->first < sm->index_count ? it->first : 0;
            si.count = it->count && si.first + it->count <= sm->index_count ? it->count : sm->index_count - si.first;
            si.flags = it->flags | NEBULA_ITEM_RING | (sm->indices ? NEBULA_ITEM_INDEXED : 0);
            if (!sm->indices) si.count = sm->vertex_count;
            gSiteMeshDraws++;
            gInSiteMesh = 1;
            draw_item(&sl, &si);
            gInSiteMesh = 0;
            return;
        }
    }
    const int ring = (it->flags & NEBULA_ITEM_RING) != 0;
    if (it->pipeline == 0 || it->pipeline > gPipelinesCount || it->block >= l->block_count || it->view >= l->view_count) {
        gDrops[DROP_STATE]++;
        return;
    }
    const Pipeline* pl = &gPipelines[it->pipeline - 1];
    const uint32_t state = pl->desc.state;
    if ((state >> 15 & 3u) == NEBULA_CULL_ALL) return;

    /* Instanced glyphs (CharWriter's runs): the font material's vertex stage, done here. Other instances: not yet. */
    const int glyphs = (it->flags & NEBULA_ITEM_INSTANCES) != 0 &&
                       pl->desc.vertex == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_GLYPH_INSTANCES << 1);
    /* Instanced particles: particle_instances.hlsl, done here too. */
    const int particles = (it->flags & NEBULA_ITEM_INSTANCES) != 0 &&
                          pl->desc.vertex == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE_INSTANCES << 1);
    if ((it->flags & NEBULA_ITEM_INSTANCES) && !glyphs && !particles) {
        gDrops[DROP_KIND]++;
        return;
    }
    const uint8_t* file = NULL;
    const NebulaModelMesh* mesh = ring || glyphs || particles ? NULL : mesh_of(it->mesh, &file);
    if (!ring && !glyphs && !particles && !mesh) {
        gDrops[DROP_NO_MESH]++;
        return;
    }
    const int rigid = ring || glyphs || particles || (it->flags & NEBULA_ITEM_ONE_MATRIX) || mesh->single_matrix != NEBULA_MODEL_NONE;
    const uint32_t matrices = gBlockMatrices[it->block];
    if (rigid && it->matrix >= matrices) {
        gDrops[DROP_MATRIX]++;
        return;
    }
    const uint32_t matrix_base = gBlockRows[it->block] + (rigid ? it->matrix * ROWS_PER_MATRIX : 0);
    const uint32_t usable = rigid ? 1 : matrices;
    const uint32_t light_base = it->light_set != NONE32 && it->light_set < l->light_set_count ? gLightRows[it->light_set] : gEmptyLights;

    Proj p;
    {
        /* A view's projection once a frame (and target size): items share a handful of views. */
        static Proj sProj[64];
        static uint32_t sProjFrame[64], sProjW[64], sProjH[64];
        static const NebulaFrameView* sProjView[64];
        const uint32_t vi = it->view & 63u;
        if (sProjFrame[vi] != gFrame || sProjW[vi] != gWidth || sProjH[vi] != gHeight || sProjView[vi] != &l->views[it->view]) {
            projection(&l->views[it->view], &sProj[vi]);
            sProjFrame[vi] = gFrame, sProjW[vi] = gWidth, sProjH[vi] = gHeight, sProjView[vi] = &l->views[it->view];
        }
        p = sProj[vi];
    }
    const float(*vrows)[4], (*prows)[4];
    uint32_t pcount;
    item_constants(l, it, &vrows, &prows, &pcount);
    ShRows rows; /* initialized only if this draw actually invokes a CPU program */
    const int programmed = !is_site(pl->desc.vertex) && sh_has_vertex(pl->desc.vertex);

    uint32_t n;
    const uint64_t tShade = smg_now_ns();
    const uint8_t* meshIdx = NULL; /* a mesh's indices: its triangles are put together a chunk at a time, below */
    uint32_t meshIdxBytes = 0, meshVc = 0;
    int meshNear = 0; /* a vertex behind the near plane: the triangles are cut on the CPU */
    const RGpuMesh* gpuMesh = NULL; /* set: the backend transforms the mesh */
    int particleLazy = 0;           /* set: particles, expanded a chunk at a time below */
    if (glyphs) {
        /* glyph_instances.hlsl: three rows a glyph (box, sheet coordinates, corner colours), six vertices (corners 0 1 2
           and 0 2 3: top left, top right, bottom right, bottom left) in the draw matrix's plane z = 0. */
        const uint32_t per = it->mesh ? it->mesh : 3u, count = it->ring_count;
        if (!l->instance_rows || per < 3 || (uint64_t)it->ring_at + (uint64_t)count * per > l->instance_row_count || count == 0) {
            gDrops[DROP_SHAPE]++;
            return;
        }
        n = count * 6;
        grow_verts(&gVerts, &gVertCap, n);
        const float(*m)[4] = gRows + matrix_base;
        static const uint8_t kCorner[6] = {0, 1, 2, 0, 2, 3};
        for (uint32_t g = 0; g < count; g++) {
            const float* box = l->instance_rows[it->ring_at + g * per];
            const float* st = l->instance_rows[it->ring_at + g * per + 1];
            const float* words = l->instance_rows[it->ring_at + g * per + 2];
            for (int k = 0; k < 6; k++) {
                const int corner = kCorner[k], right = corner == 1 || corner == 2, bottom = corner >= 2;
                RVertex* o = &gVerts[g * 6 + k];
                memset(&o->v, 0, sizeof(o->v));
                const float x = right ? box[2] : box[0], y = bottom ? box[3] : box[1];
                float e[3], clip[4];
                for (int r = 0; r < 3; r++) e[r] = m[r][0] * x + m[r][1] * y + m[r][3];
                for (int r = 0; r < 4; r++) clip[r] = p.m[r][0] * e[0] + p.m[r][1] * e[1] + p.m[r][2] * e[2] + p.m[r][3];
                memcpy(o->v.pos, clip, sizeof(clip));
                uint32_t word;
                memcpy(&word, &words[corner], 4);
                o->v.color[0] = (word >> 24 & 255u) / 255.0f, o->v.color[1] = (word >> 16 & 255u) / 255.0f;
                o->v.color[2] = (word >> 8 & 255u) / 255.0f, o->v.color[3] = (word & 255u) / 255.0f;
                o->v.uv[0][0] = right ? st[2] : st[0], o->v.uv[0][1] = bottom ? st[3] : st[1], o->v.uv[0][2] = 1.0f;
                to_pixels(&p, o->v.pos, o);
            }
        }
        gRingDraws++;
    } else if (particles) {
        /* particle_instances.hlsl: ten rows a particle (its matrix now and a game frame ago, coordinate rows, words: prm,
           env, coordinate mode), `count` vertices each (a quad's two triangles; a crossed shape two quads). Corners and
           their coordinates from the quad tables, which start at the material's params.w and test.w. The material
           (particle.hlsl's MaterialConstants) is the draw's rows: params row 21, test row 22. */
        const float(*mat)[4] = pcount >= 23 ? prows : vrows;
        const uint32_t per = it->mesh ? it->mesh : 10u, count = it->ring_count, verts = it->count ? it->count : 6u;
        if (!l->instance_rows || per < 10 || (uint64_t)it->ring_at + (uint64_t)count * per > l->instance_row_count || count == 0 ||
            (pcount < 23 && prows - vrows < 23) || verts > PARTICLE_MAX_VERTS || verts % 3u != 0) {
            gDrops[DROP_SHAPE]++;
            return;
        }
        n = count * verts;
        /* Expanded a few at a time where the triangles are drawn (particle_chunk): the vertices stay in the cache. */
        sPart.l = l, sPart.it = it, sPart.m = gRows + matrix_base, sPart.p = &p, sPart.per = per, sPart.verts = verts;
        particle_corners(&sPart, (uint32_t)mat[21][3], (uint32_t)mat[22][3]);
        particleLazy = 1;
        gRingDraws++;
    } else if (ring) {
        const uint32_t stride = it->mesh; /* a ring vertex's bytes */
        const uint8_t* base = (const uint8_t*)l->ring_vertices + it->ring_at;
        n = (it->flags & NEBULA_ITEM_INDEXED) ? it->count : it->count ? it->count : it->ring_count;
        if (stride < 12 || n < 3) {
            gDrops[DROP_SHAPE]++;
            return;
        }
        const uint32_t ringLight = 1 + 4 * (uint32_t)gRows[light_base][0];
        const uint32_t ringVrows = prows >= vrows ? (uint32_t)(prows - vrows) : 0;
        const uint64_t ringFp = is_site(pl->desc.pixel) ? 0 : pl->desc.pixel;
        /* A written material with an RSX vertex program: the same route, its rows from rc[24]. */
        const int ringWrittenRows = is_site(pl->desc.vertex) && pl->desc.vertex == pl->desc.pixel ? render_rsx_written_rows(pl->desc.vertex) : -1;
        const int ringWritten = ringWrittenRows >= 0 && pcount >= (uint32_t)ringWrittenRows && 24 + pcount + ringLight <= GPU_ROWS;
        if (!gRingGpuOff && !gGpuOff && ((programmed && ringFp) || ringWritten) && gB->gpu_ready && n % 3 == 0 && n <= RING_GPU_MAX &&
            !(it->flags & (NEBULA_ITEM_WIDE | NEBULA_ITEM_SPREAD_LINES | NEBULA_ITEM_SPREAD_POINTS | NEBULA_ITEM_PARTICLE)) &&
            ringVrows <= 12 && 24 + ringLight <= GPU_ROWS && gB->gpu_ready(pl->desc.vertex, ringWritten ? 0 : ringFp)) {
            const uint32_t ringLightAt = ringWritten ? 24 + pcount : 24;
            static float sRows[GPU_ROWS][4];
            memcpy(sRows[0], p.m, sizeof(p.m));
            sRows[4][0] = p.vw / (float)gWidth, sRows[4][1] = p.vh / (float)gHeight;
            sRows[4][2] = (2.0f * p.vx + p.vw) / (float)gWidth - 1.0f, sRows[4][3] = 1.0f - (2.0f * p.vy + p.vh) / (float)gHeight;
            sRows[5][0] = (float)ringLightAt, sRows[5][1] = sRows[5][2] = sRows[5][3] = 0.0f;
            memset(sRows[6], 0, sizeof(float[4]) * 12);
            if (ringVrows) memcpy(sRows[6], vrows, sizeof(float[4]) * ringVrows);
            const int rawRing = !gRawRingOff;
            if (rawRing) {
                memcpy(sRows[18], gRows[matrix_base], sizeof(float[4]) * 6); /* the RSX places it: the draw's own matrix */
            } else {
                memset(sRows[18], 0, sizeof(float[4]) * 6);
                for (int row = 0; row < 3; ++row) sRows[18 + row][row] = sRows[21 + row][row] = 1.0f; /* placed by gpu_place */
            }
            if (ringWritten) memcpy(sRows[24], prows, sizeof(float[4]) * pcount);
            memcpy(sRows[ringLightAt], gRows[light_base], sizeof(float[4]) * ringLight);
            if (!gRingSeq[1]) for (uint32_t k = 0; k < RING_GPU_MAX; k++) gRingSeq[k] = (uint16_t)k;
            static RingFetch sRf;
            sRf.g.file = NULL, sRf.g.mesh = NULL, sRf.g.pl = pl, sRf.g.own_matrix = 0, sRf.g.usable = 1;
            sRf.g.matrix_base = matrix_base, sRf.g.preskin = 1;
            sRf.base = base, sRf.stride = stride, sRf.ring_count = it->ring_count;
            sRf.indices = (it->flags & NEBULA_ITEM_INDEXED) ? l->ring_indices + it->first : NULL;
            static RGpuMesh sRg;
            memset(&sRg, 0, sizeof(sRg));
            sRg.prepare_id = 0; /* never one the SPU prepared */
            sRg.key = 0x7E000000u | n; /* the cached copy holds only the sequential indices for n vertices */
            sRg.pipeline = it->pipeline;
            sRg.vertex_program = pl->desc.vertex;
            sRg.vertex_count = n;
            sRg.indices = (const uint8_t*)gRingSeq;
            sRg.index_count = n;
            sRg.index_bytes = 2;
            sRg.fetch = ring_fetch;
            sRg.ctx = &sRf;
            sRg.rows = (const float(*)[4])sRows;
            sRg.row_count = ringLightAt + ringLight;
            sRg.pose_rows = (const float(*)[4])(gRows + matrix_base);
            sRg.pose_matrices = 0; /* no SPU skinning: placed here */
            sRg.dynamic = 1;
            sRg.ring = 1;
            sRg.place = gpu_place;
            sRg.place_batch = gpu_place_batch;
            if (rawRing) {
                sRg.raw = base, sRg.raw_stride = stride, sRg.raw_count = it->ring_count;
                sRg.raw_inputs = pl->inputs, sRg.raw_input_count = pl->desc.input_count;
                sRg.raw_indices = sRf.indices;
            }
            gpuMesh = &sRg;
            gRingGpuDraws++, gRingGpuVertices += n;
        } else {
        if (gInSiteMesh && !gSiteCpuOn) {
            /* A site mesh the RSX can't run (fur, ...): each vertex shaded by the PPU every frame cost 20-40 ms a frame
               (Dino Piranha's grass, 2026-11-28); left out as before, until its material has an RSX vertex program. */
            gSiteSkipped++;
            return;
        }
        grow_verts(&gVerts, &gVertCap, n);
        if(programmed)bind_cpu_shader_rows(&rows,matrix_base,light_base,&p);
        int wideOther = -1, wideFlag = -1;
        if (it->flags & NEBULA_ITEM_WIDE)
            for (uint32_t k = 0; k < pl->desc.input_count; k++) {
                if (pl->inputs[k].semantic == NEBULA_INPUT_TANGENT && pl->inputs[k].offset + 12 <= stride) wideOther = (int)pl->inputs[k].offset;
                if (pl->inputs[k].semantic == NEBULA_INPUT_WIDEN && pl->inputs[k].offset + 4 <= stride) wideFlag = (int)pl->inputs[k].offset;
            }
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t index = (it->flags & NEBULA_ITEM_INDEXED) ? l->ring_indices[it->first + i] : i;
            if (index >= it->ring_count) return; /* the indices name the item's own vertices from 0 */
            const uint8_t* v = base + (size_t)index * stride;
            const uint8_t* streams[4] = {v, v, NULL, v};
            ShIn in;
            gather_inputs(streams, pl, &in);
            shade_vertex(&in, programmed, pl, vrows, prows, pcount, matrix_base, usable, &p, &gVerts[i]);
            if (wideOther >= 0) {
                /* A corner of a widened line or point (native_material.hlsli, NATIVE_WIDE): moved out in clip space by the
                   draw's size in pixels; a line across its major axis. The texture coordinates of the far edges move a
                   whole unit when the draw spreads them. */
                uint32_t widen = 0;
                if (wideFlag >= 0) memcpy(&widen, v + wideFlag, 4);
                float* c = gVerts[i].v.pos;
                const int right = (widen & 4u) != 0, bottom = (widen & 8u) != 0;
                const float rw = p.vw > 0 ? p.vw : (float)gWidth, rh = p.vh > 0 ? p.vh : (float)gHeight;
                if (widen & 1u) {
                    const float half = it->point_size * (float)gHeight;
                    c[0] += (right ? 1.0f : -1.0f) * half / rw * c[3];
                    c[1] += (bottom ? -1.0f : 1.0f) * half / rh * c[3];
                    if (it->flags & NEBULA_ITEM_SPREAD_POINTS)
                        for (int k = 0; k < 3; k++) gVerts[i].v.uv[k][0] += right ? 1.0f : 0.0f, gVerts[i].v.uv[k][1] += bottom ? 1.0f : 0.0f;
                } else {
                    float o3[3], e[3], oc[4];
                    memcpy(o3, v + wideOther, sizeof(o3));
                    const float(*m)[4] = gRows + matrix_base;
                    for (int r = 0; r < 3; r++) e[r] = m[r][0] * o3[0] + m[r][1] * o3[1] + m[r][2] * o3[2] + m[r][3];
                    for (int r = 0; r < 4; r++) oc[r] = p.m[r][0] * e[0] + p.m[r][1] * e[1] + p.m[r][2] * e[2] + p.m[r][3];
                    const float cw = c[3] != 0.0f ? c[3] : 1.0f, ow = oc[3] != 0.0f ? oc[3] : 1.0f;
                    const float dx = fabsf(c[0] / cw - oc[0] / ow), dy = fabsf(c[1] / cw - oc[1] / ow);
                    const float half = it->line_width * (float)gHeight;
                    const int tall = rh * dy > rw * dx;
                    const float ox = tall ? half / rw : 0.0f, oy = tall ? 0.0f : -half / rh;
                    c[0] += (right ? ox : -ox) * c[3];
                    c[1] += (right ? oy : -oy) * c[3];
                    if (it->flags & NEBULA_ITEM_SPREAD_LINES)
                        for (int k = 0; k < 3; k++) gVerts[i].v.uv[k][0] += right ? 1.0f : 0.0f;
                }
                gWideVertices++;
            }
        }
        }
        gRingDraws++;
    } else {
        /* Each vertex once, then the triangles from the indices. */
        const uint32_t vc = mesh->vertex_count;
        n = mesh->index_count;
        if (vc == 0 || n < 3 || !mesh->positions_at || !mesh->indices_at) {
            gDrops[DROP_SHAPE]++;
            return;
        }
        const int own_matrix = mesh->matrices_at != 0 && !(it->flags & NEBULA_ITEM_ONE_MATRIX);
        /* The backend runs the vertex program when it has it for this pixel program and the draw's rows fit in rc[]:
           projection 0-3, screen 4, light row 5, material 6-17, matrices from 18 (six rows each), then the lights. */
        const uint32_t vrowCount = prows >= vrows ? (uint32_t)(prows - vrows) : 0;
        const uint32_t lightRows = 1 + 4 * (uint32_t)gRows[light_base][0];
        const uint64_t fpId = is_site(pl->desc.pixel) ? 0 : pl->desc.pixel;
        const uint64_t flatId = NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1;
        const int flatSite = pl->desc.vertex == flatId && pl->desc.pixel == flatId;
        /* A written material whose vertex stage the RSX has (shaders/written/<name>.vcg): its rows from rc[24]. */
        const int writtenRows = !flatSite && is_site(pl->desc.vertex) && pl->desc.vertex == pl->desc.pixel ? render_rsx_written_rows(pl->desc.vertex) : -1;
        const int writtenSite = writtenRows >= 0 && pcount >= (uint32_t)writtenRows && 24 + pcount + lightRows <= GPU_ROWS;
        const int hybrid = !rigid && (flatSite || writtenSite || hybrid_ok(pl->desc.vertex));
        const uint32_t gpuMatrices = hybrid ? 1 : usable;
        if (!gGpuOff && !(gSuspectCpu && suspect_material(pl->desc.pixel)) && gB->gpu_ready && (rigid || hybrid) && (!is_site(pl->desc.vertex) || flatSite || writtenSite) && (fpId || !is_site(pl->desc.pixel) || flatSite || writtenSite) && vrowCount <= 12 &&
            18 + 6 * gpuMatrices + lightRows <= GPU_ROWS && gB->gpu_ready(pl->desc.vertex, fpId)) {
            static float sRows[GPU_ROWS][4];
            memcpy(sRows[0], p.m, sizeof(p.m));
            sRows[4][0] = p.vw / (float)gWidth, sRows[4][1] = p.vh / (float)gHeight;
            sRows[4][2] = (2.0f * p.vx + p.vw) / (float)gWidth - 1.0f, sRows[4][3] = 1.0f - (2.0f * p.vy + p.vh) / (float)gHeight;
            const uint32_t lightAt = writtenSite ? 24 + pcount : 18 + 6 * gpuMatrices;
            sRows[5][0] = (float)lightAt, sRows[5][1] = sRows[5][2] = sRows[5][3] = 0.0f;
            memset(sRows[6], 0, sizeof(float[4]) * 12);
            if (vrowCount) memcpy(sRows[6], vrows, sizeof(float[4]) * vrowCount);
            if (flatSite) {
                memset(sRows[6], 0, sizeof(float[4]) * 2);
                if (pcount) memcpy(sRows[6], prows[0], sizeof(float[4]));
                sRows[7][0] = pcount ? 1.0f : 0.0f;
            }
            if (hybrid) {
                memset(sRows[18], 0, sizeof(float[4]) * 6);
                for (int row = 0; row < 3; ++row) sRows[18 + row][row] = sRows[21 + row][row] = 1.0f;
            } else {
                memcpy(sRows[18], gRows[matrix_base], sizeof(float[4]) * 6 * usable);
            }
            if (writtenSite) memcpy(sRows[24], prows, sizeof(float[4]) * pcount);
            memcpy(sRows[lightAt], gRows[light_base], sizeof(float[4]) * lightRows);
            static GpuFetch sFetch;
            sFetch.file = file, sFetch.mesh = mesh, sFetch.pl = pl, sFetch.own_matrix = own_matrix && !rigid, sFetch.usable = usable;
            sFetch.matrix_base = matrix_base, sFetch.preskin = hybrid;
            static RGpuMesh sGm;
            sGm.prepare_id = (uint32_t)(it - l->items) + 1;
            sGm.key = it->mesh | (rigid ? 0x80000000u : 0u);
            sGm.pipeline = it->pipeline;
            sGm.vertex_program = pl->desc.vertex;
            sGm.vertex_count = vc;
            sGm.indices = file + mesh->indices_at;
            sGm.index_count = n - n % 3;
            sGm.index_bytes = mesh->index_bytes == 4 ? 4 : 2;
            sGm.fetch = gpu_fetch;
            sGm.ctx = &sFetch;
            sGm.rows = (const float(*)[4])sRows;
            sGm.row_count = lightAt + lightRows;
            sGm.pose_rows = (const float(*)[4])(gRows + matrix_base);
            sGm.pose_matrices = usable;
            sGm.dynamic = hybrid;
            sGm.place = hybrid ? gpu_place : NULL;
            sGm.place_batch = hybrid ? gpu_place_batch : NULL;
            gpuMesh = &sGm;
            gMeshDraws++;
            gGpuDraws++;
            {
                static int sLogged;
                if (sLogged < 3 && gFrame > 200) {
                    sLogged++;
                    float in[GPU_VERTEX_FLOATS];
                    gpu_fetch(&sFetch, 0, in);
                    if (hybrid) { float raw[GPU_VERTEX_FLOATS]; memcpy(raw, in, sizeof(raw)); gpu_place(&sFetch, raw, in); }
                    const float* q = in;
                    float e[3], clip[4];
                    for (int r = 0; r < 3; r++) e[r] = sRows[18 + r][0] * q[0] + sRows[18 + r][1] * q[1] + sRows[18 + r][2] * q[2] + sRows[18 + r][3];
                    for (int r = 0; r < 4; r++) clip[r] = sRows[r][0] * e[0] + sRows[r][1] * e[1] + sRows[r][2] * e[2] + sRows[r][3];
                    const float fx = sRows[4][0] * clip[0] + sRows[4][2] * clip[3], fy = sRows[4][1] * clip[1] + sRows[4][3] * clip[3];
                    smg_log("[gpu] mesh %08x v%016llx p%016llx: %u vertices %u indices (%u bytes); vertex 0 pos %.2f %.2f %.2f -> eye %.2f %.2f %.2f -> "
                            "clip %.2f %.2f %.2f %.2f -> rsx %.3f %.3f (/w) z %.3f\n", it->mesh, (unsigned long long)pl->desc.vertex,
                            (unsigned long long)pl->desc.pixel, vc, sGm.index_count, sGm.index_bytes, q[0], q[1], q[2], e[0], e[1], e[2],
                            clip[0], clip[1], clip[2], clip[3], fx / clip[3], fy / clip[3], (clip[3] - 2 * clip[2]) / clip[3]);
                    for (int r = 0; r < 6; r++) smg_log("[gpu]   rc[%d] %.4f %.4f %.4f %.4f\n", r, sRows[r][0], sRows[r][1], sRows[r][2], sRows[r][3]);
                    for (int r = 18; r < 24; r++) smg_log("[gpu]   rc[%d] %.4f %.4f %.4f %.4f\n", r, sRows[r][0], sRows[r][1], sRows[r][2], sRows[r][3]);
                }
            }
        } else {
        const uint64_t cpuStart = smg_now_ns();
        const uint32_t cpuReason = gGpuOff ? 0 : !gB->gpu_ready ? 1 : !rigid ? 2 : is_site(pl->desc.vertex) ? 3 :
            !(fpId || !is_site(pl->desc.pixel)) ? 4 : vrowCount > 12 ? 5 :
            18 + 6 * usable + lightRows > GPU_ROWS ? 6 : 7;
        grow_verts(&gShaded, &gShadedCap, vc);
        if(programmed)bind_cpu_shader_rows(&rows,matrix_base,light_base,&p);
        for (uint32_t i = 0; i < vc; i++) {
            const uint8_t* streams[4] = {file + mesh->positions_at + (size_t)i * 12,
                                         mesh->attributes_at ? file + mesh->attributes_at + (size_t)i * 24 : NULL,
                                         own_matrix ? file + mesh->matrices_at + (size_t)i * 4 : NULL,
                                         mesh->further_at ? file + mesh->further_at + (size_t)i * mesh->further_stride : NULL};
            ShIn in;
            gather_inputs(streams, pl, &in);
            in.draw_matrix = own_matrix ? rd_u32(streams[2]) : 0;
            if (in.draw_matrix >= usable) in.draw_matrix = 0;
            shade_vertex(&in, programmed, pl, vrows, prows, pcount, matrix_base, usable, &p, &gShaded[i]);
            const float* c4 = gShaded[i].v.pos;
            if (c4[3] < W_MIN || c4[3] - c4[2] < 0.0f) meshNear = 1;
        }
        meshIdx = file + mesh->indices_at;
        meshIdxBytes = mesh->index_bytes;
        meshVc = vc;
        gMeshDraws++;
        gMeshVertices += vc;
        profile_cpu_mesh(it->mesh, it->pipeline, cpuReason, vc, smg_now_ns() - cpuStart);
        }
    }

    {
        const uint64_t dt = smg_now_ns() - tShade;
        gShadeNs += dt;
        const int kind = glyphs ? KIND_GLYPH : particles ? KIND_PARTICLE : ring ? KIND_RING : gpuMesh ? KIND_MESH_GPU : KIND_MESH_CPU;
        gKindNs[kind] += dt, gKindDraws[kind]++, gKindVerts[kind] += kind == KIND_MESH_GPU ? gpuMesh->vertex_count : n;
        if (kind == KIND_RING && programmed) gProgRingNs += dt, gProgRingVerts += n;
    }
    if (gReportScreen == 1) {
        /* "Report what's on screen" (debug menu, Tools): each draw of this frame with the box it covers in pixels (its
           bounds' corners projected; a ring draw's own vertices), its programs and its blend/alpha state. */
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        int behind = 0;
        const float(*mm)[4] = gRows + matrix_base;
        float corner[8][3];
        uint32_t points = 0;
        if (mesh) {
            for (int k = 0; k < 8; k++)
                for (int c = 0; c < 3; c++) corner[k][c] = (k >> c & 1) ? mesh->max[c] : mesh->min[c];
            points = 8;
        } else if (ring && !particles && !glyphs) {
            const uint8_t* rb = (const uint8_t*)l->ring_vertices + it->ring_at;
            const uint32_t rs = it->mesh, rc = it->ring_count;
            for (uint32_t k = 0; k < rc && rs >= 12; k++) {
                float q[3];
                memcpy(q, rb + (size_t)k * rs, sizeof(q));
                if (points < 8) memcpy(corner[points++], q, sizeof(q));
                else for (int c = 0; c < 3; c++) { if (q[c] < corner[0][c]) corner[0][c] = q[c]; if (q[c] > corner[7][c]) corner[7][c] = q[c]; }
            }
        }
        for (uint32_t k = 0; k < points; k++) {
            float e[3], c4[4];
            for (int r = 0; r < 3; r++) e[r] = mm[r][0] * corner[k][0] + mm[r][1] * corner[k][1] + mm[r][2] * corner[k][2] + mm[r][3];
            for (int r = 0; r < 4; r++) c4[r] = p.m[r][0] * e[0] + p.m[r][1] * e[1] + p.m[r][2] * e[2] + p.m[r][3];
            if (c4[3] <= 1e-4f) { behind = 1; continue; }
            const float px = p.vx + (c4[0] / c4[3] * 0.5f + 0.5f) * p.vw, py = p.vy + (0.5f - c4[1] / c4[3] * 0.5f) * p.vh;
            if (px < x0) x0 = px;
            if (px > x1) x1 = px;
            if (py < y0) y0 = py;
            if (py > y1) y1 = py;
        }
        smg_log("[report] item %u: box %d,%d - %d,%d%s | v%016llx p%016llx | blend %u src %u dst %u, colour %u alpha %u, depth test %u func %u write %u, "
                "cull %u, stencil %u | %s, flags %x, mesh %08x, %u vertices\n", (uint32_t)(it - l->items), x1 >= x0 ? (int)x0 : -1,
                x1 >= x0 ? (int)y0 : -1, x1 >= x0 ? (int)x1 : -1, x1 >= x0 ? (int)y1 : -1, behind ? " (partly behind the eye)" : "",
                (unsigned long long)pl->desc.vertex, (unsigned long long)pl->desc.pixel, state & 3u, state >> 2 & 15u, state >> 6 & 15u,
                (state & NEBULA_STATE_COLOR_WRITE) != 0, (state & (NEBULA_STATE_ALPHA_WRITE | NEBULA_STATE_ALPHA_PASS)) != 0,
                state >> 10 & 1u, state >> 11 & 7u, state >> 14 & 1u, state >> 15 & 3u, state >> 20 & 3u,
                glyphs ? "text" : particles ? "particles" : ring ? "ring" : gpuMesh ? "mesh (RSX)" : "mesh (CPU)", it->flags, it->mesh, n);
        gReportItems++;
    }
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.mesh_key = ring || glyphs || particles ? 0 : it->mesh;
    {
        /* The view's depth range (viewport[4], [5]): the game's setZScaleOffset (Matter Splatter's fill at the very back
           with 0 and 1, its mark at the very front with 0 and 0). Ignored until 2026-11-28. */
        const NebulaFrameView* dv = &l->views[it->view];
        float dn = dv->viewport[4], df = dv->viewport[5];
        if (!(dn >= 0.0f && dn <= 1.0f) || !(df >= 0.0f && df <= 1.0f)) dn = 0.0f, df = 1.0f;
        if (gDepthRangeOff) dn = 0.0f, df = 1.0f;
        d.depth_near = dn, d.depth_far = df;
        static float seen[16][2];
        static uint32_t seenCount;
        int known = 0;
        for (uint32_t k = 0; k < seenCount; k++) if (seen[k][0] == dn && seen[k][1] == df) known = 1;
        if (!known && seenCount < 16) {
            seen[seenCount][0] = dn, seen[seenCount][1] = df, seenCount++;
            smg_log("[depth-range] a view with near %.4f far %.4f (item %u)\n", (double)dn, (double)df, (uint32_t)(it - l->items));
        }
    }
    d.source_vertex = pl->desc.vertex; d.source_pixel = pl->desc.pixel;
    memcpy(d.scissor, p.scissor, sizeof(d.scissor));
    d.blend.op = (uint8_t)(state & 3u);
    d.blend.src = (uint8_t)(state >> 2 & 15u);
    d.blend.dst = (uint8_t)(state >> 6 & 15u);
    d.blend.color_write = (state & NEBULA_STATE_COLOR_WRITE) != 0;
    d.blend.alpha_write = (state & (NEBULA_STATE_ALPHA_WRITE | NEBULA_STATE_ALPHA_PASS)) != 0; /* the backend keeps it to targets */
    d.depth_test = (state >> 10 & 1u) != 0;
    d.depth_func = (uint8_t)(state >> 11 & 7u);
    d.depth_write = (state >> 14 & 1u) != 0;
    d.cull = (uint8_t)(state >> 15 & 3u);
    d.stencil_test = (uint8_t)(state >> 20 & 3u);
    d.stencil_op = (uint8_t)(state >> 22 & 3u);
    d.pixel_program = programmed && !is_site(pl->desc.pixel) ? pl->desc.pixel : 0;
    d.site_pixel = is_site(pl->desc.pixel) ? (uint8_t)((pl->desc.pixel & ~NEBULA_PROGRAM_SITE) >> 1) : 0xFF;
    {
        const int why = is_site(pl->desc.vertex) ? 0 : !programmed ? 1 : is_site(pl->desc.pixel) ? 2 : -1;
        if (why >= 0) render_program_note(why, why == 1 ? pl->desc.vertex : pl->desc.pixel);
    }
    d.pixel_rows = prows;
    d.pixel_row_count = pcount;
    if (particles && pcount < 23 && prows - vrows >= 23) d.pixel_rows = vrows, d.pixel_row_count = (uint32_t)(prows - vrows);
    d.light_rows = (const float(*)[4])gRows + light_base;
    d.light_row_count = 1 + 4 * (uint32_t)gRows[light_base][0];
    if (it->textures != 0 && it->textures <= gTablesCount) {
        const Table* tab = &gTables[it->textures - 1];
        d.map_count = tab->count < 8 ? tab->count : 8;
        for (uint32_t k = 0; k < d.map_count; k++) {
            const NebulaFrameTexture* ft = &tab->list[k];
            RMap* map = &d.maps[k];
            map->wrap_s = ft->wrap_s;
            map->wrap_t = ft->wrap_t;
            map->linear = ft->mag_linear;
            map->filter_valid = 1; map->min_linear = ft->min_linear;
            map->mip_filter = ft->mip_filter; map->anisotropy = ft->anisotropy;
            map->min_lod = ft->min_lod; map->max_lod = ft->max_lod; map->lod_bias = ft->lod_bias;
            if (ft->texture >= NEBULA_TEXTURE_MOVIE_Y && ft->texture <= NEBULA_TEXTURE_MOVIE_V) {
                /* the movie's planes: the backend's own (render_rsx.c, decoded by movie.c) */
                if (render_movie_plane) map->texture = render_movie_plane(ft->texture - NEBULA_TEXTURE_MOVIE_Y);
            } else if ((ft->texture & 0x80000000u) && target_of(ft->texture)->backend) {
                map->texture = target_of(ft->texture);
            } else if (ft->texture != 0 && ft->texture <= gTexturesCount &&
                (gTextures[ft->texture - 1].backend || gB->texture_made || texture_ready(&gTextures[ft->texture - 1]))) {
                /* A backend that copies textures decodes them itself when it tries (rsx_texture_made): nothing decoded
                   here while a failed upload waits for its retry. */
                RTexture* t = &gTextures[ft->texture - 1];
                if (!t->backend && gB->texture_made && (!t->retry_frame || gFrame - t->retry_frame >= 60)) {
                    gB->texture_made(t);
                    if (!t->backend) {
                        t->retry_frame = gFrame ? gFrame : 1; /* no room now: again in a second, not every draw */
                        /* and its decoded texels let go meanwhile (main memory ran out behind a full RSX, 2026-11-28) */
                        if (t->rgba) gRgbaBytes -= (uint64_t)t->width * t->height * 4, free(t->rgba), t->rgba = NULL;
                    }
                }
                map->texture = t;
            }
        }
    }
    static int sProgramsEnv = -1;
    if (sProgramsEnv < 0) sProgramsEnv = getenv("SMG_PROGRAMS") != NULL; /* once, not every draw */
    if (sProgramsEnv && gProgramLog < 40) {
        gProgramLog++;
        fprintf(stderr, "[programs] v%016llx p%016llx state 0x%x vs %s, %u pixel rows, %u maps", (unsigned long long)pl->desc.vertex,
                (unsigned long long)pl->desc.pixel, pl->desc.state, programmed ? "run" : "fallback", pcount, d.map_count);
        for (uint32_t k = 0; k < d.map_count; k++)
            fprintf(stderr, " [%ux%u wrap %u/%u]", d.maps[k].texture ? d.maps[k].texture->width : 0, d.maps[k].texture ? d.maps[k].texture->height : 0,
                    d.maps[k].wrap_s, d.maps[k].wrap_t);
        fprintf(stderr, "\n");
    }
    /* The triangles, a chunk at a time (a mesh's put together from its indices here): the vertex buffers stay small. */
#define CHUNK_VERTICES (3u * 2048u)
    const uint32_t total = n - n % 3;
    if (gpuMesh) {
        d.gpu = gpuMesh;
        d.vertex_count = gpuMesh->vertex_count;
        dump_draw(&d, pl, vrows, prows);
        const uint64_t tBackend = smg_now_ns();
        gB->draw(&d);
        gBackendNs += smg_now_ns() - tBackend;
        return;
    }
    /* A mesh wholly in front of the near plane goes to an indexed backend as it is: each vertex once, its indices. */
    if (meshIdx && (!meshNear || (gRsxClips && !gRsxClipsOff)) && gB->indexed && total) {
        static uint32_t* sIdx;
        static uint32_t sIdxCap;
        const uint64_t tAssemble = smg_now_ns();
        if (total > sIdxCap) sIdxCap = total + total / 4, sIdx = (uint32_t*)realloc(sIdx, sizeof(uint32_t) * sIdxCap);
        if (meshIdxBytes == 4) {
            for (uint32_t i = 0; i < total; i++) {
                const uint32_t k = rd_u32(meshIdx + 4 * (size_t)i);
                sIdx[i] = k < meshVc ? k : 0;
            }
        } else {
            for (uint32_t i = 0; i < total; i++) {
                uint16_t s16;
                memcpy(&s16, meshIdx + 2 * (size_t)i, 2);
                sIdx[i] = s16 < meshVc ? s16 : 0;
            }
        }
        d.vertices = gShaded, d.vertex_count = meshVc, d.indices = sIdx, d.index_count = total;
        gAssembleNs += smg_now_ns() - tAssemble;
        const uint64_t tBackend = smg_now_ns();
        gB->draw(&d);
        gBackendNs += smg_now_ns() - tBackend;
        return;
    }
    if (meshIdx) grow_verts(&gVerts, &gVertCap, total < CHUNK_VERTICES ? total : CHUNK_VERTICES);
    /* Particles: 64 at a time (at six vertices each about 90 KB, in the PPU's 512 KB cache). */
    const uint32_t step = particleLazy ? PARTICLE_CHUNK * sPart.verts : CHUNK_VERTICES;
    if (particleLazy) grow_verts(&gVerts, &gVertCap, step);
    for (uint32_t at = 0; at < total; at += step) {
    const uint32_t cnt = total - at < step ? total - at : step;
    const RVertex *particleVertices=NULL;
    if (particleLazy) {
        const uint64_t tPart = smg_now_ns();
        particleVertices=particle_chunk(&sPart, at / sPart.verts, cnt / sPart.verts, gVerts);
        const uint64_t dt = smg_now_ns() - tPart;
        gShadeNs += dt, gKindNs[KIND_PARTICLE] += dt;
    }
    const uint64_t tAssemble = smg_now_ns();
    const RVertex* src = particleLazy ? particleVertices : gVerts + at;
    if (meshIdx) {
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t k;
            if (meshIdxBytes == 4) {
                k = rd_u32(meshIdx + 4 * (size_t)(at + i));
            } else {
                uint16_t s16;
                memcpy(&s16, meshIdx + 2 * (size_t)(at + i), 2);
                k = s16;
            }
            gVerts[i] = gShaded[k < meshVc ? k : 0];
        }
        src = gVerts;
    }
    {
        const RVertex* v;
        d.vertex_count = clip_triangles(&p, src, cnt, !ring, &v);
        d.vertices = v;
        gAssembleNs += smg_now_ns() - tAssemble;
        if (d.vertex_count == 0) continue;
    }
    if (getenv("SMG_UVLOG") && gStatsFrame) {
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        for (uint32_t i = 0; i < d.vertex_count; i++)
            for (int k = 0; k < 2; k++) {
                const float q = d.vertices[i].v.uv[0][k];
                lo[k] = q < lo[k] ? q : lo[k], hi[k] = q > hi[k] ? q : hi[k];
            }
        smg_log("[uv] p%016llx %u verts uv0 s %.3f..%.3f t %.3f..%.3f maps %u %ux%u wrap %u/%u\n", (unsigned long long)d.pixel_program,
                d.vertex_count, lo[0], hi[0], lo[1], hi[1], d.map_count, d.map_count && d.maps[0].texture ? d.maps[0].texture->width : 0,
                d.map_count && d.maps[0].texture ? d.maps[0].texture->height : 0, d.map_count ? d.maps[0].wrap_s : 0, d.map_count ? d.maps[0].wrap_t : 0);
    }
    if (gStatsFrame && !ring) {
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, a = 0;
        uint32_t behind = 0;
        for (uint32_t i = 0; i < d.vertex_count; i++) {
            const RVertex* v = &d.vertices[i];
            const float q[3] = {v->x, v->y, v->z};
            for (int k = 0; k < 3; k++) lo[k] = q[k] < lo[k] ? q[k] : lo[k], hi[k] = q[k] > hi[k] ? q[k] : hi[k];
            if (v->w <= 0) behind++;
            a += v->v.color[3];
        }
        smg_log("[render]  mesh %08x block %u view %u: %u verts, x %.0f..%.0f y %.0f..%.0f z %.3f..%.3f, %u behind, alpha %.2f, "
                "vs %s, depth %u/%u/%u cull %u blend %u/%u/%u, %u maps, scissor %d,%d-%d,%d\n",
                it->mesh, it->block, it->view, d.vertex_count, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], behind,
                d.vertex_count ? a / d.vertex_count : 0, programmed ? "run" : "fallback", d.depth_test, d.depth_func, d.depth_write,
                d.cull, d.blend.op, d.blend.src, d.blend.dst, d.map_count, d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3]);
    }
    dump_draw(&d, pl, vrows, prows);
    const uint64_t tBackend = smg_now_ns();
    gB->draw(&d);
    gBackendNs += smg_now_ns() - tBackend;
    }
}

extern uint64_t gRenderNs; /* host.c: render_submit's time this frame */
static void render_submit_body(NebulaFrameList* l);
void render_submit(void* user, NebulaFrameList* l) {
    (void)user;
    const uint64_t t0 = smg_now_ns();
    uint32_t w, h;
    if (gB && gB->resize && gB->resize(&w, &h)) gWidth = w, gHeight = h;
    render_submit_body(l);
    gRenderNs += smg_now_ns() - t0;
}

/* Frames whose whole draw list goes to the log: the title screen at the first boot (500, 620), and the same after a
   reset (host.c sets gDumpAfterReset to the frame of the reset). */
uint32_t gDumpAfterReset;
void render_mark_reset(void) { gDumpAfterReset = gFrame ? gFrame : 1; }
static void render_submit_body(NebulaFrameList* l) {
    if (gDbg.dump_draws == 2) gDbg.dump_draws = 1; /* armed last frame: this one is logged */
    if (gReportScreen == 1) {
        smg_log("[report] #%u ends: %u draws listed\n", gReportCount, gReportItems);
        gReportScreen = 0;
    }
    if (gReportScreen == 2) {
        gReportScreen = 1, gReportItems = 0, gReportCount++;
        smg_log("[report] #%u: every draw of frame %u, its screen box in pixels (%ux%u)\n", gReportCount, gFrame, gWidth, gHeight);
    }
    {
        const uint32_t f = gFrame + 1, r = gDumpAfterReset;
        if (!gDbg.dump_draws && (f == 500 || f == 620 || (r && (f == r + 500 || f == r + 620)))) {
            gDbg.dump_draws = 1;
            smg_log("[dump] frame %u (%s): its draws follow\n", f, r && f > r ? "after a reset" : "first boot");
        }
    }
    if((gFrame+1)%600==0)smg_log("[registry-warm] %u validated lookups avoided full hashing since boot\n",__atomic_load_n(&gRegistryWarmHits,__ATOMIC_RELAXED));
    gFrame++;
    if (gB->wants && !gB->wants(gFrame)) {
        __atomic_store_n(&l->released, 1u, __ATOMIC_RELEASE);
        return;
    }
    RENDER_AT("core: frame begin (frame)", gFrame, 0);
    const uint64_t tSetup = smg_now_ns();
    gWalkStart = tSetup;
    if (gB->frame_begin) gB->frame_begin();
    warm_textures();
    RENDER_AT("core: rows (frame, blocks)", gFrame, l->block_count);
    list_rows(l);
    gSetupNs = smg_now_ns() - tSetup;
    memset(gDrops, 0, sizeof(gDrops));
    gShadeNs = gAssembleNs = gBackendNs = 0;
    gStatsFrame = getenv("SMG_STATS") || (gB->wants && gFrame % 600 == 0);
    gMeshDraws = gMeshVertices = gRingDraws = 0;
    gCpuProfileCount = 0;
    memset(gKindNs, 0, sizeof(gKindNs)), memset(gKindDraws, 0, sizeof(gKindDraws)), memset(gKindVerts, 0, sizeof(gKindVerts));
    gProgRingNs = 0, gProgRingVerts = 0, gRingGpuDraws = gRingGpuVertices = 0, gCulled = gCullTested = 0;
    for (uint32_t i = 0; i < l->pass_count; i++) {
        const NebulaFramePass* pass = &l->passes[i];
        if (gDbg.dump_draws == 1) smg_log("[draws] pass %u kind %u target %u items %u from %u\n", i, pass->kind, pass->target, pass->item_count, pass->first_item);
        /* A pass into a texture target: the backend draws into the target's picture, the viewports are its. */
        int inTarget = 0;
        const uint32_t frameW = gWidth, frameH = gHeight;
        if (pass->target != 0) {
            RTexture* tgt = target_of(pass->target);
            uint32_t w = pass->pixels ? pass->width : (uint32_t)((float)pass->width / UNITS * (float)frameW + 0.5f);
            uint32_t h = pass->pixels ? pass->height : (uint32_t)((float)pass->height / UNITS * (float)frameH + 0.5f);
            if (!w || !h) w = frameW, h = frameH;
            /* What samplers of this target read (NebulaTargetChannels): set by the pass that fills it. */
            if (tgt && (pass->kind == NEBULA_PASS_DRAW || pass->kind == NEBULA_PASS_COPY_FRAME || pass->kind == NEBULA_PASS_TAKE_FRAME))
                tgt->channels = (uint8_t)(pass->channels & 3u);
            if (!tgt || !gB->target_begin) {
                if (pass->kind == NEBULA_PASS_DRAW) gDrops[DROP_TARGET] += pass->item_count;
                continue;
            }
            tgt->screen_copy = pass->kind == NEBULA_PASS_COPY_FRAME || pass->kind == NEBULA_PASS_TAKE_FRAME;
            if (pass->kind == NEBULA_PASS_COPY_FRAME || pass->kind == NEBULA_PASS_TAKE_FRAME) {
                gB->copy_frame(tgt, w, h);
                continue;
            }
            if (pass->kind != NEBULA_PASS_DRAW && pass->kind != NEBULA_PASS_CLEAR) continue;
            if (!gB->target_begin(tgt, w, h)) {
                if (pass->kind == NEBULA_PASS_DRAW) gDrops[DROP_TARGET] += pass->item_count;
                continue;
            }
            gWidth = w, gHeight = h, inTarget = 1;
        }
        switch (pass->kind) {
        case NEBULA_PASS_PROBE:
            if (gB->probe && pass->first_probe <= l->probe_count && pass->probe_count <= l->probe_count-pass->first_probe)
                gB->probe(pass->probe_channel, l->probes+pass->first_probe, pass->probe_count);
            break;
        case NEBULA_PASS_CLEAR:
            gB->clear(pass->clear_rgba, (pass->clear_channels & 1) != 0, (pass->clear_channels & 4) != 0);
            break;
        case NEBULA_PASS_DRAW:
            if (pass->load) gB->clear(pass->clear_rgba, 1, 1);
            if(gB->prepare_reset)gB->prepare_reset();
            for (uint32_t k = 0; k < pass->item_count; k++) {
                const uint32_t firstPrepare=(gB->prepare_reset && k)?k+15:k;
                if (gB->prepare_begin && ((!gB->prepare_reset && k%16==0) ||
                    (gB->prepare_reset && (k==0 || (k%16==1 && firstPrepare<pass->item_count))))) {
                    const uint64_t prepStart = smg_now_ns();
                    gB->prepare_begin();
                    for (uint32_t j=firstPrepare; j<pass->item_count && j<firstPrepare+16; j++) prepare_item(l, &l->items[pass->first_item+j]);
                    gB->prepare_end();
                    gBackendNs += smg_now_ns() - prepStart;
                }
                const NebulaFrameItem* it = &l->items[pass->first_item + k];
                const int ortho = it->view < l->view_count && l->views[it->view].orthographic;
                {
                    /* The Sun's glare in this frame's list: the next frame's whole list goes to the log (three times, 600
                       frames apart), wherever its draws go after (RSX, CPU, indexed, merged). */
                    static uint32_t sAutoDumps, sLastDump;
                    const Pipeline* gpl = it->pipeline && it->pipeline <= gPipelinesCount ? &gPipelines[it->pipeline - 1] : NULL;
                    if (gpl && gpl->desc.pixel == 0x99265d76e8ece1efull && !gDbg.dump_draws && sAutoDumps < 3 &&
                        (sAutoDumps == 0 || gFrame - sLastDump >= 600)) {
                        sAutoDumps++, sLastDump = gFrame, gDbg.dump_draws = 2;
                        smg_log("[dump] the glare is in frame %u's list: frame %u's draws follow\n", gFrame, gFrame + 1);
                    }
                }
                if (gDbg.dump_draws == 1) {
                    const Pipeline* dpl = it->pipeline && it->pipeline <= gPipelinesCount ? &gPipelines[it->pipeline - 1] : NULL;
                    smg_log("[draws] pass %u item %u flags %x mesh %08x block %u matrix %u view %u%s v %016llx p %016llx state %x\n", i,
                            pass->first_item + k, it->flags, it->mesh, it->block, it->matrix, it->view, ortho ? " 2d" : "",
                            (unsigned long long)(dpl ? dpl->desc.vertex : 0), (unsigned long long)(dpl ? dpl->desc.pixel : 0), dpl ? dpl->desc.state : 0);
                }
                if ((ortho && gDbg.hide_2d) || (!ortho && gDbg.hide_3d)) continue;
                if (item_culled(l, pass, it)) continue;
                if (item_drawable(it)) {
                    const uint64_t t0 = smg_now_ns();
                    RENDER_AT("core: item (frame, item)", gFrame, pass->first_item + k);
                    uint32_t before[DROP_COUNT];
                    if (gDbg.dump_draws == 1) memcpy(before, gDrops, sizeof(before));
                    draw_item(l, it);
                    if (gDbg.dump_draws == 1)
                        for (int r = 0; r < DROP_COUNT; r++)
                            if (gDrops[r] != before[r]) smg_log("[draws]   item %u dropped: %s\n", pass->first_item + k, kDropNames[r]);
                    const uint64_t ms = (smg_now_ns() - t0) / 1000000u;
                    static uint32_t sSlowLogged;
                    if (ms >= 20 && sSlowLogged < 40) {
                        sSlowLogged++;
                        smg_log("[render] slow draw: %llu ms, frame %u item %u mesh %08x flags %x block %u matrix %u count %u\n",
                                (unsigned long long)ms, gFrame, pass->first_item + k, it->mesh, it->flags, it->block, it->matrix, it->count);
                    }
                } else {
                    gDrops[DROP_KIND]++;
                }
            }
            break;
        case NEBULA_PASS_SHOW:
            if (inTarget) break;
            if (gStatsFrame) {
                smg_log("[render] frame %u: %u passes, %u items, %u blocks; drawn %u ring + %u mesh (%u vertices)", gFrame, l->pass_count,
                        l->item_count, l->block_count, gRingDraws, gMeshDraws, gMeshVertices);
                for (int k = 0; k < DROP_COUNT; k++)
                    if (gDrops[k]) smg_log("; %u %s", gDrops[k], kDropNames[k]);
                smg_log("\n");
            }
            {
                const uint64_t tShow = smg_now_ns();
                gB->show(gFrame);
                gShowNs = smg_now_ns() - tShow;
            }
            break;
        default:
            break;
        }
        if (inTarget) {
            gB->target_end();
            gWidth = frameW, gHeight = frameH;
        }
    }
    RENDER_AT("core: list done (frame)", gFrame, 0);
    {
        const float k = 0.06f;
        gDbg.shade_ms += ((float)gShadeNs / 1e6f - gDbg.shade_ms) * k;
        gDbg.assemble_ms += ((float)gAssembleNs / 1e6f - gDbg.assemble_ms) * k;
        gDbg.backend_ms += ((float)gBackendNs / 1e6f - gDbg.backend_ms) * k;
        if (gFrame % 600 == 0)
            smg_log("[perf] frame %u: %.1f fps, game %.1f ms, render %.1f ms (shade %.1f, assemble %.1f, rsx %.1f); %u mesh draws, %u mesh vertices shaded, %u ring draws\n",
                    gFrame, gDbg.fps, gDbg.game_ms, gDbg.render_ms, gDbg.shade_ms, gDbg.assemble_ms, gDbg.backend_ms, gMeshDraws, gMeshVertices, gRingDraws);
        if (gFrame % 600 == 0) {
            static const char* const reasons[] = {"debug-disabled", "no-backend", "non-rigid", "site-vertex",
                "site-pixel", "material-rows", "constant-capacity", "shader-missing-or-layout"};
            for (uint32_t rank = 0; rank < 8 && rank < gCpuProfileCount; ++rank) {
                uint32_t best = rank;
                for (uint32_t j = rank + 1; j < gCpuProfileCount; ++j)
                    if (gCpuProfile[j].ns > gCpuProfile[best].ns) best = j;
                CpuMeshProfile tmp = gCpuProfile[rank];
                gCpuProfile[rank] = gCpuProfile[best];
                gCpuProfile[best] = tmp;
                const CpuMeshProfile* e = &gCpuProfile[rank];
                const Pipeline* pl = &gPipelines[e->pipeline - 1];
                smg_log("[cpu-mesh] frame %u rank %u mesh %08x pipeline %u v%016llx p%016llx: %.3f ms, %u draws, %u unique vertices; %s\n",
                    gFrame, rank + 1, e->mesh, e->pipeline, (unsigned long long)pl->desc.vertex,
                    (unsigned long long)pl->desc.pixel, (double)e->ns / 1e6, e->draws, e->vertices, reasons[e->reason]);
            }
            static const char* const kNames[KIND_COUNT] = {"glyphs", "particles", "ring", "CPU meshes", "RSX meshes"};
            char b[512];
            int at = 0;
            for (int k = 0; k < KIND_COUNT; k++)
                at += snprintf(b + at, sizeof(b) - (size_t)at, "%s%s %u draws %u vertices %.2f ms", k ? ", " : "", kNames[k], gKindDraws[k],
                               gKindVerts[k], (double)gKindNs[k] / 1e6);
            smg_log("[perf] frame %u shading: %s; ring through vertex programs %u vertices %.2f ms; ring on the RSX %u draws %u vertices\n",
                    gFrame, b, gProgRingVerts, (double)gProgRingNs / 1e6, gRingGpuDraws, gRingGpuVertices);
            const double whole = (double)(smg_now_ns() - gWalkStart) / 1e6;
            smg_log("[perf] frame %u culled %u of %u tested meshes; render split: setup %.2f, items (outside shade/assemble/rsx) %.2f, show %.2f, whole %.2f ms\n", gFrame, gCulled, gCullTested,
                    (double)gSetupNs / 1e6, whole - (double)(gSetupNs + gShowNs + gShadeNs + gAssembleNs + gBackendNs) / 1e6,
                    (double)gShowNs / 1e6, whole);
        }
    }
    {
        uint32_t dropped = 0;
        for (int k = 0; k < DROP_COUNT; k++) dropped += gDrops[k];
        gDbg.dropped = dropped;
        if (gDbg.dump_draws == 1) {
            for (int k = 0; k < DROP_COUNT; k++)
                if (gDrops[k]) smg_log("[draws] dropped: %u %s\n", gDrops[k], kDropNames[k]);
            gDbg.dump_draws = 0;
        }
    }
    __atomic_store_n(&l->released, 1u, __ATOMIC_RELEASE);
}
