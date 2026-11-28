#ifndef SMG_PS3_SAVEDATA_H
#define SMG_PS3_SAVEDATA_H
#include <stdint.h>
/* Nebula.sav split into one PS3 save per file slot: 1 written, -1 failed (0 not on this platform). */
int savedata_write(const uint8_t* data, uint32_t size);
/* The slots' PS3 saves as one Nebula.sav: 1 read, 0 none exist, -1 failed or too large. */
int savedata_read(uint8_t* out, uint32_t capacity, uint32_t* length);
/* The same from a thread of its own: the data is copied, the call returns at once; only slots that changed are written.
   A newer save waiting replaces an older one not yet written. */
void savedata_write_async(const uint8_t* data, uint32_t size);
/* 1 while the save utility reads or writes (the watchdog waits). */
int savedata_busy(void);
#endif
