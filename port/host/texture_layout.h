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
static void tex_downsample_rgba(uint8_t* pixels, uint32_t w, uint32_t h) {
    const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
    for (uint32_t y = 0; y < nh; ++y)
        for (uint32_t x = 0; x < nw; ++x) {
            const uint32_t x0 = w > 1 ? x * 2 : 0, x1 = w > 1 ? x0 + 1 : 0;
            const uint32_t y0 = h > 1 ? y * 2 : 0, y1 = h > 1 ? y0 + 1 : 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const unsigned sum = pixels[((size_t)y0 * w + x0) * 4 + c] + pixels[((size_t)y0 * w + x1) * 4 + c] +
                                     pixels[((size_t)y1 * w + x0) * 4 + c] + pixels[((size_t)y1 * w + x1) * 4 + c];
                pixels[((size_t)y * nw + x) * 4 + c] = (uint8_t)((sum + 2) / 4);
            }
        }
}
#endif
