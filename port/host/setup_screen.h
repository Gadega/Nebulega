#ifndef SMG_SETUP_SCREEN_H
#define SMG_SETUP_SCREEN_H
/* 1 when USRDIR/game.pak is missing: the first start's copy from a USB drive is needed. */
int setup_needed(void);
/* The first start's screen: waits for the USB drive, copies and checks the game files, returns when game.pak is there. */
void setup_run(void);
/* While it runs, the overlay's text is the screen's (debug.c's debug_lines asks). */
extern int setup_active;
int setup_lines(char (*out)[64], int max);
#endif
