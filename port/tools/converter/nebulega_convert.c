/* Nebulega converter: the player's own Super Mario Galaxy disc image to the files the PS3 port's setup screen copies.
   1. nebula-import identify: the image is a disc Nebula supports;
   2. nebula-import import --big-endian: the game cooked for the PS3, game.pak (in a temporary folder);
   3. game.pak cut into pieces under 2 GB (FAT32 holds no file of 4 GB) and game.pak.parts (sizes, CRC-32s);
   4. the temporary game.pak deleted (--keep keeps it).
   The result is a folder "Nebulega files" beside the image: copy what is in it to a FAT32 USB drive.

   Usage: nebulega_convert <disc image> [--ftp | --usb] [--keep]     (or drop the image onto nebulega_convert.exe: it asks)
   --ftp: one game.pak, for an FTP upload to the PS3 (recommended: far faster than USB); --usb: the pieces below.
   nebula-import (nebula-import.exe on Windows) must be in the same folder as this program.
   Build: cc -O2 -o nebulega_convert nebulega_convert.c (Windows: any C compiler for Windows). */
#define _FILE_OFFSET_BITS 64
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define MKDIR(p) _mkdir(p)
#define SEP '\\'
#define IMPORTER "nebula-import.exe"
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0777)
#define SEP '/'
#define IMPORTER "nebula-import"
#endif

#define PIECE (2000ull * 1024 * 1024)

static int gDropped;
static void finish(int code) {
    if (gDropped) {
        printf("\nPress Enter to close.\n");
        getchar();
    }
    exit(code);
}

/* The program at `exe` with its arguments, waited for: its exit status (-1 when it could not run). */
static int run(const char* exe, const char* const* args) {
#ifdef _WIN32
    /* One command line, each argument in quotes (paths have spaces), run by CreateProcess and waited for. The C
       runtimes' _spawnv differ in whether they quote for you: quoting twice split "Mario galaxy ps3" at its spaces. */
    static char line[16384];
    size_t at = 0;
    for (int n = 0; args[n] && at < sizeof(line) - 8; n++)
        at += (size_t)snprintf(line + at, sizeof(line) - at, n ? " \"%s\"" : "\"%s\"", args[n]);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)), si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessA(exe, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
    return (int)code;
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(exe, (char* const*)args);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

static uint32_t table[256];
static uint32_t crc_update(uint32_t crc, const uint8_t* p, size_t n) {
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 255] ^ (crc >> 8);
    return ~crc;
}

/* game.pak at `src` into pieces in `folder`, and game.pak.parts: 1 done. */
static int split(const char* src, const char* folder) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    FILE* in = fopen(src, "rb");
    if (!in) { printf("Cannot open %s\n", src); return 0; }
    static uint8_t buf[8u << 20];
    char manifest[8192];
    size_t mlen = (size_t)snprintf(manifest, sizeof(manifest), "SMGPAK1\n");
    for (int part = 0;; part++) {
        size_t got = fread(buf, 1, sizeof(buf), in);
        if (got == 0) break;
        char name[64], path[4200];
        snprintf(name, sizeof(name), "game.pak.%03d", part);
        snprintf(path, sizeof(path), "%s%c%s", folder, SEP, name);
        FILE* out = fopen(path, "wb");
        if (!out) { printf("Cannot write %s\n", path); fclose(in); return 0; }
        uint32_t crc = 0;
        unsigned long long size = 0;
        while (got) {
            if (fwrite(buf, 1, got, out) != got) { printf("Writing %s failed (disk full?)\n", path); fclose(out); fclose(in); return 0; }
            crc = crc_update(crc, buf, got);
            size += got;
            printf("\r  %s: %llu MB   ", name, size >> 20);
            fflush(stdout);
            if (size >= PIECE) break;
            const unsigned long long room = PIECE - size;
            got = fread(buf, 1, room < sizeof(buf) ? (size_t)room : sizeof(buf), in);
        }
        if (fclose(out) != 0) { printf("Writing %s failed\n", path); fclose(in); return 0; }
        printf("\r  %s: %llu MB, CRC-32 %08x\n", name, size >> 20, crc);
        mlen += (size_t)snprintf(manifest + mlen, sizeof(manifest) - mlen, "part %s %llu %08x\n", name, size, crc);
        if (size < PIECE) break;
    }
    fclose(in);
    char path[4200];
    snprintf(path, sizeof(path), "%s%cgame.pak.parts", folder, SEP);
    FILE* m = fopen(path, "wb");
    if (!m || fwrite(manifest, 1, mlen, m) != mlen || fclose(m) != 0) { printf("Cannot write %s\n", path); return 0; }
    return 1;
}

int main(int argc, char** argv) {
    printf("Nebulega converter - Super Mario Galaxy for the PS3 port\n\n");
    const char* image = NULL;
    int keep = 0, mode = 0; /* 1 FTP: one game.pak; 2 USB: pieces for FAT32 */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--keep")) keep = 1;
        else if (!strcmp(argv[i], "--ftp")) mode = 1;
        else if (!strcmp(argv[i], "--usb")) mode = 2;
        else if (!image) image = argv[i];
    }
    gDropped = argc == 2;
    if (image && !mode) {
        printf("How will you copy the game files to the PS3?\n"
               "  1  FTP (recommended, much faster): one file, game.pak\n"
               "  2  USB drive (FAT32): game.pak in pieces\n"
               "Type 1 or 2 and press Enter: ");
        fflush(stdout);
        int c = getchar();
        while (c == ' ' || c == '\n' || c == '\r') c = getchar();
        mode = c == '2' ? 2 : 1;
        while (c != '\n' && c != EOF) c = getchar();
        printf("\n");
    }
    if (!image) {
        printf("Drop your Super Mario Galaxy disc image (.rvz, .iso, ...) onto this program,\n"
               "or run: nebulega_convert <disc image> [--keep]\n");
        gDropped = 1;
        finish(1);
    }
    /* nebula-import beside this program */
    char importer[4200];
    snprintf(importer, sizeof(importer), "%s", argv[0]);
    char* cut = strrchr(importer, '/');
    char* back = strrchr(importer, '\\');
    if (back && (!cut || back > cut)) cut = back;
    if (cut) snprintf(cut + 1, sizeof(importer) - (size_t)(cut + 1 - importer), "%s", IMPORTER);
    else snprintf(importer, sizeof(importer), "%s%c%s", ".", SEP, IMPORTER);
    /* the output folder beside the image */
    char base[4200], out[4300], temp[4400], pak[4500];
    snprintf(base, sizeof(base), "%s", image);
    cut = strrchr(base, '/');
    back = strrchr(base, '\\');
    if (back && (!cut || back > cut)) cut = back;
    if (cut) cut[0] = 0;
    else snprintf(base, sizeof(base), ".");
    snprintf(out, sizeof(out), "%s%cNebulega files", base, SEP);
    snprintf(temp, sizeof(temp), "%s%cgame (temporary)", out, SEP);
    MKDIR(out);

    printf("1/3  Checking the disc image...\n");
    const char* idArgs[] = {importer, "identify", image, NULL};
    if (run(importer, idArgs) != 0) {
        printf("\nThis disc image is not one the port supports (or %s is missing).\n", importer);
        finish(1);
    }
    printf("\n2/3  Making the game files for the PS3 (several minutes)...\n");
    const char* imArgs[] = {importer, "import", image, "--output", temp, "--big-endian", NULL};
    if (run(importer, imArgs) != 0) {
        printf("\nThe import failed (see above).\n");
        finish(1);
    }
    snprintf(pak, sizeof(pak), "%s%cgame.pak", temp, SEP);
    if (mode == 1) {
        char final[4500];
        snprintf(final, sizeof(final), "%s%cgame.pak", out, SEP);
        remove(final);
        if (rename(pak, final) != 0) { printf("Cannot move game.pak to %s\n", final); finish(1); }
        printf("\nDone. Your game file is \"%s\".\n"
               "Upload it by FTP to /dev_hdd0/game/SMGP00001/USRDIR/ on the PS3 (Nebulega installed first),\n"
               "then start Nebulega.\n", final);
        finish(0);
    }
    printf("\n3/3  Cutting game.pak into pieces for a FAT32 USB drive...\n");
    if (!split(pak, out)) finish(1);
    if (!keep) {
        remove(pak);
        printf("  (the whole game.pak was removed again; --keep keeps it)\n");
    }
    printf("\nDone. In \"%s\":\n  game.pak.000, game.pak.001, ... and game.pak.parts\n"
           "Copy them to a FAT32 USB drive (its root or one folder down), plug it into the PS3\n"
           "and start Nebulega: it copies them by itself.\n", out);
    finish(0);
    return 0;
}
