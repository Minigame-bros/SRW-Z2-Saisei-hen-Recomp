#ifndef PSPRECOMP_TEXT_HOOK_H
#define PSPRECOMP_TEXT_HOOK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSP_TEXT_HOOK_MAX_ITEMS 128
#define PSP_TEXT_HOOK_MAX_LEN   512

typedef struct {
    char     utf8[PSP_TEXT_HOOK_MAX_LEN];
    float    psp_x;     /* 0..480 PSP coordinate */
    float    psp_y;     /* 0..272 PSP coordinate */
    uint32_t rgba;      /* 0xAABBGGRR or IM_COL32 */
    float    font_px;   /* Base font size in PSP pixels (e.g. 12..16) */
    int      max_w;     /* Wrap width in PSP pixels (0 = no wrap) */
} psp_hd_text_item;

/* Initialize/shutdown the HD Text Hook subsystem. */
void psp_text_hook_init(void);
void psp_text_hook_shutdown(void);

/* Load or reload mods/lang/<pack>/text_hook.tsv (pass "default" to clear). */
int  psp_text_hook_load_pack(const char *pack);

/* Number of loaded translation entries in the active pack. */
int  psp_text_hook_entry_count(void);

/* Swap/clear the per-frame render queue (call once per game frame flip). */
void psp_text_hook_begin_frame(void);

/* Submit a guest string (Shift-JIS or ASCII/UTF-8) from a hooked game text draw call.
 * - If dump_text is enabled in config, logs unique strings to mods/lang/dump_text.tsv.
 * - If hd_text_hook is enabled and a translation exists (or force_hd != 0),
 *   queues an HD TrueType render item and returns 1 (caller should skip PSP bitmap draw).
 * - Otherwise returns 0 (caller falls back to original PSP bitmap draw). */
int  psp_text_hook_submit(const char *guest_str, float psp_x, float psp_y,
                          uint32_t rgba, float font_px, int max_w, int force_hd);

/* Copy the current frame's queued HD text items for D3D11/ImGui rendering.
 * Returns number of items copied (thread-safe). */
int  psp_text_hook_snapshot(psp_hd_text_item *out_items, int max_items);

/* Toggle a brief on-screen Vietnamese/Unicode HD text preview banner to verify rendering. */
void psp_text_hook_trigger_preview(int frames);

#ifdef __cplusplus
}
#endif

#endif
