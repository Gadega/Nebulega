/* Real PS3 saved data, one entry per file slot (the pattern of Ship of Gadeguion's ps3_savedata.c, its author's).
   The game writes all its slots in one Nebula.sav (SaveDataHandler.cpp: "NBSV", version, CRC-32 of the rest, count;
   rows of a 16-byte name and a size; the files side by side; native byte order). Its files are named by kind and slot
   ("mario3", "luigi3", "config3"), so each slot's rows go to their own PS3 save SMGP00001-FILE<N>, a Nebula.sav of
   their own; a read puts them back together. The whole file is still written to USRDIR/saves (the backup, and the
   migration source: with no PS3 saves yet, it is what the game reads, and its next save splits it).
   Each entry's icon is its slot's head (the icon the player chose, ConfigDataMii's byte), made by xmb_setup.c from the
   player's game files; a Mii, or no head made, takes the game's ICON0.PNG. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "ps3_savedata.h"

void smg_log(const char* fmt, ...);

#define SLOTS 6
#define HEADER 16u
#define ROW 20u
#define NAME 16u
#define MAGIC 0x5653424Eu
#define VERSION 4u
#define GAME_DIR "/dev_hdd0/game/SMGP00001"
#define PREFIX "SMGP00001-FILE"

static uint32_t rd(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; } /* the game's own order (native) */
static void wr(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

/* A row's slot: the digit its name ends with (1-6), 0 none. */
static int row_slot(const uint8_t* row) {
    char name[NAME + 1];
    memcpy(name, row, NAME), name[NAME] = 0;
    const size_t n = strlen(name);
    return n && name[n - 1] >= '1' && name[n - 1] <= '0' + SLOTS ? name[n - 1] - '0' : 0;
}

/* A container of `count` rows, the data after them; header filled and its CRC computed. */
static void seal(uint8_t* buf, uint32_t count, uint32_t total) {
    wr(buf, MAGIC), wr(buf + 4, VERSION), wr(buf + 12, count);
    wr(buf + 8, (uint32_t)crc32(0L, buf + HEADER, total - HEADER));
}

static int valid(const uint8_t* buf, uint32_t size, uint32_t* count) {
    if (size < HEADER || rd(buf) != MAGIC || rd(buf + 4) != VERSION) return 0;
    const uint32_t c = rd(buf + 12);
    if (c > (size - HEADER) / ROW) return 0;
    uint64_t total = HEADER + (uint64_t)c * ROW;
    for (uint32_t i = 0; i < c; i++) total += rd(buf + HEADER + i * ROW + NAME);
    if (total > size) return 0;
    *count = c;
    return 1;
}

#if defined(__PPU__)
#include <sys/memory.h>
#include <sysutil/save.h>

static volatile int gBusy; /* the save utility runs (savedata_busy) */
typedef struct Op {
    int write;
    const uint8_t* data;
    uint8_t* buffer;
    uint32_t size, capacity, got;
    const uint8_t* icon;
    uint32_t iconSize;
    char subtitle[64], detail[128];
    int found, stage;
} Op;
static Op gOp;

static void status_cb(sysSaveCallbackResult* result, sysSaveStatusIn* in, sysSaveStatusOut* out) {
    Op* op = &gOp;
    result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
    op->stage = 0;
    if (op->write) {
        static sysSaveSystemFileParam param;
        memset(&param, 0, sizeof(param));
        strncpy(param.title, "Super Mario Galaxy", sizeof(param.title) - 1);
        strncpy(param.subtitle, op->subtitle, sizeof(param.subtitle) - 1);
        strncpy(param.detail, op->detail, sizeof(param.detail) - 1);
        strncpy(param.listParameter, "SMG", sizeof(param.listParameter) - 1);
        out->setParam = &param;
        out->recreateMode = SYS_SAVE_RECREATE_MODE_OVERWRITE_NOT_CORRUPTED;
        const int needKB = (int)((op->size + op->iconSize) / 1024) + 64;
        if (in->freeSpaceKB + in->sizeKB < needKB) {
            result->result = SYS_SAVE_CALLBACK_RESULT_NO_SPACE_LEFT;
            result->missingSpaceKB = needKB - in->freeSpaceKB - in->sizeKB;
        }
    } else {
        out->setParam = NULL;
        op->found = 0;
        for (uint32_t i = 0; i < in->numFiles; i++)
            if (!strcmp(in->fileList[i].filename, "SAVE.DAT")) op->found = 1;
        if (in->isNew || !op->found) result->result = SYS_SAVE_CALLBACK_RESULT_NOT_FOUND;
    }
}

static void file_cb(sysSaveCallbackResult* result, sysSaveFileIn* in, sysSaveFileOut* out) {
    Op* op = &gOp;
    static char dat[] = "SAVE.DAT", icon[] = "ICON0.PNG";
    memset(out, 0, sizeof(*out));
    if (!op->write) {
        if (op->stage == 0) {
            out->fileOperation = SYS_SAVE_FILE_OPERATION_READ;
            out->fileType = SYS_SAVE_FILETYPE_STANDARD_FILE;
            out->filename = dat;
            out->buffer = op->buffer, out->bufferSize = op->capacity, out->size = op->capacity;
            op->stage = 1;
            result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
        } else {
            op->got = in->previousOperationResultSize;
            result->result = SYS_SAVE_CALLBACK_RESULT_DONE;
        }
        return;
    }
    if (op->stage == 0) {
        out->fileOperation = SYS_SAVE_FILE_OPERATION_WRITE;
        out->fileType = SYS_SAVE_FILETYPE_STANDARD_FILE;
        out->filename = dat;
        out->buffer = (void*)op->data, out->bufferSize = op->size, out->size = op->size;
        op->stage = op->icon ? 1 : 2;
        result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
    } else if (op->stage == 1) {
        out->fileOperation = SYS_SAVE_FILE_OPERATION_WRITE;
        out->fileType = SYS_SAVE_FILETYPE_CONTENT_ICON0;
        out->filename = icon;
        out->buffer = (void*)op->icon, out->bufferSize = op->iconSize, out->size = op->iconSize;
        op->stage = 2;
        result->result = SYS_SAVE_CALLBACK_RESULT_CONTINUE;
    } else {
        result->result = SYS_SAVE_CALLBACK_RESULT_DONE;
    }
}

static int run_inner(int slot);
static int run(int slot) {
    gBusy = 1;
    const int r = run_inner(slot);
    gBusy = 0;
    return r;
}
static int run_inner(int slot) {
    char dir[32];
    snprintf(dir, sizeof(dir), PREFIX "%d", slot);
    sys_mem_container_t container;
    if (sysMemContainerCreate(&container, 5u << 20) != 0 && sysMemContainerCreate(&container, 3u << 20) != 0) {
        smg_log("[save] no memory container for %s\n", dir);
        return -1;
    }
    static sysSaveBufferSettings buffers;
    static uint8_t list[16 * 1024];
    memset(&buffers, 0, sizeof(buffers));
    buffers.maxDirectories = 1, buffers.maxFiles = 4, buffers.bufferSize = sizeof(list), buffers.buffer = list;
    const s32 r = gOp.write ? sysSaveAutoSave2(SYS_SAVE_CURRENT_VERSION, dir, SYS_SAVE_ERROR_DIALOG_NONE, &buffers, status_cb, file_cb, container, NULL)
                            : sysSaveAutoLoad2(SYS_SAVE_CURRENT_VERSION, dir, SYS_SAVE_ERROR_DIALOG_NONE, &buffers, status_cb, file_cb, container, NULL);
    sysMemContainerDestroy(container);
    if (r != 0) {
        if (!gOp.write && (uint32_t)r == (uint32_t)SYS_SAVE_RETURN_ERROR_CALLBACK && !gOp.found) return 0; /* no such save */
        smg_log("[save] %s %s: 0x%08x\n", gOp.write ? "writing" : "reading", dir, (unsigned)r);
        return gOp.write ? -1 : (gOp.found ? -1 : 0);
    }
    return 1;
}

/* The slot's head (its config's 'MII ' chunk: flag, eight bytes of Mii id, the icon byte; 1-5 a head, 0 a Mii). */
static int slot_icon(const uint8_t* buf, uint32_t count, int slot) {
    uint32_t at = HEADER + count * ROW;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* row = buf + HEADER + i * ROW;
        const uint32_t size = rd(row + NAME);
        if (row_slot(row) == slot && !strncmp((const char*)row, "config", 6))
            for (uint32_t k = 0; k + 22 <= size; k++)
                if (!memcmp(buf + at + k, "MII ", 4)) {
                    const uint8_t id = buf[at + k + 12 + 9];
                    return id >= 1 && id <= 5 ? id : 0;
                }
        at += size;
    }
    return 0;
}

static uint8_t* read_file(const char* path, uint32_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* b = n > 0 && n < (8 << 20) ? (uint8_t*)malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) free(b), b = NULL;
    fclose(f);
    if (b) *size = (uint32_t)n;
    return b;
}

static int gSlotSaved[SLOTS + 1]; /* a PS3 save exists for the slot (seen at the last read or written) */
static uint32_t gSlotCrc[SLOTS + 1]; /* the CRC-32 of the slot's container as last read or written (0 unknown) */
int savedata_busy(void) { return gBusy; }

/* The save mirror (2026-11-28): the PS3's save utility takes 1-2 s a slot, so reading every slot at the start held the
   black Boot scene for 7-11 s. USRDIR/save_mirror.bin keeps the last container read or written (and each slot's
   state); the start reads it at once, and the writer thread reads the PS3 saves afterwards: when they differ (a save
   deleted or restored in the XMB) the mirror takes them for the next start. */
#define MIRROR GAME_DIR "/USRDIR/save_mirror.bin"
#define MIRROR_MAGIC 0x534D4731u /* "SMG1" */
static void mirror_save(const uint8_t* data, uint32_t size) {
    FILE* f = fopen(MIRROR ".tmp", "wb");
    if (!f) return;
    const uint32_t head[2] = {MIRROR_MAGIC, size};
    int ok = fwrite(head, 4, 2, f) == 2 && fwrite(gSlotSaved, sizeof(gSlotSaved), 1, f) == 1 &&
             fwrite(gSlotCrc, sizeof(gSlotCrc), 1, f) == 1 && fwrite(data, 1, size, f) == size;
    ok &= fclose(f) == 0;
    if (ok) { remove(MIRROR); ok = rename(MIRROR ".tmp", MIRROR) == 0; }
    if (!ok) remove(MIRROR ".tmp");
}
static int mirror_load(uint8_t* out, uint32_t capacity, uint32_t* length) {
    FILE* f = fopen(MIRROR, "rb");
    if (!f) return 0;
    uint32_t head[2] = {0, 0}, count;
    int saved[SLOTS + 1];
    uint32_t crcs[SLOTS + 1];
    int ok = fread(head, 4, 2, f) == 2 && head[0] == MIRROR_MAGIC && head[1] <= capacity &&
             fread(saved, sizeof(saved), 1, f) == 1 && fread(crcs, sizeof(crcs), 1, f) == 1 && fread(out, 1, head[1], f) == head[1];
    fclose(f);
    if (!ok || !valid(out, head[1], &count)) return 0;
    memcpy(gSlotSaved, saved, sizeof(saved)), memcpy(gSlotCrc, crcs, sizeof(crcs));
    *length = head[1];
    return 1;
}
static int read_ps3(uint8_t* out, uint32_t capacity, uint32_t* length);
static volatile int gVerifyWanted;
static uint32_t gVerifyCapacity;

int savedata_write(const uint8_t* data, uint32_t size) {
    uint32_t count;
    if (!valid(data, size, &count)) return -1;
    uint8_t* blob = (uint8_t*)malloc(size);
    if (!blob) return -1;
    int failed = 0;
    for (int slot = 1; slot <= SLOTS; slot++) {
        /* this slot's rows, then their data, in the order they had */
        uint32_t n = 0, total = 0;
        for (uint32_t i = 0; i < count; i++) n += row_slot(data + HEADER + i * ROW) == slot;
        if (!n && !gSlotSaved[slot]) continue; /* never had a save: nothing to write */
        total = HEADER + n * ROW;
        uint32_t src = HEADER + count * ROW, k = 0;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* row = data + HEADER + i * ROW;
            const uint32_t len = rd(row + NAME);
            if (row_slot(row) == slot) {
                memcpy(blob + HEADER + k * ROW, row, ROW), k++;
                memcpy(blob + total, data + src, len), total += len;
            }
            src += len;
        }
        seal(blob, n, total);
        const uint32_t sum = (uint32_t)crc32(0L, blob, total);
        if (gSlotSaved[slot] && gSlotCrc[slot] == sum) continue; /* unchanged since it was written: not again */
        const int head = n ? slot_icon(blob, n, slot) : 0;
        char iconPath[96];
        if (head) snprintf(iconPath, sizeof(iconPath), GAME_DIR "/USRDIR/icons/head%d.png", head);
        else snprintf(iconPath, sizeof(iconPath), GAME_DIR "/ICON0.PNG");
        uint32_t iconSize = 0;
        uint8_t* icon = read_file(iconPath, &iconSize);
        memset(&gOp, 0, sizeof(gOp));
        gOp.write = 1, gOp.data = blob, gOp.size = total, gOp.icon = icon, gOp.iconSize = iconSize;
        snprintf(gOp.subtitle, sizeof(gOp.subtitle), n ? "File %d" : "File %d (empty)", slot);
        snprintf(gOp.detail, sizeof(gOp.detail), "Super Mario Galaxy, file %d. Played on the PS3 port.", slot);
        const int r = run(slot);
        free(icon);
        if (r == 1) gSlotSaved[slot] = 1, gSlotCrc[slot] = sum;
        else failed = 1;
        smg_log("[save] file %d: %u parts, %u bytes, head %d: %s\n", slot, n, total, head, r == 1 ? "saved" : "FAILED");
    }
    free(blob);
    return failed ? -1 : 1;
}

/* The writer thread: the newest save waiting (copied in), written when it is free. */
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/systime.h>
static sys_mutex_t gPendLock;
static uint8_t* gPend;
static uint32_t gPendSize;
static int gWriterUp;
static void writer_main(void* arg) {
    (void)arg;
    for (;;) {
        uint8_t* job = NULL;
        uint32_t size = 0;
        sysMutexLock(gPendLock, 0);
        job = gPend, size = gPendSize, gPend = NULL;
        sysMutexUnlock(gPendLock);
        if (gVerifyWanted && !job) {
            /* the PS3 saves against the mirror the start used */
            gVerifyWanted = 0;
            uint8_t* ps3 = (uint8_t*)malloc(gVerifyCapacity);
            uint8_t* mir = (uint8_t*)malloc(gVerifyCapacity);
            uint32_t n = 0, m = 0;
            int savedCopy[SLOTS + 1];
            uint32_t crcCopy[SLOTS + 1];
            memcpy(savedCopy, gSlotSaved, sizeof(savedCopy)), memcpy(crcCopy, gSlotCrc, sizeof(crcCopy));
            const int r = ps3 && mir ? read_ps3(ps3, gVerifyCapacity, &n) : -1;
            const int same = r == 1 && mirror_load(mir, gVerifyCapacity, &m) && m == n && !memcmp(mir, ps3, n);
            if (r == 1 && !same) {
                mirror_save(ps3, n); /* read_ps3 set each slot's state from the PS3 saves */
                smg_log("[save] the PS3 saves differ from the mirror the start used: the next start reads them\n");
            } else {
                memcpy(gSlotSaved, savedCopy, sizeof(savedCopy)), memcpy(gSlotCrc, crcCopy, sizeof(crcCopy));
                smg_log("[save] the PS3 saves %s\n", r == 1 ? "match the mirror" : r == 0 ? "are none (the mirror stays)" : "could not be read");
            }
            free(ps3), free(mir);
            continue;
        }
        if (!job) { sysUsleep(100000); continue; }
        if (savedata_write(job, size) == 1) mirror_save(job, size);
        free(job);
    }
}
static int writer_up(void) {
    if (!gWriterUp) {
        sys_mutex_attr_t attr;
        memset(&attr, 0, sizeof(attr));
        attr.attr_protocol = SYS_MUTEX_PROTOCOL_FIFO, attr.attr_recursive = SYS_MUTEX_ATTR_NOT_RECURSIVE;
        attr.attr_pshared = SYS_MUTEX_ATTR_NOT_PSHARED, attr.attr_adaptive = SYS_MUTEX_ATTR_NOT_ADAPTIVE;
        sys_ppu_thread_t t;
        if (sysMutexCreate(&gPendLock, &attr) != 0 ||
            sysThreadCreate(&t, writer_main, NULL, 1500, 256 * 1024, 0, (char*)"smg-save") != 0)
            return 0;
        gWriterUp = 1;
    }
    return 1;
}
void savedata_write_async(const uint8_t* data, uint32_t size) {
    if (!writer_up()) {
        if (savedata_write(data, size) == 1) mirror_save(data, size); /* no thread: as before, here */
        return;
    }
    uint8_t* copy = (uint8_t*)malloc(size);
    if (!copy) return;
    memcpy(copy, data, size);
    sysMutexLock(gPendLock, 0);
    free(gPend);
    gPend = copy, gPendSize = size;
    sysMutexUnlock(gPendLock);
}

int savedata_read(uint8_t* out, uint32_t capacity, uint32_t* length) {
    if (mirror_load(out, capacity, length)) {
        /* No PS3 save utility at the start: while it runs the system takes the screen (black, the title's music
           playing, the flips no longer held to 60) - a check in the background did that to the title (2026-11-28). */
        smg_log("[save] read the mirror (%u bytes)\n", *length);
        return 1;
    }
    const int r = read_ps3(out, capacity, length);
    if (r == 1) mirror_save(out, *length);
    return r;
}
static int read_ps3(uint8_t* out, uint32_t capacity, uint32_t* length) {
    /* every slot's container, then one Nebula.sav of all their rows */
    uint8_t* parts[SLOTS + 1] = {0};
    uint32_t sizes[SLOTS + 1] = {0}, counts[SLOTS + 1] = {0}, rows = 0, data = 0;
    int any = 0;
    for (int slot = 1; slot <= SLOTS; slot++) {
        uint8_t* b = (uint8_t*)malloc(capacity);
        if (!b) continue;
        memset(&gOp, 0, sizeof(gOp));
        gOp.buffer = b, gOp.capacity = capacity;
        const int r = run(slot);
        uint32_t c = 0;
        if (r == 1 && valid(b, gOp.got, &c)) {
            parts[slot] = b, sizes[slot] = gOp.got, counts[slot] = c, gSlotSaved[slot] = 1, any = 1;
            gSlotCrc[slot] = (uint32_t)crc32(0L, b, gOp.got);
            rows += c, data += gOp.got - HEADER - c * ROW;
        } else {
            free(b);
            if (r == 1) smg_log("[save] file %d: its PS3 save is not a container (left out)\n", slot);
        }
    }
    if (!any) return 0;
    const uint32_t total = HEADER + rows * ROW + data;
    int ok = total <= capacity;
    if (ok) {
        uint32_t r = 0, at = HEADER + rows * ROW;
        for (int slot = 1; slot <= SLOTS; slot++) {
            if (!parts[slot]) continue;
            memcpy(out + HEADER + r * ROW, parts[slot] + HEADER, counts[slot] * ROW), r += counts[slot];
            const uint32_t d = sizes[slot] - HEADER - counts[slot] * ROW;
            memcpy(out + at, parts[slot] + HEADER + counts[slot] * ROW, d), at += d;
        }
        seal(out, rows, total);
        *length = total;
    }
    for (int slot = 1; slot <= SLOTS; slot++) free(parts[slot]);
    smg_log("[save] read %u parts from the PS3 saves (%u bytes)%s\n", rows, total, ok ? "" : ": too large");
    return ok ? 1 : -1;
}
#else
int savedata_busy(void) { return 0; }
void savedata_write_async(const uint8_t* data, uint32_t size) { (void)data, (void)size; }
int savedata_write(const uint8_t* data, uint32_t size) { (void)data, (void)size; return 0; }
int savedata_read(uint8_t* out, uint32_t capacity, uint32_t* length) { (void)out, (void)capacity, (void)length; return 0; }
#endif
