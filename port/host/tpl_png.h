#ifndef SMG_TPL_PNG_H
#define SMG_TPL_PNG_H
#include <stdint.h>
/* The first image of a Wii TPL file as RGBA8 rows (malloc'd), or NULL. */
uint8_t* tpl_decode(const uint8_t* tpl, uint32_t size, uint32_t* width, uint32_t* height);
/* RGBA8 rows written as a PNG (through a .tmp file, renamed when whole): 1 written. */
int png_write(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h);
/* `img` fitted into a cw x ch canvas inside `margin`, centred, aspect kept, the rest transparent (calloc'd). */
uint8_t* icon_compose(const uint8_t* img, uint32_t iw, uint32_t ih, uint32_t cw, uint32_t ch, uint32_t margin);
#endif
