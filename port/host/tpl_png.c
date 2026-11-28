/* The player's own game textures (Wii TPL files in their game.pak) as PNG pictures for the XMB: the game's icon, its
   save icons. Decoded here on the console from the player's files; nothing of the game is in the port's package.
   tpl_decode: the first image of a TPL as RGBA8 (every GX texel format, the first level). png_write: RGBA8 rows to a
   PNG (zlib's compress2). icon_compose: an image fitted into a w x h canvas, centred, the rest transparent. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "tpl_png.h"

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void rgb565(uint16_t c, uint8_t* o) {
    const uint32_t r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
    o[0] = (uint8_t)(r << 3 | r >> 2), o[1] = (uint8_t)(g << 2 | g >> 4), o[2] = (uint8_t)(b << 3 | b >> 2), o[3] = 255;
}
static void rgb5a3(uint16_t c, uint8_t* o) {
    if (c & 0x8000) {
        const uint32_t r = c >> 10 & 31, g = c >> 5 & 31, b = c & 31;
        o[0] = (uint8_t)(r << 3 | r >> 2), o[1] = (uint8_t)(g << 3 | g >> 2), o[2] = (uint8_t)(b << 3 | b >> 2), o[3] = 255;
    } else {
        const uint32_t a = c >> 12 & 7, r = c >> 8 & 15, g = c >> 4 & 15, b = c & 15;
        o[0] = (uint8_t)(r * 17), o[1] = (uint8_t)(g * 17), o[2] = (uint8_t)(b * 17), o[3] = (uint8_t)(a << 5 | a << 2 | a >> 1);
    }
}
static void ia8(uint16_t c, uint8_t* o) { o[0] = o[1] = o[2] = (uint8_t)(c & 255), o[3] = (uint8_t)(c >> 8); }

static void palette_entry(const uint8_t* pal, uint32_t palFormat, uint32_t index, uint8_t* o) {
    const uint16_t c = be16(pal + index * 2);
    if (palFormat == 0) ia8(c, o);
    else if (palFormat == 1) rgb565(c, o);
    else rgb5a3(c, o);
}

uint8_t* tpl_decode(const uint8_t* tpl, uint32_t size, uint32_t* width, uint32_t* height) {
    if (size < 12 || be32(tpl) != 0x0020AF30u || be32(tpl + 4) == 0) return NULL;
    const uint32_t table = be32(tpl + 8);
    if (table + 8 > size) return NULL;
    const uint32_t imageAt = be32(tpl + table), palAt = be32(tpl + table + 4);
    if (imageAt + 36 > size) return NULL;
    const uint8_t* ih = tpl + imageAt;
    const uint32_t h = be16(ih), w = be16(ih + 2), format = be32(ih + 4), dataAt = be32(ih + 8);
    if (!w || !h || w > 4096 || h > 4096 || dataAt >= size) return NULL;
    if (dataAt + 64 <= size && !memcmp(tpl + dataAt, "NbTextur", 8)) {
        /* Nebula's importer put its own texture record where the texels were (nebula_cooked_texture.h: a 64-byte
           header, then level 0 in rows from the top, RGBA8 / L8 / LA8 / BLOCK4); the TPL's header still names the
           disc's format. Read as the record says (2026-11-28: read as RGB5A3 the logo came out twice, striped). */
        const uint8_t* rec = tpl + dataAt;
        const uint32_t rw = be32(rec + 16), rh = be32(rec + 20), layout = rec[28];
        if (!rw || !rh || rw > 4096 || rh > 4096) return NULL;
        const uint8_t* t = rec + 64;
        const uint64_t bpp = layout == 0 ? 4 : layout == 2 ? 2 : 1;
        const uint64_t need = layout == 3 ? (uint64_t)((rw + 3) / 4) * ((rh + 3) / 4) * 8 : (uint64_t)rw * rh * bpp;
        if (dataAt + 64 + need > size) return NULL;
        uint8_t* o = (uint8_t*)calloc((size_t)rw * rh, 4);
        if (!o) return NULL;
        if (layout == 3) { /* BLOCK4: BC1's blocks, little-endian */
            const uint32_t bw = (rw + 3) / 4;
            for (uint32_t by = 0; by < (rh + 3) / 4; by++)
                for (uint32_t bx = 0; bx < bw; bx++) {
                    const uint8_t* b = t + ((size_t)by * bw + bx) * 8;
                    uint8_t c[4][4];
                    const uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
                    rgb565(c0, c[0]), rgb565(c1, c[1]);
                    for (int k = 0; k < 3; k++) {
                        if (c0 > c1) c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3), c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3);
                        else c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2), c[3][k] = c[2][k];
                    }
                    c[2][3] = 255, c[3][3] = c0 > c1 ? 255 : 0;
                    const uint32_t bits = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
                    for (uint32_t i = 0; i < 16; i++) {
                        const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
                        if (x < rw && y < rh) memcpy(o + ((size_t)y * rw + x) * 4, c[bits >> (2 * i) & 3], 4);
                    }
                }
        } else {
            for (size_t i = 0; i < (size_t)rw * rh; i++) {
                uint8_t* d = o + i * 4;
                if (layout == 0) memcpy(d, t + i * 4, 4);
                else if (layout == 1) d[0] = d[1] = d[2] = d[3] = t[i];
                else d[0] = d[1] = d[2] = t[i * 2], d[3] = t[i * 2 + 1];
            }
        }
        *width = rw, *height = rh;
        return o;
    }
    const uint8_t* pal = NULL;
    uint32_t palFormat = 0, palCount = 0;
    if ((format == 8 || format == 9 || format == 10) && palAt && palAt + 12 <= size) {
        palCount = be16(tpl + palAt), palFormat = be32(tpl + palAt + 4);
        const uint32_t pd = be32(tpl + palAt + 8);
        if (pd + palCount * 2 <= size) pal = tpl + pd;
    }
    static const uint8_t bw[15] = {8, 8, 8, 4, 4, 4, 4, 0, 8, 8, 4, 0, 0, 0, 8};
    static const uint8_t bh[15] = {8, 4, 4, 4, 4, 4, 4, 0, 8, 4, 4, 0, 0, 0, 8};
    if (format > 14 || !bw[format] || ((format >= 8 && format <= 10) && !pal)) return NULL;
    uint8_t* out = (uint8_t*)calloc((size_t)w * h, 4);
    if (!out) return NULL;
    const uint8_t* src = tpl + dataAt;
    const uint8_t* end = tpl + size;
    const uint32_t bW = bw[format], bH = bh[format];
#define PUT(x, y) (((x) < w && (y) < h) ? out + ((size_t)(y) * w + (x)) * 4 : NULL)
    for (uint32_t by = 0; by < h; by += bH)
        for (uint32_t bx = 0; bx < w; bx += bW) {
            if (format == 14) { /* CMPR: four 4x4 sub-blocks, each DXT1-like, big-endian */
                for (uint32_t sub = 0; sub < 4; sub++) {
                    if (src + 8 > end) goto done;
                    uint8_t c[4][4];
                    const uint16_t c0 = be16(src), c1 = be16(src + 2);
                    rgb565(c0, c[0]), rgb565(c1, c[1]);
                    for (int k = 0; k < 3; k++) {
                        if (c0 > c1) c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3), c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3);
                        else c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2), c[3][k] = c[2][k];
                    }
                    c[2][3] = 255, c[3][3] = c0 > c1 ? 255 : 0;
                    const uint32_t sx = bx + (sub & 1) * 4, sy = by + (sub >> 1) * 4;
                    for (uint32_t y = 0; y < 4; y++)
                        for (uint32_t x = 0; x < 4; x++) {
                            uint8_t* o = PUT(sx + x, sy + y);
                            if (o) memcpy(o, c[src[4 + y] >> (6 - 2 * x) & 3], 4);
                        }
                    src += 8;
                }
                continue;
            }
            if (format == 6) { /* RGBA8: 32 bytes of AR, then 32 of GB */
                if (src + 64 > end) goto done;
                for (uint32_t i = 0; i < 16; i++) {
                    uint8_t* o = PUT(bx + i % 4, by + i / 4);
                    if (o) o[3] = src[i * 2], o[0] = src[i * 2 + 1], o[1] = src[32 + i * 2], o[2] = src[32 + i * 2 + 1];
                }
                src += 64;
                continue;
            }
            for (uint32_t y = 0; y < bH; y++)
                for (uint32_t x = 0; x < bW; x++) {
                    uint8_t* o = PUT(bx + x, by + y);
                    uint8_t t[4];
                    switch (format) {
                    case 0: { /* I4 */
                        if (src >= end) goto done;
                        const uint8_t v = (x & 1) ? (uint8_t)((*src & 15) * 17) : (uint8_t)((*src >> 4) * 17);
                        t[0] = t[1] = t[2] = t[3] = v;
                        if (x & 1) src++;
                        break;
                    }
                    case 1: if (src >= end) goto done; t[0] = t[1] = t[2] = t[3] = *src++; break;              /* I8 */
                    case 2: if (src >= end) goto done; t[0] = t[1] = t[2] = (uint8_t)((*src & 15) * 17), t[3] = (uint8_t)((*src >> 4) * 17), src++; break; /* IA4 */
                    case 3: if (src + 2 > end) goto done; t[3] = src[0], t[0] = t[1] = t[2] = src[1], src += 2; break; /* IA8 */
                    case 4: if (src + 2 > end) goto done; rgb565(be16(src), t), src += 2; break;
                    case 5: if (src + 2 > end) goto done; rgb5a3(be16(src), t), src += 2; break;
                    case 8: { /* C4 */
                        if (src >= end) goto done;
                        const uint32_t i = (x & 1) ? (*src & 15u) : (*src >> 4u);
                        palette_entry(pal, palFormat, i < palCount ? i : 0, t);
                        if (x & 1) src++;
                        break;
                    }
                    case 9: { if (src >= end) goto done; const uint32_t i = *src++; palette_entry(pal, palFormat, i < palCount ? i : 0, t); break; }
                    default: { if (src + 2 > end) goto done; const uint32_t i = be16(src) & 0x3FFFu; src += 2; palette_entry(pal, palFormat, i < palCount ? i : 0, t); break; }
                    }
                    if (o) memcpy(o, t, 4);
                }
        }
done:
#undef PUT
    *width = w, *height = h;
    return out;
}

static void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }
static int chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
    uint8_t head[8];
    put32(head, n), memcpy(head + 4, type, 4);
    uLong crc = crc32(0L, head + 4, 4);
    if (n) crc = crc32(crc, data, n);
    uint8_t tail[4];
    put32(tail, (uint32_t)crc);
    return fwrite(head, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(tail, 1, 4, f) == 4;
}
int png_write(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    const size_t raw = (size_t)(w * 4 + 1) * h;
    uint8_t* rows = (uint8_t*)malloc(raw);
    uLongf zn = compressBound((uLong)raw);
    uint8_t* z = (uint8_t*)malloc(zn);
    int ok = 0;
    if (rows && z) {
        for (uint32_t y = 0; y < h; y++) rows[(size_t)y * (w * 4 + 1)] = 0, memcpy(rows + (size_t)y * (w * 4 + 1) + 1, rgba + (size_t)y * w * 4, w * 4);
        if (compress2(z, &zn, rows, (uLong)raw, 9) == Z_OK) {
            char tmp[512];
            snprintf(tmp, sizeof(tmp), "%s.tmp", path);
            FILE* f = fopen(tmp, "wb");
            if (f) {
                static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
                uint8_t ihdr[13];
                put32(ihdr, w), put32(ihdr + 4, h);
                ihdr[8] = 8, ihdr[9] = 6, ihdr[10] = ihdr[11] = ihdr[12] = 0; /* 8-bit RGBA */
                ok = fwrite(sig, 1, 8, f) == 8 && chunk(f, "IHDR", ihdr, 13) && chunk(f, "IDAT", z, (uint32_t)zn) && chunk(f, "IEND", NULL, 0);
                ok = fclose(f) == 0 && ok;
                if (ok) { remove(path); ok = rename(tmp, path) == 0; }
                else remove(tmp);
            }
        }
    }
    free(rows), free(z);
    return ok;
}

uint8_t* icon_compose(const uint8_t* img, uint32_t iw, uint32_t ih, uint32_t cw, uint32_t ch, uint32_t margin) {
    uint8_t* out = (uint8_t*)calloc((size_t)cw * ch, 4); /* transparent */
    if (!out || !iw || !ih) return out;
    /* fitted inside the canvas less its margin, aspect kept */
    const uint32_t aw = cw > 2 * margin ? cw - 2 * margin : cw, ah = ch > 2 * margin ? ch - 2 * margin : ch;
    uint32_t dw = aw, dh = (uint32_t)((uint64_t)ih * aw / iw);
    if (dh > ah) dh = ah, dw = (uint32_t)((uint64_t)iw * ah / ih);
    if (!dw || !dh) return out;
    const uint32_t ox = (cw - dw) / 2, oy = (ch - dh) / 2;
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++) {
            /* the source pixels this one covers, averaged with their alpha (premultiplied): clean edges */
            const uint32_t x0 = (uint32_t)((uint64_t)x * iw / dw), x1 = (uint32_t)((uint64_t)(x + 1) * iw / dw);
            const uint32_t y0 = (uint32_t)((uint64_t)y * ih / dh), y1 = (uint32_t)((uint64_t)(y + 1) * ih / dh);
            uint64_t r = 0, g = 0, b = 0, a = 0, n = 0;
            for (uint32_t sy = y0; sy < (y1 > y0 ? y1 : y0 + 1) && sy < ih; sy++)
                for (uint32_t sx = x0; sx < (x1 > x0 ? x1 : x0 + 1) && sx < iw; sx++) {
                    const uint8_t* p = img + ((size_t)sy * iw + sx) * 4;
                    r += (uint64_t)p[0] * p[3], g += (uint64_t)p[1] * p[3], b += (uint64_t)p[2] * p[3], a += p[3], n++;
                }
            uint8_t* o = out + ((size_t)(oy + y) * cw + ox + x) * 4;
            if (a) o[0] = (uint8_t)(r / a), o[1] = (uint8_t)(g / a), o[2] = (uint8_t)(b / a);
            o[3] = n ? (uint8_t)(a / n) : 0;
        }
    return out;
}
