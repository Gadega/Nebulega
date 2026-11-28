/* Experimental PS Move mode (ps3_move.c): a PS Move as the Wii Remote, the DualShock (or a Navigation controller) as
   the Nunchuk. No PlayStation Eye: libgem gives only the Move's buttons, gyro and accelerometer, so the pointer is aimed
   by turning the Move (gyro, re-centred by its Square button), a shake is a spin, and the tilt comes from gravity.
   The mode is chosen in the debug menu and takes effect at the next start: libgem runs on its own SPURS instance (one
   SPU), and the worker pool then starts one SPU smaller (lv2 starves groups that do not fit instead of failing them).
   Turned on by an empty file USRDIR/move_mode; delete it by FTP if a start with it ever hangs. */
#ifndef SMG_PS3_MOVE_H
#define SMG_PS3_MOVE_H
#include <stdint.h>

/* The Move's buttons as libgem reports them (gemPadData.buttons). */
enum {
    MOVE_SELECT = 1u << 0, MOVE_T = 1u << 1, MOVE_MOVE = 1u << 2, MOVE_START = 1u << 3,
    MOVE_TRIANGLE = 1u << 4, MOVE_CIRCLE = 1u << 5, MOVE_CROSS = 1u << 6, MOVE_SQUARE = 1u << 7,
};

typedef struct MoveInput {
    uint32_t buttons;  /* MOVE_* held */
    float pointer[2];  /* -1..1: right, down */
    float roll[2];     /* unit vector, (1, 0) level */
    float tilt[3];     /* in g, the Wii Remote's axes: x out of its left side, y toward its far end, z up */
    uint8_t spin;      /* 1: a shake this read */
} MoveInput;

#if defined(__PPU__)
void move_boot(void);                /* host main: reads USRDIR/move_mode and, when there, starts libgem on a thread */
int move_mode_active(void);          /* 1: this start runs in Move mode (the flag was there at boot) */
int move_next_start(void);           /* what the menu row shows: the flag as it is now */
void move_set_next_start(int on);    /* the menu row: writes or removes the flag */
int move_poll(MoveInput* out);       /* 1 with a fresh Move sample; called once per game input read */
void move_rumble(uint8_t strength);
int move_aim_mode(void);             /* the menu's "Move aim" row: which gyro axes turn the pointer, and flips */
void move_set_aim_mode(int mode);
const char* move_aim_name(int mode);
#define MOVE_AIM_MODES 8
int move_status_lines(char (*out)[64], int max); /* the debug overlay: state and raw sensor values */
#else
static inline void move_boot(void) {}
static inline int move_mode_active(void) { return 0; }
static inline int move_next_start(void) { return 0; }
static inline void move_set_next_start(int on) { (void)on; }
static inline int move_poll(MoveInput* out) { (void)out; return 0; }
static inline void move_rumble(uint8_t s) { (void)s; }
static inline int move_aim_mode(void) { return 0; }
static inline void move_set_aim_mode(int m) { (void)m; }
static inline const char* move_aim_name(int m) { (void)m; return "-"; }
#define MOVE_AIM_MODES 8
static inline int move_status_lines(char (*out)[64], int max) { (void)out, (void)max; return 0; }
#endif
#endif
