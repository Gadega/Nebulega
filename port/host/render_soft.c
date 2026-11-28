/* Software backend (render.h): rasterizes the core's triangles into an RGBA framebuffer, for the test harness where
 * there is no GPU. SMG_SHOT=<frame>[,<frame>...] writes those frames as shot_<frame>.png in the working folder: the same
 * draws the RSX gets, so what the frame list means can be checked on a PC. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "render.h"

static uint32_t W, H;
static float* gColor; /* RGBA 0..1 */
static float* gDepth; /* 0 near .. 1 far */
static char gShots[256];

static void init_once(void) {
    if (!gColor) {
        W = 854;
        H = 480;
        const char* size = getenv("SMG_SOFT_SIZE"); /* e.g. 1280x720: the RSX's picture size, for comparisons */
        if (size) sscanf(size, "%ux%u", &W, &H);
        gColor = (float*)calloc((size_t)W * H * 4, sizeof(float));
        gDepth = (float*)malloc((size_t)W * H * sizeof(float));
        for (size_t i = 0; i < (size_t)W * H; i++) gDepth[i] = 1.0f;
        const char* s = getenv("SMG_SHOT");
        snprintf(gShots, sizeof(gShots), ",%s,", s ? s : "");
    }
}

static int soft_wants(uint32_t frame) {
    init_once();
    char key[32];
    snprintf(key, sizeof(key), ",%u,", frame);
    return strstr(gShots, key) != NULL;
}

static void soft_frame_begin(void) { init_once(); }

static void soft_clear(uint32_t rgba, int color, int depth) {
    if (depth)
        for (size_t i = 0; i < (size_t)W * H; i++) gDepth[i] = 1.0f;
    if (!color) return;
    float c[4] = {(rgba >> 24 & 255) / 255.0f, (rgba >> 16 & 255) / 255.0f, (rgba >> 8 & 255) / 255.0f, (rgba & 255) / 255.0f};
    for (size_t i = 0; i < (size_t)W * H; i++) memcpy(gColor + i * 4, c, sizeof(c));
}

static float factor(uint8_t f, const float* s, const float* d, int ch) {
    switch (f) {
    case 0: return 0.0f;
    case 1: return 1.0f;
    case 2: return s[ch];
    case 3: return 1.0f - s[ch];
    case 4: return s[3];
    case 5: return 1.0f - s[3];
    case 6: return d[3];
    case 7: return 1.0f - d[3];
    case 8: return d[ch];
    case 9: return 1.0f - d[ch];
    default: return 1.0f;
    }
}

static int wrap(int x, int w, uint8_t mode) {
    if (mode == 1) return ((x % w) + w) % w;
    if (mode == 2) { int p = ((x % (2 * w)) + 2 * w) % (2 * w); return p < w ? p : 2 * w - 1 - p; }
    return x < 0 ? 0 : x >= w ? w - 1 : x;
}

static void texel(const RTexture* t, int x, int y, float out[4]) {
    const uint8_t* px = t->rgba + ((size_t)y * t->width + x) * 4;
    for (int i = 0; i < 4; i++) out[i] = px[i] / 255.0f;
}

static void sample_map(const RMap* m, float s, float tt, float out[4]) {
    const RTexture* t = m->texture;
    if (!t || !t->rgba) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
    int w = (int)t->width, h = (int)t->height;
    float u = s * (float)w - 0.5f, v = tt * (float)h - 0.5f;
    if (!m->linear) {
        texel(t, wrap((int)floorf(u + 0.5f), w, m->wrap_s), wrap((int)floorf(v + 0.5f), h, m->wrap_t), out);
        return;
    }
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    float fx = u - x0, fy = v - y0, a[4], b[4], c[4], d[4];
    texel(t, wrap(x0, w, m->wrap_s), wrap(y0, h, m->wrap_t), a);
    texel(t, wrap(x0 + 1, w, m->wrap_s), wrap(y0, h, m->wrap_t), b);
    texel(t, wrap(x0, w, m->wrap_s), wrap(y0 + 1, h, m->wrap_t), c);
    texel(t, wrap(x0 + 1, w, m->wrap_s), wrap(y0 + 1, h, m->wrap_t), d);
    for (int i = 0; i < 4; i++) out[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) + (c[i] * (1 - fx) + d[i] * fx) * fy;
}

static const RDraw* gDraw;
static void sample_cb(void* user, int map, float s, float t, float out[4]) {
    (void)user;
    if (map < 0 || (uint32_t)map >= gDraw->map_count) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
    sample_map(&gDraw->maps[map], s, t, out);
}

/* font_text.hlsl: the glyph sheet mapped between two colours (m[0], m[1]) times the vertex colour; m[2].x an intensity
   font, m[2].y a distance-field sheet's range in texels (its coverage over one screen pixel: the triangle's texels a pixel). */
static void font_text(const RDraw* d, const RVarying* in, const RVertex* v[3], float out[4]) {
    float t[4];
    sample_map(&d->maps[0], in->uv[0][0], in->uv[0][1], t);
    const float(*m)[4] = d->pixel_rows;
    const RTexture* tex = d->map_count ? d->maps[0].texture : NULL;
    if (m[2][1] != 0.0f && tex) {
        /* d(uv)/d(screen) from the triangle's plane: two edges solved for x and y. */
        const float x1 = v[1]->x - v[0]->x, y1 = v[1]->y - v[0]->y, x2 = v[2]->x - v[0]->x, y2 = v[2]->y - v[0]->y;
        const float det = x1 * y2 - x2 * y1;
        float texels = 0.0625f;
        if (det != 0.0f) {
            float worst = 0.0f;
            for (int k = 0; k < 2; k++) {
                const float size = k ? (float)tex->height : (float)tex->width;
                const float a = (v[1]->v.uv[0][k] - v[0]->v.uv[0][k]) * size, b = (v[2]->v.uv[0][k] - v[0]->v.uv[0][k]) * size;
                const float dx = (a * y2 - b * y1) / det, dy = (b * x1 - a * x2) / det;
                const float w = fabsf(dx) + fabsf(dy);
                worst = w > worst ? w : worst;
            }
            texels = worst > 0.0625f ? worst : 0.0625f;
        }
        for (int k = 0; k < 4; k++) {
            const float c = (t[k] - 0.5f) * (m[2][1] / texels) + 0.5f;
            t[k] = c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c;
        }
    }
    if (m[2][0] != 0.0f) {
        out[0] = in->color[0], out[1] = in->color[1], out[2] = in->color[2], out[3] = t[3] * in->color[3];
        return;
    }
    for (int k = 0; k < 4; k++) out[k] = (m[0][k] + (m[1][k] - m[0][k]) * t[k]) * in->color[k];
}

/* particle.hlsl (the indirect lookup left out): texture 0 (1 for children) by prm and env in the colour mode, alpha by
   the alpha mode, texture 3 multiplied in, the alpha test (alpha -1e30: discard), fog. Rows: alpha_ref 20, params 21,
   test 22, fog 18, fog_color 19. */
static int particle_compare(uint32_t op, float a8, float r8) {
    switch (op) {
    case 0: return 0;
    case 1: return a8 < r8;
    case 2: return a8 == r8;
    case 3: return a8 <= r8;
    case 4: return a8 > r8;
    case 5: return a8 != r8;
    case 6: return a8 >= r8;
    default: return 1;
    }
}

static void particle(const RDraw* d, const RVarying* in, float out[4]) {
    const float(*m)[4] = d->pixel_rows;
    const uint32_t flags = (uint32_t)m[21][2];
    float uv[2] = {in->uv[0][0], in->uv[0][1]};
    if ((flags & 4u) && in->uv[0][2] != 0.0f) uv[0] /= in->uv[0][2], uv[1] /= in->uv[0][2];
    float t[4] = {1, 1, 1, 1};
    const int map = (flags & 8u) ? 1 : 0;
    if ((uint32_t)map < d->map_count) sample_map(&d->maps[map], uv[0], uv[1], t);
    const float* prm = in->color;
    const float* env = in->color1;
    float c[3];
    for (int k = 0; k < 3; k++) {
        switch ((uint32_t)m[21][0]) {
        case 0: c[k] = t[k]; break;
        case 1: c[k] = prm[k] * t[k]; break;
        case 2: c[k] = prm[k] + (1.0f - prm[k]) * t[k]; break;
        case 3: c[k] = env[k] + (prm[k] - env[k]) * t[k]; break;
        case 4: c[k] = env[k] + prm[k] * t[k]; break;
        default: c[k] = prm[k]; break;
        }
        c[k] = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k];
    }
    float a = (uint32_t)m[21][1] == 0 ? t[3] * in->color[3] : in->color[3];
    if ((flags & 2u) && d->map_count > 3) {
        float t3[4];
        sample_map(&d->maps[3], in->uv[1][0], in->uv[1][1], t3);
        for (int k = 0; k < 3; k++) c[k] *= t3[k];
        a *= t3[3];
    }
    const float a8 = roundf(a * 255.0f);
    const int p0 = particle_compare((uint32_t)m[22][0], a8, roundf(m[20][0] * 255.0f));
    const int p1 = particle_compare((uint32_t)m[22][1], a8, roundf(m[20][1] * 255.0f));
    const uint32_t logic = (uint32_t)m[22][2];
    const int pass = logic == 0 ? (p0 && p1) : logic == 1 ? (p0 || p1) : logic == 2 ? (p0 != p1) : (p0 == p1);
    if (!pass) {
        out[0] = out[1] = out[2] = 0, out[3] = -1.0e30f;
        return;
    }
    const uint32_t type = (uint32_t)m[19][3];
    if (type) {
        const float ze = (type & 8u) ? m[18][2] + (m[18][3] - m[18][2]) * in->pos[2] : in->pos[3];
        float f = (ze - m[18][0]) / fmaxf(m[18][1] - m[18][0], 1.0e-6f);
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        switch (type & 7u) {
        case 4: f = 1.0f - exp2f(-8.0f * f); break;
        case 5: f = 1.0f - exp2f(-8.0f * f * f); break;
        case 6: f = exp2f(-8.0f * (1.0f - f)); break;
        case 7: f = 1.0f - f, f = exp2f(-8.0f * f * f); break;
        default: break;
        }
        for (int k = 0; k < 3; k++) c[k] += (m[19][k] - c[k]) * f;
    }
    out[0] = c[0], out[1] = c[1], out[2] = c[2], out[3] = a;
}

static void shade(const RDraw* d, int x, int y, const float bary[3], const RVertex* v[3]) {
    float iw = bary[0] * v[0]->w + bary[1] * v[1]->w + bary[2] * v[2]->w;
    float k[3];
    for (int i = 0; i < 3; i++) k[i] = iw != 0.0f ? bary[i] * v[i]->w / iw : bary[i];
    RVarying in;
    const float* a = (const float*)&v[0]->v, *b = (const float*)&v[1]->v, *c = (const float*)&v[2]->v;
    float* o = (float*)&in;
    for (size_t i = 0; i < sizeof(RVarying) / sizeof(float); i++) o[i] = k[0] * a[i] + k[1] * b[i] + k[2] * c[i];
    float src[4];
    if (d->site_pixel == NEBULA_SHADER_FONT_TEXT && d->pixel_row_count >= 3) {
        font_text(d, &in, v, src);
    } else if (d->site_pixel == NEBULA_SHADER_PARTICLE && d->pixel_row_count >= 23) {
        particle(d, &in, src);
    } else if (!(d->pixel_program && sh_pixel(d->pixel_program, &in, d->pixel_rows, src))) {
        float tex[4];
        sample_map(&d->maps[0], in.uv[0][0], in.uv[0][1], tex);
        for (int i = 0; i < 4; i++) src[i] = in.color[i] * (d->map_count ? tex[i] : 1.0f);
    }
    if (src[3] < -1.0e29f) return; /* discard */
    float* dst = gColor + ((size_t)y * W + x) * 4;
    float out[4];
    for (int ch = 0; ch < 4; ch++) {
        float sc = src[ch] < 0.0f ? 0.0f : src[ch] > 1.0f ? 1.0f : src[ch];
        float s4[4] = {src[0], src[1], src[2], src[3]};
        for (int q = 0; q < 4; q++) s4[q] = s4[q] < 0.0f ? 0.0f : s4[q] > 1.0f ? 1.0f : s4[q];
        if (d->blend.op == 1) out[ch] = sc * factor(d->blend.src, s4, dst, ch) + dst[ch] * factor(d->blend.dst, s4, dst, ch);
        else if (d->blend.op == 2) out[ch] = dst[ch] - sc;
        else out[ch] = sc;
        out[ch] = out[ch] < 0.0f ? 0.0f : out[ch] > 1.0f ? 1.0f : out[ch];
    }
    if (d->blend.color_write) memcpy(dst, out, 3 * sizeof(float));
    if (d->blend.alpha_write) dst[3] = out[3];
}

static void soft_draw(const RDraw* d) {
    gDraw = d;
    static ShRows r; /* bound for the whole draw: the pixel program samples through it while shading */
    if (d->pixel_program) { /* the pixel program's samples and light rows (the draw's rows start 6 before its lights) */
        memset(&r, 0, sizeof(r));
        r.rows = d->light_rows - 6;
        r.light_base = 6;
        r.sample = sample_cb;
        sh_bind(&r);
    }
    int sx0 = d->scissor[0] < 0 ? 0 : d->scissor[0], sy0 = d->scissor[1] < 0 ? 0 : d->scissor[1];
    int sx1 = d->scissor[2] > (int)W ? (int)W : d->scissor[2], sy1 = d->scissor[3] > (int)H ? (int)H : d->scissor[3];
    for (uint32_t t = 0; t + 2 < d->vertex_count; t += 3) {
        const RVertex* v[3] = {&d->vertices[t], &d->vertices[t + 1], &d->vertices[t + 2]};
        if (v[0]->w <= 0 || v[1]->w <= 0 || v[2]->w <= 0) continue; /* behind the eye: no clipping yet */
        float area = (v[1]->x - v[0]->x) * (v[2]->y - v[0]->y) - (v[2]->x - v[0]->x) * (v[1]->y - v[0]->y);
        if (fabsf(area) < 1e-6f) continue;
        int x0 = (int)floorf(fminf(v[0]->x, fminf(v[1]->x, v[2]->x))), x1 = (int)ceilf(fmaxf(v[0]->x, fmaxf(v[1]->x, v[2]->x)));
        int y0 = (int)floorf(fminf(v[0]->y, fminf(v[1]->y, v[2]->y))), y1 = (int)ceilf(fmaxf(v[0]->y, fmaxf(v[1]->y, v[2]->y)));
        if (x0 < sx0) x0 = sx0;
        if (y0 < sy0) y0 = sy0;
        if (x1 > sx1) x1 = sx1;
        if (y1 > sy1) y1 = sy1;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = x + 0.5f, py = y + 0.5f;
                float b0 = ((v[1]->x - px) * (v[2]->y - py) - (v[2]->x - px) * (v[1]->y - py)) / area;
                float b1 = ((v[2]->x - px) * (v[0]->y - py) - (v[0]->x - px) * (v[2]->y - py)) / area;
                float b2 = 1.0f - b0 - b1;
                if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                float bary[3] = {b0, b1, b2};
                if (d->depth_test) {
                    const float z = b0 * v[0]->z + b1 * v[1]->z + b2 * v[2]->z, have = gDepth[(size_t)y * W + x];
                    int pass;
                    switch (d->depth_func & 7) {
                    case 0: pass = 0; break;
                    case 1: pass = z < have; break;
                    case 2: pass = z == have; break;
                    case 3: pass = z <= have; break;
                    case 4: pass = z > have; break;
                    case 5: pass = z != have; break;
                    case 6: pass = z >= have; break;
                    default: pass = 1; break;
                    }
                    if (!pass) continue;
                    if (d->depth_write) gDepth[(size_t)y * W + x] = z;
                }
                shade(d, x, y, bary, v);
            }
        }
    }
}

static void soft_texture_made(RTexture* t) { t->backend = t; /* nothing to copy */ }

/* ---- PNG: zlib stored blocks, no compression library needed ---- */
static uint32_t crc_table[256];
static uint32_t crc32_of(const uint8_t* p, size_t n, uint32_t c) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1;
            crc_table[i] = k;
        }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
    uint8_t h[8];
    be32(h, n);
    memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    fwrite(data, 1, n, f);
    uint32_t c = crc32_of((const uint8_t*)type, 4, 0);
    c = crc32_of(data, n, c);
    be32(h, c);
    fwrite(h, 1, 4, f);
}

static void write_png(const char* path) {
    size_t row = (size_t)W * 3 + 1, raw_n = row * H;
    uint8_t* raw = (uint8_t*)malloc(raw_n);
    for (uint32_t y = 0; y < H; y++) {
        raw[y * row] = 0;
        for (uint32_t x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) raw[y * row + 1 + x * 3 + c] = (uint8_t)(gColor[((size_t)y * W + x) * 4 + c] * 255.0f + 0.5f);
    }
    size_t blocks = (raw_n + 65534) / 65535, z_n = 2 + raw_n + blocks * 5 + 4;
    uint8_t* z = (uint8_t*)malloc(z_n);
    size_t o = 0;
    z[o++] = 0x78;
    z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_n; i += 65535) {
        size_t n = raw_n - i < 65535 ? raw_n - i : 65535;
        z[o++] = i + n == raw_n;
        z[o++] = n & 255;
        z[o++] = n >> 8;
        z[o++] = ~n & 255;
        z[o++] = (~n >> 8) & 255;
        memcpy(z + o, raw + i, n);
        o += n;
    }
    for (size_t i = 0; i < raw_n; i++) {
        a = (a + raw[i]) % 65521;
        b = (b + a) % 65521;
    }
    be32(z + o, b << 16 | a);
    o += 4;
    FILE* f = fopen(path, "wb");
    if (f) {
        static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t ihdr[13];
        be32(ihdr, W);
        be32(ihdr + 4, H);
        ihdr[8] = 8, ihdr[9] = 2, ihdr[10] = 0, ihdr[11] = 0, ihdr[12] = 0;
        fwrite(sig, 1, 8, f);
        chunk(f, "IHDR", ihdr, 13);
        chunk(f, "IDAT", z, (uint32_t)o);
        chunk(f, "IEND", NULL, 0);
        fclose(f);
        fprintf(stderr, "[render] wrote %s\n", path);
    }
    free(raw);
    free(z);
}

static void soft_show(uint32_t frame) {
    char key[32];
    snprintf(key, sizeof(key), ",%u,", frame);
    if (strstr(gShots, key)) {
        char path[64];
        snprintf(path, sizeof(path), "shot_%u.png", frame);
        write_png(path);
    }
}

static const RBackend kSoft = {soft_wants, soft_frame_begin, soft_clear, soft_draw, soft_texture_made, soft_show, NULL};
const RBackend* render_soft_backend(void) { return &kSoft; }

/* The RSX counts why draws lack their pixel program; the software backend runs them all. */
void render_program_note(int why, uint64_t id) { (void)why, (void)id; }

/* The RSX's debug render modes (debug.c): none here. */
int render_rsx_debug_mode(void) { return 0; }
void render_rsx_set_debug_mode(int mode) { (void)mode; }
void render_rsx_set_vsync(int on) { (void)on; }
void render_rsx_wait_flip(void) {}
void render_rsx_want_resolution(int index) { (void)index; }
int render_rsx_resolution(void) { return -1; }
/* The RSX's video settings (debug menu rows) off the console. */
int render_rsx_video_next(int which) { (void)which; return 0; }
int render_rsx_video_now(int which) { (void)which; return 0; }
void render_rsx_video_set_next(int which, int value) { (void)which, (void)value; }


int render_rsx_written_rows(uint64_t vertex_program) { (void)vertex_program; return -1; }
