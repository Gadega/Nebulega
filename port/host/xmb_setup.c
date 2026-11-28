/* The XMB's picture of the game, built on the console from the player's own game.pak (nothing of the game ships in the
   port's package, which carries only a plain "SMG PS3 PORT" card):
   - ICON0.PNG: the title logo (LayoutData/TitleLogo/timg/mytitlelogo.tpl), 320x176, transparent around it;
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

static int make_png(const char* asset, const char* out, uint32_t margin) {
    uint8_t* tpl = NULL;
    uint32_t size = 0, w = 0, h = 0;
    if (!host_read_asset(asset, &tpl, &size)) {
        smg_log("[xmb] %s: not in the store\n", asset);
        return 0;
    }
    uint8_t* rgba = tpl_decode(tpl, size, &w, &h);
    free(tpl);
    if (!rgba) {
        smg_log("[xmb] %s: not a texture this port reads\n", asset);
        return 0;
    }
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
    snprintf(stamp, sizeof(stamp), "%s %llu v2", gameId, (unsigned long long)storeSize);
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
