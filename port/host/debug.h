/* The debug menu (R3) and its overlay: what the host measures and the switches the renderer reads. */
#ifndef SMG_DEBUG_H
#define SMG_DEBUG_H
#include <stdint.h>

typedef struct DebugState {
    int menu_open;    /* the menu takes the pad */
    int menu_row;
    int show_stats;   /* the stats overlay, menu or not */
    int hide_3d;      /* draws of perspective views */
    int hide_2d;      /* draws of orthographic views */
    int dump_draws;   /* set: the next frame's draw list goes to the log (render_core clears it) */
    int screenshot;   /* set: the next frame shown is saved (render_rsx clears it) */
    int quit;         /* set: leave to the XMB (host.c) */
    int fps_mode;     /* FPS_*: what the host shows of the game's 60 steps a second (host.c fps_submit) */
    int pacing;       /* PACING_*: what a renderer that is behind does to the game (host.c threaded_submit) */
    int shake;        /* shake the DS3 to spin: 0 off, 1-5 sensitivity (1 firmest), 6 twist (ps3_sys.c ps3_pad_shake) */
    /* Measured, each frame. */
    float fps;
    float frame_ms, game_ms, render_ms;
    float shown_ms;   /* between frames sent to the renderer (host.c fps_submit) */
    float shade_ms, assemble_ms, backend_ms; /* render_ms's parts (render_core.c) */
    uint32_t draws, vertices, dropped;
    uint32_t mem_free_kb;
} DebugState;

enum { FPS_60, FPS_30, FPS_60_NO_VSYNC, FPS_UNCAPPED, FPS_MODES };
enum { PACING_SKIP, PACING_DROP, PACING_LOCKED, PACING_MODES }; /* default: skip (0) */
extern DebugState gDbg;

/* The pad while the menu is open (or R3 to open it): 1 when the game must not see it. `buttons` are PS3_*. */
int debug_input(uint32_t buttons, uint32_t pressed);
/* The overlay's lines (menu and stats), at most `max` of 64 characters: how many. */
int debug_lines(char (*out)[64], int max, int* highlight);
/* The draw finder (menu row "Find a draw"): hides half of the candidate draws, halving on each answer, until one is left.
   The backend asks for each draw in its frame order; frame tells it how many the last frame had. */
int debug_find_hidden(uint32_t at, uint64_t pixel, uint64_t vertex, uint32_t vertices);
void debug_find_frame(uint32_t draws);
/* Each frame, from the host: the times it measured. */
void debug_frame(float frame_ms, float game_ms, float render_ms);
#endif
