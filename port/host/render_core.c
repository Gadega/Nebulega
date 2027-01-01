/* The renderer's core: registries and the frame list's walk (render.h).
 *
 * Follows Nebula's renderer (runtime/src/render/core/draw_walker.cpp) where it decides what a draw means:
 *   - a block's draw matrix m: the joint itself for eye-space blocks (camera NEBULA_NONE32) and calc_mode 1; else the
 *     camera's view times the joint (calc_mode 0), or view * base * joint (calc_mode 2);
 *   - the view's six terms as its projection, orthographic or perspective, depth reversed (near 1, far 0);
 *   - viewports and scissors in NEBULA_FRAME_UNITS across the target.
 * Materials: each draw's vertex program on the CPU, its pixel program on the backend. Models: their meshes' streams in the
 * game's block, draw matrices composed as Nebula's compose.cpp does (joints, envelopes over inverse binds, billboards). */
#include <malloc.h>
#include <math.h>
#include <stdint.h>
extern uint32_t gMemoEpoch; /* kept draws (memo_draw): bumped when what they point at may have moved */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nebula_cooked_texture.h"
#include "nebula_model.h"
#include "skin_job.h"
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
    /* What the backend answered for it this frame (draw_item: the same question for every draw of the pipeline). */
    uint32_t asked_frame; /* gFrame + 1 */
    int16_t written_rows; /* render_rsx_written_rows, -2 not asked */
    int8_t gpu_ready;     /* gB->gpu_ready, -1 not asked */
} Pipeline;

typedef struct Table {
    NebulaFrameTexture* list;
    uint32_t count;
    uint32_t has_target; /* one of its textures is a texture target (the frame copies' readers: target_reads_scan) */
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
/* The textures' records never move (2026-12-29): reserved address space, a page committed as the count reaches it, so
   the game thread can register one while the render thread draws (host.c locked_texture_register: it waited for the
   render lock, a whole render frame, 12-33 ms in play). A record is written before the count that shows it. Without
   the reservation (it failed): realloc, and registration takes the lock as before. */
static RTexture* gTextures;
static uint32_t gTexturesCount, gTexturesCap;
static int gTexturesStable = -1; /* -1 not tried, 1 reserved, 0 realloc */
#define TEXTURES_SPACE (8u << 20)
#define TEXTURES_PAGE (1u << 20)
void* smg_mem_reserve(uint64_t size);
int smg_mem_commit(void* start, uint64_t size);
int render_textures_stable(void) { return gTexturesStable == 1; }
static uint32_t gTextures_add(const RTexture* v) {
    if (gTexturesStable < 0) {
        gTextures = (RTexture*)smg_mem_reserve(TEXTURES_SPACE);
        gTexturesStable = gTextures != NULL;
        gTexturesCap = 0;
    }
    if (gTexturesCount == gTexturesCap) {
        const uint64_t have = (uint64_t)gTexturesCap * sizeof(RTexture);
        const uint64_t committed = (have + TEXTURES_PAGE - 1) / TEXTURES_PAGE * TEXTURES_PAGE;
        if (gTexturesStable == 1 && committed + TEXTURES_PAGE <= TEXTURES_SPACE && smg_mem_commit((uint8_t*)gTextures + committed, TEXTURES_PAGE)) {
            gTexturesCap = (uint32_t)((committed + TEXTURES_PAGE) / sizeof(RTexture));
        } else if (gTexturesStable == 1) {
            smg_log("[render] the textures' reserved space is full (%u records): registering stops\n", gTexturesCount);
            return 0;
        } else {
            gTexturesCap = gTexturesCap ? gTexturesCap * 2 : 256;
            gTextures = (RTexture*)realloc(gTextures, sizeof(RTexture) * gTexturesCap);
        }
    }
    gTextures[gTexturesCount] = *v;
    __sync_synchronize();
    return ++gTexturesCount;
}

#include "dxt_encode.h"
int gDecodeSlow; /* opt decodeslow 1: RGBA8 and L8 levels through the per-texel loop, as before */
#define LAYOUT_DXT5 0x83u /* our own record layout: DXT5 blocks (encode_record) */
/* Level 0 of a cooked texture record as RGBA8 (nebula_cooked_texture.h); BC1 blocks are little-endian everywhere. */
static uint8_t* decode_level0(const NebulaTexture* t, const uint8_t* texels) {
    uint32_t w = t->width, h = t->height;
    uint8_t* out = (uint8_t*)smg_big_alloc((size_t)w * h * 4);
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
    } else if (!gDecodeSlow && t->layout == NEBULA_TEXTURE_RGBA8) {
        /* The same bytes as the texel loop below, in one copy (opt decodeslow 1: the loop): a 512x2048 texture took
           ~20 ms through the loop, a call per texel. */
        memcpy(out, texels, (size_t)w * h * 4);
    } else if (!gDecodeSlow && t->layout == NEBULA_TEXTURE_L8) {
        uint32_t* o = (uint32_t*)out;
        for (size_t i = 0; i < (size_t)w * h; i++) o[i] = (uint32_t)texels[i] * 0x01010101u;
    } else if (!gDecodeSlow && t->layout == NEBULA_TEXTURE_LA8) {
        /* l, a -> l, l, l, a as the loop below, a word a texel by shifts (the PPU's integer multiply is slow); Honeyhive's
           game-made 128x2048 LA8 textures, four made in one frame in play (2026-12-29). */
        uint8_t* o = out;
        for (size_t i = 0; i < (size_t)w * h; i++, o += 4) {
            const uint32_t l = texels[2 * i], a = texels[2 * i + 1];
            uint32_t v = l << 8 | l;
            v = v << 16 | v;
            v = (v & 0xFFFFFF00u) | a; /* bytes l, l, l, a in memory order on the PPU (big-endian) */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            *(uint32_t*)o = v; /* out is malloc'd: word-aligned */
#else
            o[0] = (uint8_t)(v >> 24), o[1] = (uint8_t)(v >> 16), o[2] = (uint8_t)(v >> 8), o[3] = (uint8_t)v;
#endif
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
uint32_t gTexRegistrations; /* textures handed over, ever (session.c: the slow steps at a scene's start) */
static uint32_t gSourceCount;
/* A backend that keeps its own copy (the RSX) lets the core's go. */
void render_forget_cpu_copies(RTexture* t) {
    if (t->source) gSourceBytes -= t->source_size, gSourceCount--;
    if (t->rgba && gRgbaBytes >= (uint64_t)t->width * t->height * 4) gRgbaBytes -= (uint64_t)t->width * t->height * 4;
    smg_big_free(t->rgba);
    smg_big_free(t->source);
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
uint32_t gDxtEncoded, gDxtEncodedKB, gDxtEncodeUs, gDxtCheckGood, gDxtCheckBad;
int gDxtCheck; /* opt dxtcheck 1: every SPU-encoded level encoded by the PPU too and compared */
int spu_dxt_encode(const uint8_t* rgba, uint32_t w, uint32_t h, int alpha, uint8_t* out); /* spu_jobs.c */
static uint8_t* encode_record(const NebulaTextureImage* image, uint32_t* size) {
    extern int gDxtOff;
    if (gDxtOff || image->format != NEBULA_TEXTURE_IMAGE || image->size < NEBULA_TEXTURE_HEADER) return NULL;
    const NebulaTexture* rec = nebula_texture_record(image->bytes);
    if (!rec || rec->layout != NEBULA_TEXTURE_RGBA8 || rec->source_format != 14 /* GX CMPR */) return NULL;
    const uint32_t w = rec->width, h = rec->height;
    if (w < 4 || h < 4 || (w & (w - 1)) || (h & (h - 1)) || w > 4096 || h > 4096) return NULL;
    extern int gEnhMips; /* render_rsx.c: the cook's generated levels kept too (sampled where Nebula's enhanced mipmaps would) */
    const int generated = (rec->flags & NEBULA_TEXTURE_GENERATED_LEVELS) != 0;
    uint32_t levels = generated && !gEnhMips ? 1 : rec->levels;
    if (levels < 1) levels = 1;
    while (levels > 1 && nebula_texture_level_bytes(w, h, levels, NEBULA_TEXTURE_RGBA8) > image->size - NEBULA_TEXTURE_HEADER) levels--;
    if (nebula_texture_level_bytes(w, h, levels, NEBULA_TEXTURE_RGBA8) > image->size - NEBULA_TEXTURE_HEADER) return NULL;
    const uint8_t* texels = (const uint8_t*)image->bytes + NEBULA_TEXTURE_HEADER;
    const int alpha = dxt_alpha_kind(texels, w * h);
    if (alpha == 2) return NULL;
    const uint64_t t0 = smg_now_ns();
    const uint32_t block = alpha ? 16u : 8u, bytes = dxt_bytes(w, h, levels, block);
    uint8_t* out = (uint8_t*)smg_big_alloc(NEBULA_TEXTURE_HEADER + bytes); /* the SPUs write its blocks (16-byte DMA): 128-byte aligned */
    if (!out) return NULL;
    memcpy(out, rec, NEBULA_TEXTURE_HEADER);
    NebulaTexture* hdr = (NebulaTexture*)out;
    hdr->layout = alpha ? (uint8_t)LAYOUT_DXT5 : (uint8_t)NEBULA_TEXTURE_BLOCK4;
    hdr->levels = levels;
    hdr->flags = generated && levels > 1 ? NEBULA_TEXTURE_GENERATED_LEVELS : 0;
    hdr->size = NEBULA_TEXTURE_HEADER + bytes;
    uint8_t* o = out + NEBULA_TEXTURE_HEADER;
    const uint8_t* in = texels;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        if (l && dxt_alpha_kind(in, lw * lh) > alpha) { levels = l; hdr->levels = l; break; } /* a level the first's form can't hold */
        extern int gDxtCheck;
        int spu = spu_dxt_encode(in, lw, lh, alpha, o);
        if (spu && gDxtCheck) { /* debug: the PPU's bytes beside the SPU's */
            static uint8_t* check; static uint32_t checkSize;
            const uint32_t need = dxt_bytes(lw, lh, 1, block);
            if (need > checkSize) free(check), check = (uint8_t*)malloc(need), checkSize = check ? need : 0;
            if (check) {
                dxt_encode_level(in, lw, lh, alpha, check);
                if (memcmp(check, o, need)) gDxtCheckBad++, smg_log("[dxt] SPU and PPU blocks differ: %ux%u alpha %d\n", lw, lh, alpha);
                else gDxtCheckGood++;
            }
        }
        o += spu ? dxt_bytes(lw, lh, 1, block) : dxt_encode_level(in, lw, lh, alpha, o);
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
    smg_big_free(t->source);
    smg_big_free(t->rgba);
    t->rgba = NULL;
    t->backend = NULL;
    uint32_t encodedSize = 0;
    uint8_t* encoded = encode_record(image, &encodedSize);
    if (encoded) {
        t->source = encoded;
        gSourceBytes += encodedSize, gSourceCount++;
        t->source_size = encodedSize;
    } else {
        t->source = (uint8_t*)smg_big_alloc(image->size ? image->size : 1);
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
    gRegisteredBytes += image->size, gTexRegistrations++;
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
            smg_big_free(made.rgba);
        }
    }
    const uint32_t id = gTextures_add(&t);
    if (!id) { smg_big_free(t.source); return 0; }
    if (gTexturesStable != 1) gMemoEpoch++; /* the textures' records may have moved (kept draws point at them) */
    if (gWarmTail - gWarmHead < WARM_QUEUE) {
        gWarmQueue[gWarmTail % WARM_QUEUE] = id;
        __sync_synchronize(); /* the render thread reads the queue up to the tail */
        gWarmTail++;
    }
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
    gMemoEpoch++;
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
    smg_big_free(gTextures[texture - 1].rgba);
    smg_big_free(gTextures[texture - 1].source);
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
/* Which passes of a list read each target (bit = pass number, lists of up to 128 passes): a frame copy is made only when
   an item after it reads it (debug: opt copyskipoff 1 makes every copy again). */
int gCopySkipOff;
uint32_t gCopySkipped, gCopyMade, gCopyLate;
static uint64_t gTargetReads[MAX_TARGETS][2];
void render_rsx_copy_prev(RTexture* target, uint32_t w, uint32_t h) __attribute__((weak)); /* render_rsx.c */
struct Table;
static void target_reads_scan(const NebulaFrameList* l);
/* Read by any item of this frame's list: also one in a pass before the copy (Honeyhive's water reads the copy the frame
   before made, 2026-12-19), whose next frame must find this frame's copy made. */
/* A depth clear nothing reads (2026-12-22: the game clears depth before the 2D layout, MR::clearZBuffer, and the layout
   neither tests nor writes it: 0.41 ms of the RSX at 1080p every frame): whether a draw after pass `at`, up to the next
   depth clear, tests or writes depth or stencil (targets share the frame's depth, so theirs count). */
int gDepthClearKeep; /* debug: every depth clear made, as before */
int gClearFillKeep; /* debug: flat colours of alpha zero drawn, as before */
uint32_t gClearFills, gClearFillNotes;
uint32_t gDepthClearsSkipped;
static int depth_used_after(const NebulaFrameList* l, uint32_t at) {
    if (gDepthClearKeep) return 1;
    for (uint32_t i = at + 1; i < l->pass_count; i++) {
        const NebulaFramePass* pass = &l->passes[i];
        if (pass->kind == NEBULA_PASS_CLEAR && (pass->clear_channels & 4) && pass->target == 0) return 0;
        if (pass->kind != NEBULA_PASS_DRAW) continue;
        if (pass->load && pass->target == 0) return 0;
        for (uint32_t k = 0; k < pass->item_count; k++) {
            const NebulaFrameItem* it = &l->items[pass->first_item + k];
            if (it->pipeline == 0 || it->pipeline > gPipelinesCount) return 1;
            const uint32_t state = gPipelines[it->pipeline - 1].desc.state;
            /* a test that always passes reads nothing; a write alone matters only to a later test (which counts) */
            if (((state >> 10 & 1u) && (state >> 11 & 7u) != NEBULA_COMPARE_ALWAYS) || (state >> 20 & 3u)) return 1;
        }
    }
    return 0;
}

static int target_read_after(uint32_t target, uint32_t pass) {
    (void)pass;
    const uint64_t* r = gTargetReads[target & (MAX_TARGETS - 1)];
    return (r[0] | r[1]) != 0;
}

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
    Table t = {(NebulaFrameTexture*)malloc(sizeof(NebulaFrameTexture) * (count ? count : 1)), count, 0};
    if (count) memcpy(t.list, list, sizeof(NebulaFrameTexture) * count);
    for (uint32_t k = 0; k < count; k++) t.has_target |= (list[k].texture & 0x80000000u) != 0;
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
    gMemoEpoch++;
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

int gMirrorCull; /* opt mirrorcull 1: mirrored meshes' culls swapped (default off until the console's pictures show it right) */
uint32_t gMirrorCulls;
int gRingFlatOff; /* opt ringflatoff 1: flat-colour ring draws shaded by the PPU again (through the RSX placed route they were no faster; read as written they are, render_rsx.c) */
uint32_t gRingFlatDraws;
int gPaletteCpu = 1; /* draw matrices composed on the PPU: staging each for the SPU palette job cost more than the products (2026-12-19: render thread -1.8 ms in Honeyhive). opt palettecpu 0: through the SPU jobs again */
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
        if (!gPaletteCpu && compose_palette(l,b,h,d,view,place)) continue; /* opt palettecpu 1: every matrix made here */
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

/* The blocks' rows made by the RSX backend's SPU while the render thread goes on (render_rsx.c render_rsx_rows_async):
   whatever reads a block's rows here first makes sure the SPU has made them (rows_need). opt rowsppu 1: made here. */
uint32_t render_rsx_rows_async(const void*, uint32_t, const void*, uint32_t, const void*, uint32_t, uint32_t, void*, const uint32_t*, const uint32_t*, uint32_t) __attribute__((weak));
uint32_t render_rsx_rows_done(uint32_t ticket) __attribute__((weak));
int gRowsPpu;
static uint32_t gRowsTicket, gRowsMade, gRowsWaits, gRowsAsyncFrames, gRowsLate;
static uint64_t gRowsWaitNs;
static const NebulaFrameList* gRowsList;
static void compose_block(const NebulaFrameList* l, const NebulaFrameBlock* b, float (*out)[4]);
static void rows_wait(uint32_t block) {
    const uint64_t t = smg_now_ns();
    gRowsWaits++;
    for (uint32_t spins = 0;; spins++) {
        const uint32_t done = render_rsx_rows_done(gRowsTicket);
        if (done == 0xFFFFFFFFu) { gRowsTicket = 0; break; }
        if (done > block) { gRowsMade = done; break; }
        if (smg_now_ns() - t > 50000000ull) {
            /* the SPU does not answer: the rows are made here (the same values, whoever writes them) */
            for (uint32_t b = 0; b < gRowsList->block_count; b++) compose_block(gRowsList, &gRowsList->blocks[b], gRows + gBlockRows[b]);
            gRowsTicket = 0, gRowsLate++;
            break;
        }
        for (volatile int pause = 0; pause < 20; pause++) {}
    }
    gRowsWaitNs += smg_now_ns() - t;
}
/* A block read before the SPU has made it is made here, as before (the same rows to the last bits or nearly: the RSX
   alone reads them), instead of waiting: the first build waited, 0.8 ms a frame in Honeyhive, all that the SPU had
   saved. The SPU soon runs ahead of the items. A block that takes its normal rows from another is waited for. */
static uint32_t gRowsHelped;
static inline void rows_need(uint32_t block) {
    if (!gRowsTicket || block < gRowsMade) return;
    const uint32_t done = render_rsx_rows_done(gRowsTicket);
    if (done == 0xFFFFFFFFu) { gRowsTicket = 0; return; }
    gRowsMade = done;
    if (block < done) return;
    if (block < gRowsList->block_count && gRowsList->blocks[block].normals_from == NONE32) {
        compose_block(gRowsList, &gRowsList->blocks[block], gRows + gBlockRows[block]);
        gRowsHelped++;
        return;
    }
    rows_wait(block);
}
static inline void rows_need_all(void) {
    if (gRowsTicket) rows_wait(0xFFFFFFFEu);
}
/* debug (opt blockprobe N): every N frames, the frame's blocks with calc_mode 2 (Mario's silhouette, his shadows) and
   those with the same joint count: joint 0's place in eye space (view * base * joint for 2, view * joint for 0), and
   the base's rows, to see whether the silhouette lands on Mario (Sweet Sweet's wall slide, 2026-12-29) */
int gBlockProbe;
/* opt texgenscale 1: rc[5].y = 1, the projected texgen of vprograms3.bin's programs scaled by its q row's size (the RSX
   drew Good Egg's sea of clouds with staircase edges from s, t, q up to 3.7e5; tools/hlsl_to_cg_vertex.py texgen_scale) */
int gTexgenScale;
static uint32_t gFrame;
static void block_probe(const NebulaFrameList* l) {
    if (!gBlockProbe || gFrame % (uint32_t)gBlockProbe) return;
    uint32_t joints2 = 0, shown = 0;
    for (uint32_t b = 0; b < l->block_count; b++) if (l->blocks[b].calc_mode == 2) { joints2 = l->blocks[b].joint_count; break; }
    if (!joints2) return;
    for (uint32_t b = 0; b < l->block_count && shown < 10; b++) {
        const NebulaFrameBlock* k = &l->blocks[b];
        if (k->calc_mode != 2 && k->joint_count != joints2) continue;
        shown++;
        M34 m, vb;
        const float(*view)[4] = k->camera != NONE32 && k->calc_mode != 1 && k->camera < l->camera_count ? l->cameras[k->camera].view : NULL;
        const float(*j0)[4] = k->joints ? k->joints : NULL;
        if (!j0) { smg_log("[block] frame %u block %u calc %u: no joints\n", gFrame, b, k->calc_mode); continue; }
        if (k->calc_mode == 2) { if (view) mul34(view, k->base, vb); else memcpy(vb, k->base, sizeof(vb)); mul34(vb, j0, m); }
        else if (view) mul34(view, j0, m);
        else memcpy(m, j0, sizeof(m));
        smg_log("[block] frame %u block %u model %u calc %u joints %u camera %u flags %x: joint 0 at eye %.1f %.1f %.1f (axes %.2f %.2f %.2f); "
                "base %.3f %.3f %.3f %.1f / %.3f %.3f %.3f %.1f / %.3f %.3f %.3f %.1f; joint 0 %.1f %.1f %.1f\n",
                gFrame, b, k->model, k->calc_mode, k->joint_count, k->camera, k->flags, m[0][3], m[1][3], m[2][3],
                sqrtf(m[0][0] * m[0][0] + m[1][0] * m[1][0] + m[2][0] * m[2][0]), sqrtf(m[0][1] * m[0][1] + m[1][1] * m[1][1] + m[2][1] * m[2][1]),
                sqrtf(m[0][2] * m[0][2] + m[1][2] * m[1][2] + m[2][2] * m[2][2]),
                k->base[0][0], k->base[0][1], k->base[0][2], k->base[0][3], k->base[1][0], k->base[1][1], k->base[1][2], k->base[1][3],
                k->base[2][0], k->base[2][1], k->base[2][2], k->base[2][3], j0[0][3], j0[1][3], j0[2][3]);
    }
}
static void list_rows(const NebulaFrameList* l) {
    block_probe(l);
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
        free(gRows); /* every row is written anew each frame; 128-byte aligned for the SPU's transfers */
        gRows = (float(*)[4])memalign(128, (sizeof(float[4]) * gRowsCap + 127u) & ~(size_t)127u);
    }
    gRowsTicket = 0, gRowsMade = 0, gRowsList = l;
#if defined(__PPU__)
    if (!gRowsPpu && render_rsx_rows_async && l->block_count && l->block_count <= 1024u) { /* ENC_ROWS_BLOCKS */
        int fits = 1;
        for (uint32_t b = 0; b < l->block_count && fits; b++) fits = gBlockMatrices[b] <= 256u && l->blocks[b].joint_count <= 256u;
        /* each block's model file, looked up here (the registry may move while the SPU works) */
        static uint32_t* sFiles;
        static uint32_t sFilesCap;
        if (fits && l->block_count > sFilesCap) {
            sFilesCap = l->block_count * 2;
            free(sFiles);
            sFiles = (uint32_t*)memalign(128, ((size_t)sFilesCap * 4u + 127u) & ~(size_t)127u);
        }
        if (fits && sFiles) {
            for (uint32_t b = 0; b < l->block_count; b++) sFiles[b] = l->blocks[b].model ? (uint32_t)(uintptr_t)model_of(l->blocks[b].model) : 0u;
            gRowsTicket = render_rsx_rows_async(l->blocks, l->block_count, l->cameras, l->camera_count, sFiles, 0, 0, gRows, gBlockRows, gBlockMatrices, gMemoEpoch);
        }
        if (gRowsTicket) gRowsAsyncFrames++;
    }
#endif
    if (!gRowsTicket) {
    for (uint32_t b = 0; b < l->block_count; b++) compose_block(l, &l->blocks[b], gRows + gBlockRows[b]);
#if defined(__PPU__)
    spu_palette_flush();
#endif
    }
    for (uint32_t b = 0; !gRowsTicket && b < l->block_count; b++) {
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

/* opt zclip (2026-12-30, the skies' grain): 1 the RSX clips at near and far itself (render_rsx.c, instead of clamping
   depth); 2 also the far plane at infinity (the depth row's eye-z term 0: depth f/d, 0.0001 off the game's), so the
   skies just past far stay. */
int gZClip;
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
        if (gZClip >= 2) p->m[2][2] = 0.0f;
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
int gStreamZRaw; /* vertex_stream.h */
static int gForceCpuClip; /* this draw cut at the near plane here (opt nearclip, near_clip_wanted) */
static uint32_t clip_triangles(const Proj* p, const RVertex* in, uint32_t n, int near_too, const RVertex** result) {
    if (gRsxClips && !gRsxClipsOff && !gForceCpuClip) { *result = in; return n - n % 3; }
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


/* One triangle cut at the near plane and behind the eye, as clip_triangles does it; its polygon's corners in pixels.
   Returns the corner count (0: nothing left). */
static int clip_one(const Proj* p, const RVertex* a, const RVertex* b, const RVertex* c, RVertex poly[2][9], int* which) {
    int pn = 3, cur = 0;
    poly[0][0] = *a, poly[0][1] = *b, poly[0][2] = *c;
    for (int plane = 0; plane < 2 && pn >= 3; plane++) {
        const RVertex* src = poly[cur];
        RVertex* dst = poly[cur ^ 1];
        int dn = 0;
        for (int k = 0; k < pn; k++) {
            const RVertex *u = &src[k], *w = &src[(k + 1) % pn];
            const float du = plane_dist(u, plane, 1), dw = plane_dist(w, plane, 1);
            if (du >= 0) dst[dn++] = *u;
            if ((du >= 0) != (dw >= 0)) lerp_vertex(u, w, du / (du - dw), &dst[dn++]);
        }
        pn = dn;
        cur ^= 1;
    }
    if (pn < 3) return 0;
    for (int k = 0; k < pn; k++) to_pixels(p, poly[cur][k].v.pos, &poly[cur][k]);
    *which = cur;
    return pn;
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
    for (uint32_t k = end; k > (end > 32 ? end - 32 : 0) && at + 1 < size; k--) { /* newest first */
        const RenderStep* r = &gRenderHistory[(k - 1) & 31u];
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

static uint32_t gUnorm8Bits[256] __attribute__((aligned(128))), gIndexBits[1024];
static int gWordTables;
/* The plan of a mesh's packed vertices (skin_job.h MeshWordsPlan): where each word comes from, after gather_inputs'
   order (a later input wins). The PPU runs it (mesh_words_run) and so does the skinning SPU (opt meshspu): one rule. */
static int gpu_fetch_plan(const void* ctx, const uint8_t offset[8], uint32_t floats, void* planOut) {
    static const uint8_t source[8] = {0, 3, 4, 8, 12, 16, 18, 20};
    static const uint8_t sizes[8] = {3, 1, 3, 4, 4, 2, 2, 2};
    MeshWordsPlan* p = (MeshWordsPlan*)planOut;
    const GpuFetch* f = (const GpuFetch*)ctx;
    const NebulaModelMesh* mesh = f->mesh;
    if (!gWordTables) {
        for (uint32_t k = 0; k < 256; k++) { const float v = rd_unorm8((uint8_t)k); memcpy(&gUnorm8Bits[k], &v, 4); }
        for (uint32_t k = 0; k < 1024; k++) { const float v = (float)k; memcpy(&gIndexBits[k], &v, 4); }
        gWordTables = 1;
    }
    memset(p, 0, sizeof(*p));
    const uint8_t* bases[4] = {f->file + mesh->positions_at, mesh->attributes_at ? f->file + mesh->attributes_at : NULL,
                               f->own_matrix ? f->file + mesh->matrices_at : NULL, mesh->further_at ? f->file + mesh->further_at : NULL};
    const uint32_t strides[4] = {12, 24, 4, mesh->further_stride};
    for (uint32_t k = 0; k < 4; k++) p->base[k] = (uint64_t)(uintptr_t)bases[k], p->stride[k] = strides[k];
    p->table = (uint64_t)(uintptr_t)gUnorm8Bits, p->floats = floats, p->usable = f->usable, p->preskin = (uint32_t)(f->preskin != 0);
    struct { uint8_t stream, kind, slot; uint32_t offset; } ops[16];
    uint32_t nops = 0;
    for (uint32_t i = 0; i < f->pl->desc.input_count && nops < 16; i++) { /* gather_inputs' cases, in its order */
        const NebulaLayoutInput* li = &f->pl->inputs[i];
        if (li->stream >= 4 || !bases[li->stream]) continue;
        uint8_t kind = 0, slot = 0;
        if (li->semantic == NEBULA_INPUT_NORMAL && li->format == 0) kind = 1, slot = 4;
        else if ((li->semantic == NEBULA_INPUT_COLOR0 || li->semantic == NEBULA_INPUT_COLOR1) && li->format == 2)
            kind = 2, slot = li->semantic == NEBULA_INPUT_COLOR0 ? 8 : 12;
        else if (li->semantic >= NEBULA_INPUT_COORD0 && li->semantic < NEBULA_INPUT_COORD0 + 3 && li->format == 1)
            kind = 3, slot = (uint8_t)(16 + 2 * (li->semantic - NEBULA_INPUT_COORD0)); /* gpu_fetch keeps coordinates 0-2 */
        if (!kind) continue;
        ops[nops].stream = li->stream, ops[nops].offset = li->offset, ops[nops].kind = kind, ops[nops].slot = slot;
        nops++;
    }
    /* each of the 22 input words: 0 a constant (value), 1 a stream word, 2 a colour byte, 3 the matrix number */
    struct { uint8_t kind, stream; uint32_t arg; } src[22];
    for (uint32_t k = 0; k < 22; k++) src[k].kind = 0, src[k].stream = 0, src[k].arg = k >= 8 && k < 12 ? 0x3f800000u : 0u;
    for (uint32_t k = 0; k < 3; k++) src[k].kind = 1, src[k].stream = 0, src[k].arg = 4 * k;
    if (f->own_matrix) src[3].kind = 3, src[3].stream = 2, src[3].arg = 0;
    for (uint32_t k = 0; k < nops; k++) {
        const uint32_t n = ops[k].kind == 1 ? 3 : ops[k].kind == 2 ? 4 : 2;
        for (uint32_t j = 0; j < n; j++) {
            src[ops[k].slot + j].kind = ops[k].kind == 2 ? 2 : 1;
            src[ops[k].slot + j].stream = ops[k].stream;
            src[ops[k].slot + j].arg = ops[k].offset + (ops[k].kind == 2 ? j : 4 * j);
        }
    }
    int clean = 1; /* every word inside the vertex (the SPU's condition; the PPU writes as it always did) */
    for (uint32_t k = 0; k < 8; k++) {
        if (offset[k] == 0xff) continue;
        for (uint32_t j = 0; j < sizes[k] && p->nops < MESH_WORDS_MAX; j++) {
            const uint32_t from = source[k] + j, dst = offset[k] + j;
            if (dst >= floats) clean = 0;
            MeshWordsOp* o = &p->ops[p->nops++];
            o->kind = src[from].kind, o->stream = src[from].stream, o->dst = (uint8_t)dst, o->arg = src[from].arg;
        }
    }
    return clean;
}
/* A plan's vertices first .. first + count - 1 into `out` (`floats` words each), word stores only: RSX memory takes no
   64-bit unaligned ones, and nothing is stored and read back (no store forwarding on the PPU: ~40 cycles a word). */
void mesh_words_run(const MeshWordsPlan* p, uint32_t first, uint32_t count, uint32_t* out, int prefetch) {
    struct { uint32_t dst; const uint8_t* base; uint32_t stride; } raw[MESH_WORDS_MAX], byt[MESH_WORDS_MAX];
    struct { uint32_t dst, value; } cst[MESH_WORDS_MAX];
    uint32_t nraw = 0, nbyt = 0, ncst = 0, matrixDst = 0xffffffffu;
    for (uint32_t k = 0; k < p->nops; k++) {
        const MeshWordsOp* o = &p->ops[k];
        const uint8_t* b = (const uint8_t*)(uintptr_t)p->base[o->stream];
        if (o->kind == 1) raw[nraw].dst = o->dst, raw[nraw].base = b + o->arg, raw[nraw].stride = p->stride[o->stream], nraw++;
        else if (o->kind == 2) byt[nbyt].dst = o->dst, byt[nbyt].base = b + o->arg, byt[nbyt].stride = p->stride[o->stream], nbyt++;
        else if (o->kind == 3) matrixDst = o->dst;
        else cst[ncst].dst = o->dst, cst[ncst].value = o->arg, ncst++;
    }
    const uint8_t* b0 = (const uint8_t*)(uintptr_t)p->base[0];
    const uint8_t* b1 = (const uint8_t*)(uintptr_t)p->base[1];
    const uint8_t* b2 = (const uint8_t*)(uintptr_t)p->base[2];
    const uint8_t* b3 = (const uint8_t*)(uintptr_t)p->base[3];
    const uint32_t* table = (const uint32_t*)(uintptr_t)p->table;
    for (uint32_t v = first; v < first + count; v++) {
        if (prefetch) { /* the streams 512 bytes ahead */
            __builtin_prefetch(b0 + (size_t)v * 12 + 512);
            if (b1) __builtin_prefetch(b1 + (size_t)v * 24 + 512);
            if (b3) __builtin_prefetch(b3 + (size_t)v * p->stride[3] + 512);
        }
        volatile uint32_t* o = out + (size_t)(v - first) * p->floats;
        for (uint32_t k = 0; k < nraw; k++) {
            uint32_t word;
            memcpy(&word, raw[k].base + (size_t)v * raw[k].stride, 4);
            o[raw[k].dst] = word;
        }
        for (uint32_t k = 0; k < nbyt; k++) o[byt[k].dst] = table[byt[k].base[(size_t)v * byt[k].stride]];
        for (uint32_t k = 0; k < ncst; k++) o[cst[k].dst] = cst[k].value;
        if (matrixDst != 0xffffffffu) {
            uint32_t dm;
            memcpy(&dm, b2 + (size_t)v * 4, 4);
            if (p->preskin) o[matrixDst] = dm;
            else {
                if (dm >= p->usable) dm = 0;
                if (dm < 1024) o[matrixDst] = gIndexBits[dm];
                else { const float fd = (float)dm; uint32_t b; memcpy(&b, &fd, 4); o[matrixDst] = b; }
            }
        }
    }
}
/* gpu_fetch then gpu_input_pack, in integer words (2026-12-29): the per-vertex path stored ~30 floats through memcpy,
   divided each colour byte by 255 and read every float back as a word: load-hit-store stalls on the PPU, ~1 us a vertex,
   60-100 ms of a stage's first frame. Here the floats' bits move as words; a colour byte's word comes from a table of
   b / 255.0f, the matrix number's from one of (float)k: the same bits. opt fetchwordsoff: the old way. */
static void gpu_fetch_words(const void* ctx, uint32_t first, uint32_t count, const uint8_t offset[8], uint32_t floats, uint32_t* out) {
    MeshWordsPlan p;
    extern int gFetchPrefetchOff;
    (void)gpu_fetch_plan(ctx, offset, floats, &p);
    mesh_words_run(&p, first, count, out, !gFetchPrefetchOff);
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
int smg_site_cpu_on(void) { return gSiteCpuOn; } /* the game does not make the fur layers' draws while they are left out (FurCtrl.cpp) */
uint32_t gWideVertices; /* widened line and point corners placed this report */
static uint16_t gRingSeq[RING_GPU_MAX];
uint32_t gRingGpuDraws, gRingGpuVertices; /* the [perf] line */
int gRawRingOff; /* debug: ring draws' vertices fetched and placed on the PPU again */
int gRingGpuOff; /* debug: ring draws' vertex programs on the CPU again */

#include "hybrid_shaders.h"
void render_rsx_pass_stamp(uint32_t kind, uint32_t target, uint32_t items) __attribute__((weak)); /* render_rsx.c: the lab's RSX profile by pass */
int gHybridWorldOff; /* debug: skinned meshes whose programs read world rows back on the CPU */
static int hybrid_ok(uint64_t id) { return hybrid_shader(id) || (!gHybridWorldOff && hybrid_shader_world(id)); }
int render_rsx_written_rows(uint64_t vertex_program); /* render_rsx.c: -1 when the RSX has no vertex program for it */

#ifndef SMG_GPU_OFF
#define SMG_GPU_OFF 0
#endif
int gGpuOff = SMG_GPU_OFF; /* debug (debug.c): the CPU transforms everything */
int gRowsOff; /* debug: the staged constant rows written whole for every draw (as before 2026-12-19) */
/* debug (debug.c): the Sun, its glare and the water (the materials that look wrong on the PS3) take the CPU's vertex path, the
   rest stays on the RSX; and the first draws of each are logged (their rows and shaded vertices). */
int gSuspectCpu = 0;
static int suspect_material(uint64_t pixel) {
    return pixel == 0x99265d76e8ece1efull || pixel == 0xd21bc1528a941fb6ull || pixel == 0x3cfbd10ca5507e11ull ||
           pixel == 0xc6c870633469b505ull || pixel == 0x056bbfd4e15b15aeull ||
           /* Peach's castle lake (2026-11-28): the screen-copy bottom, its pattern layers and the shine */
           pixel == 0xfca1149b55822346ull || pixel == 0x791a8f056a059f54ull || pixel == 0x120591cfd7ba9085ull ||
           /* the crystals (2026-12-22): the refracting body and the highlight */
           pixel == 0xe73544dec343e3b4ull || pixel == 0x2f3788d425bcadf8ull;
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


/* Particles on the RSX (particle_rsx.vcg): the draw goes to the backend whole, with the game's rows and the corner table;
   no vertex is made here or by the SPUs. Only when every particle of the draw has the same coordinate mode (the program's
   rc[5]), and the backend takes it (gPartRefused: else the expansion below as before). Debug: opt partcpu 1. */
int gPartCpu, gPartRefused, gPartCheck;
static uint32_t gPartRsxMixed, gPartChecked;
static float gPartCheckPos, gPartCheckUv;
void render_part_report(void) {
    smg_log("[part-check] %u draws checked: largest clip difference %g (of w), coordinates %g; %u draws with mixed modes (expanded as before)\n", gPartChecked, (double)gPartCheckPos, (double)gPartCheckUv, gPartRsxMixed);
    gPartChecked = gPartRsxMixed = 0, gPartCheckPos = gPartCheckUv = 0.0f;
}
static int particle_rsx(RDraw* d, const Proj* p, uint32_t total) {
    const PartDraw* s = &sPart;
    if (!s->verts || s->verts > PARTICLE_MAX_VERTS) return 0;
    const uint32_t count = total / s->verts;
    if (!count) return 0;
    const float(*r)[4] = s->l->instance_rows + s->it->ring_at;
    uint32_t mode;
    memcpy(&mode, &r[9][2], sizeof(mode));
    for (uint32_t g = 1; g < count; g++) {
        uint32_t m;
        memcpy(&m, &r[(size_t)g * s->per + 9][2], sizeof(m));
        if (m != mode) { gPartRsxMixed++; return 0; }
    }
    static RParticles rp;
    rp.rows = r, rp.count = count, rp.per = s->per, rp.verts = s->verts, rp.mode = mode == 1u ? 1u : mode == 2u ? 2u : 0u;
    const float(*m)[4] = s->m;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            rp.clip[i][j] = p->m[i][0] * m[0][j] + p->m[i][1] * m[1][j] + p->m[i][2] * m[2][j] + (j == 3 ? p->m[i][3] : 0.0f);
    rp.vx = p->vx, rp.vy = p->vy, rp.vw = p->vw, rp.vh = p->vh;
    memcpy(rp.pp, s->pp, sizeof(float[4]) * s->verts);
    memcpy(rp.st, s->st, sizeof(float[2]) * s->verts);
    if (gPartCheck) {
        /* opt partcheck 1: the vertex program's math (particle_rsx.vcg) on the PPU against particle_chunk's, for the
           draw's first particle (all its corners): the largest difference in the clip place, coordinates and colours. */
        static RVertex ref[PARTICLE_MAX_VERTS];
        {
            /* particle_chunk without the SPU paths: the PPU loop (the reference) */
            const float(*r0)[4] = r;
            float A[3][4], C[4][4];
            for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++)
                A[i][j] = m[i][0] * r0[0][j] + m[i][1] * r0[1][j] + m[i][2] * r0[2][j] + (j == 3 ? m[i][3] : 0.0f);
            for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++)
                C[i][j] = p->m[i][0] * A[0][j] + p->m[i][1] * A[1][j] + p->m[i][2] * A[2][j] + (j == 3 ? p->m[i][3] : 0.0f);
            for (uint32_t v = 0; v < s->verts; v++) {
                const float* pp = s->pp[v];
                const float* st = s->st[v];
                float uv[2] = {st[0], st[1]}, q = 1.0f;
                if (rp.mode == 1u) {
                    uv[0] = r0[6][0] * st[0] + r0[6][1] * st[1] + r0[6][2] + r0[6][3];
                    uv[1] = r0[7][0] * st[0] + r0[7][1] * st[1] + r0[7][2] + r0[7][3];
                } else if (rp.mode == 2u) {
                    uv[0] = r0[6][0] * pp[0] + r0[6][1] * pp[1] + r0[6][2] * pp[2] + r0[6][3];
                    uv[1] = r0[7][0] * pp[0] + r0[7][1] * pp[1] + r0[7][2] * pp[2] + r0[7][3];
                    q = r0[8][0] * pp[0] + r0[8][1] * pp[1] + r0[8][2] * pp[2] + r0[8][3];
                }
                for (int i = 0; i < 4; i++) ref[v].v.pos[i] = C[i][0] * pp[0] + C[i][1] * pp[1] + C[i][2] * pp[2] + C[i][3];
                ref[v].v.uv[0][0] = uv[0], ref[v].v.uv[0][1] = uv[1], ref[v].v.uv[0][2] = q;
            }
        }
        for (uint32_t v = 0; v < s->verts; v++) {
            /* the vertex program, as written */
            const float* pp = s->pp[v];
            const float* st = s->st[v];
            const float P4[4] = {pp[0], pp[1], pp[2], 1.0f};
            float local[4], clip[4];
            for (int i = 0; i < 3; i++) local[i] = r[i][0] * P4[0] + r[i][1] * P4[1] + r[i][2] * P4[2] + r[i][3];
            local[3] = 1.0f;
            for (int i = 0; i < 4; i++) clip[i] = rp.clip[i][0] * local[0] + rp.clip[i][1] * local[1] + rp.clip[i][2] * local[2] + rp.clip[i][3];
            const float s1[4] = {st[0], st[1], 1.0f, 1.0f};
            const float m1[2] = {r[6][0] * s1[0] + r[6][1] * s1[1] + r[6][2] + r[6][3], r[7][0] * s1[0] + r[7][1] * s1[1] + r[7][2] + r[7][3]};
            const float m2[3] = {r[6][0] * P4[0] + r[6][1] * P4[1] + r[6][2] * P4[2] + r[6][3], r[7][0] * P4[0] + r[7][1] * P4[1] + r[7][2] * P4[2] + r[7][3],
                                 r[8][0] * P4[0] + r[8][1] * P4[1] + r[8][2] * P4[2] + r[8][3]};
            const float w0 = rp.mode == 0, w1 = rp.mode == 1, w2 = rp.mode == 2;
            const float uv[3] = {st[0] * w0 + m1[0] * w1 + m2[0] * w2, st[1] * w0 + m1[1] * w1 + m2[1] * w2, w0 + w1 + m2[2] * w2};
            for (int i = 0; i < 4; i++) {
                const float e = fabsf(clip[i] - ref[v].v.pos[i]) / (fabsf(ref[v].v.pos[3]) + 1e-3f);
                if (e > gPartCheckPos) gPartCheckPos = e;
            }
            for (int i = 0; i < 3; i++) {
                const float e = fabsf(uv[i] - ref[v].v.uv[0][i]);
                if (e > gPartCheckUv) gPartCheckUv = e;
            }
        }
        gPartChecked++;
    }
    d->particles = &rp, d->vertices = NULL, d->vertex_count = count * s->verts;
    gPartRefused = 0;
    const uint64_t tBackend = smg_now_ns();
    gB->draw(d);
    gBackendNs += smg_now_ns() - tBackend;
    d->particles = NULL;
    if (gPartRefused) { gPartRefused = 0; return 0; }
    return 1;
}

static void prepare_particle_item(const NebulaFrameList *l,const NebulaFrameItem *it) {
 if(it->block<l->block_count)rows_need(it->block);
 if(gB->particles && !gPartCpu)return; /* the RSX expands them (particle_rsx) */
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
 if(it->block<l->block_count)rows_need(it->block);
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
 g.fetch=gpu_fetch;g.fetch_words=gpu_fetch_words;g.ctx=&fetch;g.dynamic=1;g.pose_rows=(const float(*)[4])(gRows+fetch.matrix_base);g.pose_matrices=usable;
 gB->prepare_gpu(&g);
}

/* Particle corner positions already contain the current game pose. Only wide
   point/line expansion remains unsupported; ordinary particle triangles/stripes
   use the written particle material and the normal ring geometry path. */
int gWideOff; /* debug: widened lines and points dropped again (as before 2026-11-27) */
/* A reader the frustum test will leave out (item_culled) reads nothing: a copy only such readers want is not made
   (2026-12-22; switch copycullkeep). The report frame lists each reader with its screen box. */
int gCopyCullKeep;
uint32_t gReadersCulled;
static int item_culled(const NebulaFrameList* l, const NebulaFramePass* pass, const NebulaFrameItem* it);
static int item_screen_box(const NebulaFrameList* l, const NebulaFrameItem* it, float box[4]);
extern int gReportScreen;
static void target_reads_scan(const NebulaFrameList* l) {
    memset(gTargetReads, 0, sizeof(gTargetReads));
    for (uint32_t i = 0; i < l->pass_count && i < 128; i++) {
        const NebulaFramePass* pass = &l->passes[i];
        if (pass->kind != NEBULA_PASS_DRAW) continue;
        for (uint32_t k = 0; k < pass->item_count; k++) {
            const NebulaFrameItem* it = &l->items[pass->first_item + k];
            if (it->textures == 0 || it->textures > gTablesCount) continue;
            const Table* tab = &gTables[it->textures - 1];
            if (!tab->has_target) continue;
            const int culled = !gCopyCullKeep && item_culled(l, pass, it);
            if (gReportScreen == 1) {
                float b[4] = {-1, -1, -1, -1};
                const int known = item_screen_box(l, it, b);
                const Pipeline* rp = it->pipeline && it->pipeline <= gPipelinesCount ? &gPipelines[it->pipeline - 1] : NULL;
                smg_log("[reader] pass %u item %u reads target %u: p%016llx mesh %08x flags %x, %s, box %s %d,%d - %d,%d\n", i, pass->first_item + k,
                        (unsigned)(tab->list[0].texture & (MAX_TARGETS - 1)), rp ? (unsigned long long)rp->desc.pixel : 0ull, it->mesh, it->flags,
                        culled ? "culled" : "drawn", known ? "" : "(unknown)", (int)b[0], (int)b[1], (int)b[2], (int)b[3]);
            }
            if (culled) { gReadersCulled++; continue; }
            for (uint32_t j = 0; j < tab->count && j < 8; j++)
                if (tab->list[j].texture & 0x80000000u) gTargetReads[tab->list[j].texture & (MAX_TARGETS - 1)][i >> 6] |= 1ull << (i & 63);
        }
    }
}

/* Where the frame's stencil can be set (2026-12-22): the screen box of every draw since the last stencil clear that adds
   to it or takes from it (its vertices, or its mesh's bounds under each matrix it can take, projected). A draw that
   passes only where the stencil is set (NEBULA_STENCIL_IF_SET: the shadow volumes' darkening, fillSilhouetteColor,
   Mario's shadow) is cut to that box: elsewhere every pixel failed its test, at full cost. sStState: 0 nothing set,
   1 the box, 2 anywhere (a point behind the eye, a draw into a target, instances). Switch: stencilboxoff. */
int gStencilBoxOff;
uint32_t gStencilBoxCut, gStencilBoxSkip, gStencilBoxWhole;
static int sStState = 2, sPassToFrame;
static float sStBox[4];
static const Proj* view_proj(const NebulaFrameList* l, uint32_t view);
static int item_screen_box(const NebulaFrameList* l, const NebulaFrameItem* it, float box[4]) {
    if (it->flags & NEBULA_ITEM_INSTANCES) return 0;
    const Proj* p = view_proj(l, it->view);
    const uint32_t matrices = gBlockMatrices[it->block];
    rows_need(it->block);
    float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
#define PUT(mm, x, y, z)                                                                                                   \
    do {                                                                                                                   \
        float e_[3], c_[4];                                                                                                \
        for (int r_ = 0; r_ < 3; r_++) e_[r_] = (mm)[r_][0] * (x) + (mm)[r_][1] * (y) + (mm)[r_][2] * (z) + (mm)[r_][3];   \
        for (int r_ = 0; r_ < 4; r_++) c_[r_] = p->m[r_][0] * e_[0] + p->m[r_][1] * e_[1] + p->m[r_][2] * e_[2] + p->m[r_][3]; \
        if (!(c_[3] > 1e-4f)) return 0;                                                                                    \
        const float sx_ = p->vx + (c_[0] / c_[3] * 0.5f + 0.5f) * p->vw, sy_ = p->vy + (0.5f - c_[1] / c_[3] * 0.5f) * p->vh; \
        if (!(sx_ > -1e7f && sx_ < 1e7f && sy_ > -1e7f && sy_ < 1e7f)) return 0;                                           \
        if (sx_ < lo[0]) lo[0] = sx_;                                                                                      \
        if (sx_ > hi[0]) hi[0] = sx_;                                                                                      \
        if (sy_ < lo[1]) lo[1] = sy_;                                                                                      \
        if (sy_ > hi[1]) hi[1] = sy_;                                                                                      \
    } while (0)
    if (it->flags & NEBULA_ITEM_RING) {
        if (it->matrix >= matrices || it->mesh < 12) return 0;
        const float(*mm)[4] = (const float(*)[4])gRows + gBlockRows[it->block] + it->matrix * ROWS_PER_MATRIX;
        const uint8_t* rb = (const uint8_t*)l->ring_vertices + it->ring_at;
        for (uint32_t k = 0; k < it->ring_count; k++) {
            float q[3];
            memcpy(q, rb + (size_t)k * it->mesh, sizeof(q));
            PUT(mm, q[0], q[1], q[2]);
        }
    } else {
        const uint8_t* file = NULL;
        const NebulaModelMesh* mesh = mesh_of(it->mesh, &file);
        if (!mesh) return 0;
        const int rigid = (it->flags & NEBULA_ITEM_ONE_MATRIX) || mesh->single_matrix != NEBULA_MODEL_NONE;
        if (rigid && it->matrix >= matrices) return 0;
        /* skinned: every vertex is a blend of its matrices' images of a point inside the bounds, so inside the box of
           all the matrices' images of the bounds */
        const uint32_t first = rigid ? it->matrix : 0, end = rigid ? it->matrix + 1 : matrices;
        if (end - first > 256) return 0;
        for (uint32_t j = first; j < end; j++) {
            const float(*mm)[4] = (const float(*)[4])gRows + gBlockRows[it->block] + j * ROWS_PER_MATRIX;
            for (int k = 0; k < 8; k++) PUT(mm, (k & 1) ? mesh->max[0] : mesh->min[0], (k & 2) ? mesh->max[1] : mesh->min[1], (k & 4) ? mesh->max[2] : mesh->min[2]);
        }
    }
#undef PUT
    if (hi[0] < lo[0]) return 0;
    box[0] = lo[0] - 2.0f, box[1] = lo[1] - 2.0f, box[2] = hi[0] + 2.0f, box[3] = hi[1] + 2.0f;
    return 1;
}

/* The bloom's glowing models (2026-12-22): the screen box of what the game draws between BLOOM_HOLD and BLOOM_NORMAL
   (black fills left out: they add no glow), for render_rsx.c's bloom to read, clear and add only there and round it
   (gGlowState 0 nothing drawn, 1 gGlowBox, 2 anywhere). */
float gGlowBox[4];
int gGlowState = 2;
uint32_t gGlowWhy[6]; /* why a frame's box was the whole screen: 1 two holds, 2 a clear, 3 a loading pass, 4 an item's box unknown, 5 no end */
static void glow_note(const NebulaFrameList* l, const NebulaFrameItem* it, int why) {
    gGlowWhy[why]++;
    static uint32_t sNotes;
    if (it && sNotes < 12 && (gFrame & 255u) == 0) {
        sNotes++;
        const Pipeline* pl = &gPipelines[it->pipeline - 1];
        smg_log("[glow] frame %u: item %u's box unknown: flags %x mesh %08x matrix %u of %u, v%016llx p%016llx, view %u%s\n", gFrame, (uint32_t)(it - l->items),
                it->flags, it->mesh, it->matrix, gBlockMatrices[it->block], (unsigned long long)pl->desc.vertex, (unsigned long long)pl->desc.pixel, it->view,
                l->views[it->view].orthographic ? " (2D)" : "");
    }
}
static void glow_scan(const NebulaFrameList* l) {
    int in = 0, holds = 0;
    gGlowState = 2;
    for (uint32_t i = 0; i < l->pass_count; i++) {
        const NebulaFramePass* pass = &l->passes[i];
        if (pass->kind == NEBULA_PASS_BLOOM_HOLD) {
            if (holds++) { gGlowState = 2; glow_note(l, NULL, 1); return; }
            in = 1, gGlowState = 0;
            continue;
        }
        if (!in) continue;
        if (pass->kind == NEBULA_PASS_BLOOM_NORMAL || pass->kind == NEBULA_PASS_BLOOM_SIMPLE) { in = 0; continue; }
        if (pass->target != 0) continue;
        if (pass->kind == NEBULA_PASS_CLEAR && (pass->clear_channels & 1)) { gGlowState = 2; glow_note(l, NULL, 2); return; }
        if (pass->kind != NEBULA_PASS_DRAW) continue;
        if (pass->load) { gGlowState = 2; glow_note(l, NULL, 3); return; }
        for (uint32_t k = 0; k < pass->item_count; k++) {
            const NebulaFrameItem* it = &l->items[pass->first_item + k];
            if (!it->pipeline || it->pipeline > gPipelinesCount || it->block >= l->block_count || it->view >= l->view_count) continue;
            const Pipeline* pl = &gPipelines[it->pipeline - 1];
            if (!(pl->desc.state & NEBULA_STATE_COLOR_WRITE) || (pl->desc.state >> 15 & 3u) == NEBULA_CULL_ALL) continue;
            if (pl->desc.pixel == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1)) {
                const float(*vr)[4], (*pr)[4];
                uint32_t pc = 0;
                item_constants(l, it, &vr, &pr, &pc);
                if (pc && pr[0][0] <= 0.0f && pr[0][1] <= 0.0f && pr[0][2] <= 0.0f) continue;
            }
            float b[4];
            if (!item_screen_box(l, it, b)) { gGlowState = 2; glow_note(l, it, 4); return; }
            if (gGlowState == 0) memcpy(gGlowBox, b, sizeof(b)), gGlowState = 1;
            else {
                if (b[0] < gGlowBox[0]) gGlowBox[0] = b[0];
                if (b[1] < gGlowBox[1]) gGlowBox[1] = b[1];
                if (b[2] > gGlowBox[2]) gGlowBox[2] = b[2];
                if (b[3] > gGlowBox[3]) gGlowBox[3] = b[3];
            }
        }
    }
    if (in) gGlowState = 2, glow_note(l, NULL, 5);
}

static int item_drawable(const NebulaFrameItem *it) {
    if (it->flags & NEBULA_ITEM_WIDE) return !gWideOff && (it->flags & NEBULA_ITEM_RING);
    if (!(it->flags & NEBULA_ITEM_PARTICLE)) return 1;
    return (it->flags & NEBULA_ITEM_RING) && it->pipeline && it->pipeline <= gPipelinesCount &&
        gPipelines[it->pipeline-1].desc.vertex == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE << 1) &&
        gPipelines[it->pipeline-1].desc.pixel == (NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_PARTICLE << 1);
}

/* opt nearclip (2026-12-29, the skies' and Good Egg's sea of clouds' grain): the RSX does not cut triangles at the near
   plane (the renderer had assumed it did, gRsxClips): it keeps the whole triangle and drops the near pixels by depth, so
   a background mesh's huge triangle with a corner by the eye (Good Egg's sea: eye z -0.1 and -239033 in one triangle)
   is interpolated with 1/w spanning a million to one, and its texture coordinates come out as noise and streaks (seen
   with opt seatest 1). The Wii's GX cuts at the near plane. A rigid mesh with huge triangles that reaches inside the near
   plane this frame is shaded by the PPU and cut there (clip_triangles) instead; small meshes, and huge ones away from the
   eye, stay on the RSX. Background meshes are a few dozen vertices. */
int gNearClip, gNearClipMax = 600; /* most vertices a mesh may have to be cut here (Dusty Dune's 10014-vertex ground: 17.7 ms) */
uint32_t gNearClipDraws;
#define NEAR_EDGE_SLOTS 512u
static struct { const NebulaModelMesh* mesh; float edge; } gNearEdge[NEAR_EDGE_SLOTS];
static float mesh_max_edge_scan(const NebulaModelMesh* mesh, const uint8_t* file) {
    if (mesh->index_count > 60000u || !mesh->indices_at || !mesh->positions_at) return 0.0f;
    float most = 0.0f;
    const uint8_t* idx = file + mesh->indices_at;
    for (uint32_t t = 0; t + 2 < mesh->index_count; t += 3) {
        float q[3][3];
        for (int k = 0; k < 3; k++) {
            uint32_t i;
            if (mesh->index_bytes == 4) i = rd_u32(idx + 4 * (size_t)(t + k));
            else { uint16_t s16; memcpy(&s16, idx + 2 * (size_t)(t + k), 2); i = s16; }
            if (i >= mesh->vertex_count) i = 0;
            const uint8_t* v = file + mesh->positions_at + (size_t)i * 12;
            q[k][0] = rd_f32(v), q[k][1] = rd_f32(v + 4), q[k][2] = rd_f32(v + 8);
        }
        for (int k = 0; k < 3; k++) {
            const float* a = q[k]; const float* b = q[(k + 1) % 3];
            const float e = (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
            if (e > most) most = e;
        }
    }
    return sqrtf(most);
}
static float mesh_max_edge(const NebulaModelMesh* mesh, const uint8_t* file) {
    const uint32_t h = (uint32_t)((uintptr_t)mesh >> 4) * 2654435761u;
    for (uint32_t k = 0; k < 8; k++) {
        const uint32_t slot = (h + k) & (NEAR_EDGE_SLOTS - 1u);
        if (gNearEdge[slot].mesh == mesh) return gNearEdge[slot].edge;
        if (!gNearEdge[slot].mesh) {
            gNearEdge[slot].mesh = mesh, gNearEdge[slot].edge = mesh_max_edge_scan(mesh, file);
            return gNearEdge[slot].edge;
        }
    }
    return mesh_max_edge_scan(mesh, file);
}
static const float (*gNearPlace)[4]; /* near_clip_wanted's: the draw's object-to-eye rows */
/* opt nearclip 2: the RSX still transforms the mesh and draws the triangles wholly in front of the near plane (this
   frame's index list); only the triangles that cross it are shaded and cut on the CPU, a second draw. nearclip 1 shaded
   the whole mesh on the PPU (about 1 us a vertex: render thread +1.5-3 ms in the A/B, 2026-12-30). */
static uint32_t* gSplitIdx; static uint32_t gSplitIdxCap;  /* the RSX's triangles */
static RVertex* gSplitV; static uint32_t gSplitVCap;       /* the cut triangles' corners (CPU) */
static uint32_t* gSplitCi; static uint32_t gSplitCiCap;
uint32_t gSplitCutTris, gSplitKeptTris, gSplitMiss;      /* since report */
/* A crossing triangle's clip-space corners cut at the two near planes (as clip_one), then tested against the four side
   planes with room (x and y within 1.25 w): 1 when no part of it can reach the screen (no CPU shading needed). */
static int near_cut_offscreen(const float c[3][4]) {
    float a[9][4], b[9][4];
    int n = 3;
    memcpy(a, c, sizeof(float) * 12);
    for (int plane = 0; plane < 2; plane++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const float* P = a[i];
            const float* Q = a[(i + 1) % n];
            const float dp = plane ? P[3] - P[2] : P[3] - W_MIN, dq = plane ? Q[3] - Q[2] : Q[3] - W_MIN;
            if (dp >= 0.0f) memcpy(b[m++], P, sizeof(float) * 4);
            if ((dp >= 0.0f) != (dq >= 0.0f)) {
                const float t = dp / (dp - dq);
                for (int k = 0; k < 4; k++) b[m][k] = P[k] + (Q[k] - P[k]) * t;
                m++;
            }
        }
        n = m;
        if (n < 3) return 1;
        memcpy(a, b, sizeof(float) * 4 * (size_t)n);
    }
    for (int side = 0; side < 4; side++) {
        int out = 0;
        for (int i = 0; i < n; i++) {
            const float v = side < 2 ? a[i][0] : a[i][1];
            out += ((side & 1) ? -v : v) > 1.25f * a[i][3];
        }
        if (out == n) return 1;
    }
    return 0;
}
uint32_t gSplitOffscreen; /* since report: triangles dropped wholly off screen */
int gNearRatio = -1; /* opt nearratio (nearclip 2): -1 off-screen test for crossing triangles only, every whole one to the
                        RSX; 0 the same with the whole ones tested too; N > 0 also whole ones whose w range is over N to the CPU */
static int near_clip_wanted(const NebulaFrameList* l, const NebulaFrameItem* it, const NebulaModelMesh* mesh, const uint8_t* file) {
    if (!gNearClip || it->view >= l->view_count || it->block >= l->block_count || mesh->vertex_count > (uint32_t)gNearClipMax) return 0;
    const NebulaFrameView* v = &l->views[it->view];
    if (v->orthographic) return 0;
    if (!(it->flags & NEBULA_ITEM_ONE_MATRIX) && mesh->single_matrix == NEBULA_MODEL_NONE) return 0;
    if (it->matrix >= gBlockMatrices[it->block]) return 0;
    rows_need(it->block);
    const float(*place)[4] = gRows + gBlockRows[it->block] + it->matrix * ROWS_PER_MATRIX;
    float centre[3], radius = 0.0f, scale = 0.0f;
    for (int r = 0; r < 3; r++) {
        float extent = 0.0f, value = place[r][3], row = 0.0f;
        for (int c = 0; c < 3; c++) {
            value += place[r][c] * (mesh->min[c] + mesh->max[c]) * 0.5f;
            extent += fabsf(place[r][c]) * (mesh->max[c] - mesh->min[c]) * 0.5f;
            row += place[r][c] * place[r][c];
        }
        centre[r] = value;
        radius += extent * extent;
        if (row > scale) scale = row;
    }
    radius = sqrtf(radius), scale = sqrtf(scale);
    if (!(radius < 1e30f) || !(fabsf(centre[2]) < 1e30f)) return 0;
    const float e = v->terms[4], f = v->terms[5];
    float nearZ = 1.0f - e != 0.0f ? f / (1.0f - e) : 100.0f;
    if (!(nearZ > 0.01f && nearZ < 1.0e5f)) nearZ = 100.0f;
    if (-centre[2] - radius >= nearZ) return 0; /* wholly beyond the near plane */
    if (radius < 50.0f * nearZ) return 0;       /* not a big mesh */
    const float edge = mesh_max_edge(mesh, file) * scale;
    if (edge < 50.0f * nearZ) return 0; /* no huge triangles */
    gNearClipDraws++;
    gNearPlace = place;
    {
        static uint32_t sSeen[256], sSeenCount;
        uint32_t k = 0;
        while (k < sSeenCount && sSeen[k] != it->mesh) k++;
        if (k == sSeenCount && sSeenCount < 256) {
            sSeen[sSeenCount++] = it->mesh;
            smg_log("[nearclip] mesh %08x: %u vertices %u indices, longest edge %.0f, radius %.0f, near %.1f, eye depth %.0f\n", it->mesh,
                    mesh->vertex_count, mesh->index_count, (double)edge, (double)radius, (double)nearZ, (double)-centre[2]);
        }
    }
    return 1;
}

/* Off-screen meshes skipped before any work (the PC renderer's RenderCore::item_culled): a rigid scene mesh whose bounds,
   placed by its matrix (eye space, as compose_block leaves it), lie wholly outside one of the view's four side planes.
   Skinned meshes, sites, 2D, masks (no colour write, stencil) and NEBULA_ITEM_NO_CULL are always drawn. */
int gCullOff;                 /* debug: draw everything */
uint32_t gCulled, gCullTested; /* this frame's */
int gCullMulti; /* opt cullmulti 1: meshes of several draw matrices tested too (item_culled) */
uint32_t gCulledMulti; /* those left out, since boot */
static int gCullWhy;
static int item_culled_inner(const NebulaFrameList* l, const NebulaFramePass* pass, const NebulaFrameItem* it) {
    if (gCullOff || (it->flags & (NEBULA_ITEM_NO_CULL | NEBULA_ITEM_RING | NEBULA_ITEM_INSTANCES | NEBULA_ITEM_PARTICLE)) ||
        pass->layer != NEBULA_LAYER_SCENE || pass->target != 0)
        return (gCullWhy = 1, 0);
    if (!it->pipeline || it->pipeline > gPipelinesCount || it->block >= l->block_count || it->view >= l->view_count) return (gCullWhy = 2, 0);
    const uint32_t state = gPipelines[it->pipeline - 1].desc.state;
    if (!(state & NEBULA_STATE_COLOR_WRITE) || (state >> 20 & 3u)) return (gCullWhy = 3, 0);
    const NebulaFrameView* v = &l->views[it->view];
    if (v->orthographic) return (gCullWhy = 4, 0);
    const uint8_t* file = NULL;
    const NebulaModelMesh* mesh = mesh_of(it->mesh, &file);
    if (!mesh) return (gCullWhy = 5, 0);
    /* opt cullmulti 1 (2026-12-31, OFF until A/B): a mesh of several draw matrices too. Each vertex lies in the mesh's
       bounds placed by one of them, or (weighted) in a convex mix of such places: left out when every matrix's placed
       bounds lie outside the same side plane. Galaxy Reactor's lava (5-joint models behind the camera): 8 draws of
       3510 vertices a frame with no pixel, ~1.5 ms of the RSX's vertex work. */
    const int multi = !(it->flags & NEBULA_ITEM_ONE_MATRIX) && mesh->single_matrix == NEBULA_MODEL_NONE;
    uint32_t m0 = it->matrix, m1 = it->matrix + 1;
    if (multi) {
        if (!gCullMulti || !gBlockMatrices[it->block] || gBlockMatrices[it->block] > 64u) return (gCullWhy = 6, 0);
        m0 = 0, m1 = gBlockMatrices[it->block];
    } else if (it->matrix >= gBlockMatrices[it->block]) return (gCullWhy = 7, 0);
    gCullTested++;
    rows_need(it->block);
    const float a = v->terms[0], b = v->terms[1], c = v->terms[2], d = v->terms[3];
    const float xs = fabsf(a) * 0.01f + 0.01f, ys = fabsf(c) * 0.01f + 0.01f;
    const float pn[4][3] = {{a, 0.0f, b - 1.0f - xs}, {-a, 0.0f, -b - 1.0f - xs}, {0.0f, c, d - 1.0f - ys}, {0.0f, -c, -d - 1.0f - ys}};
    float plen[4];
    for (int k = 0; k < 4; k++) plen[k] = sqrtf(pn[k][0] * pn[k][0] + pn[k][1] * pn[k][1] + pn[k][2] * pn[k][2]);
    int outAll[4] = {1, 1, 1, 1};
    for (uint32_t m = m0; m < m1; m++) {
        const float(*place)[4] = gRows + gBlockRows[it->block] + m * ROWS_PER_MATRIX;
        float centre[3], radius = 0.0f;
        for (int r = 0; r < 3; r++) {
            float extent = 0.0f, value = place[r][3];
            for (int cc = 0; cc < 3; cc++) {
                value += place[r][cc] * (mesh->min[cc] + mesh->max[cc]) * 0.5f;
                extent += fabsf(place[r][cc]) * (mesh->max[cc] - mesh->min[cc]) * 0.5f;
            }
            centre[r] = value;
            radius += extent * extent;
        }
        radius = sqrtf(radius);
        if (!(radius < 1e30f) || !(fabsf(centre[0]) + fabsf(centre[1]) + fabsf(centre[2]) < 1e30f)) return (gCullWhy = 8, 0);
        int any = 0;
        for (int k = 0; k < 4; k++) {
            outAll[k] = outAll[k] && pn[k][0] * centre[0] + pn[k][1] * centre[1] + pn[k][2] * centre[2] < -radius * plen[k];
            any |= outAll[k];
        }
        if (!any) return (gCullWhy = 9, 0);
    }
    const int out = outAll[0] || outAll[1] || outAll[2] || outAll[3];
    if (out && multi) gCulledMulti++;
    if (out) gCulled++;
    return out;
}
/* opt culllog <mesh id> (2026-12-31): at the probe frames, why item_culled keeps that mesh's items ([cull-why]). */
int gCullLog;
static int item_culled(const NebulaFrameList* l, const NebulaFramePass* pass, const NebulaFrameItem* it) {
    gCullWhy = 0;
    const int out = item_culled_inner(l, pass, it);
    static uint32_t sLogFrame = ~0u, sLogFrames;
    if (gCullLog && it->mesh == (uint32_t)gCullLog && sLogFrame != gFrame && gFrame % 240 == 0 && sLogFrames < 12) sLogFrame = gFrame, sLogFrames++;
    if (gCullLog && it->mesh == (uint32_t)gCullLog && sLogFrame == gFrame) {
        const NebulaFrameBlock* b = it->block < l->block_count ? &l->blocks[it->block] : NULL;
        smg_log("[cull-why] mesh %08x item flags %x pass layer %u target %u block %u matrices %u calc %u: %s (exit %d)\n", it->mesh, it->flags,
                pass->layer, pass->target, it->block, it->block < l->block_count ? gBlockMatrices[it->block] : 0, b ? b->calc_mode : 0, out ? "culled" : "kept", gCullWhy);
        if (it->block < l->block_count && gBlockMatrices[it->block] <= 64u)
            for (uint32_t m = 0; m < gBlockMatrices[it->block] && m < 8u; m++) {
                const float(*p)[4] = gRows + gBlockRows[it->block] + m * ROWS_PER_MATRIX;
                smg_log("[cull-why]   m%u t %.0f %.0f %.0f  r0 %.3f %.3f %.3f\n", m, p[0][3], p[1][3], p[2][3], p[0][0], p[0][1], p[0][2]);
            }
    }
    return out;
}

extern float gItemEyeToWorld[3][4];
int gWorldRows; /* host.c: set with vprograms5.bin (world space through eye -> world, item_eye_to_world); the CPU's programs the same */
static void bind_cpu_shader_rows(ShRows *rows,uint32_t matrix_base,uint32_t light_base,const Proj *p) {
    memset(rows,0,sizeof(*rows));rows->rows=(const float(*)[4])gRows;
    rows->matrix_base=rows->world_base=matrix_base;rows->light_base=light_base;
    if(gWorldRows)rows->eye_to_world=(const float(*)[4])gItemEyeToWorld;
    memcpy(rows->projection,p->m,sizeof(p->m));sh_bind(rows);
}

/* SMG_DUMPP=<pixel program id, hex> (harness), and the suspect materials (always): a few draws' rows, maps and vertices. */
static void dump_draw(const RDraw* dp, const Pipeline* pl, const float (*vrows)[4], const float (*prows)[4]) {
#define d (*dp) /* read in place: the copy of every draw made here cost more than the checks (profile, 2026-12-19) */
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
#undef d

static int gTimed = 1; /* the per-item clocks run on one frame in eight (see draw_item) */
#define TNOW() (gTimed ? smg_now_ns() : 0ull)
/* A view's projection once a frame (and target size): items share a handful of views. */
static const Proj* view_proj(const NebulaFrameList* l, uint32_t view) {
    static Proj sProj[64];
    static uint32_t sProjFrame[64], sProjW[64], sProjH[64];
    static const NebulaFrameView* sProjView[64];
    const uint32_t vi = view & 63u;
    if (sProjFrame[vi] != gFrame || sProjW[vi] != gWidth || sProjH[vi] != gHeight || sProjView[vi] != &l->views[view]) {
        projection(&l->views[view], &sProj[vi]);
        sProjFrame[vi] = gFrame, sProjW[vi] = gWidth, sProjH[vi] = gHeight, sProjView[vi] = &l->views[view];
    }
    return &sProj[vi];
}

/* The rows a mesh's vertex program reads on the RSX (rc[]): projection 0-3, the view's place on the screen 4, where the
   lights start 5, the material's rows 6-17, the draw's matrices from 18 (six rows each), a written material's rows from
   24, then the lights. One static array, staged by draw_item and by memo_draw. */
/* debug (opt uvscale N with opt uvprobe P): the projected texgen rows (6-8 and 11-13: s, t, q alike) of program P's draws
   divided by N, the divided coordinate unchanged; tests whether the RSX loses Good Egg's sea of clouds to the size of
   s, t and q (up to 3.7e5 before the divide). Such draws skip the kept-draw path so they always come through here. */
int gUvScale;
static int gUvScaleNow;
static float (*stage_mesh_rows(const Proj* p, uint32_t view, const float (*vrows)[4], uint32_t vrowCount, int flatSite, const float (*prows)[4],
                               uint32_t pcount, int hybrid, uint32_t usable, uint32_t matrix_base, int writtenSite, uint32_t light_base,
                               uint32_t lightRows, uint32_t lightAt))[4] {
    static float sRows[GPU_ROWS][4];
            /* The staged rows by section, each written only when its source changed since the draw before (the view; the
               material's rows; the light set): the same view, material or lights over many draws in a row were copied
               again for each, a kilobyte a draw (profile, 2026-12-19: memcpy and memset 15 % of the render thread).
               gRowsOff (opt rowsoff 1): every section every draw, as before. */
            static struct { uint32_t frame, view, w, h; const void* vrows; uint32_t vcount, flat; const void* flatRow; uint32_t light, lightAt, lightRows; } sKey = {~0u};
            const int sameFrame = !gRowsOff && sKey.frame == gFrame;
            if (!sameFrame || sKey.view != view || sKey.w != gWidth || sKey.h != gHeight) {
                memcpy(sRows[0], p->m, sizeof(p->m));
                sRows[4][0] = p->vw / (float)gWidth, sRows[4][1] = p->vh / (float)gHeight;
                sRows[4][2] = (2.0f * p->vx + p->vw) / (float)gWidth - 1.0f, sRows[4][3] = 1.0f - (2.0f * p->vy + p->vh) / (float)gHeight;
                sKey.view = view, sKey.w = gWidth, sKey.h = gHeight;
            }
            sRows[5][0] = (float)lightAt, sRows[5][1] = (float)gTexgenScale, sRows[5][2] = sRows[5][3] = 0.0f;
            static int sScaled;
            if (!sameFrame || sKey.vrows != (const void*)vrows || sKey.vcount != vrowCount || sKey.flat != (uint32_t)flatSite ||
                (flatSite && (sKey.flatRow != (const void*)prows || !pcount)) || gUvScaleNow || sScaled) {
                memset(sRows[6], 0, sizeof(float[4]) * 12);
                if (vrowCount) memcpy(sRows[6], vrows, sizeof(float[4]) * vrowCount);
                if (flatSite) {
                    memset(sRows[6], 0, sizeof(float[4]) * 2);
                    if (pcount) memcpy(sRows[6], prows[0], sizeof(float[4]));
                    sRows[7][0] = pcount ? 1.0f : 0.0f;
                }
                sKey.vrows = vrows, sKey.vcount = vrowCount, sKey.flat = (uint32_t)flatSite, sKey.flatRow = flatSite && pcount ? (const void*)prows : NULL;
                sScaled = 0;
                if (gUvScaleNow && vrowCount >= 8) {
                    const float k = 1.0f / (float)gUvScale;
                    static const int kRows[6] = {6, 7, 8, 11, 12, 13};
                    for (int r = 0; r < 6; r++) for (int c = 0; c < 4; c++) sRows[kRows[r]][c] *= k;
                    sScaled = 1;
                }
            }
            if (hybrid) {
                memset(sRows[18], 0, sizeof(float[4]) * 6);
                for (int row = 0; row < 3; ++row) sRows[18 + row][row] = sRows[21 + row][row] = 1.0f;
            } else {
                memcpy(sRows[18], gRows[matrix_base], sizeof(float[4]) * 6 * usable);
            }
            if (writtenSite) memcpy(sRows[24], prows, sizeof(float[4]) * pcount);
            /* The lights' rows lie after the matrices (or a written material's rows): written again when the set or its
               place changed, or when something else was staged over them (more matrices, a written material's rows). */
            if (!sameFrame || sKey.light != light_base || sKey.lightAt != lightAt || sKey.lightRows != lightRows) {
                memcpy(sRows[lightAt], gRows[light_base], sizeof(float[4]) * lightRows);
                sKey.light = light_base, sKey.lightAt = lightAt, sKey.lightRows = lightRows;
            }
            sKey.frame = gFrame;
    return sRows;
}

/* ---- kept draws -----------------------------------------------------------------------------------------------------
   A rigid mesh the RSX transforms is the same draw frame after frame: the same mesh, pipeline, textures and kind of
   material; only its matrix, the lights and the view move. draw_item worked all of it out again for each of them every
   frame (which path, which programs, the texture table, the draw's whole record): some 790 times a frame in Honeyhive,
   with the backend doing the same on its side, 14-17 us a draw of the render thread. The draw as it was sent is kept by
   (mesh, pipeline, texture table, flags); the next frames copy it, stage this frame's rows and send it, with the
   backend's own notes beside it (RDraw.memo). A kept draw is used only while what it points at is as it was: the epoch
   (textures or models registered or freed, a debug switch changed), each texture's copy on the RSX, the material's row
   counts and the light set's size. opt memooff 1: every draw worked out again. */
uint64_t gHidePixel; /* lab: hidep <id>: every draw with that pixel (or vertex) program left out, to find what draws what */
int gMemoOff;
int gSkinKeepOff; /* debug: opt skinkeepoff 1 (skinned meshes worked out and sent by the PPU every frame, as before) */
uint32_t gMemoEpoch = 1, gMemoHits, gMemoKept;
void render_rsx_plan_forget(void) __attribute__((weak));
void render_memo_forget(void) { gMemoEpoch++; if (render_rsx_plan_forget) render_rsx_plan_forget(); }
typedef struct ItemMemo {
    uint32_t epoch, mesh, pipeline, textures, flags, lightRows, vrowCount, pcount, lightAt;
    uint8_t flatSite, writtenSite;
    uint8_t hybrid;  /* a skinned mesh (placed by the skinning SPU each frame): kept for the SPU encoder only */
    uint16_t usable; /* its matrices */
    const void* backends[8]; /* each map's copy on the RSX when the draw was kept */
    RDraw d;
    RGpuMesh gm;
    GpuFetch fetch;
    uint64_t plan[RENDER_MEMO_BYTES / 8]; /* the backend's */
} ItemMemo;
#define MEMO_SLOTS 2048u /* pairs: an item's two places (a stage has 700-1200 kept draws; one place each lost half of them to others) */
static ItemMemo* gMemo;
static int memo_is(const ItemMemo* m, const NebulaFrameItem* it) {
    return m->epoch == gMemoEpoch && m->mesh == it->mesh && m->pipeline == it->pipeline && m->textures == it->textures && m->flags == it->flags;
}
/* The item's kept draw, or with `make` the place to keep it in (its own if kept, else a stale one, else the first). */
static ItemMemo* memo_slot(const NebulaFrameItem* it, int make) {
    uint32_t h = it->mesh * 2654435761u ^ it->pipeline * 2246822519u ^ it->textures * 3266489917u ^ it->flags * 668265263u;
    ItemMemo* a = &gMemo[((h ^ h >> 15) & (MEMO_SLOTS / 2 - 1)) * 2];
    if (memo_is(a, it)) return a;
    if (memo_is(a + 1, it)) return a + 1;
    if (!make) return NULL;
    return a->epoch != gMemoEpoch ? a : a[1].epoch != gMemoEpoch ? a + 1 : a + (h >> 20 & 1u);
}
static void view_depth_range(const NebulaFrameView* dv, RDraw* d) {
    float dn = dv->viewport[4], df = dv->viewport[5];
    if (!(dn >= 0.0f && dn <= 1.0f) || !(df >= 0.0f && df <= 1.0f)) dn = 0.0f, df = 1.0f;
    if (gDepthRangeOff) dn = 0.0f, df = 1.0f;
    d->depth_near = dn, d->depth_far = df;
}
/* A backend that stages a kept draw's rows itself (the RSX's SPU encoder) gets where they lie; when it sends the draw
   the old way after all, render_memo_stage stages them as before. The projection's five rows are made once a view. */
static struct { const Proj* p; uint32_t view; const float (*vrows)[4]; uint32_t vrowCount; int flatSite; const float (*prows)[4]; uint32_t pcount;
                uint32_t matrix_base; int writtenSite; uint32_t light_base, lightRows, lightAt, block; int hybrid; uint32_t usable; } gMemoStage;
const float (*render_memo_stage(void))[4] {
    rows_need(gMemoStage.block);
    return (const float (*)[4])stage_mesh_rows(gMemoStage.p, gMemoStage.view, gMemoStage.vrows, gMemoStage.vrowCount, gMemoStage.flatSite, gMemoStage.prows,
                                               gMemoStage.pcount, gMemoStage.hybrid, gMemoStage.usable, gMemoStage.matrix_base, gMemoStage.writtenSite, gMemoStage.light_base,
                                               gMemoStage.lightRows, gMemoStage.lightAt);
}
#define ENC_VIEWS 64u
static const float (*enc_view_rows(const Proj* p, uint32_t view))[4] {
    /* rows 5..7: the item's eye -> world (item_eye_to_world), the encoder's rc[457..459] for vprograms5 */
    static float sRows[ENC_VIEWS][8][4] __attribute__((aligned(16)));
    static struct { uint32_t view, w, h; const Proj* p; } sKey[ENC_VIEWS];
    static uint32_t sCount, sFrame = ~0u;
    if (sFrame != gFrame) sCount = 0, sFrame = gFrame;
    for (uint32_t i = sCount; i-- > 0;)
        if (sKey[i].view == view && sKey[i].p == p && sKey[i].w == gWidth && sKey[i].h == gHeight && !memcmp(sRows[i][5], gItemEyeToWorld, 48)) return (const float (*)[4])sRows[i];
    if (sCount == ENC_VIEWS) return NULL;
    float (*r)[4] = sRows[sCount];
    memcpy(r[0], p->m, sizeof(p->m));
    r[4][0] = p->vw / (float)gWidth, r[4][1] = p->vh / (float)gHeight;
    r[4][2] = (2.0f * p->vx + p->vw) / (float)gWidth - 1.0f, r[4][3] = 1.0f - (2.0f * p->vy + p->vh) / (float)gHeight;
    memcpy(r[5], gItemEyeToWorld, 48);
    sKey[sCount].view = view, sKey[sCount].p = p, sKey[sCount].w = gWidth, sKey[sCount].h = gHeight;
    sCount++;
    return (const float (*)[4])r;
}
static int memo_draw(const NebulaFrameList* l, const NebulaFrameItem* it, const Pipeline* pl) {
    { extern int gUvProbe; if (gUvScale > 1 && gUvProbe && (uint32_t)(pl->desc.pixel >> 32) == (uint32_t)gUvProbe) return 0; }
    if (!gMemo || it->constants >= l->constants_count) return 0;
    ItemMemo* m = memo_slot(it, 0);
    if (!m) return 0;
    if (m->hybrid ? gBlockMatrices[it->block] != m->usable : it->matrix >= gBlockMatrices[it->block]) return 0;
    /* The material's rows as this frame has them (a registered material's, or the list's own: read again every frame). */
    const float(*vrows)[4], (*prows)[4];
    uint32_t pcount;
    item_constants(l, it, &vrows, &prows, &pcount);
    if ((uint32_t)(prows - vrows) != m->vrowCount || pcount != m->pcount) return 0;
    const uint32_t light_base = it->light_set != NONE32 && it->light_set < l->light_set_count ? gLightRows[it->light_set] : gEmptyLights;
    const uint32_t lightRows = 1 + 4 * (uint32_t)gRows[light_base][0];
    if (lightRows != m->lightRows) return 0;
    for (uint32_t k = 0; k < m->d.map_count; k++)
        if (m->d.maps[k].texture && m->d.maps[k].texture->backend != m->backends[k]) return 0;
    const Proj* p = view_proj(l, it->view);
    const uint32_t matrix_base = gBlockRows[it->block] + (m->hybrid ? 0 : it->matrix * ROWS_PER_MATRIX);
    if (render_rsx_enc_active && render_rsx_enc_active() && m->vrowCount <= 12 && m->pcount <= 160 && lightRows <= 64) {
        const float (*viewRows)[4] = enc_view_rows(p, it->view);
        if (viewRows) {
            if (m->hybrid) rows_need(it->block); /* the backend copies the pose's rows for the skinning SPU */
            /* The kept copy sent as it lies (what changes by frame is written into it), its rows left where they are. */
            static RRowSources src;
            src.view = viewRows, src.vrows = vrows, src.prows = prows;
            src.matrix = (const float (*)[4])(gRows + matrix_base), src.lights = (const float (*)[4])(gRows + light_base);
            src.vrow_count = (uint16_t)m->vrowCount, src.pcount = (uint16_t)m->pcount, src.light_rows = (uint16_t)lightRows, src.light_at = (uint16_t)m->lightAt;
            src.flat = m->flatSite, src.written = m->writtenSite;
            gMemoStage.p = p, gMemoStage.view = it->view, gMemoStage.vrows = vrows, gMemoStage.vrowCount = m->vrowCount, gMemoStage.flatSite = m->flatSite;
            gMemoStage.prows = prows, gMemoStage.pcount = m->pcount, gMemoStage.matrix_base = matrix_base, gMemoStage.writtenSite = m->writtenSite;
            gMemoStage.light_base = light_base, gMemoStage.lightRows = lightRows, gMemoStage.lightAt = m->lightAt, gMemoStage.block = it->block;
            gMemoStage.hybrid = m->hybrid, gMemoStage.usable = m->hybrid ? m->usable : 1;
            RDraw* kd = &m->d;
            m->fetch.pl = pl, m->fetch.matrix_base = matrix_base;
            m->gm.prepare_id = (uint32_t)(it - l->items) + 1;
            m->gm.ctx = &m->fetch;
            m->gm.rows = NULL, m->gm.sources = &src;
            m->gm.pose_rows = (const float(*)[4])(gRows + matrix_base);
            kd->gpu = &m->gm;
            view_depth_range(&l->views[it->view], kd);
            memcpy(kd->scissor, p->scissor, sizeof(kd->scissor));
            kd->pixel_rows = prows;
            kd->light_rows = (const float(*)[4])gRows + light_base;
            kd->light_row_count = lightRows;
            kd->memo = m->plan;
            gMeshDraws++, gGpuDraws++, gMemoHits++;
            gKindDraws[KIND_MESH_GPU]++, gKindVerts[KIND_MESH_GPU] += m->gm.vertex_count;
            const uint64_t tEnc = TNOW();
            gB->draw(kd);
            gBackendNs += TNOW() - tEnc;
            return 1;
        }
    }
    if (m->hybrid) return 0; /* a skinned mesh's kept copy is the SPU encoder's alone: worked out as before otherwise */
    rows_need(it->block);
    float(*rows)[4] = stage_mesh_rows(p, it->view, vrows, m->vrowCount, m->flatSite, prows, m->pcount, 0, 1, matrix_base, m->writtenSite, light_base, lightRows, m->lightAt);
    static RDraw d;
    static RGpuMesh gm;
    static GpuFetch fetch;
    d = m->d, gm = m->gm, fetch = m->fetch;
    fetch.pl = pl, fetch.matrix_base = matrix_base;
    gm.prepare_id = (uint32_t)(it - l->items) + 1;
    gm.ctx = &fetch;
    gm.rows = (const float(*)[4])rows, gm.sources = NULL;
    gm.pose_rows = (const float(*)[4])(gRows + matrix_base);
    d.gpu = &gm;
    view_depth_range(&l->views[it->view], &d);
    memcpy(d.scissor, p->scissor, sizeof(d.scissor));
    d.pixel_rows = prows;
    d.light_rows = (const float(*)[4])gRows + light_base;
    d.light_row_count = lightRows;
    d.memo = m->plan;
    gMeshDraws++, gGpuDraws++, gMemoHits++;
    gKindDraws[KIND_MESH_GPU]++, gKindVerts[KIND_MESH_GPU] += gm.vertex_count;
    const uint64_t tBackend = TNOW();
    gB->draw(&d);
    gBackendNs += TNOW() - tBackend;
    return 1;
}
/* The draw draw_item just built for the RSX, kept if it is of the kind memo_draw can send again. */
static void memo_keep(const NebulaFrameList* l, const NebulaFrameItem* it, RDraw* d, const RGpuMesh* gm, const GpuFetch* fetch, uint32_t vrowCount,
                      uint32_t pcount, uint32_t lightRows, uint32_t lightAt, int flatSite, int writtenSite, uint32_t hybridUsable) {
    d->memo = NULL;
    if (gMemoOff || it->constants >= l->constants_count) return;
    if (it->textures == 0 || it->textures > gTablesCount) { if (d->map_count) return; }
    else {
        const Table* tab = &gTables[it->textures - 1];
        if (tab->has_target) return; /* a target's picture changes hands (screen copies, effects): worked out each frame */
        for (uint32_t k = 0; k < d->map_count; k++) {
            const uint32_t t = tab->list[k].texture;
            if (t >= NEBULA_TEXTURE_MOVIE_Y && t <= NEBULA_TEXTURE_MOVIE_V) return;
            if (t != 0 && (!d->maps[k].texture || !d->maps[k].texture->backend)) return; /* not on the RSX yet */
        }
    }
    if (!gMemo) gMemo = (ItemMemo*)calloc(MEMO_SLOTS, sizeof(ItemMemo));
    if (!gMemo) return;
    ItemMemo* m = memo_slot(it, 1);
    m->epoch = gMemoEpoch, m->mesh = it->mesh, m->pipeline = it->pipeline, m->textures = it->textures, m->flags = it->flags;
    m->lightRows = lightRows, m->vrowCount = vrowCount, m->pcount = pcount, m->lightAt = lightAt;
    m->flatSite = (uint8_t)flatSite, m->writtenSite = (uint8_t)writtenSite;
    m->hybrid = hybridUsable != 0, m->usable = (uint16_t)hybridUsable;
    for (uint32_t k = 0; k < 8; k++) m->backends[k] = k < d->map_count && d->maps[k].texture ? d->maps[k].texture->backend : NULL;
    m->d = *d, m->gm = *gm, m->fetch = *fetch;
    memset(m->plan, 0, sizeof(m->plan));
    d->memo = m->plan;
    gMemoKept++;
}

/* The per-item clocks (the overlay's shade/assemble/rsx split, the [perf] lines, the slow-draw note) run on one frame in
   eight: reading the clock a dozen times an item cost the render thread over 2 % of a heavy frame (profile, 2026-12-19). */
int gSmtPrio; /* an experiment (host.c nebula_ps3_game_phase): 1 the render thread asks for the smaller share of the core */
static struct { uint64_t v, p; uint32_t n, state, draws, cpu, flags; int site; } gRingCensus[48];
static int gRingCensusAt = -1; /* the census entry of the ring draw being worked out */
static uint32_t gRingCensusCount;
/* Eye -> world for the item's block, as Nebula's world rows remove the view (draw_walker.cpp: compose_world_rows): the
   inverse of the camera the block's rows were made under (compose_block), identity when they hold no camera. Vertex
   programs from vprograms5.bin (tools/hlsl_to_cg_vertex.py VP_WORLD) read it as rc[457..459] (render_rsx.c
   upload_vertex_constants) for texture coordinates generated in world space: Gusty Garden's sea of clouds followed the
   camera without it (2026-12-31). */
float gItemEyeToWorld[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
static void item_eye_to_world(const NebulaFrameList* l, const NebulaFrameItem* it) {
    static float sInv[8][3][4];
    static uint32_t sCam[8], sCount, sFrame = ~0u;
    static const float kIdentity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    if (sFrame != gFrame) sCount = 0, sFrame = gFrame;
    const NebulaFrameBlock* b = it->block < l->block_count ? &l->blocks[it->block] : NULL;
    if (!b || b->camera == NONE32 || b->camera >= l->camera_count || (b->calc_mode != 1 && (b->flags & NEBULA_BLOCK_EYE_SPACE))) {
        memcpy(gItemEyeToWorld, kIdentity, sizeof(kIdentity));
        return;
    }
    for (uint32_t i = 0; i < sCount; i++)
        if (sCam[i] == b->camera) { memcpy(gItemEyeToWorld, sInv[i], sizeof(sInv[i])); return; }
    const float(*v)[4] = l->cameras[b->camera].view;
    const float a = v[0][0], bb = v[0][1], c = v[0][2], d = v[1][0], e = v[1][1], f = v[1][2], g = v[2][0], h = v[2][1], k = v[2][2];
    const float det = a * (e * k - f * h) - bb * (d * k - f * g) + c * (d * h - e * g);
    float r[3][4];
    if (!(fabsf(det) > 1e-20f)) {
        memcpy(r, kIdentity, sizeof(r));
    } else {
        const float id = 1.0f / det;
        r[0][0] = (e * k - f * h) * id, r[0][1] = (c * h - bb * k) * id, r[0][2] = (bb * f - c * e) * id;
        r[1][0] = (f * g - d * k) * id, r[1][1] = (a * k - c * g) * id, r[1][2] = (c * d - a * f) * id;
        r[2][0] = (d * h - e * g) * id, r[2][1] = (bb * g - a * h) * id, r[2][2] = (a * e - bb * d) * id;
        for (int i = 0; i < 3; i++) r[i][3] = -(r[i][0] * v[0][3] + r[i][1] * v[1][3] + r[i][2] * v[2][3]);
    }
    memcpy(gItemEyeToWorld, r, sizeof(r));
    if (sCount < 8) sCam[sCount] = b->camera, memcpy(sInv[sCount], r, sizeof(r)), sCount++;
}
static void draw_item(const NebulaFrameList* l, const NebulaFrameItem* it) {
    gForceCpuClip = 0;
    item_eye_to_world(l, it);
#if defined(__PPU__)
    if (gSmtPrio == 1) __asm__ volatile("or 1,1,1");
#endif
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
    int stCut = 0; /* cut to sStBox below */
    {
        const uint32_t stTest = state >> 20 & 3u, stOp = state >> 22 & 3u;
        if (stOp == NEBULA_STENCIL_ADD || stOp == NEBULA_STENCIL_TAKE) {
            float b[4];
            if (gStencilBoxOff || !sPassToFrame || !item_screen_box(l, it, b)) sStState = 2, gStencilBoxWhole++;
            else if (sStState == 0) memcpy(sStBox, b, sizeof(b)), sStState = 1;
            else if (sStState == 1) {
                if (b[0] < sStBox[0]) sStBox[0] = b[0];
                if (b[1] < sStBox[1]) sStBox[1] = b[1];
                if (b[2] > sStBox[2]) sStBox[2] = b[2];
                if (b[3] > sStBox[3]) sStBox[3] = b[3];
            }
        } else if (stOp == NEBULA_STENCIL_ZERO && stTest == NEBULA_STENCIL_ALWAYS && sPassToFrame && sStState != 0 && (it->flags & NEBULA_ITEM_RING)) {
            /* the whole screen zeroed (clearStencil's quad) */
            float b[4];
            if (item_screen_box(l, it, b) && b[0] <= 2.0f && b[1] <= 2.0f && b[2] >= (float)gWidth - 2.0f && b[3] >= (float)gHeight - 2.0f) sStState = 0;
        } else if (stTest == NEBULA_STENCIL_IF_SET && sPassToFrame && !gStencilBoxOff && sStState != 2) {
            if (sStState == 0) { gStencilBoxSkip++; return; }
            stCut = 1;
        }
    }
    /* A draw kept from an earlier frame (memo_draw): sent again with this frame's rows. */
    if (!gMemoOff && !gGpuOff && !stCut && !(it->flags & (NEBULA_ITEM_RING | NEBULA_ITEM_INSTANCES)) && gDbg.dump_draws == 0 && gReportScreen != 1 &&
        memo_draw(l, it, pl))
        return;
    rows_need(it->block); /* the rows are read from here on (made by the SPU: list_rows) */
    int memoOk = 0, memoFlat = 0, memoWritten = 0;
    uint32_t memoVrows = 0, memoLightRows = 0, memoLightAt = 0, memoHybrid = 0;
    const GpuFetch* memoFetch = NULL;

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

    Proj p = *view_proj(l, it->view);
    const float(*vrows)[4], (*prows)[4];
    uint32_t pcount;
    item_constants(l, it, &vrows, &prows, &pcount);
    ShRows rows; /* initialized only if this draw actually invokes a CPU program */
    const int programmed = !is_site(pl->desc.vertex) && sh_has_vertex(pl->desc.vertex);

    uint32_t n;
    const uint64_t tShade = TNOW();
    const uint8_t* meshIdx = NULL; /* a mesh's indices: its triangles are put together a chunk at a time, below */
    uint32_t meshIdxBytes = 0, meshVc = 0;
    int meshNear = 0; /* a vertex behind the near plane: the triangles are cut on the CPU */
    const RGpuMesh* gpuMesh = NULL; /* set: the backend transforms the mesh */
    uint32_t splitVc = 0, splitCi = 0; /* opt nearclip 2: the cut triangles' CPU draw (gSplitV, gSplitCi) */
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
        if (gFrame % 600 == 0) { /* a census of the frame's ring draws by programs and size (the [ring-census] lines) */
            uint32_t k = 0;
            for (; k < gRingCensusCount; k++)
                if (gRingCensus[k].v == pl->desc.vertex && gRingCensus[k].p == pl->desc.pixel && gRingCensus[k].n == n && gRingCensus[k].state == pl->desc.state) break;
            if (k == gRingCensusCount && k < 48) gRingCensus[k].v = pl->desc.vertex, gRingCensus[k].p = pl->desc.pixel, gRingCensus[k].n = n, gRingCensus[k].state = pl->desc.state, gRingCensus[k].draws = 0, gRingCensus[k].cpu = 0, gRingCensus[k].flags = it->flags, gRingCensus[k].site = gInSiteMesh, gRingCensusCount++;
            if (k < 48) gRingCensus[k].draws++;
            gRingCensusAt = k < 48 ? (int)k : -1;
        }
        const uint32_t ringLight = 1 + 4 * (uint32_t)gRows[light_base][0];
        const uint32_t ringVrows = prows >= vrows ? (uint32_t)(prows - vrows) : 0;
        const uint64_t ringFp = is_site(pl->desc.pixel) ? 0 : pl->desc.pixel;
        /* A written material with an RSX vertex program: the same route, its rows from rc[24]. */
        const int ringWrittenRows = is_site(pl->desc.vertex) && pl->desc.vertex == pl->desc.pixel ? render_rsx_written_rows(pl->desc.vertex) : -1;
        const int ringWritten = ringWrittenRows >= 0 && pcount >= (uint32_t)ringWrittenRows && 24 + pcount + ringLight <= GPU_ROWS;
        /* Flat-colour ring draws (the shadow volumes: a couple of hundred small draws a frame) take the RSX route too, with
           the flat vertex program the meshes of that material use; until 2026-12-19 the PPU shaded and packed each of
           their vertices (2.3 ms a frame of the render thread in Honeyhive). opt ringflatoff 1: the PPU again. */
        const uint64_t ringFlatId = NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1;
        const int ringFlat = !gRingFlatOff && pl->desc.vertex == ringFlatId && pl->desc.pixel == ringFlatId;
        /* A flat colour blended by its own alpha with alpha zero changes nothing (2026-12-22: a full-screen one every frame
           in every stage, 0.41 ms of the RSX at 1080p): left out, unless it writes depth or stencil. debug: clearfillkeep. */
        if (ringFlat && pcount && !gClearFillKeep && (state & 3u) == NEBULA_BLEND_ADD && (state >> 2 & 15u) == NEBULA_FACTOR_SRC_ALPHA &&
            (state >> 6 & 15u) == NEBULA_FACTOR_INV_SRC_ALPHA && !(state >> 14 & 1u) && !(state >> 20 & 3u) && prows[0][3] <= 0.0f) {
            gClearFills++;
            return;
        }
        if (ringFlat && pcount && n == 6 && gClearFillNotes < 8 && (state & 3u)) {
            gClearFillNotes++;
            smg_log("[flat-fill] frame %u: a 6-vertex flat draw, colour %.3f %.3f %.3f %.3f, blend %u src %u dst %u, depth test %u write %u\n",
                    gFrame, (double)prows[0][0], (double)prows[0][1], (double)prows[0][2], (double)prows[0][3], state & 3u,
                    state >> 2 & 15u, state >> 6 & 15u, state >> 10 & 1u, state >> 14 & 1u);
        }
        if (!gRingGpuOff && !gGpuOff && ((programmed && ringFp) || ringWritten || ringFlat) && gB->gpu_ready && n % 3 == 0 && n <= RING_GPU_MAX &&
            !(it->flags & (NEBULA_ITEM_WIDE | NEBULA_ITEM_SPREAD_LINES | NEBULA_ITEM_SPREAD_POINTS)) &&
            (!(it->flags & NEBULA_ITEM_PARTICLE) || (ringWritten && (pl->desc.vertex & ~NEBULA_PROGRAM_SITE) >> 1 == NEBULA_SHADER_PARTICLE)) &&
            ringVrows <= 12 && 24 + ringLight <= GPU_ROWS && gB->gpu_ready(pl->desc.vertex, ringWritten || ringFlat ? 0 : ringFp)) {
            const uint32_t ringLightAt = ringWritten ? 24 + pcount : 24;
            static float sRows[GPU_ROWS][4];
            memcpy(sRows[0], p.m, sizeof(p.m));
            sRows[4][0] = p.vw / (float)gWidth, sRows[4][1] = p.vh / (float)gHeight;
            sRows[4][2] = (2.0f * p.vx + p.vw) / (float)gWidth - 1.0f, sRows[4][3] = 1.0f - (2.0f * p.vy + p.vh) / (float)gHeight;
            sRows[5][0] = (float)ringLightAt, sRows[5][1] = (float)gTexgenScale, sRows[5][2] = sRows[5][3] = 0.0f;
            memset(sRows[6], 0, sizeof(float[4]) * 12);
            if (ringVrows) memcpy(sRows[6], vrows, sizeof(float[4]) * ringVrows);
            if (ringFlat) { /* the flat program's colour row and its flag, as for meshes */
                memset(sRows[6], 0, sizeof(float[4]) * 2);
                if (pcount) memcpy(sRows[6], prows[0], sizeof(float[4]));
                sRows[7][0] = pcount ? 1.0f : 0.0f;
                gRingFlatDraws++;
            }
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
            sRg.site = gInSiteMesh;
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
        if (gFrame % 600 == 0 && gRingCensusAt >= 0) gRingCensus[gRingCensusAt].cpu++;
        grow_verts(&gVerts, &gVertCap, n);
        if(programmed)bind_cpu_shader_rows(&rows,matrix_base,light_base,&p);
        int wideOther = -1, wideFlag = -1;
        if (it->flags & NEBULA_ITEM_WIDE)
            for (uint32_t k = 0; k < pl->desc.input_count; k++) {
                if (pl->inputs[k].semantic == NEBULA_INPUT_TANGENT && pl->inputs[k].offset + 12 <= stride) wideOther = (int)pl->inputs[k].offset;
                if (pl->inputs[k].semantic == NEBULA_INPUT_WIDEN && pl->inputs[k].offset + 4 <= stride) wideFlag = (int)pl->inputs[k].offset;
            }
        RENDER_AT("core: ring shaded by the CPU (pipeline, vertices)", it->pipeline, n);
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
        Pipeline* const plc = (Pipeline*)pl; /* its answers kept for the frame */
        if (plc->asked_frame != gFrame + 1 || gRowsOff) plc->asked_frame = gFrame + 1, plc->written_rows = -2, plc->gpu_ready = -1;
        if (plc->written_rows == -2)
            plc->written_rows = (int16_t)(!flatSite && is_site(pl->desc.vertex) && pl->desc.vertex == pl->desc.pixel ? render_rsx_written_rows(pl->desc.vertex) : -1);
        const int writtenRows = plc->written_rows;
        const int writtenSite = writtenRows >= 0 && pcount >= (uint32_t)writtenRows && 24 + pcount + lightRows <= GPU_ROWS;
        const int hybrid = !rigid && (flatSite || writtenSite || hybrid_ok(pl->desc.vertex));
        const uint32_t gpuMatrices = hybrid ? 1 : usable;
        RENDER_AT("core: mesh, RSX readiness (pipeline, vertices)", it->pipeline, vc);
        gForceCpuClip = rigid && !is_site(pl->desc.vertex) && near_clip_wanted(l, it, mesh, file);
        const int nearSplit = gForceCpuClip && gNearClip >= 2 && usable == 1;
        if ((!gForceCpuClip || nearSplit) && !gGpuOff && !(gSuspectCpu && suspect_material(pl->desc.pixel)) && gB->gpu_ready && (rigid || hybrid) && (!is_site(pl->desc.vertex) || flatSite || writtenSite) && (fpId || !is_site(pl->desc.pixel) || flatSite || writtenSite) && vrowCount <= 12 &&
            18 + 6 * gpuMatrices + lightRows <= GPU_ROWS && (plc->gpu_ready >= 0 ? plc->gpu_ready : (plc->gpu_ready = (int8_t)(gB->gpu_ready(pl->desc.vertex, fpId) != 0)))) {
            const uint32_t lightAt = writtenSite ? 24 + pcount : 18 + 6 * gpuMatrices;
            RENDER_AT("core: mesh on the RSX (pipeline, vertices)", it->pipeline, vc);
            { extern int gUvProbe; gUvScaleNow = gUvScale > 1 && gUvProbe && (uint32_t)(pl->desc.pixel >> 32) == (uint32_t)gUvProbe; }
            float(*sRows)[4] = stage_mesh_rows(&p, it->view, vrows, vrowCount, flatSite, prows, pcount, hybrid, usable, matrix_base, writtenSite, light_base, lightRows, lightAt);
            gUvScaleNow = 0;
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
            sGm.fetch_words = gpu_fetch_words;
            sGm.fetch_plan = gpu_fetch_plan;
            sGm.ctx = &sFetch;
            sGm.rows = (const float(*)[4])sRows;
            sGm.row_count = lightAt + lightRows;
            sGm.pose_rows = (const float(*)[4])(gRows + matrix_base);
            sGm.pose_matrices = usable;
            sGm.dynamic = hybrid;
            sGm.place = hybrid ? gpu_place : NULL;
            sGm.place_batch = hybrid ? gpu_place_batch : NULL;
            gpuMesh = &sGm;
            if (rigid && !hybrid && usable == 1)
                memoOk = 1, memoFlat = flatSite, memoWritten = writtenSite, memoVrows = vrowCount, memoLightRows = lightRows, memoLightAt = lightAt, memoFetch = &sFetch;
            else if (hybrid && !rigid && usable >= 1 && usable <= 256 && !gSkinKeepOff) /* skinned: kept for the SPU encoder (memo_draw) */
                memoOk = 1, memoFlat = flatSite, memoWritten = writtenSite, memoVrows = vrowCount, memoLightRows = lightRows, memoLightAt = lightAt, memoFetch = &sFetch,
                memoHybrid = usable;
            sGm.frame_indices = NULL, sGm.frame_index_count = 0;
            if (nearSplit) {
                memoOk = 0; /* this frame's own triangles: never kept */
                const uint32_t tot = n - n % 3;
                static float* sZw; static uint32_t* sStamp; static uint32_t sZwCap, sSerial;
                if (vc > sZwCap) {
                    sZwCap = vc + 64;
                    sZw = (float*)realloc(sZw, sizeof(float) * 4 * sZwCap);
                    sStamp = (uint32_t*)realloc(sStamp, sizeof(uint32_t) * sZwCap);
                    memset(sStamp, 0, sizeof(uint32_t) * sZwCap), sSerial = 0;
                }
                sSerial++;
                const float(*pc)[4] = gNearPlace;
                for (uint32_t i = 0; i < vc; i++) {
                    const uint8_t* v = file + mesh->positions_at + (size_t)i * 12;
                    const float x = rd_f32(v), y = rd_f32(v + 4), z = rd_f32(v + 8);
                    float e[3];
                    for (int r = 0; r < 3; r++) e[r] = pc[r][0] * x + pc[r][1] * y + pc[r][2] * z + pc[r][3];
                    for (int r = 0; r < 4; r++) sZw[4 * i + r] = p.m[r][0] * e[0] + p.m[r][1] * e[1] + p.m[r][2] * e[2] + p.m[r][3];
                }
                if (tot > gSplitIdxCap) gSplitIdxCap = tot + 64, gSplitIdx = (uint32_t*)realloc(gSplitIdx, sizeof(uint32_t) * gSplitIdxCap);
                const uint8_t* idx = file + mesh->indices_at;
                uint32_t ni = 0, vcount = 0, ci = 0;
                int bound = 0;
                for (uint32_t t = 0; t + 2 < tot; t += 3) {
                    uint32_t ix[3];
                    for (int k = 0; k < 3; k++) {
                        uint32_t q;
                        if (mesh->index_bytes == 4) q = rd_u32(idx + 4 * (size_t)(t + k));
                        else { uint16_t s16; memcpy(&s16, idx + 2 * (size_t)(t + k), 2); q = s16; }
                        ix[k] = q < vc ? q : 0;
                    }
                    int out0 = 0, out1 = 0;
                    for (int k = 0; k < 3; k++) {
                        const float zz = sZw[4 * ix[k] + 2], ww = sZw[4 * ix[k] + 3];
                        out0 += ww - W_MIN < 0.0f, out1 += ww - zz < 0.0f;
                    }
                    if (out0 == 3 || out1 == 3) continue;
                    if (out0 == 0 && out1 == 0) {
                        /* wholly in front: the RSX's, unless its depth range is wide (opt nearratio N: the largest w more
                           than N times the smallest goes to the CPU, as nearclip 1 drew everything; 0 none) or none of it
                           is on screen (dropped) */
                        const float w0 = sZw[4 * ix[0] + 3], w1 = sZw[4 * ix[1] + 3], w2 = sZw[4 * ix[2] + 3];
                        const float wlo = w0 < w1 ? (w0 < w2 ? w0 : w2) : (w1 < w2 ? w1 : w2);
                        const float whi = w0 > w1 ? (w0 > w2 ? w0 : w2) : (w1 > w2 ? w1 : w2);
                        if (gNearRatio >= 0) {
                            float cc[3][4];
                            for (int k = 0; k < 3; k++) memcpy(cc[k], &sZw[4 * ix[k]], sizeof(float) * 4);
                            if (near_cut_offscreen(cc)) { gSplitOffscreen++; continue; }
                        }
                        if (gNearRatio <= 0 || whi <= (float)gNearRatio * wlo) {
                            gSplitIdx[ni++] = ix[0], gSplitIdx[ni++] = ix[1], gSplitIdx[ni++] = ix[2];
                            continue;
                        }
                    }
                    /* a crossing triangle: dropped when no part of it reaches the screen; else its corners shaded on the
                       CPU (each once), then cut */
                    {
                        float cc[3][4];
                        for (int k = 0; k < 3; k++) memcpy(cc[k], &sZw[4 * ix[k]], sizeof(float) * 4);
                        const int off = near_cut_offscreen(cc);
                        static int sOffLog;
                        if (sOffLog < 12 && gFrame > 300) {
                            /* debug: the classified corners against the CPU's own shading of them */
                            sOffLog++;
                            if (programmed) bind_cpu_shader_rows(&rows, matrix_base, light_base, &p);
                            for (int k = 0; k < 3; k++) {
                                const uint32_t i = ix[k];
                                const uint8_t* streams[4] = {file + mesh->positions_at + (size_t)i * 12,
                                                             mesh->attributes_at ? file + mesh->attributes_at + (size_t)i * 24 : NULL,
                                                             own_matrix ? file + mesh->matrices_at + (size_t)i * 4 : NULL,
                                                             mesh->further_at ? file + mesh->further_at + (size_t)i * mesh->further_stride : NULL};
                                ShIn in;
                                RVertex sv;
                                gather_inputs(streams, pl, &in);
                                in.draw_matrix = own_matrix ? rd_u32(streams[2]) : 0;
                                if (in.draw_matrix >= usable) in.draw_matrix = 0;
                                shade_vertex(&in, programmed, pl, vrows, prows, pcount, matrix_base, usable, &p, &sv);
                                smg_log("[nearsplit] mesh %08x tri %u corner %d: classified %.1f %.1f %.1f %.1f, CPU %.1f %.1f %.1f %.1f; off %d\n",
                                        it->mesh, t / 3, k, (double)cc[k][0], (double)cc[k][1], (double)cc[k][2], (double)cc[k][3],
                                        (double)sv.v.pos[0], (double)sv.v.pos[1], (double)sv.v.pos[2], (double)sv.v.pos[3], off);
                            }
                            bound = 0;
                        }
                        if (gNearClip >= 2 && gNearClip != 3 && off) { gSplitOffscreen++; continue; }
                    }
                    if (!bound) {
                        bound = 1;
                        grow_verts(&gShaded, &gShadedCap, vc);
                        if (programmed) bind_cpu_shader_rows(&rows, matrix_base, light_base, &p);
                    }
                    for (int k = 0; k < 3; k++) {
                        const uint32_t i = ix[k];
                        if (sStamp[i] == sSerial) continue;
                        sStamp[i] = sSerial;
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
                        const float a1 = c4[3] - c4[2], b1 = sZw[4 * i + 3] - sZw[4 * i + 2];
                        if ((a1 < 0.0f) != (b1 < 0.0f) && fabsf(a1 - b1) > 1e-3f * (fabsf(c4[3]) + 1.0f)) {
                            if (gSplitMiss++ < 4)
                                smg_log("[nearsplit] mesh %08x vertex %u: CPU clip z %.3f w %.3f, classified z %.3f w %.3f\n", it->mesh, i,
                                        (double)c4[2], (double)c4[3], (double)sZw[4 * i + 2], (double)sZw[4 * i + 3]);
                        }
                    }
                    RVertex poly[2][9];
                    int which = 0;
                    const int pn = clip_one(&p, &gShaded[ix[0]], &gShaded[ix[1]], &gShaded[ix[2]], poly, &which);
                    if (pn < 3) continue;
                    if (vcount + (uint32_t)pn > gSplitVCap) gSplitVCap = (vcount + 9) * 2, gSplitV = (RVertex*)realloc(gSplitV, sizeof(RVertex) * gSplitVCap);
                    if (ci + 3 * (uint32_t)(pn - 2) > gSplitCiCap) gSplitCiCap = (ci + 27) * 2, gSplitCi = (uint32_t*)realloc(gSplitCi, sizeof(uint32_t) * gSplitCiCap);
                    for (int k = 0; k < pn; k++) gSplitV[vcount + k] = poly[which][k];
                    for (int k = 1; k + 1 < pn; k++) gSplitCi[ci++] = vcount, gSplitCi[ci++] = vcount + (uint32_t)k, gSplitCi[ci++] = vcount + (uint32_t)k + 1;
                    vcount += (uint32_t)pn;
                    gSplitCutTris++;
                }
                gSplitKeptTris += ni / 3;
                sGm.frame_indices = gSplitIdx, sGm.frame_index_count = ni;
                splitVc = vcount, splitCi = ci;
            }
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
                /* debug (opt uvprobe N, N the pixel program's top 32 bits in decimal): the projected texture coordinates of
                   three of the draw's vertices as its vertex program makes them (rc[6-8] and rc[11-13] times the eye place),
                   to see their scale (Good Egg's sea of clouds, 2026-12-29) */
                extern int gUvProbe;
                static int sUv;
                if (gUvProbe && (uint32_t)(pl->desc.pixel >> 32) == (uint32_t)gUvProbe && sUv < 4 && rigid && !hybrid && vrowCount >= 8) {
                    sUv++;
                    for (int r = 5; r < 6 + (int)vrowCount && r < 18; r++) smg_log("[uv]   rc[%d] %.5f %.5f %.5f %.5f\n", r, sRows[r][0], sRows[r][1], sRows[r][2], sRows[r][3]);
                    const uint32_t pick[3] = {0, vc / 2, vc ? vc - 1 : 0};
                    for (int k = 0; k < 3; k++) {
                        float in[GPU_VERTEX_FLOATS];
                        gpu_fetch(&sFetch, pick[k], in);
                        float e[4] = {0, 0, 0, 1}, u[6];
                        for (int r = 0; r < 3; r++) e[r] = sRows[18 + r][0] * in[0] + sRows[18 + r][1] * in[1] + sRows[18 + r][2] * in[2] + sRows[18 + r][3];
                        for (int r = 0; r < 6; r++) {
                            const int row = r < 3 ? 6 + r : 11 + (r - 3);
                            u[r] = row < 6 + (int)vrowCount ? sRows[row][0] * e[0] + sRows[row][1] * e[1] + sRows[row][2] * e[2] + sRows[row][3] : 0.0f;
                        }
                        smg_log("[uv] mesh %08x v%016llx p%016llx vertex %u of %u: eye %.1f %.1f %.1f; uv0 %.3f %.3f %.3f (/z %.3f %.3f); uv2 %.3f %.3f %.3f (/z %.3f %.3f)\n",
                                it->mesh, (unsigned long long)pl->desc.vertex, (unsigned long long)pl->desc.pixel, pick[k], vc, e[0], e[1], e[2], u[0], u[1], u[2],
                                u[2] != 0 ? u[0] / u[2] : 0, u[2] != 0 ? u[1] / u[2] : 0, u[3], u[4], u[5], u[5] != 0 ? u[3] / u[5] : 0, u[5] != 0 ? u[4] / u[5] : 0);
                        {
                            /* the CPU's own shading of the same vertex (sh_vertex), every varying, to compare */
                            ShRows cr;
                            if (programmed) bind_cpu_shader_rows(&cr, matrix_base, light_base, &p);
                            const uint8_t* streams[4] = {file + mesh->positions_at + (size_t)pick[k] * 12,
                                                         mesh->attributes_at ? file + mesh->attributes_at + (size_t)pick[k] * 24 : NULL,
                                                         own_matrix ? file + mesh->matrices_at + (size_t)pick[k] * 4 : NULL,
                                                         mesh->further_at ? file + mesh->further_at + (size_t)pick[k] * mesh->further_stride : NULL};
                            ShIn sin;
                            RVertex sv;
                            gather_inputs(streams, pl, &sin);
                            sin.draw_matrix = 0;
                            shade_vertex(&sin, programmed, pl, vrows, prows, pcount, matrix_base, usable, &p, &sv);
                            smg_log("[uv]   CPU pos %.1f %.1f %.1f %.1f; uv0 %.3f %.3f %.3f %.3f; uv1 %.3f %.3f %.3f %.3f; uv2 %.3f %.3f %.3f %.3f; uv3 %.3f %.3f %.3f %.3f; col %.3f %.3f %.3f %.3f\n",
                                    sv.v.pos[0], sv.v.pos[1], sv.v.pos[2], sv.v.pos[3], sv.v.uv[0][0], sv.v.uv[0][1], sv.v.uv[0][2], sv.v.uv[0][3],
                                    sv.v.uv[1][0], sv.v.uv[1][1], sv.v.uv[1][2], sv.v.uv[1][3], sv.v.uv[2][0], sv.v.uv[2][1], sv.v.uv[2][2], sv.v.uv[2][3],
                                    sv.v.uv[3][0], sv.v.uv[3][1], sv.v.uv[3][2], sv.v.uv[3][3], sv.v.color[0], sv.v.color[1], sv.v.color[2], sv.v.color[3]);
                        }
                    }
                }
            }
        } else {
        const uint64_t cpuStart = TNOW();
        const uint32_t cpuReason = gGpuOff ? 0 : !gB->gpu_ready ? 1 : !rigid ? 2 : is_site(pl->desc.vertex) ? 3 :
            !(fpId || !is_site(pl->desc.pixel)) ? 4 : vrowCount > 12 ? 5 :
            18 + 6 * usable + lightRows > GPU_ROWS ? 6 : 7;
        RENDER_AT("core: mesh shaded by the CPU (reason, vertices)", cpuReason, vc);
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
        profile_cpu_mesh(it->mesh, it->pipeline, cpuReason, vc, TNOW() - cpuStart);
        }
    }

    {
        const uint64_t dt = TNOW() - tShade;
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
    if (stCut) {
        const int bx0 = (int)floorf(sStBox[0]), by0 = (int)floorf(sStBox[1]), bx1 = (int)ceilf(sStBox[2]), by1 = (int)ceilf(sStBox[3]);
        if (bx0 > d.scissor[0]) d.scissor[0] = bx0;
        if (by0 > d.scissor[1]) d.scissor[1] = by0;
        if (bx1 < d.scissor[2]) d.scissor[2] = bx1;
        if (by1 < d.scissor[3]) d.scissor[3] = by1;
        if (d.scissor[2] <= d.scissor[0] || d.scissor[3] <= d.scissor[1]) { gStencilBoxSkip++; return; }
        gStencilBoxCut++;
    }
    d.blend.op = (uint8_t)(state & 3u);
    d.blend.src = (uint8_t)(state >> 2 & 15u);
    d.blend.dst = (uint8_t)(state >> 6 & 15u);
    d.blend.color_write = (state & NEBULA_STATE_COLOR_WRITE) != 0;
    d.blend.alpha_write = (state & (NEBULA_STATE_ALPHA_WRITE | NEBULA_STATE_ALPHA_PASS)) != 0; /* the backend keeps it to targets */
    d.depth_test = (state >> 10 & 1u) != 0;
    d.depth_func = (uint8_t)(state >> 11 & 7u);
    d.depth_write = (state >> 14 & 1u) != 0;
    d.cull = (uint8_t)(state >> 15 & 3u);
    /* opt mirrorcull 1: a mesh whose joints are mirrored (determinant below zero: Mario's wall slide and wall hold on one
       side, MarioAnimator::switchMirrorMode's -1 scale) turns its triangles' winding over; its front and back culls are
       swapped so the faces facing the camera stay (the camera's own determinant taken out: mirror views are the game's). */
    if (gMirrorCull && (d.cull == NEBULA_CULL_BACK || d.cull == NEBULA_CULL_FRONT) && it->block < l->block_count) {
        const float(*m)[4] = gRows + gBlockRows[it->block];
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        const NebulaFrameBlock* bk = &l->blocks[it->block];
        if (bk->camera != NONE32 && bk->calc_mode != 1 && !(bk->flags & NEBULA_BLOCK_EYE_SPACE) && bk->camera < l->camera_count) {
            const float(*v)[4] = l->cameras[bk->camera].view;
            det *= v[0][0] * (v[1][1] * v[2][2] - v[1][2] * v[2][1]) - v[0][1] * (v[1][0] * v[2][2] - v[1][2] * v[2][0]) +
                   v[0][2] * (v[1][0] * v[2][1] - v[1][1] * v[2][0]);
        }
        if (det < 0.0f) {
            d.cull = d.cull == NEBULA_CULL_BACK ? NEBULA_CULL_FRONT : NEBULA_CULL_BACK;
            if (!(gMirrorCulls++ & 1023u)) smg_log("[mirrorcull] frame %u: %u mirrored draws' culls swapped (block %u, item mesh %08x)\n", gFrame, gMirrorCulls, it->block, it->mesh);
        }
    }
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
                        if (t->rgba) gRgbaBytes -= (uint64_t)t->width * t->height * 4, smg_big_free(t->rgba), t->rgba = NULL;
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
    if (particleLazy && gB->particles && !gPartCpu && particle_rsx(&d, &p, total)) return;
    if (gpuMesh) {
        d.gpu = gpuMesh;
        d.vertex_count = gpuMesh->vertex_count;
        if (memoOk) memo_keep(l, it, &d, gpuMesh, memoFetch, memoVrows, pcount, memoLightRows, memoLightAt, memoFlat, memoWritten, memoHybrid);
        dump_draw(&d, pl, vrows, prows);
        const uint64_t tBackend = TNOW();
        if (!gpuMesh->frame_indices || gpuMesh->frame_index_count) gB->draw(&d);
        if (splitCi && gB->indexed) {
            /* opt nearclip 2: the cut triangles, CPU-shaded (the same material, after the rest of the mesh) */
            d.gpu = NULL;
            d.vertices = gSplitV, d.vertex_count = splitVc, d.indices = gSplitCi, d.index_count = splitCi;
            gB->draw(&d);
        }
        gBackendNs += TNOW() - tBackend;
        return;
    }
    /* A mesh wholly in front of the near plane goes to an indexed backend as it is: each vertex once, its indices. */
    if (meshIdx && meshNear && gForceCpuClip && gB->indexed && total) {
        /* opt nearclip: still one indexed draw; only the triangles that cross the near plane are cut, their new corners
           after the mesh's own vertices (the rest of the mesh as it is) */
        static uint32_t* sNi;
        static uint32_t sNiCap;
        const uint64_t tAssemble = TNOW();
        if (total * 2 + 64 > sNiCap) sNiCap = total * 2 + 64, sNi = (uint32_t*)realloc(sNi, sizeof(uint32_t) * sNiCap);
        uint32_t vcount = meshVc, ni = 0;
        for (uint32_t t = 0; t + 2 < total; t += 3) {
            uint32_t ix[3];
            for (int k = 0; k < 3; k++) {
                uint32_t q;
                if (meshIdxBytes == 4) q = rd_u32(meshIdx + 4 * (size_t)(t + k));
                else { uint16_t s16; memcpy(&s16, meshIdx + 2 * (size_t)(t + k), 2); q = s16; }
                ix[k] = q < meshVc ? q : 0;
            }
            const RVertex *a = &gShaded[ix[0]], *b = &gShaded[ix[1]], *c = &gShaded[ix[2]];
            const float d00 = plane_dist(a, 0, 1), d01 = plane_dist(b, 0, 1), d02 = plane_dist(c, 0, 1);
            const float d10 = plane_dist(a, 1, 1), d11 = plane_dist(b, 1, 1), d12 = plane_dist(c, 1, 1);
            if ((d00 < 0 && d01 < 0 && d02 < 0) || (d10 < 0 && d11 < 0 && d12 < 0)) continue;
            if (d00 >= 0 && d01 >= 0 && d02 >= 0 && d10 >= 0 && d11 >= 0 && d12 >= 0) {
                if (ni + 3 > sNiCap) sNiCap = sNiCap * 2, sNi = (uint32_t*)realloc(sNi, sizeof(uint32_t) * sNiCap);
                sNi[ni++] = ix[0], sNi[ni++] = ix[1], sNi[ni++] = ix[2];
                continue;
            }
            RVertex poly[2][9];
            int which = 0;
            const RVertex ca = *a, cb = *b, cc = *c; /* gShaded may move as it grows */
            const int pn = clip_one(&p, &ca, &cb, &cc, poly, &which);
            if (pn < 3) continue;
            grow_verts(&gShaded, &gShadedCap, vcount + (uint32_t)pn);
            for (int k = 0; k < pn; k++) gShaded[vcount + k] = poly[which][k];
            if (ni + 3 * (uint32_t)(pn - 2) > sNiCap) sNiCap = sNiCap * 2 + 3 * 9, sNi = (uint32_t*)realloc(sNi, sizeof(uint32_t) * sNiCap);
            for (int k = 1; k + 1 < pn; k++) sNi[ni++] = vcount, sNi[ni++] = vcount + (uint32_t)k, sNi[ni++] = vcount + (uint32_t)k + 1;
            vcount += (uint32_t)pn;
        }
        gAssembleNs += TNOW() - tAssemble;
        if (ni == 0) return;
        d.vertices = gShaded, d.vertex_count = vcount, d.indices = sNi, d.index_count = ni;
        const uint64_t tBackend = TNOW();
        gB->draw(&d);
        gBackendNs += TNOW() - tBackend;
        return;
    }
    if (meshIdx && (!meshNear || (gRsxClips && !gRsxClipsOff && !gForceCpuClip)) && gB->indexed && total) {
        static uint32_t* sIdx;
        static uint32_t sIdxCap;
        const uint64_t tAssemble = TNOW();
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
        gAssembleNs += TNOW() - tAssemble;
        const uint64_t tBackend = TNOW();
        gB->draw(&d);
        gBackendNs += TNOW() - tBackend;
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
        const uint64_t tPart = TNOW();
        particleVertices=particle_chunk(&sPart, at / sPart.verts, cnt / sPart.verts, gVerts);
        const uint64_t dt = TNOW() - tPart;
        gShadeNs += dt, gKindNs[KIND_PARTICLE] += dt;
    }
    const uint64_t tAssemble = TNOW();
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
        gAssembleNs += TNOW() - tAssemble;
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
    const uint64_t tBackend = TNOW();
    gB->draw(&d);
    gBackendNs += TNOW() - tBackend;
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
int gDumpBoot; /* opt dumpboot 1: the draws of frames 500 and 620 after boot and after a reset to the log */
void render_mark_reset(void) { gDumpAfterReset = gFrame ? gFrame : 1; }
static uint64_t gSetupBeginNs, gSetupWarmNs, gSetupRowsNs; /* the setup's parts: the backend's frame begin, textures, the rows */
static uint32_t gSetupMatrices, gSetupBlocks;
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
        /* Off unless opt dumpboot 1 (2026-12-29): logging every draw of a frame and the kept plans skipped while it does
           made frame 620 after boot 40-135 ms in every build (Honeyhive's one leftover stutter, found by opt rendersample). */
        if (gDumpBoot && !gDbg.dump_draws && (f == 500 || f == 620 || (r && (f == r + 500 || f == r + 620)))) {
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
    const uint64_t tWarm = smg_now_ns();
    warm_textures();
    RENDER_AT("core: rows (frame, blocks)", gFrame, l->block_count);
    const uint64_t tRows = smg_now_ns();
    list_rows(l);
    gSetupNs = smg_now_ns() - tSetup;
    gSetupBeginNs = tWarm - tSetup, gSetupWarmNs = tRows - tWarm, gSetupRowsNs = smg_now_ns() - tRows;
    { uint32_t m = 0; for (uint32_t b = 0; b < l->block_count; b++) m += gBlockMatrices[b]; gSetupMatrices = m, gSetupBlocks = l->block_count; }
    memset(gDrops, 0, sizeof(gDrops));
    gShadeNs = gAssembleNs = gBackendNs = 0;
    gTimed = (gFrame & 7u) == 0;
    gStatsFrame = getenv("SMG_STATS") || (gB->wants && gFrame % 600 == 0);
    gMeshDraws = gMeshVertices = gRingDraws = 0;
    gCpuProfileCount = 0;
    memset(gKindNs, 0, sizeof(gKindNs)), memset(gKindDraws, 0, sizeof(gKindDraws)), memset(gKindVerts, 0, sizeof(gKindVerts));
    gProgRingNs = 0, gProgRingVerts = 0, gRingGpuDraws = gRingGpuVertices = 0, gCulled = gCullTested = 0;
    glow_scan(l);
    const int copySkip = !gCopySkipOff && render_rsx_copy_prev && l->pass_count <= 128;
    if (copySkip) {
        target_reads_scan(l);
        /* A target whose copy was left out last frame and that this frame reads before copying it again: the copy is made
           now from the last frame's picture (still whole in the other buffer). */
        for (uint32_t t = 0; t < MAX_TARGETS; t++) {
            RTexture* tg = &gTargets[t];
            if (!tg->copy_skipped || !(gTargetReads[t][0] | gTargetReads[t][1])) continue;
            uint32_t firstCopy = l->pass_count;
            for (uint32_t i = 0; i < l->pass_count; i++)
                if ((l->passes[i].kind == NEBULA_PASS_COPY_FRAME || l->passes[i].kind == NEBULA_PASS_TAKE_FRAME) &&
                    (l->passes[i].target & 0x80000000u) && (l->passes[i].target & (MAX_TARGETS - 1)) == t) { firstCopy = i; break; }
            int early = 0;
            for (uint32_t i = 0; i < firstCopy && i < 128; i++) early |= (int)((gTargetReads[t][i >> 6] >> (i & 63)) & 1u);
            if (!early) continue;
            render_rsx_copy_prev(tg, tg->skip_w, tg->skip_h);
            tg->copy_skipped = 0;
            if (gCopyLate++ < 20) smg_log("[copy-skip] frame %u: target %u read before its copy; copied late from the last frame's picture\n", gFrame, t);
        }
    }
    static struct { uint64_t ns, v, p; uint32_t pass, item, mesh, flags, count; } sSlowItems[6];
    /* [pass-time]: each pass's share of the walk, summed over the report's frames by pass number (the slowest six logged). */
    static uint64_t sPassNs[128];
    static uint32_t sPassKind[128], sPassItems[128], sPassTarget[128], sPassFrames;
    uint64_t passFrom = smg_now_ns();
    for (uint32_t i = 0; i < l->pass_count; i++) {
        if (i > 0 && i <= 128) {
            const uint64_t now = smg_now_ns();
            sPassNs[i - 1] += now - passFrom;
            passFrom = now;
        }
        const NebulaFramePass* pass = &l->passes[i];
        if (i < 128) sPassKind[i] = pass->kind, sPassItems[i] = pass->item_count, sPassTarget[i] = pass->target;
        if (render_rsx_pass_stamp && pass->kind != NEBULA_PASS_SHOW) render_rsx_pass_stamp(pass->kind, pass->target, pass->item_count);
        if (gDbg.dump_draws == 1) smg_log("[draws] pass %u kind %u target %u items %u from %u\n", i, pass->kind, pass->target, pass->item_count, pass->first_item);
        /* A pass into a texture target: the backend draws into the target's picture, the viewports are its. */
        int inTarget = 0;
        sPassToFrame = pass->target == 0;
        if (i == 0) sStState = 2;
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
                /* A copy of the frame nothing in this frame reads is not made (the game copies the scene for its
                   refracting materials every frame, a full-screen pass, also when none is on the screen). */
                if (copySkip && pass->kind == NEBULA_PASS_COPY_FRAME && !target_read_after(pass->target, i)) {
                    tgt->copy_skipped = 1, tgt->skip_w = (uint16_t)w, tgt->skip_h = (uint16_t)h;
                    gCopySkipped++;
                    continue;
                }
                tgt->copy_skipped = 0;
                /* TAKE_FRAME: the RSX backend may hand the frame's picture to the target instead (opt takeswap) */
                extern int render_rsx_take(RTexture* target, uint32_t w, uint32_t h) __attribute__((weak));
                if (pass->kind == NEBULA_PASS_TAKE_FRAME && render_rsx_take && render_rsx_take(tgt, w, h)) continue;
                gB->copy_frame(tgt, w, h);
                gCopyMade++;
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
        case NEBULA_PASS_BLOOM_HOLD:
        case NEBULA_PASS_BLOOM_NORMAL:
        case NEBULA_PASS_BLOOM_SIMPLE: {
            extern void render_rsx_bloom(uint32_t kind, uint32_t a, uint32_t b) __attribute__((weak));
            if (render_rsx_bloom) render_rsx_bloom(pass->kind, pass->arg0, pass->arg1);
            break;
        }
        case NEBULA_PASS_PROBE:
            if (gB->probe && pass->first_probe <= l->probe_count && pass->probe_count <= l->probe_count-pass->first_probe)
                gB->probe(pass->probe_channel, l->probes+pass->first_probe, pass->probe_count);
            break;
        case NEBULA_PASS_CLEAR: {
            int depth = (pass->clear_channels & 4) != 0;
            if (depth && i > 0 && !inTarget && !depth_used_after(l, i)) depth = 0, gDepthClearsSkipped++;
            if ((pass->clear_channels & 1) || depth) gB->clear(pass->clear_rgba, (pass->clear_channels & 1) != 0, depth);
            if (depth && !inTarget) sStState = 0; /* the stencil goes with the depth */
            break;
        }
        case NEBULA_PASS_DRAW:
            if (pass->load) { gB->clear(pass->clear_rgba, 1, 1); if (!inTarget) sStState = 0; }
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
                if (gHidePixel && it->pipeline && it->pipeline <= gPipelinesCount &&
                    (gPipelines[it->pipeline - 1].desc.pixel == gHidePixel || gPipelines[it->pipeline - 1].desc.vertex == gHidePixel))
                    continue;
                const uint64_t tItem = gFrame % 600 == 0 ? smg_now_ns() : 0;
                if (item_culled(l, pass, it)) continue;
                if (item_drawable(it)) {
                    const uint64_t t0 = TNOW();
                    RENDER_AT("core: item (frame, item)", gFrame, pass->first_item + k);
                    uint32_t before[DROP_COUNT];
                    if (gDbg.dump_draws == 1) memcpy(before, gDrops, sizeof(before));
                    draw_item(l, it);
                    if (gDbg.dump_draws == 1)
                        for (int r = 0; r < DROP_COUNT; r++)
                            if (gDrops[r] != before[r]) smg_log("[draws]   item %u dropped: %s\n", pass->first_item + k, kDropNames[r]);
                    if (tItem) {
                        /* [item-time]: the report frame's slowest items (culling test and draw). */
                        const uint64_t ns = smg_now_ns() - tItem;
                        int slot = -1;
                        for (int r = 0; r < 6; r++)
                            if (slot < 0 || sSlowItems[r].ns < sSlowItems[slot].ns) slot = r;
                        if (ns > sSlowItems[slot].ns) {
                            const Pipeline* spl = it->pipeline && it->pipeline <= gPipelinesCount ? &gPipelines[it->pipeline - 1] : NULL;
                            sSlowItems[slot].ns = ns, sSlowItems[slot].pass = i, sSlowItems[slot].item = pass->first_item + k;
                            sSlowItems[slot].mesh = it->mesh, sSlowItems[slot].flags = it->flags, sSlowItems[slot].count = it->count;
                            sSlowItems[slot].v = spl ? spl->desc.vertex : 0, sSlowItems[slot].p = spl ? spl->desc.pixel : 0;
                        }
                    }
                    const uint64_t ms = (TNOW() - t0) / 1000000u;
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
    if (gFrame % 600 == 0) {
        for (int r = 0; r < 6; r++)
            if (sSlowItems[r].ns)
                smg_log("[item-time] frame %u: %.3f ms pass %u item %u mesh %08x flags %x count %u v %016llx p %016llx\n", gFrame, (double)sSlowItems[r].ns / 1e6,
                        sSlowItems[r].pass, sSlowItems[r].item, sSlowItems[r].mesh, sSlowItems[r].flags, sSlowItems[r].count,
                        (unsigned long long)sSlowItems[r].v, (unsigned long long)sSlowItems[r].p);
        memset(sSlowItems, 0, sizeof(sSlowItems));
    }
    if (l->pass_count && l->pass_count <= 128) sPassNs[l->pass_count - 1] += smg_now_ns() - passFrom;
    sPassFrames++;
    if (gFrame % 600 == 0 && sPassFrames) {
        char b[600];
        int at = snprintf(b, sizeof(b), "[pass-time] frame %u, %u passes; slowest by mean ms (pass: kind, items, target):", gFrame, l->pass_count);
        uint8_t used[128] = {0};
        for (int r = 0; r < 6; r++) {
            int best = -1;
            for (uint32_t i = 0; i < 128 && i < l->pass_count; i++)
                if (!used[i] && (best < 0 || sPassNs[i] > sPassNs[best])) best = (int)i;
            if (best < 0) break;
            used[best] = 1;
            at += snprintf(b + at, sizeof(b) - (size_t)at, " %d: %u, %u, %x %.2f;", best, sPassKind[best], sPassItems[best], sPassTarget[best],
                           (double)sPassNs[best] / sPassFrames / 1e6);
        }
        smg_log("%s\n", b);
        memset(sPassNs, 0, sizeof(sPassNs));
        sPassFrames = 0;
    }
    {
        const float k = gTimed ? 0.3f : 0.0f; /* one frame in eight is timed */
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
            for (uint32_t k = 0; k < gRingCensusCount; k++)
                smg_log("[ring-census] %u draws of %u vertices: v%016llx p%016llx state 0x%x flags 0x%x%s; %u of them shaded by the PPU\n", gRingCensus[k].draws, gRingCensus[k].n,
                        (unsigned long long)gRingCensus[k].v, (unsigned long long)gRingCensus[k].p, gRingCensus[k].state, gRingCensus[k].flags, gRingCensus[k].site ? " (a site mesh)" : "",
                        gRingCensus[k].cpu);
            gRingCensusCount = 0;
            smg_log("[rows] %u frames' rows made by the SPU since the last such line; the render thread made %u blocks itself (read before the SPU had them), waited for a block %u times, %.3f ms in all; %u frames made here after no answer\n",
                    gRowsAsyncFrames, gRowsHelped, gRowsWaits, (double)gRowsWaitNs / 1e6, gRowsLate);
            gRowsAsyncFrames = gRowsWaits = gRowsLate = gRowsHelped = 0, gRowsWaitNs = 0;
            smg_log("[perf] frame %u setup: backend's frame begin %.2f, textures %.2f, rows %.2f ms (%u matrices in %u blocks)\n", gFrame, (double)gSetupBeginNs / 1e6,
                    (double)gSetupWarmNs / 1e6, (double)gSetupRowsNs / 1e6, gSetupMatrices, gSetupBlocks);
            smg_log("[perf] frame %u culled %u of %u tested meshes (%u of several matrices since boot); render split: setup %.2f, items (outside shade/assemble/rsx) %.2f, show %.2f, whole %.2f ms\n", gFrame, gCulled, gCullTested, gCulledMulti,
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
