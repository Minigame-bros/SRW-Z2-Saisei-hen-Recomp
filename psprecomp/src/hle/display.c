/* psprecomp — sceDisplay.
 *
 * The PSP's display is a framebuffer address plus a pixel format, scanned out
 * at ~59.94 Hz. There is no blitting and no compositing: a game writes pixels
 * (usually via the GE) and tells sceDisplay where they are.
 *
 * That makes this small but pivotal — it is the first point in bring-up where
 * a recompiled game produces something you can *look at*. psp_display_capture()
 * exists for exactly that: dump whatever the game currently considers the
 * front buffer, and compare it against the same frame from an emulator.
 */

#include "psprecomp/hle.h"
#include "psprecomp/text_hook.h"
#include "psprecomp/window.h"
#include "psprecomp/render.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
extern void psp_d3d11_gpu_on_present(uint32_t fb_addr);
extern int  psp_d3d11_gpu_has_front(void);
extern void psp_window_notify_frame(void);
#endif

#define PSP_SCREEN_W 480
#define PSP_SCREEN_H 272

/* Pixel formats, as passed to sceDisplaySetFrameBuf. */
#define PSP_DISPLAY_PIXEL_FORMAT_565  0
#define PSP_DISPLAY_PIXEL_FORMAT_5551 1
#define PSP_DISPLAY_PIXEL_FORMAT_4444 2
#define PSP_DISPLAY_PIXEL_FORMAT_8888 3

static uint32_t g_fb_addr;
static uint32_t g_fb_width;      /* in pixels, the stride -- usually 512 */
static uint32_t g_fb_format;
static uint32_t g_mode, g_mode_w, g_mode_h;
static uint64_t g_vblank_count;

/* Completed front-buffer snapshot so the UI presentation thread never reads a
 * buffer while the game thread is mid-draw (prevents bottom-bar flicker). */
static uint32_t g_front_px[PSP_SCREEN_W * PSP_SCREEN_H];
static int      g_front_valid = 0;
static volatile uint64_t g_front_seq = 0;
#ifdef _WIN32
static CRITICAL_SECTION g_front_cs;
static int              g_front_cs_init = 0;
static void front_lock(void) {
    if (!g_front_cs_init) { InitializeCriticalSection(&g_front_cs); g_front_cs_init = 1; }
    EnterCriticalSection(&g_front_cs);
}
static void front_unlock(void) { LeaveCriticalSection(&g_front_cs); }
#else
static void front_lock(void) {}
static void front_unlock(void) {}
#endif

void psp_display_reset(void) {
    g_fb_addr = 0;
    g_fb_width = 512;
    g_fb_format = PSP_DISPLAY_PIXEL_FORMAT_8888;
    g_mode = 0;
    g_mode_w = PSP_SCREEN_W;
    g_mode_h = PSP_SCREEN_H;
    g_vblank_count = 0;
    g_front_valid = 0;
    g_front_seq = 0;
}

void psp_display_init(void) { psp_display_reset(); }

uint64_t psp_display_vblanks(void) { return g_vblank_count; }
uint64_t psp_display_frame_seq(void) { return g_front_seq; }
uint32_t psp_display_framebuffer(void) { return g_fb_addr; }

/* Write the current framebuffer as a binary PPM. Returns 0 on success, -1 if
 * no framebuffer has been set yet (which is itself worth knowing during
 * bring-up: the game never got as far as showing anything). */
int psp_display_capture(const char *path) {
    psp_ge_wait_idle();
    static uint32_t px[PSP_SCREEN_W * PSP_SCREEN_H];
    if (psp_display_read(px) != 0) return -1;

    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", PSP_SCREEN_W, PSP_SCREEN_H);
    for (int i = 0; i < PSP_SCREEN_W * PSP_SCREEN_H; i++) {
        const uint32_t c = px[i];
        uint8_t rgb[3] = { (uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16) };
        fwrite(rgb, 1, 3, f);            /* PPM is RGB; alpha is dropped */
    }
    fclose(f);
    return 0;
}

/* The front buffer, converted, for a window or a capture. Read while the game
 * runs: a frame being drawn into the *back* buffer is never seen, which is the
 * point of the game double-buffering. */
static void capture_front_snapshot(void) {
    const uint32_t addr = g_fb_addr, stride = g_fb_width, fmt = g_fb_format;
    if (!addr) return;
    const int bpp = (fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) ? 4 : 2;
    const uint8_t *ptr = (const uint8_t *)psp_mem_ptr(addr, (stride * 271 + PSP_SCREEN_W) * (uint32_t)bpp);
    front_lock();
    if (ptr && fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) {
        for (int y = 0; y < PSP_SCREEN_H; y++) {
            memcpy(&g_front_px[y * PSP_SCREEN_W], ptr + (uint32_t)(y * stride) * 4u, PSP_SCREEN_W * 4u);
        }
    } else {
        for (int y = 0; y < PSP_SCREEN_H; y++) {
            for (int x = 0; x < PSP_SCREEN_W; x++) {
                uint32_t at = addr + (uint32_t)(y * (int)stride + x) * (uint32_t)bpp;
                uint32_t px = (bpp == 4) ? psp_read32(at) : psp_read16(at);
                g_front_px[y * PSP_SCREEN_W + x] = psp_color_expand(px, (int)fmt);
            }
        }
    }
    g_front_valid = 1;
    g_front_seq++;
    front_unlock();
}

int psp_display_read(uint32_t *out) {
    if (!g_fb_addr) return -1;
    if (g_front_valid) {
        front_lock();
        memcpy(out, g_front_px, sizeof(g_front_px));
        front_unlock();
        return 0;
    }
    psp_ge_wait_idle();
    const uint32_t addr = g_fb_addr, stride = g_fb_width, fmt = g_fb_format;
    const int bpp = (fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) ? 4 : 2;
    const uint8_t *ptr = (const uint8_t *)psp_mem_ptr(addr, (stride * 271 + PSP_SCREEN_W) * (uint32_t)bpp);
    if (ptr && fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) {
        for (int y = 0; y < PSP_SCREEN_H; y++) {
            memcpy(&out[y * PSP_SCREEN_W], ptr + (uint32_t)(y * stride) * 4u, PSP_SCREEN_W * 4u);
        }
        return 0;
    }
    for (int y = 0; y < PSP_SCREEN_H; y++) {
        for (int x = 0; x < PSP_SCREEN_W; x++) {
            uint32_t at = addr + (uint32_t)(y * (int)stride + x) * (uint32_t)bpp;
            uint32_t px = (bpp == 4) ? psp_read32(at) : psp_read16(at);
            out[y * PSP_SCREEN_W + x] = psp_color_expand(px, (int)fmt);
        }
    }
    return 0;
}

/* ---- the calls ----------------------------------------------------------- */

static void hle_SetMode(void) {
    g_mode   = psp_arg(0);
    g_mode_w = psp_arg(1);
    g_mode_h = psp_arg(2);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetFrameBuf(void) {
    /* (topaddr, bufferwidth, pixelformat, sync) */
    psp_ge_wait_idle();
    g_fb_addr   = psp_arg(0);
    g_fb_width  = psp_arg(1);
    g_fb_format = psp_arg(2);
    if (!g_fb_width) g_fb_width = 512;
#ifdef _WIN32
    psp_d3d11_gpu_on_present(g_fb_addr);
    if (!psp_d3d11_gpu_has_front()) {
        capture_front_snapshot();
    } else {
        front_lock();
        g_front_valid = 0;
        g_front_seq++;
        front_unlock();
    }
#else
    capture_front_snapshot();
#endif
    psp_text_hook_begin_frame();
    psp_ui_sprites_flip();
    psp_ret(SCE_KERNEL_ERROR_OK);
}

extern void psp_threadman_frame_pace(void);

/* There is no scanout, so a vblank wait does not wait for one: it bumps the
 * counter and gives the CPU away. A game's main loop is usually
 * `render(); WaitVblank();`, which means this counter is the frame number --
 * the most useful single number to have during bring-up, because it tells you
 * whether the game is looping or stuck -- and the yield is what lets the
 * threads that feed that loop run. */
static void wait_vblank_n(uint32_t count) {
    if (count < 1) count = 1;
    static int perf_init = 0, perf_on = 0;
    static LARGE_INTEGER perf_freq, last_report, last_end;
    static double acc_ge_ms = 0.0, acc_cpu_ms = 0.0;
    static int acc_frames = 0;
    if (!perf_init) {
        perf_init = 1;
        const char *e = getenv("PSPRECOMP_PERF");
        perf_on = (e && e[0] == '1');
        if (perf_on) {
            QueryPerformanceFrequency(&perf_freq);
            QueryPerformanceCounter(&last_report);
            last_end = last_report;
        }
    }
    LARGE_INTEGER t0, t1;
    if (perf_on) QueryPerformanceCounter(&t0);
    psp_ge_wait_idle();
    if (perf_on) {
        QueryPerformanceCounter(&t1);
        acc_cpu_ms += (double)(t0.QuadPart - last_end.QuadPart) * 1000.0 / (double)perf_freq.QuadPart;
        acc_ge_ms  += (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)perf_freq.QuadPart;
        acc_frames++;
        double el = (double)(t1.QuadPart - last_report.QuadPart) * 1000.0 / (double)perf_freq.QuadPart;
        if (el >= 2000.0) {
            uint64_t px = psp_render_pixels();
            psp_render_reset_pixels();
            fprintf(stderr, "[PERF] %.1f FPS | cpu=%.1fms/f | ge_wait=%.1fms/f | %.2f Mpix/s\n",
                    acc_frames * 1000.0 / el, acc_cpu_ms / acc_frames, acc_ge_ms / acc_frames,
                    (double)px / (el * 1000.0));
            acc_cpu_ms = acc_ge_ms = 0.0;
            acc_frames = 0;
            last_report = t1;
        }
    }
    g_vblank_count += count;
    /* A frame boundary is the guest asking for time to pass, so it is the third
     * point where an interrupt is delivered (src/hle/intrman.c) -- and, on one
     * CPU, the most natural place to hand the CPU over. */
    psp_threadman_frame_wait_n(count);
    psp_threadman_frame_pace_n(count);
    if (perf_on) QueryPerformanceCounter(&last_end);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_WaitVblank(void) {
    wait_vblank_n(1);
}

static void hle_WaitVblankMulti(void) {
    wait_vblank_n(psp_arg(0));
}

static void hle_GetFramePerSec(void) {
    psp_cpu.f[0] = 59.94005994f;
    psp_ret(0);
}

void psp_display_register(void) {
    psp_hle_register(0x0E20F177, "sceDisplay", "sceDisplaySetMode",                 hle_SetMode);
    psp_hle_register(0x77ED8B3A, "sceDisplay", "sceDisplayWaitVblankStartMultiCB",   hle_WaitVblankMulti);
    psp_hle_register(0x8EB52C32, "sceDisplay", "sceDisplayWaitVblankStartCB",        hle_WaitVblank);
    psp_hle_register(0x40F1469E, "sceDisplay", "sceDisplayWaitVblankStartMulti",     hle_WaitVblankMulti);
    psp_hle_register(0x289D82FE, "sceDisplay", "sceDisplaySetFrameBuf",       hle_SetFrameBuf);
    psp_hle_register(0x36CDFADE, "sceDisplay", "sceDisplayWaitVblank",        hle_WaitVblank);
    psp_hle_register(0x984C27E7, "sceDisplay", "sceDisplayWaitVblankStart",   hle_WaitVblank);
    psp_hle_register(0x46F186C3, "sceDisplay", "sceDisplayWaitVblankStartCB", hle_WaitVblank);
    psp_hle_register(0xDBA6C4C4, "sceDisplay", "sceDisplayGetFramePerSec",    hle_GetFramePerSec);
}
