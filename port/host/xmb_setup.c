/* The XMB's picture of the game, built on the console from the player's own game.pak (nothing of the game ships in the
   port's package, which carries only a plain "SMG PS3 PORT" card):
   - ICON0.PNG: the title logo (LayoutData/TitleLogo/timg/mytitlelogo.tpl), 320x176, transparent around it; the GALAXY
     letters are windows in it that the game fills with a moving picture of space (mytitlespace.tpl, through the letters'
     shape mytitlemask.tpl): here the picture fills them still, so the XMB shows no holes;
   - USRDIR/icons/head<N>.png: the file-select heads (LayoutData/MiiIcon/timg/mymii*.tpl, by the game's icon numbers
     1 Mario, 2 Luigi, 3 Yoshi, 4 Toad, 5 Peach), for the save icons (ps3_savedata.c);
   - PARAM.SFO's TITLE: "Super Mario Galaxy" when the store is that game (its id RMG...).
   Done once per store (USRDIR/xmb.done holds the store's size and id), again when the store changes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "tpl_png.h"
#include "xmb_setup.h"

#define GAME_DIR "/dev_hdd0/game/SMGP00001"
#define USRDIR GAME_DIR "/USRDIR"

int host_read_asset(const char* path, uint8_t** data, uint32_t* size); /* host.c */
void smg_log(const char* fmt, ...);

static uint8_t* read_tpl(const char* asset, uint32_t* w, uint32_t* h) {
    uint8_t* tpl = NULL;
    uint32_t size = 0;
    if (!host_read_asset(asset, &tpl, &size)) {
        smg_log("[xmb] %s: not in the store\n", asset);
        return NULL;
    }
    uint8_t* rgba = tpl_decode(tpl, size, w, h);
    free(tpl);
    if (!rgba) smg_log("[xmb] %s: not a texture this port reads\n", asset);
    return rgba;
}

/* The space picture into the logo's GALAXY letters: the mask (the letters' shape, transparent inside them) is as wide as
   the logo; its row in the logo is where its holes match the logo's best. */
static void fill_galaxy(uint8_t* logo, uint32_t lw, uint32_t lh) {
    uint32_t mw = 0, mh = 0, sw = 0, sh = 0;
    uint8_t* mask = read_tpl("/LayoutData/TitleLogo/timg/mytitlemask.tpl", &mw, &mh);
    uint8_t* space = read_tpl("/LayoutData/TitleLogo/timg/mytitlespace.tpl", &sw, &sh);
    if (!mask || !space || mw != lw || mh > lh || !sw || !sh) {
        smg_log("[xmb] the logo's letters stay as they are (mask %ux%u, space %ux%u, logo %ux%u)\n", mw, mh, sw, sh, lw, lh);
        free(mask), free(space);
        return;
    }
    uint32_t bestY = 0, bestScore = 0;
    for (uint32_t oy = 0; oy + mh <= lh; oy++) {
        uint32_t score = 0;
        for (uint32_t y = 0; y < mh; y += 2)
            for (uint32_t x = 0; x < mw; x += 2)
                score += (mask[((size_t)y * mw + x) * 4 + 3] < 128) == (logo[((size_t)(oy + y) * lw + x) * 4 + 3] < 128);
        if (score > bestScore) bestScore = score, bestY = oy;
    }
    for (uint32_t y = 0; y < mh; y++)
        for (uint32_t x = 0; x < mw; x++) {
            const uint32_t inside = 255u - mask[((size_t)y * mw + x) * 4 + 3]; /* the letters' inside */
            if (!inside) continue;
            /* the space picture stretched over the mask (bilinear) */
            const float fx = ((float)x + 0.5f) * (float)sw / (float)mw - 0.5f, fy = ((float)y + 0.5f) * (float)sh / (float)mh - 0.5f;
            const int x0 = fx < 0 ? 0 : (int)fx, y0 = fy < 0 ? 0 : (int)fy;
            const int x1 = x0 + 1 < (int)sw ? x0 + 1 : x0, y1 = y0 + 1 < (int)sh ? y0 + 1 : y0;
            const float ax = fx - x0 < 0 ? 0 : fx - x0, ay = fy - y0 < 0 ? 0 : fy - y0;
            uint8_t* d = logo + ((size_t)(bestY + y) * lw + x) * 4;
            const float la = d[3] / 255.0f, sa = inside / 255.0f;
            for (int c = 0; c < 3; c++) {
                const float s00 = space[((size_t)y0 * sw + x0) * 4 + c], s10 = space[((size_t)y0 * sw + x1) * 4 + c];
                const float s01 = space[((size_t)y1 * sw + x0) * 4 + c], s11 = space[((size_t)y1 * sw + x1) * 4 + c];
                const float sp = (s00 * (1 - ax) + s10 * ax) * (1 - ay) + (s01 * (1 - ax) + s11 * ax) * ay;
                /* the logo over the picture */
                const float outA = la + sa * (1 - la);
                d[c] = (uint8_t)(outA > 0 ? (d[c] * la + sp * sa * (1 - la)) / outA + 0.5f : 0);
            }
            const float outA = la + sa * (1 - la);
            d[3] = (uint8_t)(outA * 255.0f + 0.5f);
        }
    smg_log("[xmb] the logo's letters filled with space (mask at row %u, %u of %u samples matched)\n", bestY, bestScore,
            ((mw + 1) / 2) * ((mh + 1) / 2));
    free(mask), free(space);
}

static int make_png(const char* asset, const char* out, uint32_t margin) {
    uint32_t w = 0, h = 0;
    uint8_t* rgba = read_tpl(asset, &w, &h);
    if (!rgba) return 0;
    if (strstr(asset, "/mytitlelogo.tpl")) fill_galaxy(rgba, w, h);
    uint8_t* icon = icon_compose(rgba, w, h, 320, 176, margin);
    free(rgba);
    const int ok = icon && png_write(out, icon, 320, 176);
    free(icon);
    smg_log("[xmb] %s (%ux%u) -> %s: %s\n", asset, w, h, out, ok ? "written" : "FAILED");
    return ok;
}

/* PARAM.SFO (PSF, little-endian): the TITLE entry's value replaced when it fits its room. */
static int sfo_set_title(const char* path, const char* title) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t buf[8192];
    const size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n < 20 || memcmp(buf, "\0PSF", 4) != 0) return 0;
#define LE32(p) ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 | (uint32_t)(p)[2] << 16 | (uint32_t)(p)[3] << 24)
    const uint32_t keys = LE32(buf + 8), data = LE32(buf + 12), count = LE32(buf + 16);
    for (uint32_t i = 0; i < count && 20 + i * 16 + 16 <= n; i++) {
        uint8_t* e = buf + 20 + i * 16;
        const uint32_t keyAt = keys + (e[0] | e[1] << 8), len = LE32(e + 4), room = LE32(e + 8), at = data + LE32(e + 12);
        (void)len;
        if (keyAt >= n || strcmp((const char*)buf + keyAt, "TITLE") != 0) continue;
        const uint32_t want = (uint32_t)strlen(title) + 1;
        if (want > room || at + room > n) return 0;
        if (!memcmp(buf + at, title, want)) return 1; /* already */
        memset(buf + at, 0, room);
        memcpy(buf + at, title, want);
        e[4] = (uint8_t)want, e[5] = (uint8_t)(want >> 8), e[6] = e[7] = 0;
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE* o = fopen(tmp, "wb");
        if (!o) return 0;
        const int ok = fwrite(buf, 1, n, o) == n;
        if (fclose(o) != 0 || !ok) { remove(tmp); return 0; }
        remove(path);
        return rename(tmp, path) == 0;
    }
#undef LE32
    return 0;
}

void xmb_setup(const char* gameId, uint64_t storeSize) {
    char stamp[64], have[64] = "";
    snprintf(stamp, sizeof(stamp), "%s %llu v3", gameId, (unsigned long long)storeSize);
    FILE* f = fopen(USRDIR "/xmb.done", "rb");
    if (f) {
        if (!fgets(have, sizeof(have), f)) have[0] = 0;
        fclose(f);
    }
    if (!strcmp(have, stamp)) return; /* this store's pictures are made */
    mkdir(USRDIR "/icons", 0777);
    int ok = make_png("/LayoutData/TitleLogo/timg/mytitlelogo.tpl", GAME_DIR "/ICON0.PNG", 4);
    static const char* const heads[5] = {"mymiimario", "mymiiluigi", "mymiiyoshi", "mymiikinopio", "mymiipeach"};
    for (int i = 0; i < 5; i++) {
        char asset[96], out[96];
        snprintf(asset, sizeof(asset), "/LayoutData/MiiIcon/timg/%s.tpl", heads[i]);
        snprintf(out, sizeof(out), USRDIR "/icons/head%d.png", i + 1);
        ok &= make_png(asset, out, 8);
    }
    if (!strncmp(gameId, "RMG", 3)) {
        const int t = sfo_set_title(GAME_DIR "/PARAM.SFO", "Super Mario Galaxy");
        smg_log("[xmb] PARAM.SFO title: %s\n", t ? "Super Mario Galaxy" : "not changed (no TITLE room?)");
        ok &= t;
    }
    if (ok) {
        f = fopen(USRDIR "/xmb.done", "wb");
        if (f) fputs(stamp, f), fclose(f);
    }
}
