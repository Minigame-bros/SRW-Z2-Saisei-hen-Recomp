/* psprecomp -- a window to play in.
 *
 * Shows the PSP display, scaled, and turns the keyboard and the first game
 * controller into sceCtrl input. It runs on a host thread of its own and
 * reads the game's front buffer on a 60 Hz timer, so it never waits on the
 * game and the game never waits on it.
 *
 *   Keyboard            Controller (XInput)     PSP
 *   arrows              d-pad                   d-pad
 *   (none)              left stick              analog stick
 *   Z                   A                       Cross
 *   X                   B                       Circle
 *   A                   X                       Square
 *   S                   Y                       Triangle
 *   Q / W               LB, LT / RB, RT         L / R
 *   Enter               Start                   Start
 *   Backspace           Back                    Select
 *
 * Windows only for now (Win32 + GDI + XInput: no dependencies). Elsewhere
 * psp_window_start() returns -1. */
#ifndef PSPRECOMP_WINDOW_H
#define PSPRECOMP_WINDOW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open the window, `scale` times the PSP's 480x272, or with `scale` 0 as
 * large as fits the screen. Returns 0 if it opened. */
int psp_window_start(const char *title, int scale);

/* Nonzero once the user has closed the window. */
int psp_window_closed(void);

/* Runtime graphics controls (safe to call from UI/overlay thread). */
int         psp_window_get_filter(void);
void        psp_window_set_filter(int mode);
const char *psp_window_filter_name(int mode);
int         psp_window_filter_count(void);

int         psp_window_get_gpu_scale(void);
void        psp_window_set_gpu_scale(int scale);

int         psp_window_get_use_gpu(void);
void        psp_window_set_use_gpu(int use_gpu);

int         psp_window_is_fullscreen(void);
void        psp_window_set_fullscreen(int fullscreen);

int         psp_window_get_vsync(void);
void        psp_window_set_vsync(int vsync);

/* ---- Native PC Mouse Layer ----------------------------------------------- */

enum {
    PSP_MOUSE_BTN_LEFT   = 1u << 0,
    PSP_MOUSE_BTN_RIGHT  = 1u << 1,
    PSP_MOUSE_BTN_MIDDLE = 1u << 2,
};

typedef struct {
    float    x, y;             /* Cursor position in PSP 480x272 space */
    float    dx, dy;           /* Delta in PSP pixels since last 60Hz tick */
    float    drag_dx, drag_dy; /* Total drag delta in PSP pixels since button press */
    uint32_t buttons_down;     /* Currently held PSP_MOUSE_BTN_* */
    uint32_t buttons_pressed;  /* Newly pressed since last tick */
    uint32_t buttons_released; /* Newly released since last tick */
    uint32_t clicked_buttons;  /* Clean click (released without exceeding drag threshold) */
    int      wheel_delta;      /* Accumulated wheel notches (+up, -down) since last tick */
    int      in_viewport;      /* 1 if cursor is inside the 16:9 PSP viewport */
    int      is_dragging;      /* 1 if drag threshold exceeded while a button is held */
    uint32_t drag_button;      /* PSP_MOUSE_BTN_* that initiated the drag */
    int      active;           /* 1 if mouse is active (not overridden by keyboard/pad) */
    int      shift_down;       /* 1 if Shift key is currently held */
    int      ctrl_down;        /* 1 if Ctrl key is currently held */
} psp_mouse_state;

/* Game-specific mouse callback invoked once per 60Hz tick when overlay is closed.
 * May inspect mouse state, directly update guest RAM (cursors/camera), and OR extra
 * PSP button bits into *io_buttons or override *io_ax / *io_ay.
 * Return non-zero if handled (skips default fallback button/drag mapping). */
typedef int (*psp_mouse_handler_fn)(const psp_mouse_state *ms,
                                    uint32_t *io_buttons,
                                    uint8_t *io_ax,
                                    uint8_t *io_ay);

void psp_mouse_set_handler(psp_mouse_handler_fn fn);
void psp_mouse_get_state(psp_mouse_state *out_state);

/* Queue a short synthetic PSP button pulse (held for `ticks` 60Hz frames). */
void psp_mouse_pulse_button(uint32_t psp_btn_mask, int ticks);

/* ---- Automatic Per-Frame UI Sprite Hitbox Tracker (Milestone 2C) --------- */

#define PSP_UI_MAX_SPRITES 256

typedef struct {
    float    x1, y1, x2, y2; /* PSP 480x272 screen-space rectangle */
    float    u1, v1;         /* Top-left UV texel coord (distinguishes selected vs unselected sprites) */
    uint32_t tex_addr;       /* Texture base address (0 if untextured) */
    uint32_t rgba;           /* Vertex colour (0xAABBGGRR) */
} psp_ui_sprite;

void psp_ui_sprites_add(float x1, float y1, float x2, float y2,
                        float u1, float v1,
                        uint32_t tex_addr, uint32_t rgba);
void psp_ui_sprites_flip(void);
int  psp_ui_sprites_snapshot(psp_ui_sprite *out_sprites, int max_sprites);

#ifdef __cplusplus
}
#endif

#endif
