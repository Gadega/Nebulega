/* A controller as the host reads it, whatever compiled the reader: DualShock-shaped buttons, sticks 0..255 (128 rest,
   down and right growing). On the PS3, ps3_sys.c fills it from the pads; elsewhere SMG_INPUT scripts it (host.c). */
#ifndef SMG_PS3_PAD_H
#define SMG_PS3_PAD_H
#include <stdint.h>

enum {
    PS3_CROSS = 1u << 0, PS3_CIRCLE = 1u << 1, PS3_SQUARE = 1u << 2, PS3_TRIANGLE = 1u << 3,
    PS3_L1 = 1u << 4, PS3_R1 = 1u << 5, PS3_L2 = 1u << 6, PS3_R2 = 1u << 7, PS3_L3 = 1u << 8, PS3_R3 = 1u << 9,
    PS3_START = 1u << 10, PS3_SELECT = 1u << 11,
    PS3_UP = 1u << 12, PS3_DOWN = 1u << 13, PS3_LEFT = 1u << 14, PS3_RIGHT = 1u << 15,
};

typedef struct Ps3Pad {
    uint32_t buttons;
    uint8_t axes[4]; /* left x, left y, right x, right y */
} Ps3Pad;

void ps3_pad_refresh(void);
int ps3_pad_state(Ps3Pad* out);
int ps3_select_held(void);
/* Shake to spin with the DS3's motion sensors: profile 0 off, 1-5 sensitivity (1 the firmest), 6 twist (gyro). */
int ps3_pad_shake(int profile);
void ps3_pad_shake_levels(float* linear, float* rate);
void ps3_pad_rumble(int strength); /* 0 off .. 255 */
void ps3_pad_sensor_raw(int* x, int* y, int* z, int* g, int* len);
#endif
