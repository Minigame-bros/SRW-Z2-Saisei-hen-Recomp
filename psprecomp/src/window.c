/* psprecomp -- a window to play in. See include/psprecomp/window.h. */

#include "psprecomp/window.h"
#include "psprecomp/config.h"
#include "psprecomp/hle.h"
#include "psprecomp/overlay.h"
#include "psprecomp/render.h"

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <xinput.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "d3d11_vs.h"
#include "d3d11_ps_filters.h"

#define W 480
#define H 272

enum {
    FILTER_SHARP = 0,
    FILTER_NEAREST = 1,
    FILTER_BILINEAR = 2,
    FILTER_XBRZ = 3,
    FILTER_FSR = 4,
    FILTER_COUNT = 5
};
static const char *const g_filter_names[FILTER_COUNT] = {
    "Sharp Bilinear", "Nearest", "Bilinear", "xBRZ", "FSR+RCAS"
};
static int g_filter_mode = FILTER_FSR;

/* GPU backend bridge (implemented in render_d3d11.c) */
extern ID3D11ShaderResourceView *psp_d3d11_gpu_front_srv(int *out_w, int *out_h);
extern int  psp_d3d11_gpu_get_scale(void);
extern void psp_d3d11_gpu_set_scale(int scale);

static CRITICAL_SECTION g_d3d_cs;
static int g_d3d_cs_init = 0;

void psp_d3d11_lock(void) {
    if (!g_d3d_cs_init) { InitializeCriticalSection(&g_d3d_cs); g_d3d_cs_init = 1; }
    EnterCriticalSection(&g_d3d_cs);
}
void psp_d3d11_unlock(void) {
    if (g_d3d_cs_init) LeaveCriticalSection(&g_d3d_cs);
}

/* PSP button bits (SceCtrlData.Buttons). */
enum {
    B_SELECT = 0x0001, B_START = 0x0008,
    B_UP = 0x0010, B_RIGHT = 0x0020, B_DOWN = 0x0040, B_LEFT = 0x0080,
    B_L = 0x0100, B_R = 0x0200,
    B_TRIANGLE = 0x1000, B_CIRCLE = 0x2000, B_CROSS = 0x4000, B_SQUARE = 0x8000
};

static volatile LONG g_closed;
static int g_scale;
static const char *g_title = "psprecomp";
static uint32_t g_px[W * H];
static HWND g_hwnd = NULL;
static int g_fullscreen = 0;
static int g_vsync = 0;
static WINDOWPLACEMENT g_saved_wp = { sizeof(WINDOWPLACEMENT) };

/* ---- Native PC Mouse state ----------------------------------------------- */
#define MOUSE_DRAG_THRESHOLD_PX 4.0f
#define MOUSE_WAKE_DEADZONE_PX  3.0f
#define MOUSE_PULSE_SLOTS       8

typedef struct {
    uint32_t mask;
    int      ticks_left;
} mouse_pulse_slot;

static psp_mouse_handler_fn g_mouse_handler = NULL;
static psp_mouse_state      g_mouse_snap;
static struct {
    float    psp_x, psp_y;
    float    prev_tick_x, prev_tick_y;
    float    press_psp_x, press_psp_y;
    int      press_client_x, press_client_y;
    int      last_client_x, last_client_y;
    int      has_pos;
    int      in_viewport;
    uint32_t buttons_down;
    uint32_t pending_pressed;
    uint32_t pending_released;
    uint32_t pending_clicked;
    int      pending_wheel;      /* raw WHEEL_DELTA accumulator */
    int      is_dragging;
    uint32_t drag_button;
    int      active;
    mouse_pulse_slot pulses[MOUSE_PULSE_SLOTS];
} g_mouse;

void psp_mouse_set_handler(psp_mouse_handler_fn fn) {
    g_mouse_handler = fn;
}

void psp_mouse_get_state(psp_mouse_state *out_state) {
    if (!out_state) return;
    *out_state = g_mouse_snap;
}

void psp_mouse_pulse_button(uint32_t psp_btn_mask, int ticks) {
    if (!psp_btn_mask || ticks <= 0) return;
    /* Refresh existing slot for same mask if present */
    for (int i = 0; i < MOUSE_PULSE_SLOTS; i++) {
        if (g_mouse.pulses[i].ticks_left > 0 && g_mouse.pulses[i].mask == psp_btn_mask) {
            if (ticks > g_mouse.pulses[i].ticks_left) g_mouse.pulses[i].ticks_left = ticks;
            return;
        }
    }
    for (int i = 0; i < MOUSE_PULSE_SLOTS; i++) {
        if (g_mouse.pulses[i].ticks_left <= 0) {
            g_mouse.pulses[i].mask = psp_btn_mask;
            g_mouse.pulses[i].ticks_left = ticks;
            return;
        }
    }
}

/* ---- Automatic Per-Frame UI Sprite Hitbox Tracker ------------------------ */
static CRITICAL_SECTION g_ui_spr_cs;
static int              g_ui_spr_cs_init = 0;
static psp_ui_sprite    g_ui_back[PSP_UI_MAX_SPRITES];
static int              g_ui_back_count = 0;
static psp_ui_sprite    g_ui_front[PSP_UI_MAX_SPRITES];
static int              g_ui_front_count = 0;

static void ui_spr_lock(void) {
    if (!g_ui_spr_cs_init) { InitializeCriticalSection(&g_ui_spr_cs); g_ui_spr_cs_init = 1; }
    EnterCriticalSection(&g_ui_spr_cs);
}
static void ui_spr_unlock(void) {
    if (g_ui_spr_cs_init) LeaveCriticalSection(&g_ui_spr_cs);
}

void psp_ui_sprites_add(float x1, float y1, float x2, float y2,
                        float u1, float v1,
                        uint32_t tex_addr, uint32_t rgba) {
    if (x2 < x1) { float t = x1; x1 = x2; x2 = t; }
    if (y2 < y1) { float t = y1; y1 = y2; y2 = t; }
    const float w = x2 - x1;
    const float h = y2 - y1;
    /* Keep UI-bar-sized rectangles (including full-width Weapon/Unit list rows up to 476px,
     * while ignoring tiny font glyphs and tall full-screen backgrounds). */
    if (w < 36.0f || w > 476.0f || h < 10.0f || h > 42.0f) return;
    if (x2 <= 0.0f || y2 <= 0.0f || x1 >= (float)W || y1 >= (float)H) return;
    ui_spr_lock();
    if (g_ui_back_count < PSP_UI_MAX_SPRITES) {
        psp_ui_sprite *s = &g_ui_back[g_ui_back_count++];
        s->x1 = x1; s->y1 = y1; s->x2 = x2; s->y2 = y2;
        s->u1 = u1; s->v1 = v1;
        s->tex_addr = tex_addr;
        s->rgba = rgba;
    }
    ui_spr_unlock();
}

void psp_ui_sprites_flip(void) {
    ui_spr_lock();
    g_ui_front_count = g_ui_back_count;
    if (g_ui_front_count > 0) {
        memcpy(g_ui_front, g_ui_back, (size_t)g_ui_front_count * sizeof(psp_ui_sprite));
    }
    g_ui_back_count = 0;
    ui_spr_unlock();
}

int psp_ui_sprites_snapshot(psp_ui_sprite *out_sprites, int max_sprites) {
    if (!out_sprites || max_sprites <= 0) return 0;
    ui_spr_lock();
    int n = g_ui_front_count;
    if (n > max_sprites) n = max_sprites;
    if (n > 0) {
        memcpy(out_sprites, g_ui_front, (size_t)n * sizeof(psp_ui_sprite));
    }
    ui_spr_unlock();
    return n;
}

static void calc_psp_viewport(HWND h, int *out_x0, int *out_y0,
                              int *out_w, int *out_h,
                              int *out_cw, int *out_ch) {
    RECT r;
    GetClientRect(h, &r);
    const int cw = r.right - r.left;
    const int ch = r.bottom - r.top;
    int w = cw;
    int hh = (cw > 0) ? (cw * H / W) : 0;
    if (hh > ch) {
        hh = ch;
        w = (ch > 0) ? (ch * W / H) : 0;
    }
    if (out_x0) *out_x0 = (cw - w) / 2;
    if (out_y0) *out_y0 = (ch - hh) / 2;
    if (out_w)  *out_w  = w;
    if (out_h)  *out_h  = hh;
    if (out_cw) *out_cw = cw;
    if (out_ch) *out_ch = ch;
}

static int window_to_psp(HWND h, int mx, int my, float *out_px, float *out_py) {
    int x0, y0, w, hh;
    calc_psp_viewport(h, &x0, &y0, &w, &hh, NULL, NULL);
    if (w <= 0 || hh <= 0) {
        if (out_px) *out_px = 0.0f;
        if (out_py) *out_py = 0.0f;
        return 0;
    }
    float px = (float)(mx - x0) * (float)W / (float)w;
    float py = (float)(my - y0) * (float)H / (float)hh;
    int inside = (mx >= x0 && mx < x0 + w && my >= y0 && my < y0 + hh) ? 1 : 0;
    if (px < 0.0f) px = 0.0f;
    if (px > (float)W) px = (float)W;
    if (py < 0.0f) py = 0.0f;
    if (py > (float)H) py = (float)H;
    if (out_px) *out_px = px;
    if (out_py) *out_py = py;
    return inside;
}

static void mouse_reset_buttons(void) {
    /* Only clear held/drag state; NEVER wipe pending_clicked/pending_released,
     * because ReleaseCapture() synchronously sends WM_CAPTURECHANGED right
     * after mouse_on_button_up() records the click! */
    g_mouse.buttons_down = 0;
    g_mouse.is_dragging = 0;
    g_mouse.drag_button = 0;
}

static void mouse_on_button_down(HWND h, uint32_t btn, int mx, int my) {
    float px = 0.0f, py = 0.0f;
    g_mouse.in_viewport = window_to_psp(h, mx, my, &px, &py);
    g_mouse.psp_x = px;
    g_mouse.psp_y = py;
    g_mouse.last_client_x = mx;
    g_mouse.last_client_y = my;
    g_mouse.has_pos = 1;
    g_mouse.active = 1;

    if (g_mouse.buttons_down == 0) {
        g_mouse.press_client_x = mx;
        g_mouse.press_client_y = my;
        g_mouse.press_psp_x = px;
        g_mouse.press_psp_y = py;
        g_mouse.is_dragging = 0;
        g_mouse.drag_button = btn;
        SetCapture(h);
    }
    g_mouse.buttons_down |= btn;
    g_mouse.pending_pressed |= btn;
}

static void mouse_on_button_up(HWND h, uint32_t btn, int mx, int my) {
    float px = 0.0f, py = 0.0f;
    g_mouse.in_viewport = window_to_psp(h, mx, my, &px, &py);
    g_mouse.psp_x = px;
    g_mouse.psp_y = py;
    g_mouse.last_client_x = mx;
    g_mouse.last_client_y = my;
    g_mouse.has_pos = 1;

    if (g_mouse.buttons_down & btn) {
        g_mouse.buttons_down &= ~btn;
        g_mouse.pending_released |= btn;
        if (!g_mouse.is_dragging && g_mouse.in_viewport) {
            g_mouse.pending_clicked |= btn;
        }
    }
    if (g_mouse.buttons_down == 0) {
        g_mouse.is_dragging = 0;
        g_mouse.drag_button = 0;
        if (GetCapture() == h) ReleaseCapture();
    }
}

static void mouse_on_move(HWND h, int mx, int my) {
    float px = 0.0f, py = 0.0f;
    g_mouse.in_viewport = window_to_psp(h, mx, my, &px, &py);
    if (g_mouse.has_pos) {
        float cdx = (float)(mx - g_mouse.last_client_x);
        float cdy = (float)(my - g_mouse.last_client_y);
        if (cdx * cdx + cdy * cdy >= MOUSE_WAKE_DEADZONE_PX * MOUSE_WAKE_DEADZONE_PX) {
            g_mouse.active = 1;
        }
    } else {
        g_mouse.prev_tick_x = px;
        g_mouse.prev_tick_y = py;
        g_mouse.has_pos = 1;
    }
    g_mouse.psp_x = px;
    g_mouse.psp_y = py;
    g_mouse.last_client_x = mx;
    g_mouse.last_client_y = my;

    if (g_mouse.buttons_down && !g_mouse.is_dragging) {
        float ddx = (float)(mx - g_mouse.press_client_x);
        float ddy = (float)(my - g_mouse.press_client_y);
        if (ddx * ddx + ddy * ddy >= MOUSE_DRAG_THRESHOLD_PX * MOUSE_DRAG_THRESHOLD_PX) {
            g_mouse.is_dragging = 1;
        }
    }
}

static void mouse_tick_update(uint32_t *io_buttons, uint8_t *io_ax, uint8_t *io_ay,
                              uint32_t physical_b, uint8_t physical_ax, uint8_t physical_ay) {
    const psp_pc_config *cfg = psp_config_get();
    if (!cfg->mouse_enabled) {
        g_mouse.pending_pressed = 0;
        g_mouse.pending_released = 0;
        g_mouse.pending_clicked = 0;
        g_mouse.pending_wheel = 0;
        return;
    }

    /* Yield pointer control back to keyboard/gamepad if user uses directional input */
    const uint32_t dir_mask = B_UP | B_DOWN | B_LEFT | B_RIGHT;
    if ((physical_b & dir_mask) != 0 ||
        abs((int)physical_ax - 128) > 16 || abs((int)physical_ay - 128) > 16) {
        g_mouse.active = 0;
    }

    int wheel_notches = g_mouse.pending_wheel / WHEEL_DELTA;
    g_mouse.pending_wheel -= wheel_notches * WHEEL_DELTA;

    psp_mouse_state ms;
    ZeroMemory(&ms, sizeof(ms));
    ms.x                = g_mouse.psp_x;
    ms.y                = g_mouse.psp_y;
    ms.dx               = g_mouse.psp_x - g_mouse.prev_tick_x;
    ms.dy               = g_mouse.psp_y - g_mouse.prev_tick_y;
    ms.drag_dx          = g_mouse.is_dragging ? (g_mouse.psp_x - g_mouse.press_psp_x) : 0.0f;
    ms.drag_dy          = g_mouse.is_dragging ? (g_mouse.psp_y - g_mouse.press_psp_y) : 0.0f;
    ms.buttons_down     = g_mouse.buttons_down;
    ms.buttons_pressed  = g_mouse.pending_pressed;
    ms.buttons_released = g_mouse.pending_released;
    ms.clicked_buttons  = g_mouse.pending_clicked;
    ms.wheel_delta      = wheel_notches;
    ms.in_viewport      = g_mouse.in_viewport;
    ms.is_dragging      = g_mouse.is_dragging;
    ms.drag_button      = g_mouse.drag_button;
    ms.active           = g_mouse.active;
    ms.shift_down       = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 1 : 0;
    ms.ctrl_down        = (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1 : 0;

    g_mouse.prev_tick_x = g_mouse.psp_x;
    g_mouse.prev_tick_y = g_mouse.psp_y;
    g_mouse.pending_pressed = 0;
    g_mouse.pending_released = 0;
    g_mouse.pending_clicked = 0;
    g_mouse_snap = ms;

    int handled = 0;
    if (g_mouse_handler) {
        handled = g_mouse_handler(&ms, io_buttons, io_ax, io_ay);
    }

    if (!handled) {
        const uint32_t confirm_btn = cfg->mouse_confirm_cross ? B_CROSS : B_CIRCLE;
        const uint32_t cancel_btn  = cfg->mouse_confirm_cross ? B_CIRCLE : B_CROSS;
        const uint32_t drag_btn = (cfg->mouse_drag_button == 1) ? PSP_MOUSE_BTN_RIGHT :
                                  (cfg->mouse_drag_button == 2) ? PSP_MOUSE_BTN_MIDDLE :
                                                                  PSP_MOUSE_BTN_LEFT;

        if (ms.clicked_buttons & PSP_MOUSE_BTN_LEFT) {
            psp_mouse_pulse_button(confirm_btn, 3);
        }
        if (ms.clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
            psp_mouse_pulse_button(cancel_btn, 3);
        }
        if (ms.wheel_delta > 0) {
            psp_mouse_pulse_button((ms.shift_down || ms.ctrl_down) ? B_L : B_UP, 2);
        } else if (ms.wheel_delta < 0) {
            psp_mouse_pulse_button((ms.shift_down || ms.ctrl_down) ? B_R : B_DOWN, 2);
        }

        /* Dragging emulates smooth analog stick deflection (and D-Pad if fast) */
        if (ms.is_dragging && (ms.drag_button == drag_btn)) {
            float sign = cfg->mouse_invert_drag ? -1.0f : 1.0f;
            float sens = cfg->mouse_sensitivity * 14.0f;
            float vx = ms.dx * sens * sign;
            float vy = ms.dy * sens * sign;
            int ax = 128 + (int)vx;
            int ay = 128 + (int)vy;
            if (ax < 0) ax = 0;
            if (ax > 255) ax = 255;
            if (ay < 0) ay = 0;
            if (ay > 255) ay = 255;
            *io_ax = (uint8_t)ax;
            *io_ay = (uint8_t)ay;
        }
    }

    /* Apply active synthetic button pulses */
    for (int i = 0; i < MOUSE_PULSE_SLOTS; i++) {
        if (g_mouse.pulses[i].ticks_left > 0) {
            *io_buttons |= g_mouse.pulses[i].mask;
            g_mouse.pulses[i].ticks_left--;
        }
    }
}

/* Direct3D 11 Presenter state */
static ID3D11Device *g_d3d_dev = NULL;
static ID3D11DeviceContext *g_d3d_ctx = NULL;
static IDXGISwapChain *g_d3d_swapchain = NULL;
static ID3D11RenderTargetView *g_d3d_rtv = NULL;
static ID3D11Texture2D *g_d3d_tex = NULL;
static ID3D11ShaderResourceView *g_d3d_srv = NULL;
static ID3D11SamplerState *g_d3d_sampler = NULL;
static ID3D11SamplerState *g_d3d_sampler_linear = NULL;
static ID3D11Buffer *g_d3d_cb = NULL;
static ID3D11RasterizerState *g_d3d_rast = NULL;
static ID3D11VertexShader *g_d3d_vs = NULL;
static ID3D11PixelShader *g_d3d_ps[FILTER_COUNT] = { NULL };

ID3D11Device        *psp_d3d11_get_device(void)  { return g_d3d_dev; }
ID3D11DeviceContext *psp_d3d11_get_context(void) { return g_d3d_ctx; }

static int init_filter_mode(void) {
    const char *env = getenv("PSP_FILTER");
    if (!env) {
        int m = psp_config_get()->filter_mode;
        return (m >= 0 && m < FILTER_COUNT) ? m : FILTER_FSR;
    }
    if (strcmp(env, "sharp") == 0) return FILTER_SHARP;
    if (strcmp(env, "nearest") == 0) return FILTER_NEAREST;
    if (strcmp(env, "bilinear") == 0) return FILTER_BILINEAR;
    if (strcmp(env, "xbrz") == 0) return FILTER_XBRZ;
    if (strcmp(env, "fsr") == 0) return FILTER_FSR;
    return FILTER_FSR;
}

static void update_window_title(HWND h) {
    if (!h) return;
    SetWindowTextA(h, g_title);
}

static void apply_fullscreen_state(HWND h, int fs) {
    if (!h) return;
    if (fs == g_fullscreen) return;
    DWORD style = (DWORD)GetWindowLongA(h, GWL_STYLE);
    if (fs) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetWindowPlacement(h, &g_saved_wp) &&
            GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongA(h, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(h, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_fullscreen = 1;
        }
    } else {
        SetWindowLongA(h, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &g_saved_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
    }
}

int psp_window_get_filter(void) { return g_filter_mode; }
void psp_window_set_filter(int mode) {
    if (mode < 0 || mode >= FILTER_COUNT) return;
    g_filter_mode = mode;
    psp_config_get()->filter_mode = mode;
    update_window_title(g_hwnd);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}
const char *psp_window_filter_name(int mode) {
    if (mode < 0 || mode >= FILTER_COUNT) return "Unknown";
    return g_filter_names[mode];
}
int psp_window_filter_count(void) { return FILTER_COUNT; }

int psp_window_get_gpu_scale(void) { return psp_d3d11_gpu_get_scale(); }
void psp_window_set_gpu_scale(int scale) {
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    psp_d3d11_gpu_set_scale(scale);
    psp_config_get()->gpu_scale = scale;
    update_window_title(g_hwnd);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

int psp_window_get_use_gpu(void) {
    return (psp_render_current() == &psp_render_d3d11) ? 1 : 0;
}
void psp_window_set_use_gpu(int use_gpu) {
    psp_render_select(use_gpu ? "d3d11" : "software");
    psp_config_get()->use_gpu = use_gpu ? 1 : 0;
    update_window_title(g_hwnd);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

int psp_window_is_fullscreen(void) { return g_fullscreen; }
void psp_window_set_fullscreen(int fullscreen) {
    int fs = fullscreen ? 1 : 0;
    apply_fullscreen_state(g_hwnd, fs);
    psp_config_get()->fullscreen = g_fullscreen;
}

int psp_window_get_vsync(void) { return g_vsync; }
void psp_window_set_vsync(int vsync) {
    g_vsync = vsync ? 1 : 0;
    psp_config_get()->vsync = g_vsync;
}

static const GUID IID_ID3D11Texture2D_val = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

static uint32_t keyboard(void) {
    static const struct { int vk; uint32_t bit; } K[] = {
        { VK_UP, B_UP }, { VK_RIGHT, B_RIGHT }, { VK_DOWN, B_DOWN }, { VK_LEFT, B_LEFT },
        { 'Z', B_CIRCLE }, { VK_SPACE, B_CIRCLE },
        { 'X', B_CROSS },  { VK_ESCAPE, B_CROSS },
        { 'A', B_SQUARE }, { 'C', B_SQUARE },
        { 'S', B_TRIANGLE }, { 'V', B_TRIANGLE },
        { 'Q', B_L }, { 'W', B_R }, { 'E', B_R },
        { VK_RETURN, B_START }, { VK_BACK, B_SELECT },
    };
    uint32_t b = 0;
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++)
        if (GetAsyncKeyState(K[i].vk) & 0x8000) b |= K[i].bit;
    return b;
}

/* The first XInput controller, if one is connected. */
static uint32_t pad(uint8_t *ax, uint8_t *ay) {
    static const struct { WORD x; uint32_t bit; } P[] = {
        { XINPUT_GAMEPAD_DPAD_UP, B_UP }, { XINPUT_GAMEPAD_DPAD_RIGHT, B_RIGHT },
        { XINPUT_GAMEPAD_DPAD_DOWN, B_DOWN }, { XINPUT_GAMEPAD_DPAD_LEFT, B_LEFT },
        { XINPUT_GAMEPAD_A, B_CIRCLE }, { XINPUT_GAMEPAD_B, B_CROSS },
        { XINPUT_GAMEPAD_X, B_SQUARE }, { XINPUT_GAMEPAD_Y, B_TRIANGLE },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, B_L }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, B_R },
        { XINPUT_GAMEPAD_START, B_START }, { XINPUT_GAMEPAD_BACK, B_SELECT },
    };
    XINPUT_STATE s;
    if (XInputGetState(0, &s) != ERROR_SUCCESS) return 0;
    uint32_t b = 0;
    for (size_t i = 0; i < sizeof P / sizeof P[0]; i++)
        if (s.Gamepad.wButtons & P[i].x) b |= P[i].bit;
    if (s.Gamepad.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) b |= B_L;
    if (s.Gamepad.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) b |= B_R;
    /* The PSP stick is 0..255 with 128 at rest and y growing downwards. */
    const int lx = s.Gamepad.sThumbLX, ly = s.Gamepad.sThumbLY;
    if (lx * lx + ly * ly > XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE * XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) {
        *ax = (uint8_t)((lx + 32768) >> 8);
        *ay = (uint8_t)((32767 - ly) >> 8);
    }
    return b;
}

/* Initialize Direct3D 11 hardware presentation pipeline */
static int d3d11_init(HWND hwnd, int width, int height) {
    if (width <= 0) width = W;
    if (height <= 0) height = H;

    DXGI_SWAP_CHAIN_DESC scd;
    ZeroMemory(&scd, sizeof(scd));
    scd.BufferCount = 1;
    scd.BufferDesc.Width = width;
    scd.BufferDesc.Height = height;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate.Numerator = 60;
    scd.BufferDesc.RefreshRate.Denominator = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.SampleDesc.Quality = 0;
    scd.Windowed = TRUE;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL feature_level;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        NULL,
        D3D_DRIVER_TYPE_HARDWARE,
        NULL,
        0,
        feature_levels,
        3,
        D3D11_SDK_VERSION,
        &scd,
        &g_d3d_swapchain,
        &g_d3d_dev,
        &feature_level,
        &g_d3d_ctx
    );

    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            NULL,
            D3D_DRIVER_TYPE_WARP,
            NULL,
            0,
            feature_levels,
            3,
            D3D11_SDK_VERSION,
            &scd,
            &g_d3d_swapchain,
            &g_d3d_dev,
            &feature_level,
            &g_d3d_ctx
        );
    }
    if (FAILED(hr)) return -1;

    ID3D11Texture2D *back_buffer = NULL;
    hr = IDXGISwapChain_GetBuffer(g_d3d_swapchain, 0, &IID_ID3D11Texture2D_val, (void**)&back_buffer);
    if (FAILED(hr)) return -1;

    hr = ID3D11Device_CreateRenderTargetView(g_d3d_dev, (ID3D11Resource*)back_buffer, NULL, &g_d3d_rtv);
    ID3D11Texture2D_Release(back_buffer);
    if (FAILED(hr)) return -1;

    D3D11_TEXTURE2D_DESC td;
    ZeroMemory(&td, sizeof(td));
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = ID3D11Device_CreateTexture2D(g_d3d_dev, &td, NULL, &g_d3d_tex);
    if (FAILED(hr)) return -1;

    hr = ID3D11Device_CreateShaderResourceView(g_d3d_dev, (ID3D11Resource*)g_d3d_tex, NULL, &g_d3d_srv);
    if (FAILED(hr)) return -1;

    D3D11_SAMPLER_DESC samp_desc;
    ZeroMemory(&samp_desc, sizeof(samp_desc));
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; /* Crisp nearest-neighbor scaling */
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp_desc.MinLOD = 0;
    samp_desc.MaxLOD = D3D11_FLOAT32_MAX;

    hr = ID3D11Device_CreateSamplerState(g_d3d_dev, &samp_desc, &g_d3d_sampler);
    if (FAILED(hr)) return -1;

    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    hr = ID3D11Device_CreateSamplerState(g_d3d_dev, &samp_desc, &g_d3d_sampler_linear);
    if (FAILED(hr)) return -1;

    D3D11_BUFFER_DESC cbd;
    ZeroMemory(&cbd, sizeof(cbd));
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = ID3D11Device_CreateBuffer(g_d3d_dev, &cbd, NULL, &g_d3d_cb);
    if (FAILED(hr)) return -1;

    D3D11_RASTERIZER_DESC rd;
    ZeroMemory(&rd, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;

    hr = ID3D11Device_CreateRasterizerState(g_d3d_dev, &rd, &g_d3d_rast);
    if (FAILED(hr)) return -1;

    hr = ID3D11Device_CreateVertexShader(g_d3d_dev, g_vs_main, sizeof(g_vs_main), NULL, &g_d3d_vs);
    if (FAILED(hr)) return -1;

    const struct { const BYTE *bc; SIZE_T sz; } ps_list[FILTER_COUNT] = {
        { g_ps_sharp,    sizeof(g_ps_sharp) },
        { g_ps_nearest,  sizeof(g_ps_nearest) },
        { g_ps_bilinear, sizeof(g_ps_bilinear) },
        { g_ps_xbrz,     sizeof(g_ps_xbrz) },
        { g_ps_fsr,      sizeof(g_ps_fsr) },
    };
    for (int i = 0; i < FILTER_COUNT; i++) {
        hr = ID3D11Device_CreatePixelShader(g_d3d_dev, ps_list[i].bc, ps_list[i].sz, NULL, &g_d3d_ps[i]);
        if (FAILED(hr)) return -1;
    }

    psp_pc_config *cfg = psp_config_get();
    g_filter_mode = init_filter_mode();
    {
        const char *renv = getenv("PSP_RENDER");
        if (renv) {
            psp_render_select(strcmp(renv, "software") == 0 ? "software" : "d3d11");
        } else {
            psp_render_select(cfg->use_gpu ? "d3d11" : "software");
        }
    }
    if (!getenv("PSP_GPU_SCALE") && cfg->gpu_scale >= 1 && cfg->gpu_scale <= 4) {
        psp_d3d11_gpu_set_scale(cfg->gpu_scale);
    }
    {
        const char *venv = getenv("PSP_VSYNC");
        g_vsync = venv ? (strcmp(venv, "1") == 0 ? 1 : 0) : (cfg->vsync ? 1 : 0);
    }
    if (cfg->default_save_slot[0] && !getenv("SRWZ2_SAVE_SLOT")) {
        psp_savedata_set_default_slot(cfg->default_save_slot);
    }
    update_window_title(hwnd);
    psp_overlay_init(hwnd, g_d3d_dev, g_d3d_ctx);
    return 0;
}

static void d3d11_resize(int width, int height) {
    if (!g_d3d_swapchain || !g_d3d_dev || width <= 0 || height <= 0) return;
    psp_d3d11_lock();
    if (g_d3d_ctx) {
        ID3D11DeviceContext_OMSetRenderTargets(g_d3d_ctx, 0, NULL, NULL);
    }
    if (g_d3d_rtv) {
        ID3D11RenderTargetView_Release(g_d3d_rtv);
        g_d3d_rtv = NULL;
    }
    IDXGISwapChain_ResizeBuffers(g_d3d_swapchain, 0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, 0);
    ID3D11Texture2D *back_buffer = NULL;
    if (SUCCEEDED(IDXGISwapChain_GetBuffer(g_d3d_swapchain, 0, &IID_ID3D11Texture2D_val, (void**)&back_buffer))) {
        ID3D11Device_CreateRenderTargetView(g_d3d_dev, (ID3D11Resource*)back_buffer, NULL, &g_d3d_rtv);
        ID3D11Texture2D_Release(back_buffer);
    }
    psp_d3d11_unlock();
}

static void d3d11_cleanup(void) {
    if (psp_render_current() == &psp_render_d3d11 && psp_render_d3d11.shutdown) {
        psp_render_select("software");
        psp_render_d3d11.shutdown();
    }
    psp_d3d11_lock();
    if (g_d3d_ctx) {
        ID3D11DeviceContext_ClearState(g_d3d_ctx);
    }
    for (int i = 0; i < FILTER_COUNT; i++) {
        if (g_d3d_ps[i]) { ID3D11PixelShader_Release(g_d3d_ps[i]); g_d3d_ps[i] = NULL; }
    }
    if (g_d3d_vs) { ID3D11VertexShader_Release(g_d3d_vs); g_d3d_vs = NULL; }
    if (g_d3d_rast) { ID3D11RasterizerState_Release(g_d3d_rast); g_d3d_rast = NULL; }
    if (g_d3d_cb) { ID3D11Buffer_Release(g_d3d_cb); g_d3d_cb = NULL; }
    if (g_d3d_sampler_linear) { ID3D11SamplerState_Release(g_d3d_sampler_linear); g_d3d_sampler_linear = NULL; }
    if (g_d3d_sampler) { ID3D11SamplerState_Release(g_d3d_sampler); g_d3d_sampler = NULL; }
    if (g_d3d_srv) { ID3D11ShaderResourceView_Release(g_d3d_srv); g_d3d_srv = NULL; }
    psp_overlay_shutdown();
    if (g_d3d_tex) { ID3D11Texture2D_Release(g_d3d_tex); g_d3d_tex = NULL; }
    if (g_d3d_rtv) { ID3D11RenderTargetView_Release(g_d3d_rtv); g_d3d_rtv = NULL; }
    if (g_d3d_swapchain) { IDXGISwapChain_Release(g_d3d_swapchain); g_d3d_swapchain = NULL; }
    if (g_d3d_ctx) { ID3D11DeviceContext_Release(g_d3d_ctx); g_d3d_ctx = NULL; }
    if (g_d3d_dev) { ID3D11Device_Release(g_d3d_dev); g_d3d_dev = NULL; }
    psp_d3d11_unlock();
}

static uint64_t g_presented_seq = 0;

static void d3d11_present(HWND h) {
    if (!g_d3d_ctx || !g_d3d_swapchain || !g_d3d_rtv) return;

    int x0, y0, w, hh, cw, ch;
    calc_psp_viewport(h, &x0, &y0, &w, &hh, &cw, &ch);
    if (cw <= 0 || ch <= 0) return;

    psp_d3d11_lock();

    int src_w = W, src_h = H;
    ID3D11ShaderResourceView *src_srv = psp_d3d11_gpu_front_srv(&src_w, &src_h);
    if (!src_srv) {
        /* CPU framebuffer path (software backend or CPU-written FMV frame) */
        static uint64_t g_last_seq = 0;
        uint64_t seq = psp_display_frame_seq();
        if (seq != g_last_seq && psp_display_read(g_px) == 0) {
            g_last_seq = seq;
            D3D11_MAPPED_SUBRESOURCE mapped;
            HRESULT hr = ID3D11DeviceContext_Map(g_d3d_ctx, (ID3D11Resource*)g_d3d_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
            if (SUCCEEDED(hr)) {
                if (mapped.RowPitch == (UINT)(W * 4)) {
                    memcpy(mapped.pData, g_px, W * H * 4);
                } else {
                    const uint8_t *src = (const uint8_t*)g_px;
                    uint8_t *dst = (uint8_t*)mapped.pData;
                    for (int y = 0; y < H; y++) {
                        memcpy(dst + y * mapped.RowPitch, src + y * W * 4, W * 4);
                    }
                }
                ID3D11DeviceContext_Unmap(g_d3d_ctx, (ID3D11Resource*)g_d3d_tex, 0);
            }
        }
        src_srv = g_d3d_srv;
        src_w = W;
        src_h = H;
    }

    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_d3d_ctx, 0, 1, &null_srv);
    ID3D11DeviceContext_OMSetRenderTargets(g_d3d_ctx, 1, &g_d3d_rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(g_d3d_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(g_d3d_ctx, NULL, 0);

    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(g_d3d_ctx, g_d3d_rtv, black);

    D3D11_VIEWPORT vp;
    vp.TopLeftX = (FLOAT)x0;
    vp.TopLeftY = (FLOAT)y0;
    vp.Width = (FLOAT)w;
    vp.Height = (FLOAT)hh;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(g_d3d_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(g_d3d_ctx, g_d3d_rast);

    D3D11_MAPPED_SUBRESOURCE cb_map;
    if (g_d3d_cb && SUCCEEDED(ID3D11DeviceContext_Map(g_d3d_ctx, (ID3D11Resource*)g_d3d_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &cb_map))) {
        float *p = (float*)cb_map.pData;
        p[0] = (float)src_w; p[1] = (float)src_h; p[2] = (float)w; p[3] = (float)hh;
        ID3D11DeviceContext_Unmap(g_d3d_ctx, (ID3D11Resource*)g_d3d_cb, 0);
    }

    ID3D11SamplerState *samplers[2] = { g_d3d_sampler, g_d3d_sampler_linear };
    ID3D11DeviceContext_IASetInputLayout(g_d3d_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_d3d_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_d3d_ctx, g_d3d_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_d3d_ctx, g_d3d_ps[g_filter_mode], NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_d3d_ctx, 0, 1, &g_d3d_cb);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d_ctx, 0, 1, &src_srv);
    ID3D11DeviceContext_PSSetSamplers(g_d3d_ctx, 0, 2, samplers);

    ID3D11DeviceContext_Draw(g_d3d_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(g_d3d_ctx, 0, 1, &null_srv);

    psp_overlay_render(cw, ch);

    /* Present: game threadman paces at 59.94 Hz; respect runtime VSync toggle. */
    g_presented_seq = psp_display_frame_seq();
    IDXGISwapChain_Present(g_d3d_swapchain, g_vsync ? 1u : 0u, 0);
    psp_d3d11_unlock();
}

static void paint(HWND h) {
    if (g_d3d_dev && g_d3d_swapchain) {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        d3d11_present(h);
        EndPaint(h, &ps);
        return;
    }

    /* GDI Fallback */
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    int x0, y0, w, hh, cw, ch;
    calc_psp_viewport(h, &x0, &y0, &w, &hh, &cw, &ch);
    PatBlt(dc, 0, 0, cw, y0, BLACKNESS);
    PatBlt(dc, 0, y0 + hh, cw, ch - y0 - hh, BLACKNESS);
    PatBlt(dc, 0, 0, x0, ch, BLACKNESS);
    PatBlt(dc, x0 + w, 0, cw - x0 - w, ch, BLACKNESS);

    if (psp_display_read(g_px) == 0) {
        for (int i = 0; i < W * H; i++) {      /* 0xAABBGGRR to the DIB's BGRA */
            const uint32_t c = g_px[i];
            g_px[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
        }
        BITMAPINFO bi;
        ZeroMemory(&bi, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;            /* top-down */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, COLORONCOLOR);   /* nearest: crisp pixels */
        StretchDIBits(dc, x0, y0, w, hh, 0, 0, W, H, g_px, &bi, DIB_RGB_COLORS, SRCCOPY);
    } else {
        PatBlt(dc, x0, y0, w, hh, BLACKNESS);
    }
    EndPaint(h, &ps);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    {
        int handled = 0;
        LRESULT ores = psp_overlay_wndproc(h, msg, wp, lp, &handled);
        if (handled) return ores;
    }
    switch (msg) {
    case WM_TIMER: {
        if (psp_overlay_is_open()) {
            mouse_reset_buttons();
            psp_ctrl_set(0, 128, 128);
            InvalidateRect(h, NULL, FALSE);
            return 0;
        }
        uint8_t ax = 128, ay = 128;
        uint32_t b = pad(&ax, &ay);
        if (GetForegroundWindow() == h) b |= keyboard();   /* keys only when focused */
        uint32_t phys_b = b;
        uint8_t phys_ax = ax, phys_ay = ay;
        if (GetForegroundWindow() == h) {
            mouse_tick_update(&b, &ax, &ay, phys_b, phys_ax, phys_ay);
        }
        b |= psp_ctrl_get_injected();
        if (psp_overlay_take_exit_pulse()) b |= B_CROSS;
        psp_ctrl_set(b, ax, ay);
        uint64_t seq = psp_display_frame_seq();
        if (seq != g_presented_seq) {
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!psp_overlay_is_open()) {
            mouse_on_move(h, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_LBUTTONDOWN:
        if (!psp_overlay_is_open()) {
            mouse_on_button_down(h, PSP_MOUSE_BTN_LEFT, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_LBUTTONUP:
        if (!psp_overlay_is_open()) {
            mouse_on_button_up(h, PSP_MOUSE_BTN_LEFT, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_RBUTTONDOWN:
        if (!psp_overlay_is_open()) {
            mouse_on_button_down(h, PSP_MOUSE_BTN_RIGHT, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_RBUTTONUP:
        if (!psp_overlay_is_open()) {
            mouse_on_button_up(h, PSP_MOUSE_BTN_RIGHT, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_MBUTTONDOWN:
        if (!psp_overlay_is_open()) {
            mouse_on_button_down(h, PSP_MOUSE_BTN_MIDDLE, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_MBUTTONUP:
        if (!psp_overlay_is_open()) {
            mouse_on_button_up(h, PSP_MOUSE_BTN_MIDDLE, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (!psp_overlay_is_open()) {
            g_mouse.pending_wheel += (int)(short)HIWORD(wp);
            g_mouse.active = 1;
        }
        return 0;
    case WM_CAPTURECHANGED:
    case WM_KILLFOCUS:
        mouse_reset_buttons();
        return DefWindowProcA(h, msg, wp, lp);
    case WM_KEYDOWN:
        if (!(lp & (1 << 30)) && g_d3d_dev) {
            if (wp == VK_F11) {
                psp_window_set_fullscreen(!g_fullscreen);
                psp_config_save(NULL);
                return 0;
            }
        }
        return DefWindowProcA(h, msg, wp, lp);
    case WM_PAINT:
        paint(h);
        return 0;
    case WM_SIZE:
        if (g_d3d_swapchain && wp != SIZE_MINIMIZED) {
            d3d11_resize(LOWORD(lp), HIWORD(lp));
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        d3d11_cleanup();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcA(h, msg, wp, lp);
    }
}

static DWORD WINAPI window_main(LPVOID arg) {
    HANDLE ready = (HANDLE)arg;
    WNDCLASSA wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "psprecomp_window";
    RegisterClassA(&wc);

    /* Per-monitor pixels, not Windows' blurry bitmap stretch of a DPI-unaware
     * window. With no scale asked for, take the largest whole multiple that
     * fits most of the screen's height. */
    SetProcessDPIAware();
    if (g_scale <= 0) {
        RECT wa;
        SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
        g_scale = (int)((wa.bottom - wa.top) * 7 / 10 / H);
        if (g_scale < 1) g_scale = 1;
    }
    RECT r = { 0, 0, W * g_scale, H * g_scale };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND h = CreateWindowA(wc.lpszClassName, g_title, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                           NULL, NULL, wc.hInstance, NULL);
    if (!h) { InterlockedExchange(&g_closed, 1); SetEvent(ready); return 1; }
    g_hwnd = h;

    RECT cr;
    GetClientRect(h, &cr);
    if (d3d11_init(h, cr.right - cr.left, cr.bottom - cr.top) == 0) {
        printf("[D3D11] Hardware GPU presentation initialized successfully (%dx%d).\n", cr.right - cr.left, cr.bottom - cr.top);
    } else {
        printf("[D3D11] Warning: Hardware D3D11 initialization failed, using GDI fallback.\n");
    }
    if (psp_config_get()->fullscreen) {
        apply_fullscreen_state(h, 1);
    }

    SetTimer(h, 1, 16, NULL);
    SetEvent(ready);

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    InterlockedExchange(&g_closed, 1);
    return 0;
}

void psp_window_notify_frame(void) {
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

int psp_window_start(const char *title, int scale) {
    if (title) g_title = title;
    g_scale = scale;
    HANDLE ready = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, window_main, ready, 0, NULL);
    if (!t) { CloseHandle(ready); return -1; }
    WaitForSingleObject(ready, INFINITE);       /* the window exists, or failed */
    CloseHandle(ready);
    CloseHandle(t);
    return g_closed ? -1 : 0;
}

int psp_window_closed(void) { return g_closed != 0; }

#else

/* ponytail: no window off Windows yet; SDL2, as ps3recomp uses there, is the
 * obvious next step. */
void psp_window_notify_frame(void) {
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

int psp_window_start(const char *title, int scale) { (void)title; (void)scale; return -1; }
int psp_window_closed(void) { return 0; }
void psp_mouse_set_handler(psp_mouse_handler_fn fn) { (void)fn; }
void psp_mouse_get_state(psp_mouse_state *out_state) { if (out_state) memset(out_state, 0, sizeof(*out_state)); }
void psp_mouse_pulse_button(uint32_t psp_btn_mask, int ticks) { (void)psp_btn_mask; (void)ticks; }
void psp_ui_sprites_add(float x1, float y1, float x2, float y2, float u1, float v1, uint32_t tex_addr, uint32_t rgba) {
    (void)x1; (void)y1; (void)x2; (void)y2; (void)u1; (void)v1; (void)tex_addr; (void)rgba;
}
void psp_ui_sprites_flip(void) {}
int  psp_ui_sprites_snapshot(psp_ui_sprite *out_sprites, int max_sprites) {
    (void)out_sprites; (void)max_sprites; return 0;
}

#endif
