/* RGBA8 Morton layout and box-filter mip helpers. Independent of RSX headers. */
#ifndef SMG_TEXTURE_LAYOUT_H
#define SMG_TEXTURE_LAYOUT_H
#include <stdint.h>
#include <stddef.h>
static uint32_t tex_mip_count(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    while (w > 1 || h > 1) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; ++n; }
    return n;
}
static size_t tex_mip_bytes(uint32_t w, uint32_t h, uint32_t levels) {
    size_t bytes = 0;
    for (uint32_t i = 0; i < levels; ++i) {
        bytes += (size_t)w * h * 4;
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    return bytes;
}
static uint32_t tex_morton(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t address = 0, bit = 0;
    for (uint32_t m = 1; m < w || m < h; m <<= 1) {
        if (m < w) address |= ((x & m) != 0) << bit++;
        if (m < h) address |= ((y & m) != 0) << bit++;
    }
    return address;
}
static void tex_swizzle_rgba(const uint8_t* src, volatile uint32_t* dst, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t word;
            /* Preserve channel bytes on both BE hardware and native tests. */
            __builtin_memcpy(&word, src + ((size_t)y * w + x) * 4, 4);
            dst[tex_morton(x, y, w, h)] = word;
        }
}
/* The same bytes as tex_swizzle_rgba for an S x S square (S a power of two, >= 4) of a picture whose rows are `stride`
   bytes apart, the output written in order a 4 x 4 tile (64 bytes, eight 8-byte moves: two texels of a row each) at a
   time: tiles in the source's row order, the tile's place from per-column and per-row tables. Two tiles side by side
   make one 128-byte line, cleared first on the PPU (dcbz: no read of the line before it is overwritten) when the
   output is 128-aligned. For a w x h picture (powers of two) the Morton bits above the smaller side are the larger
   side's alone, so its min x min squares follow each other in the output: tex_swizzle_tiled swizzles them one by one. */
static inline uint64_t tex_ld8(const uint8_t* p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
static void tex_swizzle_square(const uint8_t* src, size_t stride, uint8_t* dst, uint32_t S) {
    static uint32_t tab[1024], tabS;
    if (tabS != S) {
        for (uint32_t t = 0; t < S / 4; t++) tab[t] = tex_morton(4 * t, 0, S, S) * 4;
        tabS = S;
    }
    const uint32_t n = S / 4;
#if defined(__powerpc__) || defined(__PPC__)
    const int zero = !((uintptr_t)dst & 127) && n >= 2;
#endif
    for (uint32_t ty = 0; ty < n; ty++) {
        const uint8_t* r0 = src + (size_t)ty * 4 * stride;
        const uint8_t *r1 = r0 + stride, *r2 = r1 + stride, *r3 = r2 + stride;
        uint8_t* const drow = dst + (size_t)tab[ty] * 2; /* the y bits: the x table's bits shifted up one */
        for (uint32_t tx = 0; tx < n; tx++) {
            uint64_t* o = (uint64_t*)(drow + tab[tx]);
#if defined(__powerpc__) || defined(__PPC__)
            if (zero && !(tx & 1)) __asm__ volatile("dcbz 0,%0" : : "r"(o) : "memory");
#endif
            const size_t c = (size_t)tx * 16;
            o[0] = tex_ld8(r0 + c), o[1] = tex_ld8(r1 + c), o[2] = tex_ld8(r0 + c + 8), o[3] = tex_ld8(r1 + c + 8);
            o[4] = tex_ld8(r2 + c), o[5] = tex_ld8(r3 + c), o[6] = tex_ld8(r2 + c + 8), o[7] = tex_ld8(r3 + c + 8);
        }
    }
}
/* The squares from `first` (count of them) of a w x h picture (powers of two, both >= 4) into dst, square `first` at dst. */
static void tex_swizzle_squares(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h, uint32_t first, uint32_t count) {
    const uint32_t S = w < h ? w : h;
    for (uint32_t k = 0; k < count; k++) {
        const uint32_t q = first + k;
        const uint8_t* s = w >= h ? src + (size_t)q * S * 4 : src + (size_t)q * S * w * 4;
        tex_swizzle_square(s, (size_t)w * 4, dst + (size_t)k * S * S * 4, S);
    }
}
static void tex_swizzle_tiled(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h) {
    const uint32_t S = w < h ? w : h;
    tex_swizzle_squares(src, dst, w, h, 0, (w / S) * (h / S));
}
/* The next level of a w x h picture (2x2 boxes) into dst; dst may be src (in place: each texel is written after its box is read). */
static void tex_downsample_to(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h) {
    const uint8_t* pixels = src;
    const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
    for (uint32_t y = 0; y < nh; ++y)
        for (uint32_t x = 0; x < nw; ++x) {
            const uint32_t x0 = w > 1 ? x * 2 : 0, x1 = w > 1 ? x0 + 1 : 0;
            const uint32_t y0 = h > 1 ? y * 2 : 0, y1 = h > 1 ? y0 + 1 : 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const unsigned sum = pixels[((size_t)y0 * w + x0) * 4 + c] + pixels[((size_t)y0 * w + x1) * 4 + c] +
                                     pixels[((size_t)y1 * w + x0) * 4 + c] + pixels[((size_t)y1 * w + x1) * 4 + c];
                dst[((size_t)y * nw + x) * 4 + c] = (uint8_t)((sum + 2) / 4);
            }
        }
}
static void tex_downsample_rgba(uint8_t* pixels, uint32_t w, uint32_t h) { tex_downsample_to(pixels, pixels, w, h); }
#endif
