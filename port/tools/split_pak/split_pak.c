/* split_pak: the game files for the PS3 port's first start on a FAT32 USB drive. FAT32 holds no file of 4 GB or more,
   and game.pak is larger, so it is cut into pieces of at most 2 GB (game.pak.000, .001, ...) with game.pak.parts beside
   them: "SMGPAK1", then "part <name> <size> <crc32>" for each piece. The PS3 port's setup screen copies the pieces in
   order onto the console's hard drive, checks each piece's CRC-32, and joins them into game.pak again.

   Usage: split_pak <game.pak> [output folder]    (or drop game.pak onto split_pak.exe)
   The output folder defaults to the folder game.pak is in. Copy everything it writes to the USB drive (its root or one
   folder down). Build: cc -O2 -o split_pak split_pak.c (any C compiler; no libraries). */
#define _FILE_OFFSET_BITS 64
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIECE (2000ull * 1024 * 1024) /* under 2 GB: well under FAT32's 4 GB a file */

static uint32_t table[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
}
static uint32_t crc_update(uint32_t crc, const uint8_t* p, size_t n) {
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 255] ^ (crc >> 8);
    return ~crc;
}

static void pause_if_dropped(int dropped) {
    if (!dropped) return;
    printf("\nPress Enter to close.\n");
    getchar();
}

int main(int argc, char** argv) {
    const int dropped = argc == 2; /* run by dropping a file on it: keep the window open at the end */
    if (argc < 2) {
        printf("split_pak: makes your game.pak ready for a FAT32 USB drive for the SMG PS3 port.\n"
               "Usage: split_pak <game.pak> [output folder]   (or drop game.pak onto it)\n");
        pause_if_dropped(1);
        return 1;
    }
    char folder[4096];
    if (argc >= 3) {
        snprintf(folder, sizeof(folder), "%s", argv[2]);
    } else {
        snprintf(folder, sizeof(folder), "%s", argv[1]);
        char* slash = strrchr(folder, '/');
        char* back = strrchr(folder, '\\');
        if (back && (!slash || back > slash)) slash = back;
        if (slash) slash[0] = 0;
        else snprintf(folder, sizeof(folder), ".");
    }
    FILE* in = fopen(argv[1], "rb");
    if (!in) {
        printf("Cannot open %s\n", argv[1]);
        pause_if_dropped(dropped);
        return 1;
    }
    crc_init();
    static uint8_t buf[8u << 20];
    char manifest[8192];
    size_t mlen = (size_t)snprintf(manifest, sizeof(manifest), "SMGPAK1\n");
    unsigned long long total = 0;
    for (int part = 0;; part++) {
        size_t got = fread(buf, 1, sizeof(buf), in);
        if (got == 0) break;
        char name[64], path[4200];
        snprintf(name, sizeof(name), "game.pak.%03d", part);
        snprintf(path, sizeof(path), "%s/%s", folder, name);
        FILE* out = fopen(path, "wb");
        if (!out) {
            printf("Cannot write %s\n", path);
            pause_if_dropped(dropped);
            return 1;
        }
        uint32_t crc = 0;
        unsigned long long size = 0;
        while (got) {
            if (fwrite(buf, 1, got, out) != got) {
                printf("Writing %s failed (disk full?)\n", path);
                pause_if_dropped(dropped);
                return 1;
            }
            crc = crc_update(crc, buf, got);
            size += got, total += got;
            printf("\r%s: %llu MB   ", name, size >> 20);
            fflush(stdout);
            if (size >= PIECE) break;
            const unsigned long long room = PIECE - size;
            got = fread(buf, 1, room < sizeof(buf) ? (size_t)room : sizeof(buf), in);
        }
        if (fclose(out) != 0) {
            printf("Writing %s failed\n", path);
            pause_if_dropped(dropped);
            return 1;
        }
        printf("\r%s: %llu MB, CRC-32 %08x\n", name, size >> 20, crc);
        mlen += (size_t)snprintf(manifest + mlen, sizeof(manifest) - mlen, "part %s %llu %08x\n", name, size, crc);
        if (size < PIECE) break;
    }
    fclose(in);
    char path[4200];
    snprintf(path, sizeof(path), "%s/game.pak.parts", folder);
    FILE* m = fopen(path, "wb");
    if (!m || fwrite(manifest, 1, mlen, m) != mlen || fclose(m) != 0) {
        printf("Cannot write %s\n", path);
        pause_if_dropped(dropped);
        return 1;
    }
    printf("Done: %llu MB in pieces, and game.pak.parts.\n"
           "Copy the game.pak.* files to a FAT32 USB drive (its root or one folder down),\n"
           "plug it into the PS3 and start the port.\n", total >> 20);
    pause_if_dropped(dropped);
    return 0;
}
