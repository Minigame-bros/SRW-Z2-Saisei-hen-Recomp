#ifndef PSPRECOMP_OVERLAY_H
#define PSPRECOMP_OVERLAY_H

#include <stddef.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PSP_SD_DIALOG_NONE      = 0,
    PSP_SD_DIALOG_PENDING   = 1,
    PSP_SD_DIALOG_CONFIRMED = 2,
    PSP_SD_DIALOG_CANCELLED = 3
} psp_sd_dialog_state;

typedef enum {
    PSP_OVERLAY_TAB_GRAPHICS = 0,
    PSP_OVERLAY_TAB_AUDIO    = 1,
    PSP_OVERLAY_TAB_LANGUAGE = 2,
    PSP_OVERLAY_TAB_SAVES    = 3
} psp_overlay_tab;

#ifdef _WIN32
int     psp_overlay_init(HWND hwnd, void *d3d_dev, void *d3d_ctx);
void    psp_overlay_shutdown(void);
LRESULT psp_overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int *handled);
void    psp_overlay_render(int client_w, int client_h);
int     psp_overlay_is_open(void);
void    psp_overlay_toggle(void);
void    psp_overlay_open_tab(int tab);
void    psp_overlay_open_from_datainstall(void);
int     psp_overlay_take_exit_pulse(void);
int     psp_wic_load_rgba_png(const char *path, unsigned int **out_rgba, int *out_w, int *out_h);
int     psp_wic_save_rgba_png(const char *path, const unsigned int *rgba, int w, int h);
#endif

int     psp_overlay_sd_begin(int mode, const char *game_name,
                             const char *default_slot, const char *file_name);
int     psp_overlay_sd_poll(char *out_slot, size_t cap);
void    psp_overlay_sd_end(void);

#ifdef __cplusplus
}
#endif

#endif
