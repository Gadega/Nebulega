#ifndef SMG_SETUP_UI_H
#define SMG_SETUP_UI_H
/* The setup screen's look (setup_ui.c): the Webb "Cosmic Cliffs" picture and Orbitron text, laid out in units of a
   screen 1080 high whose width follows the TV (1920 at 16:9, 1440 at 4:3), drawn at the output's own pixels. */
#include <stdint.h>

enum { SUI_REGULAR, SUI_MEDIUM, SUI_BOLD };
/* where (x, y) is on the text: left/centre/right, and its ascender top or its middle */
enum { SUI_LA, SUI_MM, SUI_RA, SUI_LM };

int sui_begin(void);   /* once per frame, before the rest; 0: nothing can be drawn */
float sui_width(void); /* the layout's width in units */
void sui_background(void);
void sui_text(int font, float size, float x, float y, uint32_t rgba, int anchor, float shadow, const char* s);
float sui_text_width(int font, float size, const char* s);
void sui_pill(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom);
void sui_ring(float x0, float y0, float x1, float y1, uint32_t rgba);
void sui_glow(float x0, float y0, float x1, float y1, float spread, uint32_t rgba);
void sui_triangle(float cx, float cy, float size, uint32_t rgba);
void sui_free(void); /* the textures and fonts gone (before the game) */
#endif
