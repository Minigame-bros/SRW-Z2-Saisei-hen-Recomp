/* SRW Z2 Saisei-hen — State-aware Native PC Mouse Handler (100% Direct RAM)
 *
 * Zero auto Up/Down button spamming: every supported screen writes its live
 * cursor index directly to guest RAM via exact engine heartbeats:
 *   - Main Menu (State=7, Sub=2)  : Direct RAM cursor (0x08DE6C04) + anim (0x08DE808A)
 *   - Unit / Map COMMAND popups   : Direct RAM cursor via 088744E0 / 088765BC / 0887DA20
 *   - Battle Forecast (4 buttons) : Direct RAM cursor via 088B5E58 / 088B0A84
 *   - Weapon Select (ListCursor)  : Direct RAM cursor (lc + 8) via 088A0BDC
 *   - Battle Map (Free / Move)    : Instant tile teleport (088A6984), wheel zoom, 60fps drag pan
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "psprecomp/config.h"
#include "psprecomp/cpu.h"
#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "psprecomp/window.h"

extern void psp_func_088D3070(void);
extern void psp_func_0897E2B8(void);
extern void psp_func_0897E3D0(void);
extern void psp_func_0883F868(void);
extern void psp_func_0883F8F0(void);
extern void psp_func_088B4E68(void);
extern void psp_func_088B4AFC(void);
extern void psp_func_088B4AB4(void);
extern void psp_ctrl_set_guest_hook(void (*fn)(void));

/* PSP button bits (matching window.c / SceCtrlData.Buttons) */
enum {
    SRW_B_SELECT   = 0x0001u,
    SRW_B_START    = 0x0008u,
    SRW_B_UP       = 0x0010u,
    SRW_B_RIGHT    = 0x0020u,
    SRW_B_DOWN     = 0x0040u,
    SRW_B_LEFT     = 0x0080u,
    SRW_B_L        = 0x0100u,
    SRW_B_R        = 0x0200u,
    SRW_B_TRIANGLE = 0x1000u,
    SRW_B_CIRCLE   = 0x2000u,
    SRW_B_CROSS    = 0x4000u,
    SRW_B_SQUARE   = 0x8000u,
};

/* ---- Known SRW Z2 RAM addresses ------------------------------------------ */
#define SRW_ADDR_STATE          0x08DE6BBCu /* 0x08DE0000 + 27580 (uint32_t) */
#define SRW_ADDR_SUB            0x08DE6C00u /* 0x08DE0000 + 27648 (int16_t)  */
#define SRW_ADDR_TITLE_CURSOR   0x08DE6C04u /* 0x08DE0000 + 27652 (int16_t: 0..4) */
#define SRW_ADDR_SUB2           0x08DE6C06u /* 0x08DE0000 + 27654 (int16_t)  */
#define SRW_ADDR_TITLE_READY    0x08DE6C20u /* 0x08DE0000 + 27680 (int16_t: >=3 ready) */
#define SRW_ADDR_TITLE_ANIM     0x08DE808Au /* 0x08DF0000 - 32630 (int16_t)  */
#define SRW_ADDR_TITLE_ANIM_TBL 0x08B395ACu /* 0x08B40000 - 27220 (uint16_t[5]) */
#define SRW_ADDR_LIB_ANIM_TBL   0x08B395E0u /* 0x08B40000 - 27168 (uint16_t[5]) */

#define SRW_ADDR_MAP_HIDDEN     0x08E4EA74u /* 0x08E50000 - 5516 (uint32_t: 0 = map active) */
#define SRW_ADDR_MAP_VIEW_PTR   0x08E4EA8Cu /* 0x08E50000 - 5492 (ptr -> map_view) */
#define SRW_ADDR_MAP_CTRL_PTR   0x08E4EA90u /* 0x08E50000 - 5488 (ptr -> map_ctrl) */
#define SRW_ADDR_MAP_W          0x08E52A94u /* 0x08E50000 + 10900 (uint16_t) */
#define SRW_ADDR_MAP_H          0x08E52A96u /* 0x08E50000 + 10902 (uint16_t) */
#define SRW_ADDR_MAP_TILE_IDX   0x08E53F48u /* 0x08E50000 + 16200 (uint32_t: y*w + x) */

typedef struct {
    float x1, y1, x2, y2;
} srw_rect;

/* Exact 480x272 hitboxes for Main Menu (State=7, Sub=2) */
static const srw_rect g_main_menu_rects[5] = {
    {  16.0f, 112.0f, 246.0f, 138.0f }, /* 0: Start       */
    {  45.0f, 139.0f, 275.0f, 165.0f }, /* 1: Load        */
    {  74.0f, 166.0f, 304.0f, 193.0f }, /* 2: Continue    */
    { 103.0f, 194.0f, 326.0f, 220.0f }, /* 3: Library     */
    { 132.0f, 221.0f, 360.0f, 248.0f }, /* 4: DataInstall */
};

/* Exact 480x272 hitboxes for Library Sub-Menu (State=7, Sub=4) */
static const srw_rect g_library_menu_rects[5] = {
    { 132.0f, 122.0f, 342.0f, 149.0f }, /* 0: Robo-Library  */
    { 158.0f, 149.0f, 368.0f, 176.0f }, /* 1: Char-Library  */
    { 184.0f, 176.0f, 394.0f, 203.0f }, /* 2: Glossary      */
    { 210.0f, 203.0f, 420.0f, 230.0f }, /* 3: SoundSelect   */
    { 236.0f, 230.0f, 446.0f, 257.0f }, /* 4: ScenarioChart */
};

/* Exact 480x272 hitboxes for Battle Forecast (Start / Anim: Skip / Support / Spirit) */
static const srw_rect g_forecast_rects[4] = {
    { 180.0f, 160.0f, 300.0f, 186.0f }, /* 0: Start       */
    { 180.0f, 186.0f, 300.0f, 212.0f }, /* 1: Anim: Skip  */
    { 180.0f, 212.0f, 300.0f, 238.0f }, /* 2: Support     */
    { 180.0f, 238.0f, 300.0f, 264.0f }, /* 3: Spirit      */
};

/* Weapon Select bottom-right [Square: Ds] button */
static const srw_rect g_weapon_ds_rect = { 390.0f, 250.0f, 442.0f, 272.0f };

/* Spirit 2-column bottom buttons */
static const srw_rect g_spirit_start_rect = { 248.0f, 250.0f, 326.0f, 272.0f };
static const srw_rect g_spirit_mrk_rect   = { 396.0f, 250.0f, 446.0f, 272.0f };

/* Spirit Pilot List bottom sort button */
static const srw_rect g_spirit2_srt_rect  = { 284.0f, 250.0f, 348.0f, 272.0f };

/* Support Weapon top buttons: Circle:OK, Triangle:Wp, Square:Ab */
static const srw_rect g_support_ok_rect   = { 234.0f, 10.0f, 280.0f, 32.0f };
static const srw_rect g_support_wp_rect   = { 308.0f, 10.0f, 358.0f, 32.0f };
static const srw_rect g_support_ab_rect   = { 382.0f, 10.0f, 432.0f, 32.0f };

/* Encyclopedia (RoboDx / CharDx / Glossary) top buttons */
static const srw_rect g_enc_kana_rect     = { 186.0f,  7.0f, 301.0f, 24.0f };
static const srw_rect g_enc_page_rect     = { 416.0f, 18.0f, 472.0f, 38.0f };
/* CharDx Detail top-right buttons: O:Portr, Square:Line */
static const srw_rect g_chardx_portr_rect = { 400.0f, 22.0f, 472.0f, 45.0f };
static const srw_rect g_chardx_line_rect  = { 400.0f, 46.0f, 472.0f, 68.0f };

/* Sound Select top buttons */
static const srw_rect g_snd_ok_rect       = { 264.0f, 10.0f, 312.0f, 26.0f };
static const srw_rect g_snd_back_rect     = { 324.0f, 10.0f, 372.0f, 26.0f };
static const srw_rect g_snd_page_rect     = { 382.0f, 10.0f, 456.0f, 26.0f };

/* Scenario Chart top buttons */
static const srw_rect g_chart_ok_rect     = { 265.0f,  5.0f, 310.0f, 18.0f };
static const srw_rect g_chart_bk_rect     = { 320.0f,  5.0f, 357.0f, 18.0f };
static const srw_rect g_chart_spd_rect    = { 364.0f,  5.0f, 429.0f, 18.0f };
static const srw_rect g_chart_map_rect    = { 305.0f, 22.0f, 467.0f, 36.0f };

/* Exact 480x272 hitboxes for Intermission Main Menu (0..12) */
static const srw_rect g_intermission_rects[13] = {
    /* Col 0: PILOT */
    { 124.0f,  61.0f, 219.0f,  82.0f }, /*  0: Pilots   */
    { 124.0f,  85.0f, 219.0f, 106.0f }, /*  1: Train    */
    { 124.0f, 109.0f, 219.0f, 130.0f }, /*  2: Change   */
    { 124.0f, 133.0f, 219.0f, 154.0f }, /*  3: Suborder */
    /* Col 1: ROBOT */
    { 234.0f,  61.0f, 329.0f,  82.0f }, /*  4: Mech     */
    { 234.0f,  85.0f, 329.0f, 106.0f }, /*  5: Upgrade  */
    { 234.0f, 109.0f, 329.0f, 130.0f }, /*  6: Equip    */
    { 234.0f, 133.0f, 329.0f, 154.0f }, /*  7: Swap     */
    /* Col 2: SUPPORT */
    { 344.0f,  61.0f, 439.0f,  82.0f }, /*  8: Search   */
    { 344.0f,  85.0f, 439.0f, 106.0f }, /*  9: Setup    */
    { 344.0f, 109.0f, 439.0f, 130.0f }, /* 10: Save     */
    { 344.0f, 133.0f, 439.0f, 154.0f }, /* 11: Load     */
    /* Bottom */
    { 228.0f, 160.0f, 335.0f, 182.0f }, /* 12: Next Map */
};

/* Intermission 9-row list common buttons */
static const srw_rect g_inter_page_rect   = { 396.0f,  10.0f, 456.0f,  34.0f };
static const srw_rect g_inter_srt_rect    = { 284.0f, 250.0f, 350.0f, 272.0f };
static const srw_rect g_inter_ab_rect     = { 382.0f, 250.0f, 434.0f, 272.0f };

/* Status 4-Tab (Unit / Pilot / Mech / Weapon) buttons */
static const srw_rect g_status_subc_rect  = { 166.0f, 250.0f, 268.0f, 272.0f };
static const srw_rect g_status_ch_rect    = { 276.0f, 250.0f, 344.0f, 272.0f };
static const srw_rect g_status_ds_rect    = { 382.0f, 250.0f, 434.0f, 272.0f };
static const srw_rect g_status_wp_arr     = { 230.0f, 168.0f, 264.0f, 188.0f };

/* Equip Unit Detail buttons */
static const srw_rect g_equip_tf_rect     = { 130.0f,   6.0f, 176.0f,  26.0f };
static const srw_rect g_equip_page_rect   = { 336.0f,  40.0f, 388.0f,  58.0f };
static const srw_rect g_equip_cat_l_rect  = { 268.0f, 186.0f, 345.0f, 208.0f };
static const srw_rect g_equip_cat_r_rect  = { 346.0f, 186.0f, 448.0f, 208.0f };

/* Train 3-Tab (Stats / Skill / Terr) buttons */
static const srw_rect g_train_tab_rects[3] = {
    { 158.0f, 8.0f, 252.0f, 26.0f }, /* 0: Stats */
    { 254.0f, 8.0f, 348.0f, 26.0f }, /* 1: Skill */
    { 350.0f, 8.0f, 444.0f, 26.0f }, /* 2: Terr  */
};
static const srw_rect g_train_ok_rect     = {  28.0f,   6.0f,  86.0f,  24.0f };
static const srw_rect g_train_sk_pg_rect  = { 344.0f,  92.0f, 398.0f, 110.0f };

/* Suborder (SubCmd) hitboxes (Hình 1, 2, 3) */
static const srw_rect g_subcmd_rects[5] = {
    {   2.0f,  48.0f, 160.0f,  72.0f }, /* 0: Train */
    {   2.0f,  74.0f, 160.0f,  96.0f }, /* 1: Guard */
    {   2.0f,  98.0f, 160.0f, 120.0f }, /* 2: Sim   */
    {   2.0f, 122.0f, 160.0f, 144.0f }, /* 3: Fund  */
    {   2.0f, 162.0f, 160.0f, 184.0f }, /* 4: Run All / RunSingle */
};
static const srw_rect g_subcmd_fill_rect  = { 176.0f, 252.0f, 244.0f, 272.0f };
static const srw_rect g_subcmd_mode_rect  = { 304.0f, 252.0f, 424.0f, 272.0f };
static const srw_rect g_sub_title_rect    = {  16.0f,   4.0f, 164.0f,  26.0f };
static const srw_rect g_sub_se_rect       = {  20.0f,  24.0f,  60.0f,  42.0f };
static const srw_rect g_sub_bk_rect       = {  90.0f,  24.0f, 134.0f,  42.0f };
static const srw_rect g_sub_page_rect     = { 196.0f,  30.0f, 258.0f,  48.0f };
static const srw_rect g_sub_order_rect    = { 160.0f, 252.0f, 258.0f, 272.0f };
static const srw_rect g_sub_srt_rect      = { 304.0f, 252.0f, 368.0f, 272.0f };
static const srw_rect g_sub_ab_rect       = { 396.0f, 252.0f, 446.0f, 272.0f };

/* Search 3-Tab (Spirit / Skill / Tech) & 3 Result Screens (Hình 4..9) */
static const srw_rect g_search_tab_rects[3] = {
    {  60.0f, 2.0f, 158.0f, 24.0f }, /* 0: Spirit */
    { 190.0f, 2.0f, 288.0f, 24.0f }, /* 1: Skill  */
    { 320.0f, 2.0f, 418.0f, 24.0f }, /* 2: Tech   */
};
static const srw_rect g_search_pg_arrow   = { 456.0f, 100.0f, 479.0f, 136.0f };
static const srw_rect g_search_pg_btn     = { 160.0f, 252.0f, 256.0f, 272.0f };
static const srw_rect g_search_find_btn   = { 286.0f, 252.0f, 358.0f, 272.0f };
static const srw_rect g_search_res_pg     = { 388.0f,   6.0f, 468.0f,  26.0f };

/* Setup / Library Popup, SETUP-SYSTEM, BGM Set, SELECT-LIBRARY (Hình 1..4) */
static const srw_rect g_setup_pop_rects[2] = {
    { 360.0f, 114.0f, 446.0f, 134.0f }, /* 0: Setup   */
    { 360.0f, 138.0f, 446.0f, 158.0f }, /* 1: Library */
};
static const srw_rect g_setup_pop_box     = { 348.0f, 102.0f, 460.0f, 168.0f };
static const srw_rect g_setup_done_rect   = { 342.0f,  24.0f, 396.0f,  42.0f };
static const srw_rect g_setup_voice_pl    = { 136.0f,  86.0f, 178.0f, 106.0f };
static const srw_rect g_lib_ok_rect       = { 250.0f,  24.0f, 288.0f,  42.0f };
static const srw_rect g_lib_bk_rect       = { 342.0f,  24.0f, 382.0f,  42.0f };
static const srw_rect g_bgm_ok_rect       = { 210.0f,   4.0f, 248.0f,  22.0f };
static const srw_rect g_bgm_pl_rect       = { 262.0f,   4.0f, 298.0f,  22.0f };
static const srw_rect g_bgm_def_rect      = { 314.0f,   4.0f, 356.0f,  22.0f };
static const srw_rect g_bgm_page_rect     = { 406.0f,   4.0f, 468.0f,  24.0f };
static const srw_rect g_bgm_srt_rect      = { 364.0f, 252.0f, 432.0f, 272.0f };

#define SRW_ADDR_SUBCMD_PTR     0x08ED0070u /* 0x08ED0000 + 112 (ptr -> sub_mgr) */
#define SRW_ADDR_SETUP_POP_OPEN 0x08E57224u /* 0x08E50000 + 29220 (int32_t: 1=open) */
#define SRW_ADDR_SETUP_POP_CUR  0x08E57228u /* 0x08E50000 + 29224 (int32_t: 0/1) */

#define SRW_ADDR_SND_SEL_PTR   0x08ED0380u /* 0x08ED0000 + 896 */
#define SRW_ADDR_CHART_ROW_TBL 0x08CB5687u /* 0x08CB0000 + 22151 */
#define SRW_ADDR_INTER_CURSOR  0x08E57230u /* 0x08E50000 + 29232 (int16_t: 0..12) */
#define SRW_ADDR_STATUS_TAB    0x08E57232u /* 0x08E50000 + 29234 (int16_t: 0..3) */
#define SRW_ADDR_WP_ROW        0x08E397A8u /* 0x08E40000 - 26712 (int16_t) */
#define SRW_ADDR_WP_MAX_PG     0x08E397ACu /* 0x08E40000 - 26708 (int16_t) */
#define SRW_ADDR_WP_CUR_PG     0x08E397AEu /* 0x08E40000 - 26706 (int16_t) */
#define SRW_ADDR_WP_VIS_CNT    0x08E397B0u /* 0x08E40000 - 26704 (int16_t) */
#define SRW_ADDR_ASSIGN_PAGE   0x08E60AECu /* 0x08E60000 + 2796  (int8_t: page) */
#define SRW_ADDR_ASSIGN_TOTAL  0x08E60AFCu /* 0x08E60000 + 2812  (int32_t: total) */
#define SRW_ADDR_ASSIGN_ROW    0x08E60B04u /* 0x08E60000 + 2820  (int32_t: 0..8) */
#define SRW_ADDR_EQUIP_SLOT    0x08E604B0u /* 0x08E60000 + 1200  (int32_t: 0..N-1) */
#define SRW_ADDR_EQUIP_PT_PG   0x08E604A3u /* 0x08E60000 + 1187  (int8_t: page) */
#define SRW_ADDR_EQUIP_PT_ROW  0x08E604B4u /* 0x08E60000 + 1204  (int32_t: 0..5) */
#define SRW_ADDR_EQUIP_PT_TOT  0x08E60508u /* 0x08E60000 + 1288  (int32_t: total) */
#define SRW_ADDR_SWAP_PK_CUR   0x08E60BB8u /* 0x08E60000 + 3000  (int32_t: cur) */
#define SRW_ADDR_SWAP_PK_CNT   0x08E60BBCu /* 0x08E60000 + 3004  (int32_t: count) */
#define SRW_ADDR_TRAIN_TAB     0x08E57A08u /* 0x08E50000 + 31240 (int32_t: 0..2) */
#define SRW_ADDR_TRAIN_STATS   0x08E57A40u /* 0x08E50000 + 31296 (int16_t: 0..5) */
#define SRW_ADDR_TRAIN_SK_TOT  0x08E57A48u /* 0x08E50000 + 31304 (int32_t: total) */
#define SRW_ADDR_TRAIN_SK_PG   0x08E57A4Cu /* 0x08E50000 + 31308 (int32_t: page) */
#define SRW_ADDR_TRAIN_SK_ROW  0x08E57A54u /* 0x08E50000 + 31316 (int32_t: 0..6) */
#define SRW_ADDR_TRAIN_SK_REP  0x08E57A58u /* 0x08E50000 + 31320 (int32_t: 0..7) */
#define SRW_ADDR_TRAIN_TERR    0x08E57A68u /* 0x08E50000 + 31336 (int32_t: 0..3) */

static int g_mouse_debug = -1;
static int g_wheel_vert_q = 0;
static int g_wheel_lr_q   = 0;
static int g_step_cooldown = 0;

/* Authentic SRW Z2 cursor move SE (SE ID 0 via 0x088D3070 on guest CPU thread) */
#define SRW_ADDR_SOUND_MGR_PTR 0x08ECF7A4u /* 0x08ED0000 - 2140 */
static volatile LONG     g_pending_cursor_se = 0;
static uint64_t          g_last_se_vblank    = 0;

/* Pending Encyclopedia visual refresh (executed on guest CPU thread) */
static volatile LONG     g_pending_enc_refresh = 0;
static volatile uint32_t g_pending_enc_list    = 0;
static volatile uint32_t g_pending_enc_grid    = 0;
static volatile int      g_pending_enc_slot    = -1;
static volatile int      g_pending_enc_page    = -1; /* >=0 means turn page via 0x0897E3D0 */
static volatile LONG     g_pending_wp_scroll   = 0;  /* +1 next page, -1 prev page */
static volatile LONG     g_pending_search_op   = 0;  /* 1=set_tab, 2=next_pg, 3=prev_pg */
static volatile uint32_t g_pending_search_obj  = 0;
static volatile int      g_pending_search_tab  = 0;

static void queue_cursor_se(void) {
    uint64_t now = psp_display_vblanks();
    if (now >= g_last_se_vblank && (now - g_last_se_vblank) < 2u) return;
    g_last_se_vblank = now;
#ifdef _WIN32
    InterlockedExchange(&g_pending_cursor_se, 1);
#else
    g_pending_cursor_se = 1;
#endif
}

static void queue_enc_slot_refresh(uint32_t list_obj, uint32_t grid_obj, int slot) {
    g_pending_enc_list = list_obj;
    g_pending_enc_grid = grid_obj;
    g_pending_enc_slot = slot;
    g_pending_enc_page = -1;
#ifdef _WIN32
    InterlockedExchange(&g_pending_enc_refresh, 1);
#else
    g_pending_enc_refresh = 1;
#endif
    queue_cursor_se();
}

static void queue_enc_page_turn(uint32_t list_obj, uint32_t grid_obj, int new_page, int new_slot) {
    g_pending_enc_list = list_obj;
    g_pending_enc_grid = grid_obj;
    g_pending_enc_slot = new_slot;
    g_pending_enc_page = new_page;
#ifdef _WIN32
    InterlockedExchange(&g_pending_enc_refresh, 1);
#else
    g_pending_enc_refresh = 1;
#endif
    queue_cursor_se();
}

static void srwz2_guest_ctrl_hook(void) {
    int do_enc = 0;
#ifdef _WIN32
    do_enc = (InterlockedExchange(&g_pending_enc_refresh, 0) != 0);
#else
    if (g_pending_enc_refresh) { g_pending_enc_refresh = 0; do_enc = 1; }
#endif
    if (do_enc) {
        uint32_t list_obj = g_pending_enc_list;
        uint32_t grid_obj = g_pending_enc_grid;
        int slot          = g_pending_enc_slot;
        int new_page      = g_pending_enc_page;
        if (list_obj >= 0x08800000u && list_obj < 0x0A000000u && psp_mem_ptr(list_obj, 96) &&
            grid_obj >= 0x08800000u && grid_obj < 0x0A000000u && psp_mem_ptr(grid_obj, 16) &&
            slot >= 0 && slot < 64) {
            psp_write8(grid_obj + 4u, (uint8_t)slot);

            psp_cpu_state saved = psp_cpu;
            psp_frame host_frame;
            host_frame.ret  = 0u;
            host_frame.prev = psp_cpu.frame;
            psp_cpu.frame   = &host_frame;
            psp_cpu.unwind  = 0u;
            if (new_page >= 0) {
                /* Turn page directly via 0x0897E3D0 (reloads list + calls 0x0897E2B8) */
                psp_cpu.r[PSP_REG_RA] = 0u;
                psp_cpu.r[PSP_REG_A0] = list_obj;
                psp_cpu.r[PSP_REG_A1] = (uint32_t)new_page;
                psp_func_0897E3D0();
            } else {
                /* Update red highlight bar + Series footer text synchronously */
                psp_cpu.r[PSP_REG_RA] = 0u;
                psp_cpu.r[PSP_REG_A0] = list_obj;
                psp_func_0897E2B8();
            }
            psp_cpu = saved;
        }
    }

    int wp_dir = 0;
#ifdef _WIN32
    wp_dir = (int)InterlockedExchange(&g_pending_wp_scroll, 0);
#else
    if (g_pending_wp_scroll) { wp_dir = (int)g_pending_wp_scroll; g_pending_wp_scroll = 0; }
#endif
    if (wp_dir != 0) {
        psp_cpu_state saved = psp_cpu;
        psp_frame host_frame;
        host_frame.ret  = 0u;
        host_frame.prev = psp_cpu.frame;
        psp_cpu.frame   = &host_frame;
        psp_cpu.unwind  = 0u;
        psp_cpu.r[PSP_REG_RA] = 0u;
        if (wp_dir > 0) psp_func_0883F868();
        else            psp_func_0883F8F0();
        uint32_t changed = psp_cpu.r[PSP_REG_V0];
        psp_cpu = saved;
        if (changed) {
            queue_cursor_se();
        }
    }

    int srch_op = 0;
#ifdef _WIN32
    srch_op = (int)InterlockedExchange(&g_pending_search_op, 0);
#else
    if (g_pending_search_op) { srch_op = (int)g_pending_search_op; g_pending_search_op = 0; }
#endif
    if (srch_op != 0) {
        uint32_t s0 = g_pending_search_obj;
        int ntab    = g_pending_search_tab;
        if (s0 >= 0x08800000u && s0 < 0x0A000000u && psp_mem_ptr(s0, 608)) {
            psp_cpu_state saved = psp_cpu;
            psp_frame host_frame;
            host_frame.ret  = 0u;
            host_frame.prev = psp_cpu.frame;
            psp_cpu.frame   = &host_frame;
            psp_cpu.unwind  = 0u;
            psp_cpu.r[PSP_REG_RA] = 0u;
            if (srch_op == 1 && ntab >= 0 && ntab <= 2) {
                psp_write32(s0 + 184u, (uint32_t)ntab);
                psp_cpu.r[PSP_REG_A0] = s0;
                psp_cpu.r[PSP_REG_A1] = (uint32_t)ntab;
                psp_func_088B4E68();
                psp_cpu = saved;
                queue_cursor_se();
            } else if (srch_op == 2) {
                psp_cpu.r[PSP_REG_A0] = s0;
                psp_func_088B4AFC();
                uint32_t changed = psp_cpu.r[PSP_REG_V0];
                psp_cpu = saved;
                if (changed) queue_cursor_se();
            } else if (srch_op == 3) {
                psp_cpu.r[PSP_REG_A0] = s0;
                psp_func_088B4AB4();
                uint32_t changed = psp_cpu.r[PSP_REG_V0];
                psp_cpu = saved;
                if (changed) queue_cursor_se();
            } else {
                psp_cpu = saved;
            }
        }
    }

#ifdef _WIN32
    if (InterlockedExchange(&g_pending_cursor_se, 0) == 0) return;
#else
    if (!g_pending_cursor_se) return;
    g_pending_cursor_se = 0;
#endif
    if (!psp_mem_ptr(SRW_ADDR_SOUND_MGR_PTR, 4)) return;
    uint32_t snd_mgr = psp_read32(SRW_ADDR_SOUND_MGR_PTR);
    if (snd_mgr < 0x08800000u || snd_mgr >= 0x0A000000u || !psp_mem_ptr(snd_mgr, 64)) return;

    psp_cpu_state saved = psp_cpu;
    psp_frame host_frame;
    host_frame.ret  = 0u;
    host_frame.prev = psp_cpu.frame;
    psp_cpu.frame   = &host_frame;
    psp_cpu.unwind  = 0u;
    psp_cpu.r[PSP_REG_RA] = 0u;
    psp_cpu.r[PSP_REG_A0] = snd_mgr;
    psp_cpu.r[PSP_REG_A1] = 0u; /* SE ID 0 = authentic SRW Z2 cursor tick */
    psp_cpu.r[PSP_REG_A2] = 0u;
    psp_cpu.r[PSP_REG_A3] = 0u;
    psp_func_088D3070();
    psp_cpu = saved;
}

/* ---- Live engine heartbeats (set by recompiled_c on active frames) ------- */
static volatile uint64_t g_last_map_cursor_vblank = 0;

static volatile uint64_t g_last_menu_vblank = 0;
static volatile int      g_last_menu_kind   = 0; /* 1=COMMAND popup, 2=Battle Forecast */
static volatile uint32_t g_last_menu_addr   = 0;
static volatile int      g_last_menu_count  = 0;
static volatile int      g_last_menu_width  = 4; /* 1 or 4 bytes */

static volatile uint64_t g_last_list_vblank = 0;
static volatile int      g_last_list_kind   = 0; /* 1=Weapon, 2=Spirit Pilot List */
static volatile uint32_t g_last_list_addr   = 0;

static volatile uint64_t g_last_spirit_vblank = 0;
static volatile uint32_t g_last_spirit_obj    = 0;

static volatile uint64_t g_last_forecast_vblank = 0;
static volatile uint32_t g_last_forecast_obj    = 0;

static volatile uint64_t g_last_enc_vblank      = 0;
static volatile uint32_t g_last_enc_ctrl_obj    = 0;
static volatile uint32_t g_last_enc_list_obj    = 0;

static volatile uint64_t g_last_snd_sel_vblank  = 0;

static volatile uint64_t g_last_chart_vblank    = 0;
static volatile uint32_t g_last_chart_obj       = 0;

static volatile uint64_t g_last_inter_menu_vblank  = 0;
static volatile uint64_t g_last_assign_mech_vblank = 0;
static volatile uint64_t g_last_status_vblank      = 0;
static volatile uint64_t g_last_equip_slot_vblank  = 0;
static volatile int      g_last_equip_slot_cnt     = 0;
static volatile uint64_t g_last_equip_parts_vblank = 0;
static volatile uint64_t g_last_swap_pack_vblank   = 0;
static volatile uint64_t g_last_train_vblank       = 0;
static volatile int      g_last_train_mode         = 0;
static volatile uint64_t g_last_subcmd_vblank      = 0;
static volatile int      g_last_subcmd_mode        = 0;
static volatile uint32_t g_last_subcmd_state       = 0xFFFFFFFFu;
static volatile uint64_t g_last_search_vblank      = 0;
static volatile uint32_t g_last_search_obj         = 0;
static volatile uint64_t g_last_setup_pop_vblank   = 0;
static volatile uint64_t g_last_setup_menu_vblank  = 0;
static volatile uint32_t g_last_setup_menu_addr    = 0;
static volatile int      g_last_setup_menu_cnt     = 0;
static volatile uint64_t g_last_profile_vblank     = 0;
static volatile uint32_t g_last_profile_obj        = 0;
static volatile uint64_t g_last_bday_vblank        = 0;
static volatile uint32_t g_last_bday_obj           = 0;
static volatile uint64_t g_last_name_vblank        = 0;
static volatile uint32_t g_last_name_obj           = 0;
static volatile uint64_t g_last_link_yn_vblank     = 0;
static volatile uint32_t g_last_link_yn_obj        = 0;
static volatile uint64_t g_last_dialog2_vblank     = 0;
static volatile uint32_t g_last_dialog2_addr       = 0;
static volatile uint32_t g_last_dialog2_mask       = 0;

void srwz2_notify_link_yn_active(uint32_t obj) {
    g_last_link_yn_obj    = obj;
    g_last_link_yn_vblank = psp_display_vblanks();
}

void srwz2_notify_dialog2_active(uint32_t cursor_addr, uint32_t btn_mask) {
    g_last_dialog2_addr   = cursor_addr;
    g_last_dialog2_mask   = btn_mask;
    g_last_dialog2_vblank = psp_display_vblanks();
}

void srwz2_notify_char_profile_active(uint32_t obj) {
    g_last_profile_obj    = obj;
    g_last_profile_vblank = psp_display_vblanks();
}

void srwz2_notify_birthday_active(uint32_t obj) {
    g_last_bday_obj    = obj;
    g_last_bday_vblank = psp_display_vblanks();
}

void srwz2_notify_name_entry_active(uint32_t obj) {
    g_last_name_obj    = obj;
    g_last_name_vblank = psp_display_vblanks();
}

void srwz2_notify_map_cursor_active(void) {
    g_last_map_cursor_vblank = psp_display_vblanks();
}

void srwz2_notify_menu_active(int kind, uint32_t cursor_addr, int count, int width) {
    int min_cnt = (kind == 3 || kind == 4) ? 1 : 2;
    if (count < min_cnt || count > 16) return;
    g_last_menu_kind   = kind;
    g_last_menu_addr   = cursor_addr;
    g_last_menu_count  = count;
    g_last_menu_width  = (width == 1) ? 1 : (width == 2) ? 2 : 4;
    g_last_menu_vblank = psp_display_vblanks();
}

void srwz2_notify_list_active(uint32_t list_cursor_addr) {
    g_last_list_addr   = list_cursor_addr;
    g_last_list_vblank = psp_display_vblanks();
}

void srwz2_notify_list_kind(int kind, uint32_t list_cursor_addr) {
    g_last_list_kind   = kind;
    g_last_list_addr   = list_cursor_addr;
    g_last_list_vblank = psp_display_vblanks();
}

void srwz2_notify_spirit_active(uint32_t spirit_obj) {
    g_last_spirit_obj    = spirit_obj;
    g_last_spirit_vblank = psp_display_vblanks();
}

void srwz2_notify_forecast_active(uint32_t forecast_obj) {
    g_last_forecast_obj    = forecast_obj;
    g_last_forecast_vblank = psp_display_vblanks();
}

void srwz2_notify_enc_active(uint32_t ctrl_obj, uint32_t list_obj) {
    g_last_enc_ctrl_obj = ctrl_obj;
    g_last_enc_list_obj = list_obj;
    g_last_enc_vblank   = psp_display_vblanks();
}

void srwz2_notify_sound_select_active(void) {
    g_last_snd_sel_vblank = psp_display_vblanks();
}

void srwz2_notify_chart_active(uint32_t chart_obj) {
    g_last_chart_obj    = chart_obj;
    g_last_chart_vblank = psp_display_vblanks();
}

void srwz2_notify_intermission_menu_active(void) {
    g_last_inter_menu_vblank = psp_display_vblanks();
}

static int valid_guest_ptr(uint32_t addr, uint32_t size);

void srwz2_repair_snd_queue(uint32_t q) {
    if (!valid_guest_ptr(0x08ECF7A4u, 4)) return;
    uint32_t snd_mgr = psp_read32(0x08ECF7A4u);
    if (!valid_guest_ptr(snd_mgr, 8500)) return;
    uint32_t expected_q = psp_read32(snd_mgr + 6572u);
    if (q != expected_q || !valid_guest_ptr(q, 20)) return;

    uint32_t expected_buf = snd_mgr + 6576u;
    uint32_t cur_buf      = psp_read32(q + 0u);
    uint32_t cur_cap      = psp_read32(q + 4u);
    uint32_t cur_head     = psp_read32(q + 12u);
    uint32_t cur_tail     = psp_read32(q + 16u);
    if (cur_buf != expected_buf || cur_cap != 65u || cur_head >= 65u || cur_tail >= 65u) {
        uint32_t s56 = psp_read32(snd_mgr + 56u);
        uint32_t s60 = psp_read32(snd_mgr + 60u);
        fprintf(stderr,
                "[SRWZ2-FIX] Repaired corrupted SoundQueue q=0x%08X (buf=0x%08X->0x%08X cap=%u->65 head=%u tail=%u s56=%u s60=%u)\n",
                q, cur_buf, expected_buf, cur_cap, cur_head, cur_tail, s56, s60);
        psp_write32(q + 0u,  expected_buf);
        psp_write32(q + 4u,  65u);
        psp_write32(q + 8u,  1u);
        psp_write32(q + 12u, 0u);
        psp_write32(q + 16u, 0u);
    }
}

void srwz2_notify_assign_mech_active(void) {
    g_last_assign_mech_vblank = psp_display_vblanks();
}

void srwz2_notify_status_active(void) {
    g_last_status_vblank = psp_display_vblanks();
}

void srwz2_notify_equip_slot_active(int slot_cnt) {
    g_last_equip_slot_cnt    = slot_cnt;
    g_last_equip_slot_vblank = psp_display_vblanks();
}

void srwz2_notify_equip_parts_active(void) {
    g_last_equip_parts_vblank = psp_display_vblanks();
}

void srwz2_notify_swap_pack_active(void) {
    g_last_swap_pack_vblank = psp_display_vblanks();
}

void srwz2_notify_train_active(int mode) {
    g_last_train_mode   = mode;
    g_last_train_vblank = psp_display_vblanks();
}

void srwz2_notify_subcmd_active(int mode) {
    g_last_subcmd_mode = mode;
    if (psp_mem_ptr(SRW_ADDR_SUBCMD_PTR, 4)) {
        uint32_t sub = psp_read32(SRW_ADDR_SUBCMD_PTR);
        if (sub >= 0x08800000u && sub < 0x0A000000u && psp_mem_ptr(sub, 4)) {
            g_last_subcmd_state = psp_read32(sub + 0u);
        }
    }
    g_last_subcmd_vblank = psp_display_vblanks();
}

void srwz2_notify_search_active(uint32_t search_obj) {
    g_last_search_obj    = search_obj;
    g_last_search_vblank = psp_display_vblanks();
}

void srwz2_notify_setup_popup_active(void) {
    g_last_setup_pop_vblank = psp_display_vblanks();
}

void srwz2_notify_setup_menu_active(uint32_t cursor_addr, int count) {
    g_last_setup_menu_addr   = cursor_addr;
    g_last_setup_menu_cnt    = count;
    g_last_setup_menu_vblank = psp_display_vblanks();
}

static int heartbeat_alive(uint64_t last_vb) {
    uint64_t now = psp_display_vblanks();
    return (last_vb > 0 && now >= last_vb && (now - last_vb) <= 3u) ? 1 : 0;
}

static int mouse_debug_enabled(void) {
    if (g_mouse_debug < 0) {
        const char *e = getenv("SRWZ2_MOUSE_DEBUG");
        g_mouse_debug = (e && atoi(e) > 0) ? 1 : 0;
    }
    return g_mouse_debug;
}

void srwz2_debug_se0(uint32_t caller_ra) {
    if (mouse_debug_enabled()) {
        fprintf(stderr, "[SE0] caller_ra=0x%08X listHB=%d(k=%d,addr=0x%08X) menuHB=%d(k=%d) fcHB=%d\n",
                caller_ra,
                heartbeat_alive(g_last_list_vblank), g_last_list_kind, (unsigned)g_last_list_addr,
                heartbeat_alive(g_last_menu_vblank), g_last_menu_kind,
                heartbeat_alive(g_last_forecast_vblank));
        fflush(stderr);
    }
}

static int valid_guest_ptr(uint32_t addr, uint32_t size) {
    if (addr < 0x08800000u || addr >= 0x0A000000u) return 0;
    return psp_mem_ptr(addr, size) != NULL;
}

static int hit_test_rect(const srw_rect *r, float x, float y) {
    return (x >= r->x1 && x <= r->x2 && y >= r->y1 && y <= r->y2) ? 1 : 0;
}

static int hit_test_rects(const srw_rect *rects, int count, float x, float y) {
    for (int i = 0; i < count; i++) {
        if (hit_test_rect(&rects[i], x, y)) return i;
    }
    return -1;
}

static int read_menu_cursor(uint32_t addr, int width) {
    if (!valid_guest_ptr(addr, (uint32_t)width)) return -1;
    if (width == 1) return (int)(int8_t)psp_read8(addr);
    if (width == 2) return (int)(int16_t)psp_read16(addr);
    return (int)(int32_t)psp_read32(addr);
}

static void write_menu_cursor(uint32_t addr, int width, int val) {
    if (!valid_guest_ptr(addr, (uint32_t)width)) return;
    if (width == 1)      psp_write8(addr, (uint8_t)val);
    else if (width == 2) psp_write16(addr, (uint16_t)val);
    else                 psp_write32(addr, (uint32_t)val);
}

/* Check if COMMAND popup is mirrored on the left side (x < 160) instead of right side (x > 340) */
/* Detect which layout a kind==1 COMMAND popup is currently drawn in:
 * 0 = Battle COMMAND on Right (x=352..468, y0=18)
 * 1 = Battle COMMAND on Top-Left (x=14..130, y0=18)
 * 2 = SORTIE Prep. Menu left COMMAND (x=18..144, y0=76, 4 items)
 * 3 = SORTIE Prep. Menu middle Menu:Command (x=142..264, y0=100, 6 items) */
static int detect_command_popup_layout(int count) {
    psp_ui_sprite spr[PSP_UI_MAX_SPRITES];
    int n = psp_ui_sprites_snapshot(spr, PSP_UI_MAX_SPRITES);
    int right_hits = 0, top_left_hits = 0, sortie_left_hits = 0, sortie_mid_hits = 0;
    for (int i = 0; i < n; i++) {
        float w = spr[i].x2 - spr[i].x1;
        float h = spr[i].y2 - spr[i].y1;
        if (w >= 70.0f && w <= 145.0f && h >= 13.0f && h <= 24.0f &&
            spr[i].y1 >= 10.0f && spr[i].y2 <= 230.0f) {
            if (spr[i].x1 >= 340.0f) {
                right_hits++;
            } else if (spr[i].x1 >= 130.0f && spr[i].x2 <= 280.0f && spr[i].y1 >= 90.0f) {
                sortie_mid_hits++;
            } else if (spr[i].x2 <= 155.0f) {
                if (spr[i].y1 >= 12.0f && spr[i].y1 < 52.0f)       top_left_hits++;
                else if (spr[i].y1 >= 68.0f && spr[i].y1 <= 155.0f) sortie_left_hits++;
            }
        }
    }
    if (count == 6 && sortie_mid_hits >= 3) return 3;
    if (right_hits >= 2 && right_hits >= top_left_hits && right_hits >= sortie_left_hits) return 0;
    if (top_left_hits >= 1) return 1;
    if (count == 4 && sortie_left_hits >= 2) return 2;
    return 0;
}

/* ---- Milestone 2B: Battle Map direct RAM detection & projection ---------- */
typedef struct {
    uint32_t map_ctrl;
    uint32_t map_view;
    int      map_w, map_h;
    float    cam_x, cam_y;
    float    tile_w, tile_h;
    int32_t  zoom_fixed; /* 20480 (wide) .. 65536 (1.0x) */
} srw_battle_map_info;

static int      g_map_free_cam = 0;
static uint32_t g_map_saved_cam_mode = 0;

static void restore_map_cam_mode(uint32_t map_ctrl) {
    if (g_map_free_cam && valid_guest_ptr(map_ctrl, 96)) {
        psp_write32(map_ctrl + 68, g_map_saved_cam_mode);
        g_map_free_cam = 0;
    }
}

static int read_battle_map_info(srw_battle_map_info *out) {
    if (!heartbeat_alive(g_last_map_cursor_vblank)) return 0;

    if (!psp_mem_ptr(SRW_ADDR_MAP_HIDDEN, 4)) return 0;
    if (psp_read32(SRW_ADDR_MAP_HIDDEN) != 0) return 0;

    uint32_t map_view = psp_read32(SRW_ADDR_MAP_VIEW_PTR);
    uint32_t map_ctrl = psp_read32(SRW_ADDR_MAP_CTRL_PTR);
    if (!valid_guest_ptr(map_view, 1360) || !valid_guest_ptr(map_ctrl, 96)) return 0;
    if (psp_read32(map_ctrl + 0) != map_view) return 0;

    uint32_t cam_mode = psp_read32(map_ctrl + 68);
    if (cam_mode != 0u && !(g_map_free_cam && cam_mode == 4u)) return 0;
    if (psp_read32(map_ctrl + 80) != 0u) return 0;
    if ((int32_t)psp_read32(map_ctrl + 28) > 0) return 0;

    int map_w = (int)psp_read16(SRW_ADDR_MAP_W);
    int map_h = (int)psp_read16(SRW_ADDR_MAP_H);
    if (map_w < 4 || map_w > 128 || map_h < 4 || map_h > 128) return 0;

    float tile_w = psp_read_f32(map_view + 1340);
    float tile_h = psp_read_f32(map_view + 1344);
    if (!(tile_w >= 8.0f && tile_w <= 64.0f) || !(tile_h >= 8.0f && tile_h <= 64.0f)) {
        float scale = psp_read_f32(map_view + 1332);
        if (!(scale >= 0.25f && scale <= 2.0f)) return 0;
        tile_w = 32.0f * scale;
        tile_h = 32.0f * scale;
    }

    float cam_x = psp_read_f32(map_view + 1304);
    float cam_y = psp_read_f32(map_view + 1308);
    if (!isfinite(cam_x) || !isfinite(cam_y)) return 0;

    int32_t zoom_fixed = (int32_t)psp_read32(map_ctrl + 12);
    if (zoom_fixed < 20480 || zoom_fixed > 65536) {
        zoom_fixed = (int32_t)psp_read32(map_view + 1324);
    }

    out->map_ctrl = map_ctrl;
    out->map_view = map_view;
    out->map_w = map_w;
    out->map_h = map_h;
    out->cam_x = cam_x;
    out->cam_y = cam_y;
    out->tile_w = tile_w;
    out->tile_h = tile_h;
    out->zoom_fixed = zoom_fixed;
    return 1;
}

static void teleport_map_cursor(const srw_battle_map_info *bm, int tx, int ty) {
    psp_write16(bm->map_ctrl + 36, (uint16_t)tx);
    psp_write16(bm->map_ctrl + 38, (uint16_t)ty);
    psp_write16(bm->map_ctrl + 40, (uint16_t)(tx * 32 + 16));
    psp_write16(bm->map_ctrl + 42, (uint16_t)(ty * 32 + 16));
    psp_write32(SRW_ADDR_MAP_TILE_IDX, (uint32_t)(ty * bm->map_w + tx));
    uint32_t anim_obj = psp_read32(bm->map_ctrl + 44);
    if (valid_guest_ptr(anim_obj, 76)) {
        psp_write32(anim_obj + 72, 0);
    }
}

static void process_wheel_queue(const psp_mouse_state *ms) {
    if (ms->wheel_delta != 0) {
        if (ms->shift_down || ms->ctrl_down) {
            g_wheel_lr_q += ms->wheel_delta;
            if (g_wheel_lr_q > 8)  g_wheel_lr_q = 8;
            if (g_wheel_lr_q < -8) g_wheel_lr_q = -8;
        } else {
            g_wheel_vert_q += ms->wheel_delta;
            if (g_wheel_vert_q > 12)  g_wheel_vert_q = 12;
            if (g_wheel_vert_q < -12) g_wheel_vert_q = -12;
        }
    }

    if (g_step_cooldown > 0) {
        g_step_cooldown--;
    } else {
        if (g_wheel_vert_q > 0) {
            psp_mouse_pulse_button(SRW_B_UP, 2);
            g_wheel_vert_q--;
            g_step_cooldown = 3;
        } else if (g_wheel_vert_q < 0) {
            psp_mouse_pulse_button(SRW_B_DOWN, 2);
            g_wheel_vert_q++;
            g_step_cooldown = 3;
        } else if (g_wheel_lr_q > 0) {
            psp_mouse_pulse_button(SRW_B_L, 2);
            g_wheel_lr_q--;
            g_step_cooldown = 4;
        } else if (g_wheel_lr_q < 0) {
            psp_mouse_pulse_button(SRW_B_R, 2);
            g_wheel_lr_q++;
            g_step_cooldown = 4;
        }
    }
}

static int srwz2_mouse_handler(const psp_mouse_state *ms,
                               uint32_t *io_buttons,
                               uint8_t *io_ax,
                               uint8_t *io_ay) {
    const psp_pc_config *cfg = psp_config_get();
    if (!cfg->mouse_enabled) {
        g_wheel_vert_q = 0;
        g_wheel_lr_q = 0;
        return 0;
    }

    const uint32_t confirm_btn = cfg->mouse_confirm_cross ? SRW_B_CROSS : SRW_B_CIRCLE;
    const uint32_t cancel_btn  = cfg->mouse_confirm_cross ? SRW_B_CIRCLE : SRW_B_CROSS;
    const uint32_t drag_btn = (cfg->mouse_drag_button == 1) ? PSP_MOUSE_BTN_RIGHT :
                              (cfg->mouse_drag_button == 2) ? PSP_MOUSE_BTN_MIDDLE :
                                                              PSP_MOUSE_BTN_LEFT;

    uint32_t g_state = psp_read32(SRW_ADDR_STATE);
    uint16_t g_sub   = psp_read16(SRW_ADDR_SUB);
    uint16_t g_sub2  = psp_read16(SRW_ADDR_SUB2);

    if (mouse_debug_enabled() && (ms->clicked_buttons || ms->buttons_pressed)) {
        uint32_t lc = g_last_list_addr;
        int lhb = heartbeat_alive(g_last_list_vblank);
        int32_t lp = 0, lr = 0, lnp = 0, llc = 0, lpp = 0;
        if (lhb && valid_guest_ptr(lc, 32)) {
            lp  = (int32_t)psp_read32(lc + 4);
            lr  = (int32_t)psp_read32(lc + 8);
            lnp = (int32_t)psp_read32(lc + 16);
            llc = (int32_t)psp_read32(lc + 20);
            lpp = (int32_t)psp_read32(lc + 24);
        }
        fprintf(stderr,
                "[MOUSE] State=%u Sub=%u PSP=(%.1f,%.1f) mapHB=%d menuHB=%d(k=%d,n=%d) fcHB=%d spHB=%d listHB=%d(k=%d,pg=%d,r=%d,np=%d,lc=%d,pp=%d)\n",
                g_state, (unsigned)g_sub, ms->x, ms->y,
                heartbeat_alive(g_last_map_cursor_vblank),
                heartbeat_alive(g_last_menu_vblank), g_last_menu_kind, g_last_menu_count,
                heartbeat_alive(g_last_forecast_vblank),
                heartbeat_alive(g_last_spirit_vblank),
                lhb, g_last_list_kind, lp, lr, lnp, llc, lpp);
        if (g_state == 21 && g_sub == 13) {
            uint32_t stCtrl  = valid_guest_ptr(0x08ED0380u, 8) ? psp_read32(0x08ED0380u) : 0;
            uint32_t stView  = valid_guest_ptr(0x08ED0380u, 8) ? psp_read32(0x08ED0384u) : 0;
            uint32_t stState = valid_guest_ptr(stCtrl, 4) ? psp_read32(stCtrl) : 0xFFFFFFFFu;
            uint32_t sndMgr  = valid_guest_ptr(0x08ECF7A4u, 4) ? psp_read32(0x08ECF7A4u) : 0;
            uint32_t s56 = 0, s60 = 0, q = 0, qb = 0, qc = 0, qh = 0, qt = 0;
            if (valid_guest_ptr(sndMgr, 6580)) {
                s56 = psp_read32(sndMgr + 56u);
                s60 = psp_read32(sndMgr + 60u);
                q   = psp_read32(sndMgr + 6572u);
                if (valid_guest_ptr(q, 20)) {
                    qb = psp_read32(q + 0u);
                    qc = psp_read32(q + 4u);
                    qh = psp_read32(q + 12u);
                    qt = psp_read32(q + 16u);
                }
            }
            uint32_t loadFlg = valid_guest_ptr(0x08DF8A90u, 4) ? psp_read32(0x08DF8A90u) : 0;
            fprintf(stderr,
                    "[SNDTEST-DBG] sndHB=%d stCtrl=0x%08X stState=%u stView=0x%08X sndMgr=0x%08X s56=%u s60=%u q=0x%08X(b=0x%08X c=%u h=%u t=%u) load=%u\n",
                    heartbeat_alive(g_last_snd_sel_vblank), stCtrl, stState, stView,
                    sndMgr, s56, s60, q, qb, qc, qh, qt, loadFlg);
        }
        fflush(stderr);
    }

    /* Release Battle Map free-cam immediately whenever Battle Map heartbeat is off */
    if (g_map_free_cam && !heartbeat_alive(g_last_map_cursor_vblank)) {
        uint32_t mc = psp_mem_ptr(SRW_ADDR_MAP_CTRL_PTR, 4) ? psp_read32(SRW_ADDR_MAP_CTRL_PTR) : 0;
        restore_map_cam_mode(mc);
    }

    /* ======================================================================
     * 1. Main Menu (State=7, Sub=2) — Instant Direct RAM Cursor
     * ====================================================================== */
    if (g_state == 7 && g_sub == 2) {
        int16_t ready = (int16_t)psp_read16(SRW_ADDR_TITLE_READY);
        if (ready >= 3) {
            int hit = ms->in_viewport ? hit_test_rects(g_main_menu_rects, 5, ms->x, ms->y) : -1;
            if (ms->active && hit >= 0) {
                int16_t cur = (int16_t)psp_read16(SRW_ADDR_TITLE_CURSOR);
                if (cur != (int16_t)hit) {
                    psp_write16(SRW_ADDR_TITLE_CURSOR, (uint16_t)hit);
                    uint16_t anim = psp_read16(SRW_ADDR_TITLE_ANIM_TBL + (uint32_t)hit * 2u);
                    psp_write16(SRW_ADDR_TITLE_ANIM, anim);
                    queue_cursor_se();
                }
            }
            if ((ms->buttons_released & PSP_MOUSE_BTN_LEFT) && hit >= 0) {
                psp_write16(SRW_ADDR_TITLE_CURSOR, (uint16_t)hit);
                uint16_t anim = psp_read16(SRW_ADDR_TITLE_ANIM_TBL + (uint32_t)hit * 2u);
                psp_write16(SRW_ADDR_TITLE_ANIM, anim);
                psp_mouse_pulse_button(SRW_B_CIRCLE, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
        }
        (void)io_buttons; (void)io_ax; (void)io_ay;
        return 1;
    }

    /* ======================================================================
     * 1B. Library Sub-Menu (State=7, Sub=4) — Instant Direct RAM Cursor
     * ====================================================================== */
    if (g_state == 7 && g_sub == 4) {
        int hit = ms->in_viewport ? hit_test_rects(g_library_menu_rects, 5, ms->x, ms->y) : -1;
        if (ms->active && hit >= 0) {
            int16_t cur = (int16_t)psp_read16(SRW_ADDR_SUB2);
            if (cur != (int16_t)hit) {
                psp_write16(SRW_ADDR_SUB2, (uint16_t)hit);
                uint16_t anim = psp_read16(SRW_ADDR_LIB_ANIM_TBL + (uint32_t)hit * 2u);
                psp_write16(SRW_ADDR_TITLE_ANIM, anim);
                queue_cursor_se();
            }
        }
        if ((ms->buttons_released & PSP_MOUSE_BTN_LEFT) && hit >= 0) {
            psp_write16(SRW_ADDR_SUB2, (uint16_t)hit);
            uint16_t anim = psp_read16(SRW_ADDR_LIB_ANIM_TBL + (uint32_t)hit * 2u);
            psp_write16(SRW_ADDR_TITLE_ANIM, anim);
            psp_mouse_pulse_button(SRW_B_CIRCLE, 3);
        }
        if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
            psp_mouse_pulse_button(cancel_btn, 3);
        }
        process_wheel_queue(ms);
        (void)io_buttons; (void)io_ax; (void)io_ay;
        return 1;
    }

    /* ======================================================================
     * 1C. Status 4-Tab Screen (Unit / Pilot / Mech / Weapon) — 0x088AF308
     *     MUST run before menuHB(kind=4) because Weapon tab uses 0x0883F440!
     * ====================================================================== */
    if (heartbeat_alive(g_last_status_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_STATUS_TAB, 2)) {
            int16_t cur_tab = (int16_t)psp_read16(SRW_ADDR_STATUS_TAB);
            if (cur_tab < 0 || cur_tab > 3) cur_tab = 0;

            /* Dynamic 4-tab hitboxes based on which tab is expanded */
            static const srw_rect tab_rects[4][4] = {
                { { 18,4,130,26 }, { 132,4,164,26 }, { 166,4,198,26 }, { 200,4,232,26 } },
                { { 34,4, 66,26 }, {  68,4,170,26 }, { 172,4,204,26 }, { 206,4,238,26 } },
                { { 34,4, 66,26 }, {  68,4,100,26 }, { 102,4,204,26 }, { 206,4,238,26 } },
                { { 34,4, 66,26 }, {  68,4,100,26 }, { 102,4,134,26 }, { 136,4,242,26 } },
            };
            int hit_tab = ms->in_viewport ? hit_test_rects(tab_rects[cur_tab], 4, ms->x, ms->y) : -1;

            /* Weapon Tab (cur_tab == 3): hover 5 rows + wheel scroll pages */
            if (cur_tab == 3 && valid_guest_ptr(SRW_ADDR_WP_ROW, 10)) {
                int16_t vis_cnt = (int16_t)psp_read16(SRW_ADDR_WP_VIS_CNT);
                int16_t cur_row = (int16_t)psp_read16(SRW_ADDR_WP_ROW);
                int16_t max_pg  = (int16_t)psp_read16(SRW_ADDR_WP_MAX_PG);
                if (vis_cnt > 5) vis_cnt = 5;

                int hit_wp = -1;
                if (vis_cnt >= 1 && ms->in_viewport && ms->x >= 12.0f && ms->x <= 468.0f &&
                    ms->y >= 66.0f && ms->y < 66.0f + (float)vis_cnt * 20.5f) {
                    hit_wp = (int)floorf((ms->y - 66.0f) / 20.5f);
                    if (hit_wp < 0) hit_wp = 0;
                    if (hit_wp >= vis_cnt) hit_wp = vis_cnt - 1;
                }
                if (ms->active && hit_wp >= 0 && hit_wp != cur_row) {
                    psp_write16(SRW_ADDR_WP_ROW, (uint16_t)hit_wp);
                    queue_cursor_se();
                }
                if (max_pg > 0) {
                    int wp_dir = 0;
                    if (ms->wheel_delta > 0) wp_dir = -1;
                    else if (ms->wheel_delta < 0) wp_dir = +1;
                    else if ((ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) &&
                             ms->in_viewport && hit_test_rect(&g_status_wp_arr, ms->x, ms->y)) {
                        wp_dir = +1;
                    }
                    if (wp_dir != 0) {
#ifdef _WIN32
                        InterlockedExchange(&g_pending_wp_scroll, (LONG)wp_dir);
#else
                        g_pending_wp_scroll = (LONG)wp_dir;
#endif
                    }
                }
            }

            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit_tab >= 0 && hit_tab != cur_tab) {
                    psp_write16(SRW_ADDR_STATUS_TAB, (uint16_t)hit_tab);
                    queue_cursor_se();
                } else if (ms->in_viewport && hit_test_rect(&g_status_subc_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ds_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_status_subc_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_L, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 2. Active Menu Heartbeat (COMMAND popups & Battle Forecast) — Direct RAM!
     * ====================================================================== */
    if (heartbeat_alive(g_last_menu_vblank)) {
        int      kind  = g_last_menu_kind;
        uint32_t addr  = g_last_menu_addr;
        int      count = g_last_menu_count;
        int      width = g_last_menu_width;

        if (kind == 1) {
            /* Auto-detect exact COMMAND popup layout from rendered UI sprites:
             *   0 = Battle COMMAND on Right (Move/Attack/Land/Spirit/Info)
             *   1 = Battle COMMAND on Top-Left (mirrored when unit is on right side)
             *   2 = SORTIE Prep. Menu Left COMMAND (Sortie/Menu/ViewMap/Save)
             *   3 = SORTIE Prep. Menu Middle Menu:Command (Train/Chng/Upgrade/Equip/Swap/Search) */
            int layout = detect_command_popup_layout(count);
            float x1, x2, y0, rh;
            srw_rect box;
            int allow_outside_cancel = 1;
            if (layout == 2) {
                x1 = 18.0f;  x2 = 144.0f;
                y0 = 73.0f;  rh = 20.0f;
                box.x1 = 12.0f; box.y1 = 60.0f; box.x2 = 152.0f; box.y2 = 160.0f;
                allow_outside_cancel = 0; /* Root SORTIE Prep menu: don't cancel on stray outside click */
            } else if (layout == 3) {
                x1 = 142.0f; x2 = 264.0f;
                y0 = 100.0f; rh = 19.5f;
                box.x1 = 134.0f; box.y1 = 82.0f; box.x2 = 272.0f; box.y2 = 224.0f;
            } else {
                int on_left = (layout == 1) ? 1 : 0;
                x1 = on_left ?  14.0f : 352.0f;
                x2 = on_left ? 130.0f : 468.0f;
                y0 = 18.0f;
                rh = 20.0f;
                box.x1 = x1 - 6.0f; box.y1 = 4.0f; box.x2 = x2 + 6.0f; box.y2 = y0 + (float)count * rh + 12.0f;
            }

            int hit = -1;
            if (ms->in_viewport && ms->x >= x1 && ms->x <= x2 &&
                ms->y >= y0 && ms->y < y0 + (float)count * rh) {
                hit = (int)floorf((ms->y - y0) / rh);
                if (hit < 0) hit = 0;
                if (hit >= count) hit = count - 1;
            }

            if (ms->active && hit >= 0) {
                if (read_menu_cursor(addr, width) != hit) {
                    write_menu_cursor(addr, width, hit);
                    queue_cursor_se();
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    write_menu_cursor(addr, width, hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                } else if (allow_outside_cancel && ms->in_viewport && !hit_test_rect(&box, ms->x, ms->y)) {
                    /* Click outside COMMAND box closes it */
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }

        if (kind == 2 && count == 4) {
            /* Battle Forecast / Preview: 0=Start, 1=Anim: Skip/ON, 2=Support, 3=Spirit */
            int hit = ms->in_viewport ? hit_test_rects(g_forecast_rects, 4, ms->x, ms->y) : -1;
            if (ms->active && hit >= 0) {
                if (read_menu_cursor(addr, width) != hit) {
                    write_menu_cursor(addr, width, hit);
                    queue_cursor_se();
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    write_menu_cursor(addr, width, hit);
                    psp_mouse_pulse_button((hit == 1) ? SRW_B_RIGHT : confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (hit == 1 && ms->wheel_delta != 0) {
                write_menu_cursor(addr, width, 1);
                psp_mouse_pulse_button((ms->wheel_delta > 0) ? SRW_B_LEFT : SRW_B_RIGHT, 2);
            } else {
                process_wheel_queue(ms);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }

        if (kind == 3) {
            /* Support Weapon Select (SELECT-SUPPORT WEAPON, 0886FCA4):
             * Row 0 = No SAtk (y=34..60), Row 1..count-1 = Support Units (y=62 + (i-1)*38, h=38) */
            int hit = -1;
            if (ms->in_viewport && ms->x >= 42.0f && ms->x <= 460.0f) {
                if (ms->y >= 34.0f && ms->y <= 60.0f && count >= 1) {
                    hit = 0;
                } else if (ms->y >= 62.0f && ms->y <= 252.0f) {
                    int idx = 1 + (int)floorf((ms->y - 62.0f) / 38.0f);
                    if (idx >= 1 && idx < count) {
                        hit = idx;
                    }
                }
            }

            if (ms->active && hit >= 0) {
                if (read_menu_cursor(addr, width) != hit) {
                    write_menu_cursor(addr, width, hit);
                    queue_cursor_se();
                }
            }

            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_support_ok_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(confirm_btn, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_support_wp_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_support_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    write_menu_cursor(addr, width, hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_TRIANGLE, 3); /* Change support weapon */
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }

        if (kind == 4 && count >= 1 && count <= 8) {
            /* Battle Weapon Select (0883F440, cursor 0x08E397A8 int16, count 0x08E397B0 int16):
             * Rows: x=12..468, y=66 + i*18; bottom-right [Square: Ds] button */
            int hit = -1;
            if (ms->in_viewport && ms->x >= 12.0f && ms->x <= 468.0f &&
                ms->y >= 66.0f && ms->y < 66.0f + (float)count * 18.0f) {
                hit = (int)floorf((ms->y - 66.0f) / 18.0f);
                if (hit < 0) hit = 0;
                if (hit >= count) hit = count - 1;
            }
            int hit_ds = ms->in_viewport ? hit_test_rect(&g_weapon_ds_rect, ms->x, ms->y) : 0;

            if (ms->active && hit >= 0) {
                if (read_menu_cursor(addr, width) != hit) {
                    write_menu_cursor(addr, width, hit);
                    queue_cursor_se();
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit_ds) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    write_menu_cursor(addr, width, hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 2A. Active Battle Forecast / Preview Heartbeat (088712EC) — Direct RAM!
     *     Cursor: s1 + 124 (0=Start, 1=Anim: Skip, 2=Support, 3=Spirit)
     *     Disabled flag array: uint8_t s1[88 + i] (nonzero = disabled)
     * ====================================================================== */
    if (heartbeat_alive(g_last_forecast_vblank)) {
        uint32_t s1 = g_last_forecast_obj;
        if (valid_guest_ptr(s1, 132)) {
            int hit = ms->in_viewport ? hit_test_rects(g_forecast_rects, 4, ms->x, ms->y) : -1;
            if (hit >= 0 && psp_read8(s1 + 88u + (uint32_t)hit) != 0) {
                hit = -1; /* Greyed-out / disabled button */
            }
            if (ms->active && hit >= 0) {
                int32_t cur = (int32_t)psp_read32(s1 + 124u);
                if (cur != hit) {
                    psp_write32(s1 + 124u, (uint32_t)hit);
                    queue_cursor_se();
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    psp_write32(s1 + 124u, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 2B. Active Spirit 2-Column Heartbeat (Pilot Spirits + Others Command)
     * ====================================================================== */
    if (heartbeat_alive(g_last_spirit_vblank)) {
        uint32_t s3 = g_last_spirit_obj;
        if (valid_guest_ptr(s3, 204)) {
            int32_t cur_col   = (int32_t)psp_read32(s3 + 124); /* 0=Left Pilot, 1=Right Others */
            int32_t pilot_idx = (int32_t)psp_read32(s3 + 128);
            int32_t cur_row   = (int32_t)psp_read32(s3 + 132);
            if (pilot_idx < 0 || pilot_idx > 4) pilot_idx = 0;
            int32_t left_cnt  = (int32_t)psp_read32(s3 + 88 + (uint32_t)pilot_idx * 4u);
            int32_t right_cnt = (int32_t)(int16_t)psp_read16(s3 + 200);
            if (left_cnt < 0 || left_cnt > 6) left_cnt = 0;
            if (right_cnt < 0 || right_cnt > 6) right_cnt = 0;

            int hit_col = -1, hit_row = -1;
            if (ms->in_viewport) {
                /* Left column: Pilot's Spirits (x=186..332, y=52 + i*18) */
                if (left_cnt > 0 && ms->x >= 186.0f && ms->x <= 332.0f &&
                    ms->y >= 52.0f && ms->y < 52.0f + (float)left_cnt * 18.0f) {
                    hit_col = 0;
                    hit_row = (int)floorf((ms->y - 52.0f) / 18.0f);
                    if (hit_row >= left_cnt) hit_row = left_cnt - 1;
                }
                /* Right column: Others Command (x=356..456, y=52 + i*18) */
                else if (right_cnt > 0 && ms->x >= 356.0f && ms->x <= 456.0f &&
                         ms->y >= 52.0f && ms->y < 52.0f + (float)right_cnt * 18.0f) {
                    hit_col = 1;
                    hit_row = (int)floorf((ms->y - 52.0f) / 18.0f);
                    if (hit_row >= right_cnt) hit_row = right_cnt - 1;
                }
            }

            if (ms->active && hit_col >= 0 && hit_row >= 0) {
                if (cur_col != hit_col || cur_row != hit_row) {
                    psp_write32(s3 + 124, (uint32_t)hit_col);
                    psp_write32(s3 + 132, (uint32_t)hit_row);
                    queue_cursor_se();
                }
            }

            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_spirit_start_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_START, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_spirit_mrk_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit_col >= 0 && hit_row >= 0) {
                    psp_write32(s3 + 124, (uint32_t)hit_col);
                    psp_write32(s3 + 132, (uint32_t)hit_row);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3. Active ListCursor Heartbeat (Weapon Select & Spirit Pilot List)
     * ====================================================================== */
    if (heartbeat_alive(g_last_list_vblank)) {
        uint32_t lc = g_last_list_addr;
        int lkind   = g_last_list_kind;
        if (valid_guest_ptr(lc, 32)) {
            int32_t page     = (int32_t)psp_read32(lc + 4);
            int32_t cur_row  = (int32_t)psp_read32(lc + 8);
            int32_t num_pg   = (int32_t)psp_read32(lc + 16);
            int32_t last_cnt = (int32_t)psp_read32(lc + 20);
            int32_t per_pg   = (int32_t)psp_read32(lc + 24);
            int vis_cnt = (page == num_pg - 1 && last_cnt > 0) ? last_cnt : per_pg;
            if (vis_cnt > per_pg) vis_cnt = per_pg;

            if ((lkind == 1 || (lkind == 3 && per_pg <= 8)) && vis_cnt >= 1 && vis_cnt <= 8) {
                /* Weapon Select: x=12..468, y=66 + i*18 */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 12.0f && ms->x <= 468.0f &&
                    ms->y >= 66.0f && ms->y < 66.0f + (float)vis_cnt * 18.0f) {
                    hit = (int)floorf((ms->y - 66.0f) / 18.0f);
                    if (hit < 0) hit = 0;
                    if (hit >= vis_cnt) hit = vis_cnt - 1;
                }
                int hit_ds = ms->in_viewport ? hit_test_rect(&g_weapon_ds_rect, ms->x, ms->y) : 0;

                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(lc + 8, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (hit_ds) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    } else if (hit >= 0) {
                        psp_write32(lc + 8, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                process_wheel_queue(ms);
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            if (lkind == 2 && vis_cnt >= 1 && vis_cnt <= 10) {
                /* Spirit Pilot List (Ev / Pilot / Cost / SP / U): x=20..468, y=52 + i*18 */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 20.0f && ms->x <= 468.0f &&
                    ms->y >= 52.0f && ms->y < 52.0f + (float)vis_cnt * 18.0f) {
                    hit = (int)floorf((ms->y - 52.0f) / 18.0f);
                    if (hit < 0) hit = 0;
                    if (hit >= vis_cnt) hit = vis_cnt - 1;
                }

                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(lc + 8, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_spirit2_srt_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_R, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_spirit_mrk_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    } else if (hit >= 0) {
                        psp_write32(lc + 8, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                process_wheel_queue(ms);
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            if (lkind == 3 && per_pg == 9 && vis_cnt >= 1 && vis_cnt <= 9) {
                /* Intermission 9-row list (Pilots / Training / Mechs / Upgrade / Equip / Swap)
                 * Rows: x=28..452, y=64 + i*17.5 */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 28.0f && ms->x <= 452.0f &&
                    ms->y >= 64.0f && ms->y < 64.0f + (float)vis_cnt * 17.5f) {
                    hit = (int)floorf((ms->y - 64.0f) / 17.5f);
                    if (hit < 0) hit = 0;
                    if (hit >= vis_cnt) hit = vis_cnt - 1;
                }

                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(lc + 8, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_inter_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_inter_srt_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_R, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    } else if (hit >= 0) {
                        psp_write32(lc + 8, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    if (ms->in_viewport && hit_test_rect(&g_inter_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_LEFT, 3);
                    } else {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                }
                if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else if (ms->wheel_delta < 0) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            if (lkind == 4 && per_pg == 9 && vis_cnt >= 1 && vis_cnt <= 9) {
                /* Search 3 Result Screens (Skill / Spirit / Tech, 109.c 0x088B9490)
                 * 9 rows: x=20..464, y=54 + i*17.5 */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 20.0f && ms->x <= 464.0f &&
                    ms->y >= 54.0f && ms->y < 54.0f + (float)vis_cnt * 17.5f) {
                    hit = (int)floorf((ms->y - 54.0f) / 17.5f);
                    if (hit < 0) hit = 0;
                    if (hit >= vis_cnt) hit = vis_cnt - 1;
                }

                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(lc + 8, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_search_res_pg, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_search_pg_btn, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_R, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_search_find_btn, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_R, 3);
                    } else if (hit >= 0) {
                        psp_write32(lc + 8, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    if (ms->in_viewport && hit_test_rect(&g_search_res_pg, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_LEFT, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_search_pg_btn, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_L, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_search_find_btn, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_L, 3);
                    } else {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                }
                if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else if (ms->wheel_delta < 0) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            if (lkind == 5 && per_pg == 9 && vis_cnt >= 1 && vis_cnt <= 9) {
                /* BGM Set (【 BGM 】 Slct, 122.c L_088D6384): 9 rows x=14..466, y=56 + i*17.5 */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 14.0f && ms->x <= 466.0f &&
                    ms->y >= 56.0f && ms->y < 56.0f + (float)vis_cnt * 17.5f) {
                    hit = (int)floorf((ms->y - 56.0f) / 17.5f);
                    if (hit < 0) hit = 0;
                    if (hit >= vis_cnt) hit = vis_cnt - 1;
                }
                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(lc + 8, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_bgm_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_bgm_ok_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(confirm_btn, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_bgm_pl_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_bgm_def_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_bgm_srt_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_R, 3);
                    } else if (hit >= 0) {
                        psp_write32(lc + 8, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    if (ms->in_viewport && hit_test_rect(&g_bgm_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_LEFT, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_bgm_srt_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_L, 3);
                    } else {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3); /* Preview BGM */
                }
                if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else if (ms->wheel_delta < 0) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }
        }
    }

    /* ======================================================================
     * 3D. Intermission Main Menu (13 buttons: 3x4 grid + Next Map)
     * ====================================================================== */
    if (heartbeat_alive(g_last_inter_menu_vblank) &&
        !(valid_guest_ptr(SRW_ADDR_SETUP_POP_OPEN, 4) && psp_read32(SRW_ADDR_SETUP_POP_OPEN) == 1u)) {
        if (valid_guest_ptr(SRW_ADDR_INTER_CURSOR, 2)) {
            int hit = ms->in_viewport ? hit_test_rects(g_intermission_rects, 13, ms->x, ms->y) : -1;
            if (ms->active && hit >= 0) {
                int16_t cur = (int16_t)psp_read16(SRW_ADDR_INTER_CURSOR);
                if (cur != (int16_t)hit) {
                    psp_write16(SRW_ADDR_INTER_CURSOR, (uint16_t)hit);
                    queue_cursor_se();
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    psp_write16(SRW_ADDR_INTER_CURSOR, (uint16_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3E. Intermission AssignMech / Change (9-row list via 0x088E9E0C)
     * ====================================================================== */
    if (heartbeat_alive(g_last_assign_mech_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_ASSIGN_PAGE, 32)) {
            int     page    = (int)(int8_t)psp_read8(SRW_ADDR_ASSIGN_PAGE);
            int32_t total   = (int32_t)psp_read32(SRW_ADDR_ASSIGN_TOTAL);
            int32_t cur_row = (int32_t)psp_read32(SRW_ADDR_ASSIGN_ROW);
            int     rem     = (int)total - page * 9;
            int     vis_cnt = (rem > 9) ? 9 : (rem < 0 ? 0 : rem);

            int hit = -1;
            if (vis_cnt >= 1 && ms->in_viewport && ms->x >= 28.0f && ms->x <= 452.0f &&
                ms->y >= 64.0f && ms->y < 64.0f + (float)vis_cnt * 17.5f) {
                hit = (int)floorf((ms->y - 64.0f) / 17.5f);
                if (hit < 0) hit = 0;
                if (hit >= vis_cnt) hit = vis_cnt - 1;
            }

            if (ms->active && hit >= 0 && hit != cur_row) {
                psp_write32(SRW_ADDR_ASSIGN_ROW, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_inter_page_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_srt_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_ASSIGN_ROW, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_inter_page_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_LEFT, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_RIGHT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3F. Equip Unit Detail — Slot Select (Left, 123.c L_088D829C)
     * ====================================================================== */
    if (heartbeat_alive(g_last_equip_slot_vblank)) {
        int slot_cnt = g_last_equip_slot_cnt;
        if (slot_cnt >= 1 && slot_cnt <= 4 && valid_guest_ptr(SRW_ADDR_EQUIP_SLOT, 4)) {
            int32_t cur_slot = (int32_t)psp_read32(SRW_ADDR_EQUIP_SLOT);
            int hit = -1;
            if (ms->in_viewport && ms->x >= 46.0f && ms->x <= 190.0f &&
                ms->y >= 38.0f && ms->y < 38.0f + (float)slot_cnt * 20.0f) {
                hit = (int)floorf((ms->y - 38.0f) / 20.0f);
                if (hit < 0) hit = 0;
                if (hit >= slot_cnt) hit = slot_cnt - 1;
            }
            if (ms->active && hit >= 0 && hit != cur_slot) {
                psp_write32(SRW_ADDR_EQUIP_SLOT, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_equip_tf_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_EQUIP_SLOT, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3G. Equip Unit Detail — Parts List (Right, 123.c L_088D879C)
     * ====================================================================== */
    if (heartbeat_alive(g_last_equip_parts_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_EQUIP_PT_PG, 128)) {
            int     page    = (int)(int8_t)psp_read8(SRW_ADDR_EQUIP_PT_PG);
            int32_t cur_row = (int32_t)psp_read32(SRW_ADDR_EQUIP_PT_ROW);
            int32_t total   = (int32_t)psp_read32(SRW_ADDR_EQUIP_PT_TOT);
            int     rem     = (int)total - page * 6;
            int     vis_cnt = (rem > 6) ? 6 : (rem < 0 ? 0 : rem);

            int hit = -1;
            if (vis_cnt >= 1 && ms->in_viewport && ms->x >= 238.0f && ms->x <= 458.0f &&
                ms->y >= 66.0f && ms->y < 66.0f + (float)vis_cnt * 20.0f) {
                hit = (int)floorf((ms->y - 66.0f) / 20.0f);
                if (hit < 0) hit = 0;
                if (hit >= vis_cnt) hit = vis_cnt - 1;
            }
            if (ms->active && hit >= 0 && hit != cur_row) {
                psp_write32(SRW_ADDR_EQUIP_PT_ROW, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_equip_page_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_equip_cat_l_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_L, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_equip_cat_r_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_EQUIP_PT_ROW, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_equip_page_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_LEFT, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_RIGHT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3H. Swap / EqpPtOK — Pack Select (137.c L_088ED72C)
     * ====================================================================== */
    if (heartbeat_alive(g_last_swap_pack_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_SWAP_PK_CUR, 8)) {
            int32_t cur = (int32_t)psp_read32(SRW_ADDR_SWAP_PK_CUR);
            int32_t cnt = (int32_t)psp_read32(SRW_ADDR_SWAP_PK_CNT);
            if (cnt > 4) cnt = 4;

            int hit = -1;
            if (cnt >= 1 && ms->in_viewport && ms->x >= 238.0f && ms->x <= 458.0f &&
                ms->y >= 186.0f && ms->y < 186.0f + (float)cnt * 18.0f) {
                hit = (int)floorf((ms->y - 186.0f) / 18.0f);
                if (hit < 0) hit = 0;
                if (hit >= cnt) hit = cnt - 1;
            }
            if (ms->active && hit >= 0 && hit != cur) {
                psp_write32(SRW_ADDR_SWAP_PK_CUR, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_SWAP_PK_CUR, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3I. Train Pilot Detail — 5 Modes (TabBar / Stats / SkillLearn / SkillRep / Terr)
     * ====================================================================== */
    if (heartbeat_alive(g_last_train_vblank)) {
        int tmode = g_last_train_mode;
        if (tmode == 0 && valid_guest_ptr(SRW_ADDR_TRAIN_TAB, 4)) {
            int32_t cur_tab = (int32_t)psp_read32(SRW_ADDR_TRAIN_TAB);
            int hit = ms->in_viewport ? hit_test_rects(g_train_tab_rects, 3, ms->x, ms->y) : -1;
            if (ms->active && hit >= 0 && hit != cur_tab) {
                psp_write32(SRW_ADDR_TRAIN_TAB, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_train_ok_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(confirm_btn, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_TRAIN_TAB, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
        if (tmode == 1 && valid_guest_ptr(SRW_ADDR_TRAIN_STATS, 2)) {
            /* Stats (6 rows: ML, RG, SK, DF, EV, HT) */
            int16_t cur = (int16_t)psp_read16(SRW_ADDR_TRAIN_STATS);
            int hit = -1;
            if (ms->in_viewport && ms->x >= 158.0f && ms->x <= 452.0f &&
                ms->y >= 118.0f && ms->y < 118.0f + 6.0f * 20.5f) {
                hit = (int)floorf((ms->y - 118.0f) / 20.5f);
                if (hit < 0) hit = 0;
                if (hit > 5) hit = 5;
            }
            if (ms->active && hit >= 0 && hit != cur) {
                psp_write16(SRW_ADDR_TRAIN_STATS, (uint16_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_train_ok_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(confirm_btn, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write16(SRW_ADDR_TRAIN_STATS, (uint16_t)hit);
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(confirm_btn, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_RIGHT, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_LEFT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
        if (tmode == 2 && valid_guest_ptr(SRW_ADDR_TRAIN_SK_TOT, 20)) {
            /* Skill Learn list (7 rows/page, 1/4 ▶) */
            int32_t total   = (int32_t)psp_read32(SRW_ADDR_TRAIN_SK_TOT);
            int32_t page    = (int32_t)psp_read32(SRW_ADDR_TRAIN_SK_PG);
            int32_t cur_row = (int32_t)psp_read32(SRW_ADDR_TRAIN_SK_ROW);
            int     rem     = (int)total - (int)page * 7;
            int     vis_cnt = (rem > 7) ? 7 : (rem < 0 ? 0 : rem);

            int hit = -1;
            if (vis_cnt >= 1 && ms->in_viewport && ms->x >= 278.0f && ms->x <= 458.0f &&
                ms->y >= 114.0f && ms->y < 114.0f + (float)vis_cnt * 18.5f) {
                hit = (int)floorf((ms->y - 114.0f) / 18.5f);
                if (hit < 0) hit = 0;
                if (hit >= vis_cnt) hit = vis_cnt - 1;
            }
            if (ms->active && hit >= 0 && hit != cur_row) {
                psp_write32(SRW_ADDR_TRAIN_SK_ROW, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_train_sk_pg_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_TRAIN_SK_ROW, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                if (ms->in_viewport && hit_test_rect(&g_train_sk_pg_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_LEFT, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_RIGHT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
        if (tmode == 3 && valid_guest_ptr(SRW_ADDR_TRAIN_SK_REP, 4)) {
            /* Skill Replace (left 8 existing pilot skills) */
            int32_t cur = (int32_t)psp_read32(SRW_ADDR_TRAIN_SK_REP);
            int hit = -1;
            if (ms->in_viewport && ms->x >= 154.0f && ms->x <= 266.0f &&
                ms->y >= 114.0f && ms->y < 114.0f + 8.0f * 16.5f) {
                hit = (int)floorf((ms->y - 114.0f) / 16.5f);
                if (hit < 0) hit = 0;
                if (hit > 7) hit = 7;
            }
            if (ms->active && hit >= 0 && hit != cur) {
                psp_write32(SRW_ADDR_TRAIN_SK_REP, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    psp_write32(SRW_ADDR_TRAIN_SK_REP, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            process_wheel_queue(ms);
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
        if (tmode == 4 && valid_guest_ptr(SRW_ADDR_TRAIN_TERR, 4)) {
            /* Terr (4 rows: A, L, W, S) */
            int32_t cur = (int32_t)psp_read32(SRW_ADDR_TRAIN_TERR);
            int hit = -1;
            if (ms->in_viewport && ms->x >= 158.0f && ms->x <= 452.0f &&
                ms->y >= 122.0f && ms->y < 122.0f + 4.0f * 27.0f) {
                hit = (int)floorf((ms->y - 122.0f) / 27.0f);
                if (hit < 0) hit = 0;
                if (hit > 3) hit = 3;
            }
            if (ms->active && hit >= 0 && hit != cur) {
                psp_write32(SRW_ADDR_TRAIN_TERR, (uint32_t)hit);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_train_ok_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(confirm_btn, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_status_ch_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_inter_ab_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (hit >= 0) {
                    psp_write32(SRW_ADDR_TRAIN_TERR, (uint32_t)hit);
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(confirm_btn, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_RIGHT, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_LEFT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3J. Suborder (SubCmd Main / 5-Pilot Select / Assign / RunSingle) — 218.c
     * ====================================================================== */
    if (heartbeat_alive(g_last_subcmd_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_SUBCMD_PTR, 4)) {
            uint32_t sub = psp_read32(SRW_ADDR_SUBCMD_PTR);
            int smode = g_last_subcmd_mode;
            if (valid_guest_ptr(sub, 192) && psp_read32(sub + 0u) == g_last_subcmd_state) {
                if (smode == 0 || smode == 3) {
                    /* SubCmd Main Menu (0..4; button 4 locked if *(sub+120)==0 or RunSingle pick) */
                    int32_t cur = (int32_t)psp_read32(sub + 4u);
                    int     can_run = (smode == 0 && psp_read32(sub + 120u) != 0u) ? 1 : 0;
                    int     cnt = can_run ? 5 : 4;
                    int     hit = ms->in_viewport ? hit_test_rects(g_subcmd_rects, cnt, ms->x, ms->y) : -1;

                    if (ms->active && hit >= 0 && hit != cur) {
                        psp_write32(sub + 4u, (uint32_t)hit);
                        queue_cursor_se();
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                        if (smode == 0 && ms->in_viewport && hit_test_rect(&g_subcmd_fill_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_SQUARE | SRW_B_R, 3);
                        } else if (smode == 0 && ms->in_viewport && hit_test_rect(&g_subcmd_mode_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_START, 3);
                        } else if (hit >= 0) {
                            psp_write32(sub + 4u, (uint32_t)hit);
                            psp_mouse_pulse_button(confirm_btn, 3);
                        }
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                    if (smode == 0 && (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE)) {
                        psp_mouse_pulse_button(SRW_B_START, 3);
                    }
                    process_wheel_queue(ms);
                    (void)io_buttons; (void)io_ax; (void)io_ay;
                    return 1;
                }
                if (smode == 1) {
                    /* Suborder 5-Pilot Select List (9 rows/page, 1/2 ▶) */
                    int     page    = (int)(int8_t)psp_read8(sub + 180u);
                    int32_t total   = (int32_t)psp_read32(sub + 116u);
                    int32_t cur_row = (int32_t)psp_read32(sub + 124u);
                    int     rem     = (int)total - page * 9;
                    int     vis_cnt = (rem > 9) ? 9 : (rem < 0 ? 0 : rem);

                    int hit = -1;
                    if (vis_cnt >= 1 && ms->in_viewport && ms->x >= 4.0f && ms->x <= 262.0f &&
                        ms->y >= 90.0f && ms->y < 90.0f + (float)vis_cnt * 18.0f) {
                        hit = (int)floorf((ms->y - 90.0f) / 18.0f);
                        if (hit < 0) hit = 0;
                        if (hit >= vis_cnt) hit = vis_cnt - 1;
                    }
                    if (ms->active && hit >= 0 && hit != cur_row) {
                        psp_write32(sub + 124u, (uint32_t)hit);
                        queue_cursor_se();
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                        if (ms->in_viewport && hit_test_rect(&g_sub_page_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                        } else if (ms->in_viewport && (hit_test_rect(&g_sub_order_rect, ms->x, ms->y) ||
                                                       hit_test_rect(&g_sub_title_rect, ms->x, ms->y))) {
                            psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_R, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_sub_srt_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_R, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_sub_ab_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_sub_se_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(confirm_btn, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_sub_bk_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(cancel_btn, 3);
                        } else if (hit >= 0) {
                            psp_write32(sub + 124u, (uint32_t)hit);
                            psp_mouse_pulse_button(confirm_btn, 3);
                        }
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                        if (ms->in_viewport && hit_test_rect(&g_sub_page_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_LEFT, 3);
                        } else if (ms->in_viewport && (hit_test_rect(&g_sub_order_rect, ms->x, ms->y) ||
                                                       hit_test_rect(&g_sub_title_rect, ms->x, ms->y))) {
                            psp_mouse_pulse_button(SRW_B_TRIANGLE | SRW_B_L, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_sub_srt_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_L, 3);
                        } else {
                            psp_mouse_pulse_button(cancel_btn, 3);
                        }
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    }
                    if (ms->wheel_delta > 0) {
                        psp_mouse_pulse_button(SRW_B_LEFT, 3);
                    } else if (ms->wheel_delta < 0) {
                        psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                    }
                    (void)io_buttons; (void)io_ax; (void)io_ay;
                    return 1;
                }
                if (smode == 2) {
                    /* Suborder Right Assign 5-Slot list (sub + 128: 0..4) */
                    int32_t cur = (int32_t)psp_read32(sub + 128u);
                    int hit = -1;
                    if (ms->in_viewport && ms->x >= 290.0f && ms->x <= 466.0f &&
                        ms->y >= 114.0f && ms->y < 114.0f + 5.0f * 20.0f) {
                        hit = (int)floorf((ms->y - 114.0f) / 20.0f);
                        if (hit < 0) hit = 0;
                        if (hit > 4) hit = 4;
                    }
                    if (ms->active && hit >= 0 && hit != cur) {
                        psp_write32(sub + 128u, (uint32_t)hit);
                        queue_cursor_se();
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                        if (hit >= 0) {
                            psp_write32(sub + 128u, (uint32_t)hit);
                            psp_mouse_pulse_button(confirm_btn, 3);
                        }
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                    process_wheel_queue(ms);
                    (void)io_buttons; (void)io_ax; (void)io_ay;
                    return 1;
                }
            }
        }
    }

    /* ======================================================================
     * 3K. Search 3-Tab Grid (Spirit 5x7 / Skill 3x8 / Tech 3x8) — 108.c
     * ====================================================================== */
    if (heartbeat_alive(g_last_search_vblank)) {
        uint32_t s0 = g_last_search_obj;
        if (valid_guest_ptr(s0, 608)) {
            int32_t  tab    = (int32_t)psp_read32(s0 + 184u);
            uint32_t layout = psp_read32(s0 + 56u);
            int32_t  total  = (int32_t)psp_read32(s0 + 596u);
            if (tab >= 0 && tab <= 2 && valid_guest_ptr(layout, 40)) {
                int32_t rows     = (int32_t)psp_read32(layout + 32u);
                int32_t cols     = (int32_t)psp_read32(layout + 36u);
                int32_t cur_idx  = (int32_t)psp_read32(s0 + 188u + (uint32_t)tab * 4u);
                int32_t per_page = rows * cols;
                int32_t cur_page = (per_page > 0) ? (cur_idx / per_page) : 0;

                int hit_tab = ms->in_viewport ? hit_test_rects(g_search_tab_rects, 3, ms->x, ms->y) : -1;
                int hit_idx = -1;
                if (ms->in_viewport && rows >= 1 && cols >= 1 && per_page > 0) {
                    if (tab == 0 && cols == 5) {
                        /* Spirit: 5 cols x 7 rows, x=18..462, y=46..189.5 */
                        if (ms->x >= 18.0f && ms->x < 462.0f &&
                            ms->y >= 46.0f && ms->y < 46.0f + (float)rows * 20.5f) {
                            int c = (int)floorf((ms->x - 18.0f) / ((462.0f - 18.0f) / 5.0f));
                            int r = (int)floorf((ms->y - 46.0f) / 20.5f);
                            int cand = cur_page * per_page + c * rows + r;
                            if (c >= 0 && c < cols && r >= 0 && r < rows && cand < total) {
                                hit_idx = cand;
                            }
                        }
                    } else if (cols == 3) {
                        /* Skill / Tech: 3 cols x 8 rows, x=18..456, y=36..192 */
                        if (ms->x >= 18.0f && ms->x < 456.0f &&
                            ms->y >= 36.0f && ms->y < 36.0f + (float)rows * 19.5f) {
                            int c = (int)floorf((ms->x - 18.0f) / ((456.0f - 18.0f) / 3.0f));
                            int r = (int)floorf((ms->y - 36.0f) / 19.5f);
                            int cand = cur_page * per_page + c * rows + r;
                            if (c >= 0 && c < cols && r >= 0 && r < rows && cand < total) {
                                hit_idx = cand;
                            }
                        }
                    }
                }

                if (ms->active && hit_idx >= 0 && hit_idx != cur_idx) {
                    psp_write32(s0 + 188u + (uint32_t)tab * 4u, (uint32_t)hit_idx);
                    queue_cursor_se();
                }

                if (ms->wheel_delta != 0 && total > per_page) {
                    g_pending_search_obj = s0;
                    g_pending_search_tab = tab;
                    LONG op = (ms->wheel_delta < 0) ? 2 : 3;
#ifdef _WIN32
                    InterlockedExchange(&g_pending_search_op, op);
#else
                    g_pending_search_op = op;
#endif
                }

                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (hit_tab >= 0 && hit_tab != tab) {
                        g_pending_search_obj = s0;
                        g_pending_search_tab = hit_tab;
#ifdef _WIN32
                        InterlockedExchange(&g_pending_search_op, 1);
#else
                        g_pending_search_op = 1;
#endif
                    } else if (ms->in_viewport && (hit_test_rect(&g_search_pg_arrow, ms->x, ms->y) ||
                                                   hit_test_rect(&g_search_pg_btn, ms->x, ms->y))) {
                        g_pending_search_obj = s0;
                        g_pending_search_tab = tab;
#ifdef _WIN32
                        InterlockedExchange(&g_pending_search_op, 2);
#else
                        g_pending_search_op = 2;
#endif
                    } else if (ms->in_viewport && hit_test_rect(&g_search_find_btn, ms->x, ms->y)) {
                        g_pending_search_obj = s0;
                        g_pending_search_tab = (tab + 1) % 3;
#ifdef _WIN32
                        InterlockedExchange(&g_pending_search_op, 1);
#else
                        g_pending_search_op = 1;
#endif
                    } else if (hit_idx >= 0) {
                        psp_write32(s0 + 188u + (uint32_t)tab * 4u, (uint32_t)hit_idx);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    if (ms->in_viewport && (hit_test_rect(&g_search_pg_arrow, ms->x, ms->y) ||
                                            hit_test_rect(&g_search_pg_btn, ms->x, ms->y))) {
                        g_pending_search_obj = s0;
                        g_pending_search_tab = tab;
#ifdef _WIN32
                        InterlockedExchange(&g_pending_search_op, 3);
#else
                        g_pending_search_op = 3;
#endif
                    } else if (ms->in_viewport && hit_test_rect(&g_search_find_btn, ms->x, ms->y)) {
                        g_pending_search_obj = s0;
                        g_pending_search_tab = (tab + 2) % 3;
#ifdef _WIN32
                        InterlockedExchange(&g_pending_search_op, 1);
#else
                        g_pending_search_op = 1;
#endif
                    } else {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }
        }
    }

    /* ======================================================================
     * 3L. Intermission Setup / Library 2-Button Popup (105.c 0x088AFEE0)
     * ====================================================================== */
    if (heartbeat_alive(g_last_setup_pop_vblank) &&
        valid_guest_ptr(SRW_ADDR_SETUP_POP_OPEN, 8) &&
        psp_read32(SRW_ADDR_SETUP_POP_OPEN) == 1u) {
        int32_t cur = (int32_t)psp_read32(SRW_ADDR_SETUP_POP_CUR);
        int hit = ms->in_viewport ? hit_test_rects(g_setup_pop_rects, 2, ms->x, ms->y) : -1;
        if (ms->active && hit >= 0 && hit != cur) {
            psp_write32(SRW_ADDR_SETUP_POP_CUR, (uint32_t)hit);
            queue_cursor_se();
        }
        if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
            if (hit >= 0) {
                psp_write32(SRW_ADDR_SETUP_POP_CUR, (uint32_t)hit);
                psp_mouse_pulse_button(confirm_btn, 3);
            } else if (ms->in_viewport && !hit_test_rect(&g_setup_pop_box, ms->x, ms->y)) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
        }
        if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
            psp_mouse_pulse_button(cancel_btn, 3);
        }
        process_wheel_queue(ms);
        (void)io_buttons; (void)io_ax; (void)io_ay;
        return 1;
    }

    /* ======================================================================
     * 3M. SETUP-SYSTEM (8 rows) & SELECT-LIBRARY (5 rows) — 117.c 0x088CC4EC
     * ====================================================================== */
    if (heartbeat_alive(g_last_setup_menu_vblank)) {
        uint32_t caddr = g_last_setup_menu_addr;
        int cnt = g_last_setup_menu_cnt;
        if (valid_guest_ptr(caddr, 4) && cnt >= 5 && cnt <= 10) {
            int32_t cur = (int32_t)psp_read32(caddr);
            if (cnt == 5) {
                /* SELECT-LIBRARY (Intermission): 5 vertical items */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 96.0f && ms->x <= 388.0f &&
                    ms->y >= 52.0f && ms->y < 52.0f + 5.0f * 28.0f) {
                    hit = (int)floorf((ms->y - 52.0f) / 28.0f);
                    if (hit < 0) hit = 0;
                    if (hit > 4) hit = 4;
                }
                if (ms->active && hit >= 0 && hit != cur) {
                    psp_write32(caddr, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_lib_ok_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(confirm_btn, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_lib_bk_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    } else if (hit >= 0) {
                        psp_write32(caddr, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                process_wheel_queue(ms);
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            } else {
                /* SETUP-SYSTEM (8 rows): BGM Mode / BGM Set / Voice / SFX / BGM / Rename / Save Sort / Install */
                int hit = -1;
                if (ms->in_viewport && ms->x >= 58.0f && ms->x <= 424.0f &&
                    ms->y >= 52.0f && ms->y < 52.0f + (float)cnt * 18.0f) {
                    hit = (int)floorf((ms->y - 52.0f) / 18.0f);
                    if (hit < 0) hit = 0;
                    if (hit >= cnt) hit = cnt - 1;
                }
                if (ms->active && hit >= 0 && hit != cur) {
                    psp_write32(caddr, (uint32_t)hit);
                    queue_cursor_se();
                    cur = hit;
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_setup_done_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_setup_voice_pl, ms->x, ms->y)) {
                        psp_write32(caddr, 2u);
                        psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                    } else if (hit >= 0) {
                        psp_write32(caddr, (uint32_t)hit);
                        if (hit == 1 || hit == 5) {
                            /* <Set>: BGM Set / Rename Squad */
                            psp_mouse_pulse_button(confirm_btn, 3);
                        } else {
                            /* Toggle or slider step left/right based on click side */
                            psp_mouse_pulse_button((ms->x < 312.0f) ? SRW_B_LEFT : SRW_B_RIGHT, 3);
                        }
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3); /* Play voice sample */
                }
                if (ms->wheel_delta != 0 && cur != 1 && cur != 5) {
                    psp_mouse_pulse_button((ms->wheel_delta > 0) ? SRW_B_RIGHT : SRW_B_LEFT, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }
        }
    }

    /* ======================================================================
     * 3R. Generic 2-Choice Menu / Question Dialog (0x088795DC)
     *     - Vertical (mask & 0x50, Up/Down): Start (0) / Link Start (1)
     *     - Horizontal (mask & 0xA0, Left/Right): Question Y (0) / No (1)
     * ====================================================================== */
    if (heartbeat_alive(g_last_dialog2_vblank)) {
        uint32_t caddr = g_last_dialog2_addr;
        uint32_t bmask = g_last_dialog2_mask;
        if (valid_guest_ptr(caddr, 4)) {
            static const srw_rect dlg_vert_rects[2] = {
                {  18.0f,  38.0f, 434.0f,  86.0f }, /* 0: Start */
                {  18.0f, 110.0f, 434.0f, 158.0f }, /* 1: Link Start */
            };
            static const srw_rect dlg_horiz_rects[2] = {
                { 156.0f, 126.0f, 234.0f, 226.0f }, /* 0: Y  (covers both 2-line and 5-line Question boxes) */
                { 244.0f, 126.0f, 324.0f, 226.0f }, /* 1: No */
            };
            int is_vert = (bmask & 0x50u) ? 1 : 0;
            int32_t cur = (int32_t)psp_read32(caddr);
            int hit = -1;
            if (ms->in_viewport) {
                hit = hit_test_rects(is_vert ? dlg_vert_rects : dlg_horiz_rects, 2, ms->x, ms->y);
            }
            if (ms->active && hit >= 0 && hit != cur) {
                psp_write32(caddr, (uint32_t)hit);
                queue_cursor_se();
                cur = hit;
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    psp_write32(caddr, (uint32_t)hit);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->wheel_delta != 0) {
                int next = (ms->wheel_delta > 0) ? 0 : 1;
                if (next != cur) {
                    psp_write32(caddr, (uint32_t)next);
                    queue_cursor_se();
                }
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3Q. Link Start Import Confirmation (Y / No) — 0x08987118 & 0x089879DC
     * ====================================================================== */
    if (heartbeat_alive(g_last_link_yn_vblank)) {
        uint32_t obj = g_last_link_yn_obj;
        if (valid_guest_ptr(obj, 16)) {
            static const srw_rect link_y_rect  = { 172.0f, 190.0f, 232.0f, 224.0f };
            static const srw_rect link_no_rect = { 246.0f, 190.0f, 308.0f, 224.0f };
            int32_t cur = (int32_t)psp_read32(obj + 8u); /* 1=Y (left), 0=No (right) */
            int hit_val = -1;
            if (ms->in_viewport) {
                if (hit_test_rect(&link_y_rect, ms->x, ms->y))       hit_val = 1;
                else if (hit_test_rect(&link_no_rect, ms->x, ms->y)) hit_val = 0;
            }
            if (ms->active && hit_val >= 0 && hit_val != cur) {
                psp_write32(obj + 8u, (uint32_t)hit_val);
                if (valid_guest_ptr(0x08ED052Cu, 4)) {
                    uint32_t mgr = psp_read32(0x08ED052Cu);
                    if (valid_guest_ptr(mgr + 32u, 4)) {
                        uint32_t slot = psp_read32(mgr + 32u);
                        uint32_t anim_addr = 0x08DE7EF0u + slot * 444u;
                        if (valid_guest_ptr(anim_addr, 2)) {
                            psp_write16(anim_addr, (hit_val == 1) ? (uint16_t)(int16_t)(-128) : 46u);
                        }
                    }
                }
                queue_cursor_se();
                cur = hit_val;
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit_val >= 0) {
                    psp_write32(obj + 8u, (uint32_t)hit_val);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->wheel_delta != 0) {
                psp_mouse_pulse_button((ms->wheel_delta > 0) ? SRW_B_LEFT : SRW_B_RIGHT, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3N. Character Profile (Name / DoB / Bloodtype / Okay) — 0x08955B48
     * ====================================================================== */
    if (heartbeat_alive(g_last_profile_vblank)) {
        uint32_t obj = g_last_profile_obj;
        if (valid_guest_ptr(obj, 40)) {
            static const srw_rect prof_rects[4] = {
                { 296.0f,  10.0f, 456.0f, 136.0f }, /* 0: Name */
                { 296.0f, 140.0f, 456.0f, 186.0f }, /* 1: DoB */
                { 296.0f, 190.0f, 456.0f, 236.0f }, /* 2: Bloodtype */
                { 314.0f, 240.0f, 430.0f, 268.0f }, /* 3: Okay */
            };
            int32_t cur = (int32_t)psp_read32(obj + 8u);
            int hit = ms->in_viewport ? hit_test_rects(prof_rects, 4, ms->x, ms->y) : -1;

            if (ms->active && hit >= 0 && hit != cur) {
                psp_write32(obj + 8u, (uint32_t)hit);
                psp_write8(obj + 34u, (hit == 3) ? 0u : 1u);
                queue_cursor_se();
                cur = hit;
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (hit >= 0) {
                    psp_write32(obj + 8u, (uint32_t)hit);
                    psp_write8(obj + 34u, (hit == 3) ? 0u : 1u);
                    if (hit == 2) {
                        /* Bloodtype: left half = Left, right half = Right */
                        psp_mouse_pulse_button((ms->x < 376.0f) ? SRW_B_LEFT : SRW_B_RIGHT, 3);
                    } else {
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->wheel_delta != 0) {
                if (hit == 2 || cur == 2) {
                    psp_mouse_pulse_button((ms->wheel_delta > 0) ? SRW_B_LEFT : SRW_B_RIGHT, 3);
                } else {
                    process_wheel_queue(ms);
                }
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3O. SELECT-BRTH DAY (Month L/R + 7x5 Day Grid) — 0x08952A14
     * ====================================================================== */
    if (heartbeat_alive(g_last_bday_vblank)) {
        uint32_t obj = g_last_bday_obj;
        if (valid_guest_ptr(obj, 16)) {
            int32_t month = (int32_t)psp_read32(obj + 8u);
            int32_t day   = (int32_t)psp_read32(obj + 12u);
            int max_day = 31;
            if (month >= 0 && month < 12 && valid_guest_ptr(0x08C48270u + (uint32_t)month, 1)) {
                int md = (int)(int8_t)psp_read8(0x08C48270u + (uint32_t)month);
                if (md >= 28 && md <= 31) max_day = md;
            }

            static const srw_rect bday_l_rect = { 176.0f, 42.0f, 220.0f, 94.0f };
            static const srw_rect bday_r_rect = { 262.0f, 42.0f, 308.0f, 94.0f };

            int hit_day = -1;
            if (ms->in_viewport && ms->x >= 114.0f && ms->x < 114.0f + 7.0f * 37.0f &&
                ms->y >= 122.0f && ms->y < 122.0f + 5.0f * 22.0f) {
                int col = (int)floorf((ms->x - 114.0f) / 37.0f);
                int row = (int)floorf((ms->y - 122.0f) / 22.0f);
                int idx = row * 7 + col;
                if (col >= 0 && col < 7 && row >= 0 && row < 5 && idx >= 0 && idx < max_day) {
                    hit_day = idx;
                }
            }

            if (ms->active && hit_day >= 0 && hit_day != day) {
                psp_write32(obj + 12u, (uint32_t)hit_day);
                queue_cursor_se();
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&bday_l_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else if (ms->in_viewport && hit_test_rect(&bday_r_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                } else if (hit_day >= 0) {
                    psp_write32(obj + 12u, (uint32_t)hit_day);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->wheel_delta > 0) {
                psp_mouse_pulse_button(SRW_B_L, 3);
            } else if (ms->wheel_delta < 0) {
                psp_mouse_pulse_button(SRW_B_R, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3P. Shared Name Entry & FORCE-NAME ENTRY / Rename Squad — 0x08954EA4
     * ====================================================================== */
    if (heartbeat_alive(g_last_name_vblank)) {
        uint32_t obj = g_last_name_obj;
        if (valid_guest_ptr(obj, 128)) {
            int32_t left_cur      = (int32_t)psp_read32(obj + 92u);
            int     charset       = (int)(int8_t)psp_read8(obj + 96u);
            int     zone          = (int)(int8_t)psp_read8(obj + 97u);   /* 0=Left col, 1=Char grid */
            int     col           = (int)(int8_t)psp_read8(obj + 98u);
            int     row           = (int)(int8_t)psp_read8(obj + 99u);
            int     is_scroll_tbl = (int)psp_read8(obj + 100u);          /* 0=normal (5 charsets), 1=Kanji list */
            int     mode          = (int)(int8_t)psp_read8(obj + 121u);

            int      max_cols = 13;
            int      max_rows = 6;
            float    grid_x0  = 160.0f; /* Exact Kanji cursor box from 0x089534CC: x = 160 + col * 23 */
            float    step_x   = 23.0f;  /* ((col*2 + col)*8 - col) = col * 23 */
            uint32_t str_tbl  = 0;
            if (!is_scroll_tbl && charset >= 0 && charset < 16) {
                grid_x0 = 140.0f;
                step_x  = 22.0f;
                uint32_t ent = 0x08C47F3Cu + (uint32_t)charset * 16u;
                if (valid_guest_ptr(ent, 16)) {
                    int mc = (int)(int8_t)psp_read8(ent + 0u);
                    int mr = (int)(int8_t)psp_read8(ent + 1u);
                    int px = (int)(int8_t)psp_read8(ent + 12u);
                    if (mc >= 1 && mc <= 20) max_cols = mc;
                    if (mr >= 1 && mr <= 8)  max_rows = mr;
                    if (px >= -4 && px <= 32) step_x  = (float)(px + 16);
                    str_tbl = psp_read32(ent + 8u);
                }
            }

            int left_cnt = 0;
            if (mode >= 0 && mode < 8) {
                uint32_t tbl = 0x08C48040u + (uint32_t)mode * 128u;
                while (left_cnt < 8 && valid_guest_ptr(tbl + (uint32_t)left_cnt * 16u, 4) &&
                       psp_read32(tbl + (uint32_t)left_cnt * 16u) != 0xFFFFFFFFu) {
                    left_cnt++;
                }
            }
            if (left_cnt < 2) left_cnt = 6;

            static const srw_rect name7_left[7] = {
                { 42.0f, 108.0f, 126.0f, 126.0f }, /* 0: West/East */
                { 42.0f, 127.0f, 126.0f, 146.0f }, /* 1: First/Last/Nick */
                { 42.0f, 152.0f, 126.0f, 174.0f }, /* 2: Character type */
                { 42.0f, 182.0f, 126.0f, 200.0f }, /* 3: L:<- */
                { 42.0f, 200.0f, 126.0f, 218.0f }, /* 4: R:-> */
                { 42.0f, 218.0f, 126.0f, 236.0f }, /* 5: Reset */
                { 42.0f, 236.0f, 126.0f, 256.0f }, /* 6: Ok */
            };
            static const srw_rect name6_left[6] = {
                { 42.0f, 108.0f, 126.0f, 146.0f }, /* 0: Random */
                { 42.0f, 152.0f, 126.0f, 174.0f }, /* 1: Character type */
                { 42.0f, 182.0f, 126.0f, 200.0f }, /* 2: L:<- */
                { 42.0f, 200.0f, 126.0f, 218.0f }, /* 3: R:-> */
                { 42.0f, 218.0f, 126.0f, 236.0f }, /* 4: Reset */
                { 42.0f, 236.0f, 126.0f, 256.0f }, /* 5: Ok */
            };
            static const srw_rect name_del_rect = { 166.0f, 248.0f, 208.0f, 272.0f };
            static const srw_rect name_bk_rect  = { 254.0f, 248.0f, 294.0f, 272.0f };
            static const srw_rect name_x_rect   = { 340.0f, 248.0f, 368.0f, 272.0f };

            int hit_left = -1;
            int hit_col  = -1;
            int hit_row  = -1;
            if (ms->in_viewport) {
                if (left_cnt == 7) {
                    hit_left = hit_test_rects(name7_left, 7, ms->x, ms->y);
                } else {
                    hit_left = hit_test_rects(name6_left, 6, ms->x, ms->y);
                    if (hit_left >= left_cnt) hit_left = -1;
                }
                /* Exact game character grid coordinates:
                 * Normal 5 charsets (0x08953DF8..0x08953EC8): x = 140 + col*(pad_x+16), y = 105 + row*20
                 * Kanji sub-table  (0x08953D58..0x08953DA0): x = 163 + col*20, y = 105 + row*20, 483 rows */
                if (hit_left < 0 && ms->x >= grid_x0 - 2.0f && ms->x < grid_x0 + (float)max_cols * step_x &&
                    ms->y >= 105.0f && ms->y < 105.0f + (float)max_rows * 20.0f) {
                    int c = (int)floorf((ms->x - grid_x0) / step_x);
                    int r = (int)floorf((ms->y - 105.0f) / 20.0f);
                    if (c >= 0 && c < max_cols && r >= 0 && r < max_rows) {
                        int cell_ok = 1;
                        if (is_scroll_tbl) {
                            /* Check Shift-JIS 2-byte cell in Kanji buffer (*(0x08ECFC10) + (scroll+r)*27 + c*2) */
                            int32_t scroll_row = (int32_t)psp_read32(obj + 104u);
                            int32_t abs_row = scroll_row + r;
                            if (abs_row < 0 || abs_row >= 483) {
                                cell_ok = 0;
                            } else if (valid_guest_ptr(0x08ECFC10u, 4)) {
                                uint32_t kbuf = psp_read32(0x08ECFC10u);
                                uint32_t off  = (uint32_t)abs_row * 27u + (uint32_t)c * 2u;
                                if (valid_guest_ptr(kbuf + off, 2)) {
                                    uint8_t b0 = psp_read8(kbuf + off);
                                    uint8_t b1 = psp_read8(kbuf + off + 1u);
                                    if (b0 == 0 || (b0 == 0x81u && b1 == 0x40u) || (b0 == 0x20u && b1 == 0x20u)) {
                                        cell_ok = 0;
                                    }
                                }
                            }
                        } else if (valid_guest_ptr(str_tbl + (uint32_t)(r * max_cols + c) * 4u, 4)) {
                            uint32_t sptr = psp_read32(str_tbl + (uint32_t)(r * max_cols + c) * 4u);
                            if (!valid_guest_ptr(sptr, 4) || psp_read8(sptr) == 0) {
                                cell_ok = 0;
                            } else if (valid_guest_ptr(0x08C47070u, 4)) {
                                /* Match game's 0x089520B4 blank-cell strcmp against 0x08C47070 */
                                int same = 1;
                                for (uint32_t k = 0; k < 8; k++) {
                                    uint8_t a = psp_read8(sptr + k);
                                    uint8_t b = psp_read8(0x08C47070u + k);
                                    if (a != b) { same = 0; break; }
                                    if (a == 0) break;
                                }
                                if (same) cell_ok = 0;
                            }
                        }
                        if (cell_ok) {
                            hit_col = c;
                            hit_row = r;
                        }
                    }
                }
            }

            if (ms->active) {
                if (hit_left >= 0) {
                    if (zone != 0 || left_cur != hit_left) {
                        psp_write8(obj + 97u, 0u);
                        psp_write32(obj + 92u, (uint32_t)hit_left);
                        queue_cursor_se();
                    }
                } else if (hit_col >= 0 && hit_row >= 0) {
                    if (zone != 1 || col != hit_col || row != hit_row) {
                        psp_write8(obj + 97u, 1u);
                        psp_write8(obj + 98u, (uint8_t)hit_col);
                        psp_write8(obj + 99u, (uint8_t)hit_row);
                        queue_cursor_se();
                    }
                }
            }

            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&name_del_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                } else if (ms->in_viewport && hit_test_rect(&name_bk_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                } else if (ms->in_viewport && hit_test_rect(&name_x_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_CROSS, 3);
                } else if (hit_left >= 0) {
                    int l_idx = (left_cnt == 7) ? 3 : 2;
                    int r_idx = (left_cnt == 7) ? 4 : 3;
                    psp_write8(obj + 97u, 0u);
                    psp_write32(obj + 92u, (uint32_t)hit_left);
                    if (hit_left == l_idx) {
                        psp_mouse_pulse_button(SRW_B_L, 3);
                    } else if (hit_left == r_idx) {
                        psp_mouse_pulse_button(SRW_B_R, 3);
                    } else {
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                } else if (hit_col >= 0 && hit_row >= 0) {
                    psp_write8(obj + 97u, 1u);
                    psp_write8(obj + 98u, (uint8_t)hit_col);
                    psp_write8(obj + 99u, (uint8_t)hit_row);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(SRW_B_TRIANGLE, 3); /* Backspace */
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_SQUARE, 3); /* Delete */
            }
            if (ms->wheel_delta != 0) {
                if (is_scroll_tbl && ms->in_viewport && ms->x >= 138.0f) {
                    /* Scroll Kanji sub-table rows smoothly (0..477) */
                    int32_t cur_sc = (int32_t)psp_read32(obj + 104u);
                    int32_t new_sc = cur_sc - ms->wheel_delta;
                    if (new_sc < 0) new_sc = 0;
                    if (new_sc > 477) new_sc = 477;
                    if (new_sc != cur_sc) {
                        psp_write32(obj + 104u, (uint32_t)new_sc);
                        queue_cursor_se();
                    }
                } else if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else {
                    psp_mouse_pulse_button(SRW_B_R, 3);
                }
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 3A. Encyclopedia (RoboDx / CharDx / Glossary) — List vs Detail Mode
     * ====================================================================== */
    if (heartbeat_alive(g_last_enc_vblank)) {
        uint32_t ctrl_obj = g_last_enc_ctrl_obj;
        uint32_t list_obj = g_last_enc_list_obj;
        if (valid_guest_ptr(ctrl_obj, 24) && valid_guest_ptr(list_obj, 96)) {
            uint32_t list_view   = psp_read32(ctrl_obj + 16u);
            uint32_t detail_view = psp_read32(ctrl_obj + 20u);
            int list_visible   = (valid_guest_ptr(list_view, 8)   && psp_read8(list_view + 4u) == 0) ? 1 : 0;
            int detail_visible = (valid_guest_ptr(detail_view, 8) && psp_read8(detail_view + 4u) == 0) ? 1 : 0;

            /* Detail View (RoboDx / CharDx / Glossary entry open):
             * Lock out all list hover & page turning! */
            if (detail_visible || !list_visible) {
                int16_t lib_sub = valid_guest_ptr(SRW_ADDR_SUB2, 2) ? (int16_t)psp_read16(SRW_ADDR_SUB2) : -1;
                if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_UP, 6);
                } else if (ms->wheel_delta < 0) {
                    psp_mouse_pulse_button(SRW_B_DOWN, 6);
                }
                if (lib_sub == 1) {
                    /* CharDx Detail ONLY: Middle-click plays voice line (Square:Line) */
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                        psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                        if (ms->in_viewport && hit_test_rect(&g_chardx_portr_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_CIRCLE, 3);
                        } else if (ms->in_viewport && hit_test_rect(&g_chardx_line_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_SQUARE, 3);
                        }
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            uint32_t grid = psp_read32(list_obj + 80u);
            if (valid_guest_ptr(grid, 16)) {
                int cur_slot    = (int)psp_read8(grid + 4u);
                int d5          = (int)psp_read8(grid + 5u);
                int d6          = (int)psp_read8(grid + 6u);
                int rows        = (d5 > d6) ? d5 : d6;
                int cols        = (d5 > d6) ? d6 : d5;
                int total_items = (int)psp_read16(grid + 8u);
                int cur_page    = (int)psp_read16(grid + 10u);
                int total_pages = (int)psp_read16(grid + 12u);
                int per_page    = rows * cols;

                if (rows >= 1 && rows <= 16 && (cols == 2 || cols == 3) && per_page > 0) {
                    int page_delta = 0;
                    int wrap_page  = 0;
                    if (ms->wheel_delta > 0) {
                        page_delta = -1;
                    } else if (ms->wheel_delta < 0) {
                        page_delta = +1;
                    } else if ((ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) &&
                               ms->in_viewport && hit_test_rect(&g_enc_page_rect, ms->x, ms->y)) {
                        page_delta = +1;
                        wrap_page  = 1;
                    } else if ((ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) &&
                               ms->in_viewport && hit_test_rect(&g_enc_page_rect, ms->x, ms->y)) {
                        page_delta = -1;
                        wrap_page  = 1;
                    }

                    if (page_delta != 0 && total_pages > 1) {
                        int np = cur_page + page_delta;
                        if (wrap_page) {
                            if (np < 0) np = total_pages - 1;
                            if (np >= total_pages) np = 0;
                        } else {
                            if (np < 0) np = 0;
                            if (np >= total_pages) np = total_pages - 1;
                        }
                        if (np != cur_page) {
                            int ns = cur_slot;
                            int max_on_pg = total_items - np * per_page;
                            if (max_on_pg < 1) max_on_pg = 1;
                            if (max_on_pg > per_page) max_on_pg = per_page;
                            if (ns >= max_on_pg) ns = max_on_pg - 1;
                            queue_enc_page_turn(list_obj, grid, np, ns);
                        }
                        (void)io_buttons; (void)io_ax; (void)io_ay;
                        return 1;
                    }

                    int hit_slot = -1;
                    if (ms->in_viewport && ms->y >= 45.0f && ms->y < 45.0f + (float)rows * 16.0f &&
                        ms->x >= 10.0f && ms->x <= 478.0f) {
                        int r = (int)floorf((ms->y - 45.0f) / 16.0f);
                        int c = 0;
                        if (cols == 2) {
                            c = (ms->x < 244.0f) ? 0 : 1;
                        } else {
                            c = (ms->x < 172.0f) ? 0 : (ms->x < 323.0f) ? 1 : 2;
                        }
                        int cand = c * rows + r;
                        if (r >= 0 && r < rows && c >= 0 && c < cols &&
                            (cur_page * per_page + cand) < total_items) {
                            hit_slot = cand;
                        }
                    }

                    if (ms->active && hit_slot >= 0 && hit_slot != cur_slot) {
                        queue_enc_slot_refresh(list_obj, grid, hit_slot);
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                        if (ms->in_viewport && hit_test_rect(&g_enc_kana_rect, ms->x, ms->y)) {
                            psp_mouse_pulse_button(SRW_B_START, 3);
                        } else if (hit_slot >= 0) {
                            if (hit_slot != cur_slot) {
                                queue_enc_slot_refresh(list_obj, grid, hit_slot);
                            }
                            psp_mouse_pulse_button(confirm_btn, 3);
                        }
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                    if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                        psp_mouse_pulse_button(SRW_B_START, 3);
                    }
                    (void)io_buttons; (void)io_ax; (void)io_ay;
                    return 1;
                }
            }
        }
    }

    /* ======================================================================
     * 3B. Sound Select (8 tracks/page) — Direct RAM (snd_sel + 44) + SE 0
     * ====================================================================== */
    if (heartbeat_alive(g_last_snd_sel_vblank)) {
        if (valid_guest_ptr(SRW_ADDR_SND_SEL_PTR, 4)) {
            uint32_t snd_sel = psp_read32(SRW_ADDR_SND_SEL_PTR);
            if (valid_guest_ptr(snd_sel, 56)) {
                int32_t total_items = (int32_t)psp_read32(snd_sel + 20u);
                int     page        = (int)(int8_t)psp_read8(snd_sel + 24u);
                int32_t cur_row     = (int32_t)psp_read32(snd_sel + 44u);

                int hit = -1;
                if (ms->in_viewport && ms->x >= 80.0f && ms->x <= 400.0f &&
                    ms->y >= 46.0f && ms->y < 46.0f + 8.0f * 24.0f) {
                    int r = (int)floorf((ms->y - 46.0f) / 24.0f);
                    if (r >= 0 && r < 8 && (page * 8 + r) < total_items) {
                        hit = r;
                    }
                }

                if (ms->active && hit >= 0 && hit != cur_row) {
                    psp_write32(snd_sel + 44u, (uint32_t)hit);
                    queue_cursor_se();
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                    if (ms->in_viewport && hit_test_rect(&g_snd_ok_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_CIRCLE, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_snd_back_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_CROSS, 3);
                    } else if (ms->in_viewport && hit_test_rect(&g_snd_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                    } else if (hit >= 0) {
                        psp_write32(snd_sel + 44u, (uint32_t)hit);
                        psp_mouse_pulse_button(confirm_btn, 3);
                    }
                }
                if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                    if (ms->in_viewport && hit_test_rect(&g_snd_page_rect, ms->x, ms->y)) {
                        psp_mouse_pulse_button(SRW_B_LEFT, 3);
                    } else {
                        psp_mouse_pulse_button(cancel_btn, 3);
                    }
                }
                if (ms->wheel_delta > 0) {
                    psp_mouse_pulse_button(SRW_B_LEFT, 3);
                } else if (ms->wheel_delta < 0) {
                    psp_mouse_pulse_button(SRW_B_RIGHT, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }
        }
    }

    /* ======================================================================
     * 3C. Scenario Chart — Direct Node Hover (chart+244/246) + Horizontal Pan
     * ====================================================================== */
    if (heartbeat_alive(g_last_chart_vblank)) {
        uint32_t chart = g_last_chart_obj;
        if (valid_guest_ptr(chart, 3320)) {
            uint8_t detail_open = psp_read8(chart + 269u);
            if (detail_open) {
                /* Stage detail popup open: click anywhere or right-click to close */
                if ((ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) ||
                    (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT)) {
                    psp_mouse_pulse_button(cancel_btn, 3);
                }
                (void)io_buttons; (void)io_ax; (void)io_ay;
                return 1;
            }

            int32_t node_count = (int32_t)psp_read32(chart + 4u);
            if (node_count > 512) node_count = 512;
            int16_t cur_wx   = (int16_t)psp_read16(chart + 244u);
            int16_t cur_wy   = (int16_t)psp_read16(chart + 246u);
            int16_t scroll_x = (int16_t)psp_read16(chart + 248u);

            int16_t max_wx = 480;
            int best_wx = 0, best_wy = 0, found_node = 0;
            float best_d2 = 999999.0f;

            if (node_count > 0 && valid_guest_ptr(chart + 3312u, (uint32_t)(node_count * 4))) {
                for (int i = 0; i < node_count; i++) {
                    uint32_t np = psp_read32(chart + 3312u + (uint32_t)(i * 4));
                    if (!valid_guest_ptr(np, 8)) continue;
                    int8_t col     = (int8_t)psp_read8(np + 4u);
                    int8_t sub_idx = (int8_t)psp_read8(np + 5u);
                    if (col < 0 || col > 120 || sub_idx < 0 || sub_idx > 3) continue;
                    int8_t layout_id = (int8_t)psp_read8(chart + 171u + (uint32_t)col);
                    uint32_t row_addr = SRW_ADDR_CHART_ROW_TBL + (uint32_t)(layout_id * 4 + sub_idx);
                    if (!valid_guest_ptr(row_addr, 1)) continue;
                    int8_t row = (int8_t)psp_read8(row_addr);

                    int16_t wx = (int16_t)(col * 24 + 64);
                    int16_t wy = (int16_t)(row * 24 + 48);
                    if (wx > max_wx) max_wx = wx;

                    if (ms->in_viewport) {
                        float sx = (float)(wx - scroll_x);
                        float sy = (float)wy;
                        float dx = ms->x - sx;
                        float dy = ms->y - sy;
                        if (fabsf(dx) <= 12.0f && fabsf(dy) <= 14.0f) {
                            float d2 = dx * dx + dy * dy;
                            if (d2 < best_d2) {
                                best_d2 = d2;
                                best_wx = wx;
                                best_wy = wy;
                                found_node = 1;
                            }
                        }
                    }
                }
            }

            int16_t max_scroll = (max_wx > 420) ? (int16_t)(max_wx - 420) : 0;

            /* Wheel Up/Down -> Horizontal Scroll */
            if (ms->wheel_delta != 0) {
                int ns = (int)scroll_x - ms->wheel_delta * 48;
                if (ns < 0) ns = 0;
                if (ns > max_scroll) ns = max_scroll;
                psp_write16(chart + 248u, (uint16_t)(int16_t)ns);
                psp_write16(chart + 254u, 0u);
                psp_write16(chart + 256u, 0u);
            }

            /* Drag -> Smooth Horizontal Scroll */
            if (ms->is_dragging && (ms->drag_button == drag_btn)) {
                const float sign = cfg->mouse_invert_drag ? -1.0f : 1.0f;
                const float sens = (cfg->mouse_sensitivity > 0.1f) ? cfg->mouse_sensitivity : 1.0f;
                int ns = (int)scroll_x - (int)roundf(ms->dx * sign * sens);
                if (ns < 0) ns = 0;
                if (ns > max_scroll) ns = max_scroll;
                psp_write16(chart + 248u, (uint16_t)(int16_t)ns);
                psp_write16(chart + 254u, 0u);
                psp_write16(chart + 256u, 0u);
            } else if (ms->active && found_node) {
                if (best_wx != cur_wx || best_wy != cur_wy) {
                    psp_write16(chart + 244u, (uint16_t)(int16_t)best_wx);
                    psp_write16(chart + 246u, (uint16_t)(int16_t)best_wy);
                    queue_cursor_se();
                }
            }

            if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
                if (ms->in_viewport && hit_test_rect(&g_chart_ok_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_CIRCLE, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_chart_bk_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_CROSS, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_chart_spd_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
                } else if (ms->in_viewport && hit_test_rect(&g_chart_map_rect, ms->x, ms->y)) {
                    psp_mouse_pulse_button(SRW_B_L, 3);
                } else if (found_node) {
                    psp_write16(chart + 244u, (uint16_t)(int16_t)best_wx);
                    psp_write16(chart + 246u, (uint16_t)(int16_t)best_wy);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
                psp_mouse_pulse_button(cancel_btn, 3);
            }
            if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
                psp_mouse_pulse_button(SRW_B_L, 3);
            }
            (void)io_buttons; (void)io_ax; (void)io_ay;
            return 1;
        }
    }

    /* ======================================================================
     * 4. Battle Map (Free Map / Move Robot ONLY) — Instant Tile + Zoom + Pan
     * ====================================================================== */
    srw_battle_map_info bm;
    if (g_state != 7 && read_battle_map_info(&bm)) {
        const float sign = cfg->mouse_invert_drag ? -1.0f : 1.0f;
        const float sens = (cfg->mouse_sensitivity > 0.1f) ? cfg->mouse_sensitivity : 1.0f;

        if (!ms->active) {
            restore_map_cam_mode(bm.map_ctrl);
        } else {
            /* Keep Battle Map camera locked in free-cam (mode 4) while using the mouse
             * so hovering/clicking units or tiles near screen edges never drifts the map.
             * Camera returns to auto-follow (mode 0) automatically when using keyboard
             * (!ms->active) or when leaving map cursor control (!heartbeat_alive). */
            uint32_t cur_mode = psp_read32(bm.map_ctrl + 68);
            if (!g_map_free_cam && cur_mode != 4u) {
                g_map_saved_cam_mode = cur_mode;
                g_map_free_cam = 1;
            }
            if (cur_mode != 4u) {
                psp_write32(bm.map_ctrl + 68, 4u);
            }
        }

        /* Wheel Up / Down -> Smooth Zoom-to-Cursor (20480 .. 65536) + Bounds Clamp */
        if (ms->wheel_delta != 0) {
            int32_t old_z = bm.zoom_fixed;
            int32_t nz = old_z + ms->wheel_delta * 4096;
            if (nz > 65536) nz = 65536;
            if (nz < 20480) nz = 20480;
            if (nz != old_z && old_z > 0) {
                float ratio  = (float)nz / (float)old_z;
                float new_tw = bm.tile_w * ratio;
                float new_th = bm.tile_h * ratio;
                float pivot_x = ms->in_viewport ? ms->x : 240.0f;
                float pivot_y = ms->in_viewport ? ms->y : 136.0f;
                float new_cx  = pivot_x - (pivot_x - bm.cam_x) * ratio;
                float new_cy  = pivot_y - (pivot_y - bm.cam_y) * ratio;
                float map_px_w = (float)bm.map_w * new_tw;
                float map_px_h = (float)bm.map_h * new_th;

                if (map_px_w <= 480.0f) {
                    new_cx = (480.0f - map_px_w) * 0.5f;
                } else {
                    float min_cx = 480.0f - map_px_w;
                    if (new_cx > 0.0f) new_cx = 0.0f;
                    if (new_cx < min_cx) new_cx = min_cx;
                }
                if (map_px_h <= 272.0f) {
                    new_cy = (272.0f - map_px_h) * 0.5f;
                } else {
                    float min_cy = 272.0f - map_px_h;
                    if (new_cy > 0.0f) new_cy = 0.0f;
                    if (new_cy < min_cy) new_cy = min_cy;
                }

                psp_write32(bm.map_ctrl + 12, (uint32_t)nz);
                psp_write_f32(bm.map_ctrl + 4, new_cx);
                psp_write_f32(bm.map_ctrl + 8, new_cy);
                psp_write_f32(bm.map_view + 1304, new_cx);
                psp_write_f32(bm.map_view + 1308, new_cy);

                bm.zoom_fixed = nz;
                bm.tile_w = new_tw;
                bm.tile_h = new_th;
                bm.cam_x  = new_cx;
                bm.cam_y  = new_cy;
            }
        }

        /* Click & Drag -> Smooth 60fps Map Pan */
        if (ms->is_dragging && (ms->drag_button == drag_btn)) {
            float new_cx = bm.cam_x + ms->dx * sign * sens;
            float new_cy = bm.cam_y + ms->dy * sign * sens;
            float map_px_w = (float)bm.map_w * bm.tile_w;
            float map_px_h = (float)bm.map_h * bm.tile_h;

            if (map_px_w <= 480.0f) {
                new_cx = (480.0f - map_px_w) * 0.5f;
            } else {
                float min_cx = 480.0f - map_px_w;
                if (new_cx > 0.0f) new_cx = 0.0f;
                if (new_cx < min_cx) new_cx = min_cx;
            }
            if (map_px_h <= 272.0f) {
                new_cy = (272.0f - map_px_h) * 0.5f;
            } else {
                float min_cy = 272.0f - map_px_h;
                if (new_cy > 0.0f) new_cy = 0.0f;
                if (new_cy < min_cy) new_cy = min_cy;
            }

            psp_write_f32(bm.map_ctrl + 4, new_cx);
            psp_write_f32(bm.map_ctrl + 8, new_cy);
            psp_write_f32(bm.map_view + 1304, new_cx);
            psp_write_f32(bm.map_view + 1308, new_cy);
        } else if (ms->active && ms->in_viewport) {
            /* Hover -> Instant Tile Cursor Teleport ONLY when mouse actually moved or clicked */
            int mouse_moved  = (fabsf(ms->dx) > 0.25f || fabsf(ms->dy) > 0.25f) ? 1 : 0;
            int left_clicked = (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) ? 1 : 0;
            if (mouse_moved || left_clicked) {
                int tx = (int)floorf((ms->x - bm.cam_x) / bm.tile_w);
                int ty = (int)floorf((ms->y - bm.cam_y) / bm.tile_h);
                if (tx < 0) tx = 0;
                if (tx >= bm.map_w) tx = bm.map_w - 1;
                if (ty < 0) ty = 0;
                if (ty >= bm.map_h) ty = bm.map_h - 1;

                int16_t cur_tx = (int16_t)psp_read16(bm.map_ctrl + 36);
                int16_t cur_ty = (int16_t)psp_read16(bm.map_ctrl + 38);
                if (tx != cur_tx || ty != cur_ty) {
                    teleport_map_cursor(&bm, tx, ty);
                }
                if (left_clicked) {
                    teleport_map_cursor(&bm, tx, ty);
                    psp_mouse_pulse_button(confirm_btn, 3);
                }
            }
        }

        if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
            psp_mouse_pulse_button(cancel_btn, 3);
        }
        if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
            psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
        }
        (void)io_buttons; (void)io_ax; (void)io_ay;
        return 1;
    }

    /* ======================================================================
     * 5. Clean Fallback (Dialogue, Cutscenes, Logo/Intro, Unmapped Screens)
     *    Zero unsolicited Up/Down stepping!
     * ====================================================================== */
    if (ms->clicked_buttons & PSP_MOUSE_BTN_LEFT) {
        if (g_state == 3 || g_state == 4) {
            psp_mouse_pulse_button(confirm_btn | SRW_B_START, 3);
        } else {
            psp_mouse_pulse_button(confirm_btn, 3);
        }
    }
    if (ms->clicked_buttons & PSP_MOUSE_BTN_RIGHT) {
        psp_mouse_pulse_button(cancel_btn, 3);
    }
    if (ms->clicked_buttons & PSP_MOUSE_BTN_MIDDLE) {
        psp_mouse_pulse_button(SRW_B_TRIANGLE, 3);
    }
    process_wheel_queue(ms);

    (void)io_buttons; (void)io_ax; (void)io_ay;
    return 1;
}

void srwz2_mouse_init(void) {
    psp_ctrl_set_guest_hook(srwz2_guest_ctrl_hook);
    psp_mouse_set_handler(srwz2_mouse_handler);
}
