/* The setup screen's look (see setup_ui.h). Everything is drawn through render_ui_image in the output's pixels:
   - the background: assets/setup/background.jpg (NASA/ESA/CSA/STScI Webb "Cosmic Cliffs", public domain), embedded in
     the EBOOT, 2048x1024 (power-of-two: the RSX samples only those right), shown cropped to fill the screen in its
     original 2000:1158 shape, never stretched;
   - text: Orbitron (SIL OFL 1.1, assets/setup/OFL.txt) by FreeType at the exact pixel size of the output, each size an
     atlas of its own, so 1080p, 720p and 480/576 (4:3 or 16:9, whose pixels are not square) are all sharp;
   - shapes: a disk, a ring, a soft disk and a triangle outline made here, caps and middles of pills from them. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "render.h"
#include "setup_ui.h"
#include "setup_assets.h"

#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_SIMD
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

void smg_log(const char* fmt, ...);
void render_ui_image(RTexture* tex, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1,
                     uint32_t tl, uint32_t tr, uint32_t bl, uint32_t br);
void render_ui_output(uint32_t* w, uint32_t* h, int* is43);
int render_ui_upload(RTexture* t);
void render_ui_drop(RTexture* t);

#define BG_ASPECT (2000.0f / 1158.0f) /* the picture's own shape (the texture is squeezed into 2048x1024) */

static float gSx, gSy, gVW; /* pixels per unit across and down; the width in units */
static uint32_t gOutW, gOutH;

/* ---- textures ------------------------------------------------------------------------------------------------- */
static RTexture gBg, gDisk, gRing, gSoft, gTri;
static int gBgTried, gShapesMade;

static int upload_rgba(RTexture* t, uint8_t* rgba, uint32_t w, uint32_t h) {
    memset(t, 0, sizeof(*t));
    t->width = w, t->height = h, t->rgba = rgba;
    return render_ui_upload(t); /* the RSX keeps it; rgba is freed */
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
enum { SHAPE = 128 };
static void make_shapes(void) {
    gShapesMade = 1;
    uint8_t* px[4];
    for (int k = 0; k < 4; k++) px[k] = (uint8_t*)malloc(SHAPE * SHAPE * 4);
    if (!px[0] || !px[1] || !px[2] || !px[3]) { for (int k = 0; k < 4; k++) free(px[k]); return; }
    const float c = SHAPE / 2.0f, r = SHAPE / 2.0f - 1.0f, ring = SHAPE * 3.0f / 44.0f;
    /* the triangle outline: points up, its outer edges and an inner triangle 0.16 of the size smaller */
    const float tc = c, ty = c + 6.0f, tr = SHAPE * 0.44f;
    for (int y = 0; y < SHAPE; y++)
        for (int x = 0; x < SHAPE; x++) {
            const float dx = x + 0.5f - c, dy = y + 0.5f - c, d = sqrtf(dx * dx + dy * dy);
            const float a[3] = {clamp01(r - d + 0.5f), clamp01(r - d + 0.5f) * clamp01(d - (r - ring) + 0.5f),
                                powf(clamp01(1.0f - d / r), 1.6f)};
            /* the triangle by 4x4 samples */
            int in = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    const float px_ = x + (sx + 0.5f) / 4 - tc, py_ = y + (sy + 0.5f) / 4 - ty;
                    for (int pass = 0; pass < 2; pass++) {
                        const float R = pass ? tr * 0.62f : tr;
                        /* an equilateral triangle, centre at its centroid: three half-planes */
                        const float e1 = py_ - R * 0.5f;                          /* bottom edge: py <= R/2 */
                        const float e2 = -0.866f * px_ - 0.5f * py_ - R * 0.5f;   /* left edge */
                        const float e3 = 0.866f * px_ - 0.5f * py_ - R * 0.5f;    /* right edge */
                        const int inside = e1 <= 0 && e2 <= 0 && e3 <= 0;
                        if (pass == 0 && !inside) break;
                        if (pass == 1 && !inside) in++;
                    }
                }
            const float at = in / 16.0f;
            const size_t o = ((size_t)y * SHAPE + x) * 4;
            for (int k = 0; k < 4; k++) px[k][o] = px[k][o + 1] = px[k][o + 2] = 255;
            px[0][o + 3] = (uint8_t)(a[0] * 255.0f + 0.5f);
            px[1][o + 3] = (uint8_t)(a[1] * 255.0f + 0.5f);
            px[2][o + 3] = (uint8_t)(a[2] * 255.0f + 0.5f);
            px[3][o + 3] = (uint8_t)(at * 255.0f + 0.5f);
        }
    upload_rgba(&gDisk, px[0], SHAPE, SHAPE);
    upload_rgba(&gRing, px[1], SHAPE, SHAPE);
    upload_rgba(&gSoft, px[2], SHAPE, SHAPE);
    upload_rgba(&gTri, px[3], SHAPE, SHAPE);
}

static void load_background(void) {
    gBgTried = 1;
    int w = 0, h = 0, n = 0;
    uint8_t* rgba = stbi_load_from_memory(setup_bg_jpg, (int)sizeof(setup_bg_jpg), &w, &h, &n, 4);
    if (!rgba) { smg_log("[setup-ui] background: the JPEG did not decode (%s)\n", stbi_failure_reason()); return; }
    /* stb's buffer goes to the renderer, which frees it with free(): stb uses malloc */
    if (!upload_rgba(&gBg, rgba, (uint32_t)w, (uint32_t)h)) smg_log("[setup-ui] background: no RSX memory for %dx%d\n", w, h);
    else smg_log("[setup-ui] background %dx%d up\n", w, h);
}

/* ---- fonts: FreeType, one atlas per (font, pixel width, pixel height) ------------------------------------------- */
static FT_Library gFt;
static FT_Face gFace[3];
static int gFtState; /* 0 not tried, 1 ready, -1 failed */
typedef struct Glyph { uint16_t x, y, w, h; int16_t left, top; float adv; } Glyph;
typedef struct Atlas { int font; uint32_t pw, ph; float asc, desc; RTexture tex; Glyph g[95]; } Atlas;
#define ATLASES 48
static Atlas gAtlas[ATLASES];
static int gAtlasCount;

static int ft_ready(void) {
    if (gFtState) return gFtState > 0;
    gFtState = -1;
    if (FT_Init_FreeType(&gFt)) return 0;
    const uint8_t* data[3] = {setup_font_regular, setup_font_medium, setup_font_bold};
    const long size[3] = {(long)sizeof(setup_font_regular), (long)sizeof(setup_font_medium), (long)sizeof(setup_font_bold)};
    for (int i = 0; i < 3; i++)
        if (FT_New_Memory_Face(gFt, data[i], size[i], 0, &gFace[i])) return 0;
    gFtState = 1;
    return 1;
}

static uint32_t pow2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }

static Atlas* atlas_for(int font, float size) {
    const uint32_t pw = (uint32_t)(size * gSx + 0.5f), ph = (uint32_t)(size * gSy + 0.5f);
    for (int i = 0; i < gAtlasCount; i++)
        if (gAtlas[i].font == font && gAtlas[i].pw == pw && gAtlas[i].ph == ph) return gAtlas[i].tex.backend ? &gAtlas[i] : NULL;
    if (gAtlasCount == ATLASES || !ft_ready() || !pw || !ph) return NULL;
    Atlas* a = &gAtlas[gAtlasCount++];
    memset(a, 0, sizeof(*a));
    a->font = font, a->pw = pw, a->ph = ph;
    FT_Face f = gFace[font];
    if (FT_Set_Pixel_Sizes(f, pw, ph)) return NULL;
    a->asc = f->size->metrics.ascender / 64.0f, a->desc = f->size->metrics.descender / 64.0f;
    /* pack rows, 2 pixels apart (linear sampling must not reach a neighbour) */
    uint8_t* bm[95];
    memset(bm, 0, sizeof(bm));
    const uint32_t AW = ph > 60 ? 1024 : ph > 28 ? 512 : 256;
    uint32_t x = 2, y = 2, rowH = 0;
    for (int c = 0; c < 95; c++) {
        if (FT_Load_Char(f, (FT_ULong)(32 + c), FT_LOAD_RENDER)) continue;
        const FT_GlyphSlot s = f->glyph;
        Glyph* g = &a->g[c];
        g->w = (uint16_t)s->bitmap.width, g->h = (uint16_t)s->bitmap.rows;
        g->left = (int16_t)s->bitmap_left, g->top = (int16_t)s->bitmap_top, g->adv = s->advance.x / 64.0f;
        if (!g->w || !g->h) continue;
        if (x + g->w + 2 > AW) x = 2, y += rowH + 2, rowH = 0;
        g->x = (uint16_t)x, g->y = (uint16_t)y;
        x += g->w + 2;
        if (g->h > rowH) rowH = g->h;
        bm[c] = (uint8_t*)malloc((size_t)g->w * g->h);
        if (bm[c])
            for (uint32_t r = 0; r < g->h; r++) memcpy(bm[c] + (size_t)r * g->w, s->bitmap.buffer + (ptrdiff_t)r * s->bitmap.pitch, g->w);
    }
    const uint32_t AH = pow2(y + rowH + 2);
    uint8_t* px = AH <= 2048 ? (uint8_t*)calloc((size_t)AW * AH, 4) : NULL;
    for (int c = 0; c < 95; c++) {
        const Glyph* g = &a->g[c];
        if (px && bm[c])
            for (uint32_t r = 0; r < g->h; r++)
                for (uint32_t q = 0; q < g->w; q++) {
                    uint8_t* p = px + (((size_t)(g->y + r)) * AW + g->x + q) * 4;
                    p[0] = p[1] = p[2] = 255, p[3] = bm[c][(size_t)r * g->w + q];
                }
        free(bm[c]);
    }
    if (!px) return NULL;
    if (!upload_rgba(&a->tex, px, AW, AH)) return NULL;
    smg_log("[setup-ui] font %d at %ux%u px: atlas %ux%u\n", font, pw, ph, AW, AH);
    return a;
}

/* ---- the frame ------------------------------------------------------------------------------------------------ */
int sui_begin(void) {
    int is43 = 0;
    render_ui_output(&gOutW, &gOutH, &is43);
    if (!gOutW || !gOutH) return 0;
    gVW = 1080.0f * (is43 ? 4.0f / 3.0f : 16.0f / 9.0f);
    gSx = (float)gOutW / gVW, gSy = (float)gOutH / 1080.0f;
    if (!gShapesMade) make_shapes();
    if (!gBgTried) load_background();
    return 1;
}
float sui_width(void) { return gVW; }

static void quad_units(RTexture* t, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1, uint32_t tl,
                       uint32_t tr, uint32_t bl, uint32_t br) {
    if (t && !t->backend) return;
    render_ui_image(t, x0 * gSx, y0 * gSy, x1 * gSx, y1 * gSy, s0, t0, s1, t1, tl, tr, bl, br);
}

static uint32_t rgba_lerp_a(uint32_t rgb, float a) { return (rgb & 0xFFFFFF00u) | (uint32_t)(clamp01(a) * 255.0f + 0.5f); }

void sui_background(void) {
    const float screen = gVW / 1080.0f;
    float s0 = 0, s1 = 1, t0 = 0, t1 = 1;
    if (screen > BG_ASPECT) { const float k = BG_ASPECT / screen; t0 = 0.5f - k / 2, t1 = 0.5f + k / 2; }
    else { const float k = screen / BG_ASPECT; s0 = 0.5f - k / 2, s1 = 0.5f + k / 2; }
    if (gBg.backend) quad_units(&gBg, 0, 0, gVW, 1080, s0, t0, s1, t1, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    else quad_units(NULL, 0, 0, gVW, 1080, 0, 0, 1, 1, 0x0B1636FFu, 0x0B1636FFu, 0x2A1048FFu, 0x2A1048FFu);
    /* darker overall, more so at the top left (the title) and along the bottom (the bar, the buttons): 16 x 9 cells */
    enum { GX = 16, GY = 9 };
    for (int j = 0; j < GY; j++)
        for (int i = 0; i < GX; i++) {
            uint32_t c[4];
            for (int k = 0; k < 4; k++) {
                const float fx = (float)(i + (k & 1)) / GX, fy = (float)(j + (k >> 1)) / GY;
                float v = 0.42f + 0.30f * fmaxf(0.0f, 1 - (fx * 1.4f + fy * 2.2f)) + 0.30f * fmaxf(0.0f, (fy - 0.55f) / 0.45f);
                c[k] = rgba_lerp_a(0x04060E00u, fminf(v, 0.85f));
            }
            quad_units(NULL, gVW * i / GX, 1080.0f * j / GY, gVW * (i + 1) / GX, 1080.0f * (j + 1) / GY, 0, 0, 1, 1, c[0], c[1], c[2], c[3]);
        }
}

float sui_text_width(int font, float size, const char* s) {
    Atlas* a = atlas_for(font, size);
    if (!a) return 0;
    float w = 0;
    for (; *s; s++) {
        const int c = (unsigned char)*s - 32;
        if (c >= 0 && c < 95) w += a->g[c].adv;
    }
    return w / gSx;
}

static void text_pass(Atlas* a, float px, float baseline, uint32_t rgba, const char* s) {
    for (; *s; s++) {
        const int c = (unsigned char)*s - 32;
        if (c < 0 || c >= 95) continue;
        const Glyph* g = &a->g[c];
        if (g->w && g->h) {
            const float x0 = floorf(px + 0.5f) + g->left, y0 = baseline - g->top;
            render_ui_image(&a->tex, x0, y0, x0 + g->w, y0 + g->h, (float)g->x / a->tex.width, (float)g->y / a->tex.height,
                            (float)(g->x + g->w) / a->tex.width, (float)(g->y + g->h) / a->tex.height, rgba, rgba, rgba, rgba);
        }
        px += g->adv;
    }
}

void sui_text(int font, float size, float x, float y, uint32_t rgba, int anchor, float shadow, const char* s) {
    Atlas* a = atlas_for(font, size);
    if (!a) return;
    float w = 0;
    for (const char* p = s; *p; p++) {
        const int c = (unsigned char)*p - 32;
        if (c >= 0 && c < 95) w += a->g[c].adv;
    }
    float px = x * gSx, py = y * gSy;
    if (anchor == SUI_MM) px -= w / 2;
    if (anchor == SUI_RA) px -= w;
    const float baseline = floorf((anchor == SUI_MM || anchor == SUI_LM ? py + (a->asc + a->desc) / 2 : py + a->asc) + 0.5f);
    if (shadow > 0) {
        /* a soft drop shadow: nine faint copies around (3, 4) units down-right */
        const float ox = 3 * gSx, oy = 4 * gSy, r = shadow * 0.5f;
        const uint32_t sc = rgba_lerp_a(0, 0.20f * ((rgba & 255) / 255.0f));
        for (int k = 0; k < 9; k++) {
            const float dx = (k % 3 - 1) * r * gSx, dy = (k / 3 - 1) * r * gSy;
            text_pass(a, px + ox + dx, baseline + oy + dy, sc, s);
        }
    }
    text_pass(a, px, baseline, rgba, s);
}

/* a pill (fully rounded ends) from a texture: left cap, middle, right cap; round on the TV whatever the pixel shape */
static void pill_tex(RTexture* t, float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom) {
    const float r = (y1 - y0) / 2;
    if (x1 - x0 < 2 * r) { const float c = (x0 + x1) / 2; x0 = c - r, x1 = c + r; }
    quad_units(t, x0, y0, x0 + r, y1, 0, 0, 0.5f, 1, top, top, bottom, bottom);
    if (x1 - r > x0 + r) quad_units(t, x0 + r, y0, x1 - r, y1, 0.5f, 0, 0.5f, 1, top, top, bottom, bottom);
    quad_units(t, x1 - r, y0, x1, y1, 0.5f, 0, 1, 1, top, top, bottom, bottom);
}
void sui_pill(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom) { pill_tex(&gDisk, x0, y0, x1, y1, top, bottom); }
void sui_ring(float x0, float y0, float x1, float y1, uint32_t rgba) { pill_tex(&gRing, x0, y0, x1, y1, rgba, rgba); }
void sui_glow(float x0, float y0, float x1, float y1, float spread, uint32_t rgba) {
    pill_tex(&gSoft, x0 - spread, y0 - spread, x1 + spread, y1 + spread, rgba, rgba);
}
void sui_triangle(float cx, float cy, float size, uint32_t rgba) {
    quad_units(&gTri, cx - size / 2, cy - size / 2, cx + size / 2, cy + size / 2, 0, 0, 1, 1, rgba, rgba, rgba, rgba);
}

void sui_free(void) {
    RTexture* t[5] = {&gBg, &gDisk, &gRing, &gSoft, &gTri};
    for (int i = 0; i < 5; i++)
        if (t[i]->backend) render_ui_drop(t[i]);
    for (int i = 0; i < gAtlasCount; i++)
        if (gAtlas[i].tex.backend) render_ui_drop(&gAtlas[i].tex);
    gAtlasCount = 0, gBgTried = gShapesMade = 0;
    if (gFtState > 0) {
        for (int i = 0; i < 3; i++) FT_Done_Face(gFace[i]);
        FT_Done_FreeType(gFt);
    }
    gFtState = 0;
}
