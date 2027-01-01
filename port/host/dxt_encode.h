/* RGBA8 texels back to DXT blocks for the RSX (render_rsx.c). The disc's CMPR textures were 4 bits a texel; the cook made
   most of them RGBA8 (any block with a transparent texel, or one it filtered), 8x the texture bandwidth on the RSX. They
   go back to blocks here when they are uploaded:
   - every texel opaque: DXT1 (8 bytes a 4x4 block);
   - alpha only 0 or 255: DXT5 (16 bytes a block), its alpha exact; the colours of the transparent texels kept (DXT1's
     transparent texel is black, which would darken filtered edges);
   - any other alpha: not encoded (the caller keeps RGBA8).
   Colours: the block's colour box along its main direction, endpoints rounded to RGB565, indices by projection (integer
   math, cheap on the PPU).
   Block bytes as PC and PS3 DXT data: colours and indices little-endian. */
#ifndef SMG_DXT_ENCODE_H
#define SMG_DXT_ENCODE_H
#include <stdint.h>
#include <string.h>

static inline uint32_t dxt_q565(int r, int g, int b) {
    /* x / 255 as (x * 257 + 257) >> 16: exact for x up to 255 * 63 + 127 (no divide: the SPU has none) */
    return (uint32_t)(((r * 31 + 127) * 257 + 257) >> 16) << 11 | (uint32_t)(((g * 63 + 127) * 257 + 257) >> 16) << 5 |
           (uint32_t)(((b * 31 + 127) * 257 + 257) >> 16);
}
static inline void dxt_exp565(uint32_t c, int out[3]) {
    const int r = (int)(c >> 11 & 31), g = (int)(c >> 5 & 63), b = (int)(c & 31);
    out[0] = r << 3 | r >> 2, out[1] = g << 2 | g >> 4, out[2] = b << 3 | b >> 2;
}

/* One block's colour half (8 bytes) from 16 RGBA texels (row order); always the 4-colour form (c0 > c1, or all index 0).
   Integer only (the PPU): the box of the block's colours, its diagonal turned by the signs of the colour covariance
   (the main axis' direction), endpoints inset by a sixteenth of the range, indices by projection onto the axis. */
static void dxt_colour_block(const uint8_t texel[16][4], uint8_t out[8]) {
    int mn[3] = {255, 255, 255}, mx[3] = {0, 0, 0}, sum[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) {
            const int v = texel[i][c];
            if (v < mn[c]) mn[c] = v;
            if (v > mx[c]) mx[c] = v;
            sum[c] += v;
        }
    /* the channel with the widest range leads; the others follow it or run against it */
    int lead = 0;
    if (mx[1] - mn[1] > mx[lead] - mn[lead]) lead = 1;
    if (mx[2] - mn[2] > mx[lead] - mn[lead]) lead = 2;
    int cov[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++) {
        const int d = texel[i][lead] * 16 - sum[lead];
        for (int c = 0; c < 3; c++) cov[c] += d * (texel[i][c] * 16 - sum[c]) / 16;
    }
    int hi[3], lo[3];
    for (int c = 0; c < 3; c++) {
        const int inset = (mx[c] - mn[c]) >> 4;
        const int a = mx[c] - inset, b = mn[c] + inset;
        if (cov[c] < 0) hi[c] = b, lo[c] = a;
        else hi[c] = a, lo[c] = b;
    }
    uint32_t c0 = dxt_q565(hi[0], hi[1], hi[2]), c1 = dxt_q565(lo[0], lo[1], lo[2]);
    if (c0 < c1) { const uint32_t t = c0; c0 = c1; c1 = t; }
    uint32_t indices = 0;
    if (c0 != c1) {
        int e0[3], e1[3];
        dxt_exp565(c0, e0);
        dxt_exp565(c1, e1);
        const int ax = e0[0] - e1[0], ay = e0[1] - e1[1], az = e0[2] - e1[2];
        const int len = ax * ax + ay * ay + az * az;
        /* t in sixths from e1 (0) to e0 (6): 0-1 -> e1 (1), 2-3 -> 1/3 (3), 3-4 -> 2/3 (2), 5-6 -> e0 (0) */
        static const uint8_t kIndex[4] = {1, 3, 2, 0};
        for (int i = 0; i < 16; i++) {
            const int d = (texel[i][0] - e1[0]) * ax + (texel[i][1] - e1[1]) * ay + (texel[i][2] - e1[2]) * az;
            /* nearest of 0, 1/3, 2/3, 1: (3d + len/2) / len clamped to 0-3, as three compares (exact; no divide) */
            const int s6 = 6 * d + len - (len & 1);
            const int step = (s6 >= 2 * len) + (s6 >= 4 * len) + (s6 >= 6 * len);
            indices |= (uint32_t)kIndex[step] << (2 * i);
        }
    }
    out[0] = (uint8_t)c0, out[1] = (uint8_t)(c0 >> 8), out[2] = (uint8_t)c1, out[3] = (uint8_t)(c1 >> 8);
    out[4] = (uint8_t)indices, out[5] = (uint8_t)(indices >> 8), out[6] = (uint8_t)(indices >> 16), out[7] = (uint8_t)(indices >> 24);
}

/* The texels' alpha: 0 every texel opaque, 1 only 0 or 255, 2 anything else. */
static int dxt_alpha_kind(const uint8_t* rgba, uint32_t texels) {
    int kind = 0;
    for (uint32_t i = 0; i < texels; i++) {
        const uint8_t a = rgba[i * 4 + 3];
        if (a == 255) continue;
        if (a != 0) return 2;
        kind = 1;
    }
    return kind;
}

/* One block (16 texels, row order): DXT1 (`alpha` 0, 8 bytes) or DXT5 (1, 16 bytes). Also the SPU's (worker_spu.c). */
static void dxt_encode_block(const uint8_t block[16][4], int alpha, uint8_t* o) {
    if (alpha) {
        /* alpha0 255 > alpha1 0: the 8-value form, index 0 is 255 and 1 is 0, three bits a texel */
        uint64_t bits = 0;
        for (int i = 0; i < 16; i++) bits |= (uint64_t)(block[i][3] == 255 ? 0u : 1u) << (3 * i);
        o[0] = 255, o[1] = 0;
        for (int k = 0; k < 6; k++) o[2 + k] = (uint8_t)(bits >> (8 * k));
        dxt_colour_block(block, o + 8);
    } else {
        dxt_colour_block(block, o);
    }
}

/* One w x h level (RGBA8 rows) as blocks: `alpha` 0 DXT1 (8 bytes a block), 1 DXT5 (16). Levels under 4 texels repeat
   their edge texels into the block. Returns the bytes written. */
static uint32_t dxt_encode_level(const uint8_t* rgba, uint32_t w, uint32_t h, int alpha, uint8_t* out) {
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bytes = alpha ? 16u : 8u;
    uint8_t block[16][4];
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 4; x++) {
                    uint32_t px = bx * 4 + x, py = by * 4 + y;
                    if (px >= w) px = w - 1;
                    if (py >= h) py = h - 1;
                    memcpy(block[y * 4 + x], rgba + ((size_t)py * w + px) * 4, 4);
                }
            dxt_encode_block(block, alpha, out + ((size_t)by * bw + bx) * bytes);
        }
    return bw * bh * bytes;
}
#endif
