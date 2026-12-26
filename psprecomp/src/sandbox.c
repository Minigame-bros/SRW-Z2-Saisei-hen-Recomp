/* SRW Z2 Saisei-hen — Native PC Battle Sandbox Engine
 *
 * Reads runtime Mech (778), Weapon, and Pilot (858) tables directly from
 * guest RAM (loaded from ULJS00460_EBOOT.BIN), builds the exact 2,632-byte
 * BattleStruct at 0x08FA1FFC, plays the chosen BGM via 0x088D2CA8, and
 * manages the clean Title -> Battle -> Sandbox return loop.
 */

#include "psprecomp/sandbox.h"
#include "psprecomp/mem.h"
#include "psprecomp/overlay.h"
#include "sandbox_mech_pilots.h"
#include "sandbox_tbg_data.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* ---- SRW Z2 Static RAM Addresses (ULJS00460) ----------------------------- */
#define Z2_MECH_TABLE_ADDR     0x08C6A250u /* 778 entries * 72 bytes */
#define Z2_MECH_COUNT          778
#define Z2_WEAPON_LINK_ADDR    0x08CB0AC8u /* 778 entries * 8 bytes {cnt, ptr} */
#define Z2_PILOT_TABLE_ADDR    0x08C81058u /* 858 entries * 74 bytes */
#define Z2_PILOT_MAP_ADDR      0x08C809A4u /* 858 * uint16: pilot_id -> Pilot62 index (0x0892A898) */
#define Z2_PILOT62_TABLE_ADDR  0x08C77D68u /* 606 entries * 62 bytes */
#define Z2_PILOT62_COUNT       606
#define Z2_PILOT_COUNT         858
#define Z2_BGM_TABLE_ADDR      0x08C5C950u /* ~135 entries * 12 bytes */
#define Z2_BGM_MAX             140
#define Z2_SUBPILOT_TABLE_ADDR 0x08CBCC68u /* 589 entries * 26 bytes */
#define Z2_SUBPILOT_COUNT      589
#define Z2_TBG_COUNT           203         /* 203 backgrounds in BTL3/TBG.BIN (0..202) */
#define Z2_CAM_DEFAULT_ADDR    0x089E8320u /* 0x089F0000 - 31968 (18 bytes) */

#define Z2_BATTLE_STRUCT_ADDR  0x08FA1FFCu /* 2,632 bytes */
#define Z2_BATTLE_STRUCT_PTR   0x08FA1F70u
#define Z2_BATTLE_STRUCT_SIZE  2632u

#define Z2_GAME_STATE_ADDR     (0x08DE0000u + 27580u)
#define Z2_TITLE_SUB_ADDR      (0x08DE0000u + 27648u)
#define Z2_TITLE_CURSOR_ADDR   (0x08DE0000u + 27652u)
#define Z2_TITLE_IDLE_ADDR     (0x08DE0000u + 27656u)
#define Z2_TITLE_ANIM_ADDR     (0x08DF0000u - 32630u)
#define Z2_DEMO_EXIT_ADDR      (0x08DE0000u + 27536u)

/* ---- Static Storage ------------------------------------------------------ */
static int              g_db_loaded = 0;
static SandboxMechInfo  g_mechs[Z2_MECH_COUNT];
static int              g_mech_count = 0;
static SandboxPilotInfo g_pilots[Z2_PILOT_COUNT];
static int              g_pilot_count = 0;
static SandboxBgmInfo   g_bgms[Z2_BGM_MAX];
static int              g_bgm_count = 0;

static SandboxConfig    g_cfg;
static int              g_cfg_inited = 0;

enum {
    SB_IDLE = 0,
    SB_WAIT_TITLE_FOR_LAUNCH = 1, /* Waiting for DataInstall (36) or Demo (31) to exit to Title (7) */
    SB_BLACKOUT_HOLD = 2,         /* 0.5s (30 frames) clean black screen for video capture/editing */
    SB_LAUNCH_PENDING = 3,        /* State 7 fadeout triggered -> waiting for State 30 (kept black) */
    SB_IN_BATTLE = 4,
    SB_RETURNING = 5,             /* State 33 -> Title (7) -> route directly into State 36 (kept black) */
    SB_WAIT_S36_RETURN = 6        /* Waiting for State 36 (DataInstall) to settle before opening Sandbox */
};
static int g_sb_phase = SB_IDLE;
static int g_blackout_frames = 0;
static int g_return_delay = 0;
static int g_stop_bgm_req = 0;

/* Automated TBG 0..202 real in-game preview capture state */
static int g_tbg_cap_active = 0;
static int g_tbg_cap_cur = 0;
static int g_tbg_cap_end = 202;
static int g_tbg_cap_s31_frames = 0;
static int g_tbg_cap_want_exit = 0;

void psp_sandbox_start_tbg_capture(int start_id, int end_id) {
    if (start_id < 0) start_id = 0;
    if (end_id >= Z2_TBG_COUNT) end_id = Z2_TBG_COUNT - 1;
    g_tbg_cap_active = 1;
    g_tbg_cap_cur = start_id;
    g_tbg_cap_end = end_id;
    g_tbg_cap_s31_frames = 0;
    g_tbg_cap_want_exit = 0;
    printf("[TBG-CAP] Armed automated real-engine capture for TBG #%d..#%d\n", start_id, end_id);
}

int psp_sandbox_is_tbg_capturing(void) {
    return g_tbg_cap_active;
}

int psp_sandbox_tbg_capture_wants_exit(void) {
    return (g_tbg_cap_active && g_tbg_cap_want_exit) ? 1 : 0;
}

int psp_sandbox_poll_tbg_capture_frame(void) {
    if (!g_tbg_cap_active || g_sb_phase != SB_IN_BATTLE) return -1;
    uint32_t gs = psp_read32(Z2_GAME_STATE_ADDR);
    if (gs != 28u && gs != 31u) return -1;
    g_tbg_cap_s31_frames++;
    if (g_tbg_cap_s31_frames == 40) {
        return g_tbg_cap_cur;
    }
    if (g_tbg_cap_s31_frames >= 42) {
        g_tbg_cap_want_exit = 1;
    }
    return -1;
}

/* ---- Terrain Modes: 0=Mat dat (Air/Ground/Water), 1=Vu tru (Space), 2=Gia lap Z2 (#0) ---- */
static SandboxTerrainInfo g_terrains[4];
static int g_terrain_count = 0;

static void init_terrains(void) {
    if (g_terrain_count > 0) return;
    int n = 0;
    g_terrains[n++] = (SandboxTerrainInfo){ 67, 12, 15, 38, 0, 0, 1, "Mặt đất" };
    g_terrains[n++] = (SandboxTerrainInfo){  1,  1,  1, 38, 0, 1, 0, "Vũ trụ" };
    g_terrains[n++] = (SandboxTerrainInfo){  0,  0,  0,  0, 0, 0, 0, "Giả lập Z2 (#0)" };
    g_terrain_count = n;
}

/* ---- Series Names (0..41) ------------------------------------------------ */
static const char *g_series_names[42] = {
    "Zambot 3",            /* 0 */
    "Daitarn 3",           /* 1 */
    "Trider G7",           /* 2 */
    "God Sigma",           /* 3 */
    "Baldios",             /* 4 */
    "Godmars",             /* 5 */
    "Xabungle",            /* 6 */
    "VOTOMS",              /* 7 */
    "VOTOMS: Pailsen",     /* 8 */
    "VOTOMS: Red Shoulder",/* 9 */
    "VOTOMS: Last Red",    /* 10 */
    "Orguss",              /* 11 */
    "Zeta Gundam",         /* 12 */
    "Char's Counterattack",/* 13 */
    "Gundam Wing",         /* 14 */
    "Gundam X",            /* 15 */
    "Turn A Gundam",       /* 16 */
    "Gundam SEED Destiny", /* 17 */
    "Gundam 00 (S1)",      /* 18 */
    "Dancouga",            /* 19 */
    "Dancouga Nova",       /* 20 */
    "Shin Getter Robo",    /* 21 */
    "Shin Mazinger Z",     /* 22 */
    "Dai-Guard",           /* 23 */
    "The Big O",           /* 24 */
    "King Gainer",         /* 25 */
    "Gravion Zwei",        /* 26 */
    "Aquarion",            /* 27 */
    "Code Geass R1",       /* 28 */
    "Gurren Lagann",       /* 29 */
    "Gurren Lagann Movie", /* 30 */
    "Macross Frontier",    /* 31 */
    "Series 32",           /* 32 */
    "Eureka Seven",        /* 33 */
    "SRW Original / Enemy",/* 34 */
    "Tetsujin 28-go",      /* 35 */
    "Gundam 00 (S2)",      /* 36 */
    "Macross 7",           /* 37 */
    "Macross Dynamite 7",  /* 38 */
    "Macross F Movie",     /* 39 */
    "Aquarion / Special",  /* 40 */
    "Code Geass R2"        /* 41 */
};

/* Convert SRW Z2 Full-width Shift-JIS string from guest RAM to clean ASCII */
static void read_z2_sjis_to_ascii(uint32_t addr, char *out, int out_sz, int max_bytes) {
    int oi = 0;
    if (addr < 0x08800000u || addr >= 0x0A000000u) {
        if (out_sz > 0) out[0] = '\0';
        return;
    }
    for (int i = 0; i < max_bytes && oi < out_sz - 1; ) {
        uint8_t b0 = psp_read8(addr + (uint32_t)i);
        if (b0 == 0) break;
        if (b0 < 0x80u) {
            out[oi++] = (b0 >= 0x20u) ? (char)b0 : ' ';
            i += 1;
        } else {
            uint8_t b1 = psp_read8(addr + (uint32_t)i + 1u);
            if (b1 == 0) break;
            char ch = 0;
            if (b0 == 0x82u) {
                if (b1 >= 0x4Fu && b1 <= 0x58u)      ch = (char)('0' + (b1 - 0x4Fu));
                else if (b1 >= 0x60u && b1 <= 0x79u) ch = (char)('A' + (b1 - 0x60u));
                else if (b1 >= 0x81u && b1 <= 0x9Au) ch = (char)('a' + (b1 - 0x81u));
            } else if (b0 == 0x81u) {
                switch (b1) {
                    case 0x40u: ch = ' '; break;
                    case 0x44u: ch = '.'; break;
                    case 0x45u: ch = ' '; break; /* middle dot */
                    case 0x46u: ch = ':'; break;
                    case 0x49u: ch = '!'; break;
                    case 0x5Bu: ch = '-'; break;
                    case 0x5Du: ch = '-'; break;
                    case 0x5Eu: ch = '/'; break;
                    case 0x69u: ch = '('; break;
                    case 0x6Au: ch = ')'; break;
                    case 0x7Cu: ch = '-'; break;
                    case 0x7Bu: ch = '+'; break;
                    case 0x95u: ch = '&'; break;
                    default:    ch = ' '; break;
                }
            }
            if (ch != 0) {
                out[oi++] = ch;
            }
            i += 2;
        }
    }
    /* Trim trailing spaces */
    while (oi > 0 && out[oi - 1] == ' ') oi--;
    out[oi] = '\0';
}

/* Convert Shift-JIS string from guest RAM to UTF-8 (for Japanese/English BGM names) */
static void read_z2_sjis_to_utf8(uint32_t addr, char *out, int out_sz, int max_bytes) {
    if (out_sz <= 0) return;
    out[0] = '\0';
    if (addr < 0x08800000u || addr >= 0x0A000000u) return;
    char raw[128];
    int len = 0;
    if (max_bytes > (int)sizeof(raw) - 1) max_bytes = (int)sizeof(raw) - 1;
    while (len < max_bytes) {
        uint8_t c = psp_read8(addr + (uint32_t)len);
        if (c == 0) break;
        raw[len++] = (char)c;
    }
    raw[len] = '\0';
    if (len == 0) return;
#ifdef _WIN32
    wchar_t wbuf[128];
    int wlen = MultiByteToWideChar(932, 0, raw, len, wbuf, 127);
    if (wlen > 0) {
        wbuf[wlen] = 0;
        for (int i = 0; i < wlen; i++) {
            if (wbuf[i] == 0x3000) wbuf[i] = L' ';
            else if (wbuf[i] >= 0xFF01 && wbuf[i] <= 0xFF5E) wbuf[i] = (wchar_t)(wbuf[i] - 0xFEE0);
        }
        int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, wlen, out, out_sz - 1, NULL, NULL);
        if (ulen > 0) { out[ulen] = '\0'; return; }
    }
#endif
    read_z2_sjis_to_ascii(addr, out, out_sz, max_bytes);
}

static void init_default_config(void) {
    if (g_cfg_inited) return;
    g_cfg_inited = 1;
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.terrain_idx     = 0;  /* 0 = Mat dat (Air/Ground/Water), 1 = Vu tru, 2 = Gia lap Z2 (#0) */
    g_cfg.tbg_air         = 12; /* Verified Air sky */
    g_cfg.tbg_ground      = 67; /* Verified Ruined City ground */
    g_cfg.tbg_water       = 15; /* Sea/Water */
    g_cfg.tbg_space       = 1;  /* Space */
    g_cfg.bgm_id          = 12; /* Verified battle BGM */
    g_cfg.first_attacker  = 1;  /* Phe Phai (Ally) attacks first */
    g_cfg.counter_enabled = 1;
    g_cfg.hide_hud        = 0;

    /* Left: D-Beast DAMON Kai (672) */
    g_cfg.side[0].mech_id    = 672;
    g_cfg.side[0].weapon_idx = 0;
    g_cfg.side[0].pilot_id   = 797;
    g_cfg.side[0].upgrade_lv = 0;
    g_cfg.side[0].hp_pct     = 100;
    g_cfg.side[0].en_pct     = 100;
    g_cfg.side[0].will       = 110;
    g_cfg.side[0].altitude   = 2; /* Ground */
    g_cfg.side[0].outcome    = 0; /* Hit */
    g_cfg.side[0].debuff     = 0;
    g_cfg.side[0].passive    = 0;
    g_cfg.side[0].dmg_pct    = 30;
    g_cfg.side[0].dmg_exact  = -1;

    /* Right: Gundam 00 (217) */
    g_cfg.side[1].mech_id    = 217;
    g_cfg.side[1].weapon_idx = 2; /* GN Sword 2 */
    g_cfg.side[1].pilot_id   = 242; /* Setsuna S2 */
    g_cfg.side[1].upgrade_lv = 5;
    g_cfg.side[1].hp_pct     = 100;
    g_cfg.side[1].en_pct     = 100;
    g_cfg.side[1].will       = 130;
    g_cfg.side[1].altitude   = 1; /* Air */
    g_cfg.side[1].outcome    = 0; /* Hit */
    g_cfg.side[1].debuff     = 0;
    g_cfg.side[1].passive    = 0;
    g_cfg.side[1].dmg_pct    = 100; /* Dynamic Kill! */
    g_cfg.side[1].dmg_exact  = -1;

    /* V2 Support Attack (default Nu Gundam #137, disabled) */
    g_cfg.sup_atk.enabled    = 0;
    g_cfg.sup_atk.mech_id    = 137;
    g_cfg.sup_atk.weapon_idx = 0;
    g_cfg.sup_atk.pilot_id   = 100;
    g_cfg.sup_atk.upgrade_lv = 5;
    g_cfg.sup_atk.hp_pct     = 100;
    g_cfg.sup_atk.en_pct     = 100;
    g_cfg.sup_atk.altitude   = 1;
    g_cfg.sup_atk.outcome    = 0;
    g_cfg.sup_atk.debuff     = 0;
    g_cfg.sup_atk.dmg_pct    = 40;
    g_cfg.sup_atk.dmg_exact  = -1;

    /* V2 Support Defend (default Mazinger Z / Zambot 3 #4, disabled) */
    g_cfg.sup_def.enabled    = 0;
    g_cfg.sup_def.mech_id    = 4;
    g_cfg.sup_def.weapon_idx = 0;
    g_cfg.sup_def.pilot_id   = 1;
    g_cfg.sup_def.upgrade_lv = 5;
    g_cfg.sup_def.hp_pct     = 100;
    g_cfg.sup_def.en_pct     = 100;
    g_cfg.sup_def.altitude   = 2;
    g_cfg.sup_def.outcome    = 0;
    g_cfg.sup_def.debuff     = 0;
    g_cfg.sup_def.dmg_pct    = 30;
    g_cfg.sup_def.dmg_exact  = -1;
}

void psp_sandbox_db_ensure_loaded(void) {
    init_default_config();
    if (g_db_loaded) return;

    /* Check if EBOOT is loaded in guest RAM */
    if (psp_read32(Z2_MECH_TABLE_ADDR + 72u + 8u) == 0) return;

    g_pilot_count = 0;
    for (int p = 1; p < Z2_PILOT_COUNT; p++) {
        uint32_t pa = Z2_PILOT_TABLE_ADDR + (uint32_t)p * 74u;
        char nm[48];
        read_z2_sjis_to_ascii(pa, nm, sizeof(nm), 21);
        if (nm[0] == '\0') continue;
        SandboxPilotInfo *pi = &g_pilots[g_pilot_count++];
        pi->pilot_id     = p;
        pi->series_id    = psp_read8(pa + 71u);
        uint16_t p62_idx = psp_read16(Z2_PILOT_MAP_ADDR + (uint32_t)p * 2u);
        pi->norikae_mask = (p62_idx < Z2_PILOT62_COUNT)
                           ? psp_read16(Z2_PILOT62_TABLE_ADDR + (uint32_t)p62_idx * 62u + 20u)
                           : 0u;
        snprintf(pi->name, sizeof(pi->name), "%s", nm);
    }

    g_bgm_count = 0;
    for (int b = 0; b < Z2_BGM_MAX; b++) {
        uint32_t ba = Z2_BGM_TABLE_ADDR + (uint32_t)b * 12u;
        uint32_t nptr = psp_read32(ba);
        if (nptr < 0x08C50000u || nptr >= 0x08C70000u) break;
        uint16_t ser = psp_read16(ba + 4u);
        uint16_t bid = psp_read16(ba + 6u);
        char bnm[80];
        read_z2_sjis_to_utf8(nptr, bnm, sizeof(bnm), 64);
        if (bnm[0] == '\0') continue;
        SandboxBgmInfo *bi = &g_bgms[g_bgm_count++];
        bi->bgm_id    = bid;
        bi->series_id = ser;
        snprintf(bi->name, sizeof(bi->name), "%s", bnm);
    }

    g_mech_count = 0;
    for (int m = 1; m < Z2_MECH_COUNT; m++) {
        /* 100% zero-hardcode deduplicated roster from 168 scenarios */
        if (!g_z2_mech_visible[m]) continue;

        uint32_t ma = Z2_MECH_TABLE_ADDR + (uint32_t)m * 72u;
        uint32_t name_ptr = psp_read32(ma + 4u);
        uint32_t wcnt = psp_read32(Z2_WEAPON_LINK_ADDR + (uint32_t)m * 8u);
        uint32_t wptr = psp_read32(Z2_WEAPON_LINK_ADDR + (uint32_t)m * 8u + 4u);
        if (wcnt == 0 || wcnt > 32 || wptr < 0x08800000u) continue;

        char nm[64];
        read_z2_sjis_to_ascii(name_ptr, nm, sizeof(nm), 48);
        if (nm[0] == '\0') continue;

        SandboxMechInfo *mi = &g_mechs[g_mech_count++];
        memset(mi, 0, sizeof(*mi));
        mi->mech_id          = m;
        snprintf(mi->name, sizeof(mi->name), "%s", nm);
        mi->series_id        = psp_read16(ma + 64u);
        mi->base_hp          = psp_read32(ma + 8u);
        mi->base_en          = psp_read16(ma + 12u);
        mi->size             = psp_read8(ma + 21u);
        mi->norikae_group    = psp_read8(ma + 49u);
        for (int t = 0; t < 4; t++) mi->terrain_ranks[t] = psp_read8(ma + 34u + (uint32_t)t);
        mi->default_pilot_id = (int)g_z2_mech_default_pilot[m];
        if (mi->default_pilot_id <= 0) mi->default_pilot_id = 1;

        int raw_wc = (int)wcnt;
        int out_wc = 0;
        for (int pass = 0; pass < 2 && out_wc == 0; pass++) {
            for (int w = 0; w < raw_wc && out_wc < SANDBOX_MAX_WEAPONS; w++) {
                uint32_t wa = wptr + (uint32_t)w * 44u;
                /* Pass 0: filter out MAP weapons (wa+31 != 0) which have no 1v1 battle animation */
                if (pass == 0 && psp_read8(wa + 31u) != 0u) continue;
                SandboxWeaponInfo *wi = &mi->weapons[out_wc++];
                wi->index    = (int)psp_read16(wa + 0u); /* True weapon/animation slot ID! */
                wi->is_combo = (psp_read8(wa + 30u) != 0u) ? 1u : 0u;
                char raw_wnm[52];
                read_z2_sjis_to_ascii(psp_read32(wa + 4u), raw_wnm, sizeof(raw_wnm), 48);
                if (raw_wnm[0] == '\0') snprintf(raw_wnm, sizeof(raw_wnm), "Weapon #%d", wi->index);
                if (wi->is_combo) {
                    snprintf(wi->name, sizeof(wi->name), "%s [Hợp thể]", raw_wnm);
                } else {
                    snprintf(wi->name, sizeof(wi->name), "%s", raw_wnm);
                }
                wi->power    = psp_read16(wa + 14u);
                wi->en_cost  = psp_read8(wa + 23u);
                wi->will_req = psp_read8(wa + 24u);
            }
        }
        mi->weapon_count = out_wc;
    }

    /* Append weapon count disambiguator e.g. "(5W)" ONLY when 2+ visible mechs share the exact same name
     * (e.g. Mazinger Z Normal 5W / Jet Scrander 6W / God Scrander 8W) */
    for (int i = 0; i < g_mech_count; i++) {
        int dup_cnt = 0;
        for (int j = 0; j < g_mech_count; j++) {
            if (i != j && strcmp(g_mechs[i].name, g_mechs[j].name) == 0) {
                dup_cnt = 1;
                break;
            }
        }
        if (dup_cnt) {
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "%s (%dW)", g_mechs[i].name, g_mechs[i].weapon_count);
            snprintf(g_mechs[i].name, sizeof(g_mechs[i].name), "%s", tmp);
        }
    }

    g_db_loaded = 1;
    printf("[SANDBOX] Loaded runtime DB: %d Mechs, %d Pilots, %d BGM tracks directly from guest RAM.\n",
           g_mech_count, g_pilot_count, g_bgm_count);
}

int psp_sandbox_mech_count(void) { psp_sandbox_db_ensure_loaded(); return g_mech_count; }
const SandboxMechInfo *psp_sandbox_mech_at(int idx) {
    psp_sandbox_db_ensure_loaded();
    if (idx < 0 || idx >= g_mech_count) return NULL;
    return &g_mechs[idx];
}
const SandboxMechInfo *psp_sandbox_find_mech(int mech_id) {
    psp_sandbox_db_ensure_loaded();
    for (int i = 0; i < g_mech_count; i++) {
        if (g_mechs[i].mech_id == mech_id) return &g_mechs[i];
    }
    return g_mech_count > 0 ? &g_mechs[0] : NULL;
}

int psp_sandbox_pilot_count(void) { psp_sandbox_db_ensure_loaded(); return g_pilot_count; }
const SandboxPilotInfo *psp_sandbox_pilot_at(int idx) {
    psp_sandbox_db_ensure_loaded();
    if (idx < 0 || idx >= g_pilot_count) return NULL;
    return &g_pilots[idx];
}
const SandboxPilotInfo *psp_sandbox_find_pilot(int pilot_id) {
    psp_sandbox_db_ensure_loaded();
    for (int i = 0; i < g_pilot_count; i++) {
        if (g_pilots[i].pilot_id == pilot_id) return &g_pilots[i];
    }
    return g_pilot_count > 0 ? &g_pilots[0] : NULL;
}

int psp_sandbox_terrain_count(void) { init_terrains(); return g_terrain_count; }
const SandboxTerrainInfo *psp_sandbox_terrain_at(int idx) {
    init_terrains();
    if (idx < 0 || idx >= g_terrain_count) idx = 0;
    return &g_terrains[idx];
}

const char *psp_sandbox_series_name(uint16_t series_id) {
    if (series_id < 42) return g_series_names[series_id];
    return "Other";
}

int psp_sandbox_bgm_count(void) {
    psp_sandbox_db_ensure_loaded();
    return g_bgm_count;
}

const SandboxBgmInfo *psp_sandbox_bgm_at(int idx) {
    psp_sandbox_db_ensure_loaded();
    if (idx < 0 || idx >= g_bgm_count) return NULL;
    return &g_bgms[idx];
}

const SandboxBgmInfo *psp_sandbox_find_bgm(int bgm_id) {
    psp_sandbox_db_ensure_loaded();
    for (int i = 0; i < g_bgm_count; i++) {
        if ((int)g_bgms[i].bgm_id == bgm_id) return &g_bgms[i];
    }
    return NULL;
}

uint8_t psp_sandbox_tbg_cat_mask(int tbg_id) {
    if (tbg_id < 0 || tbg_id >= Z2_TBG_COUNT) return 0;
    return g_z2_tbg_meta[tbg_id].cat_mask;
}

const char *psp_sandbox_tbg_label(int tbg_id) {
    if (tbg_id < 0 || tbg_id >= Z2_TBG_COUNT) return "Khung cảnh TBG";
    return g_z2_tbg_meta[tbg_id].label;
}

int psp_sandbox_mech_pilot_locked(int mech_id) {
    if (g_cfg.unlock_all_pilots) return 0;
    const SandboxMechInfo *m = psp_sandbox_find_mech(mech_id);
    if (!m) return 1;
    /* Check scenario extra pilots (e.g. multiple story pilots who piloted this mech) */
    if (m->mech_id >= 1 && m->mech_id < Z2_MECH_COUNT) {
        for (int k = 0; k < 3; k++) {
            if (g_z2_mech_extra_pilots[m->mech_id][k] > 0) return 0;
        }
    }
    if (m->norikae_group == 0 || m->norikae_group > 16) return 1;
    uint16_t mech_mask = (uint16_t)(1u << (m->norikae_group - 1));
    for (int i = 0; i < g_pilot_count; i++) {
        if (g_pilots[i].pilot_id != m->default_pilot_id &&
            (g_pilots[i].norikae_mask & mech_mask) != 0) {
            return 0; /* At least one other pilot is natively compatible */
        }
    }
    return 1;
}

int psp_sandbox_is_pilot_compatible(int mech_id, int pilot_id) {
    if (g_cfg.unlock_all_pilots) return 1;
    const SandboxMechInfo *m = psp_sandbox_find_mech(mech_id);
    const SandboxPilotInfo *p = psp_sandbox_find_pilot(pilot_id);
    if (!m || !p) return 0;
    if (pilot_id == m->default_pilot_id) return 1;

    /* Allow any pilot who canonically piloted this mech in the 168 Scenarios */
    if (m->mech_id >= 1 && m->mech_id < Z2_MECH_COUNT) {
        for (int k = 0; k < 3; k++) {
            int ep = (int)g_z2_mech_extra_pilots[m->mech_id][k];
            if (ep > 0 && ep == pilot_id) return 1;
        }
    }

    if (m->norikae_group == 0 || m->norikae_group > 16) {
        /* Locked Mech: allow only same-name story/costume variants of the canonical pilot */
        const SandboxPilotInfo *def_p = psp_sandbox_find_pilot(m->default_pilot_id);
        return (def_p && strcmp(p->name, def_p->name) == 0) ? 1 : 0;
    }

    /* Banpresto's exact native Norikae bitmask check (psp_func_08940C2C / 08940C7C) */
    uint16_t mech_mask = (uint16_t)(1u << (m->norikae_group - 1));
    return ((p->norikae_mask & mech_mask) != 0) ? 1 : 0;
}

SandboxConfig *psp_sandbox_config(void) {
    init_default_config();
    return &g_cfg;
}

void psp_sandbox_select_mech(int side_idx, int mech_id) {
    if (side_idx < 0 || side_idx > 1) return;
    const SandboxMechInfo *m = psp_sandbox_find_mech(mech_id);
    if (!m) return;
    SandboxSideConfig *sc = &g_cfg.side[side_idx];
    sc->mech_id    = m->mech_id;
    sc->pilot_id   = m->default_pilot_id;
    sc->weapon_idx = (m->weapon_count > 0) ? (m->weapon_count - 1) : 0; /* Pick signature finisher by default */
}

void psp_sandbox_select_support_mech(int is_def, int mech_id) {
    const SandboxMechInfo *m = psp_sandbox_find_mech(mech_id);
    if (!m) return;
    SandboxSupportConfig *sp = is_def ? &g_cfg.sup_def : &g_cfg.sup_atk;
    sp->mech_id  = m->mech_id;
    sp->pilot_id = m->default_pilot_id;
    /* Pick strongest single-target (non-combo) weapon per SRW Support/Re-Attack rules */
    sp->weapon_idx = 0;
    for (int w = m->weapon_count - 1; w >= 0; w--) {
        if (!m->weapons[w].is_combo) { sp->weapon_idx = w; break; }
    }
}

int psp_sandbox_is_reattack(void) {
    if (!g_cfg.sup_atk.enabled) return 0;
    const SandboxSideConfig *atk = &g_cfg.side[g_cfg.first_attacker ? 1 : 0];
    return (g_cfg.sup_atk.mech_id == atk->mech_id &&
            g_cfg.sup_atk.pilot_id == atk->pilot_id) ? 1 : 0;
}

/* ---- V2 Preset Save / Load (sandbox_presets.dat) ------------------------- */
#define SANDBOX_MAX_PRESETS 24
#define SANDBOX_PRESET_MAGIC 0x53525732u /* 'SRW2' */

typedef struct {
    char          name[48];
    SandboxConfig cfg;
} SandboxPresetEntry;

static SandboxPresetEntry g_presets[SANDBOX_MAX_PRESETS];
static int g_preset_count = 0;
static int g_presets_loaded = 0;

static void presets_ensure_loaded(void) {
    if (g_presets_loaded) return;
    g_presets_loaded = 1;
    FILE *fp = fopen("sandbox_presets.dat", "rb");
    if (!fp) return;
    uint32_t magic = 0, ver = 0, cnt = 0;
    if (fread(&magic, 4, 1, fp) == 1 && fread(&ver, 4, 1, fp) == 1 && fread(&cnt, 4, 1, fp) == 1 &&
        magic == SANDBOX_PRESET_MAGIC && ver == 3u && cnt <= SANDBOX_MAX_PRESETS) {
        if (cnt > 0 && fread(g_presets, sizeof(SandboxPresetEntry), cnt, fp) == cnt) {
            g_preset_count = (int)cnt;
        }
    }
    fclose(fp);
}

static void presets_flush(void) {
    FILE *fp = fopen("sandbox_presets.dat", "wb");
    if (!fp) return;
    uint32_t magic = SANDBOX_PRESET_MAGIC, ver = 3u, cnt = (uint32_t)g_preset_count;
    fwrite(&magic, 4, 1, fp);
    fwrite(&ver, 4, 1, fp);
    fwrite(&cnt, 4, 1, fp);
    if (g_preset_count > 0) {
        fwrite(g_presets, sizeof(SandboxPresetEntry), (size_t)g_preset_count, fp);
    }
    fclose(fp);
}

int psp_sandbox_preset_count(void) {
    presets_ensure_loaded();
    return g_preset_count;
}

const char *psp_sandbox_preset_name(int idx) {
    presets_ensure_loaded();
    if (idx < 0 || idx >= g_preset_count) return "";
    return g_presets[idx].name;
}

int psp_sandbox_preset_save(const char *name) {
    presets_ensure_loaded();
    if (!name || !name[0]) return 0;
    int slot = -1;
    for (int i = 0; i < g_preset_count; i++) {
        if (strcmp(g_presets[i].name, name) == 0) { slot = i; break; }
    }
    if (slot < 0) {
        if (g_preset_count >= SANDBOX_MAX_PRESETS) return 0;
        slot = g_preset_count++;
    }
    snprintf(g_presets[slot].name, sizeof(g_presets[slot].name), "%s", name);
    g_presets[slot].cfg = g_cfg;
    presets_flush();
    return 1;
}

int psp_sandbox_preset_load(int idx) {
    presets_ensure_loaded();
    if (idx < 0 || idx >= g_preset_count) return 0;
    g_cfg = g_presets[idx].cfg;
    return 1;
}

int psp_sandbox_preset_delete(int idx) {
    presets_ensure_loaded();
    if (idx < 0 || idx >= g_preset_count) return 0;
    for (int i = idx; i < g_preset_count - 1; i++) g_presets[i] = g_presets[i + 1];
    g_preset_count--;
    presets_flush();
    return 1;
}

void psp_sandbox_swap_sides(void) {
    SandboxSideConfig tmp = g_cfg.side[0];
    g_cfg.side[0] = g_cfg.side[1];
    g_cfg.side[1] = tmp;
    g_cfg.first_attacker = 1 - g_cfg.first_attacker;
}

void psp_sandbox_randomize(void) {
    static int seeded = 0;
    if (!seeded) {
        seeded = 1;
#ifdef _WIN32
        srand((unsigned int)GetTickCount());
#endif
    }
    psp_sandbox_db_ensure_loaded();
    if (g_mech_count <= 0) return;
    int i0 = rand() % g_mech_count;
    int i1 = rand() % g_mech_count;
    psp_sandbox_select_mech(0, g_mechs[i0].mech_id);
    psp_sandbox_select_mech(1, g_mechs[i1].mech_id);
    if (g_mechs[i0].weapon_count > 0) g_cfg.side[0].weapon_idx = rand() % g_mechs[i0].weapon_count;
    if (g_mechs[i1].weapon_count > 0) g_cfg.side[1].weapon_idx = rand() % g_mechs[i1].weapon_count;
    g_cfg.terrain_idx = rand() % psp_sandbox_terrain_count();
    g_cfg.tbg_air     = 1 + (rand() % (Z2_TBG_COUNT - 1));
    g_cfg.tbg_ground  = 1 + (rand() % (Z2_TBG_COUNT - 1));
    g_cfg.tbg_water   = 1 + (rand() % (Z2_TBG_COUNT - 1));
    g_cfg.tbg_space   = 1 + (rand() % (Z2_TBG_COUNT - 1));
    if (g_cfg.terrain_idx == 1) {
        g_cfg.side[0].altitude = 0;
        g_cfg.side[1].altitude = 0;
    } else {
        g_cfg.side[0].altitude = 1 + (rand() % 3);
        g_cfg.side[1].altitude = 1 + (rand() % 3);
    }
    if (g_bgm_count > 0) g_cfg.bgm_id = (int)g_bgms[rand() % g_bgm_count].bgm_id;
}

int psp_sandbox_calc_max_hp(const SandboxSideConfig *sc) {
    const SandboxMechInfo *m = psp_sandbox_find_mech(sc->mech_id);
    int base = m ? (int)m->base_hp : 5000;
    if (base <= 0) base = 5000;
    /* SRW Z2 Saisei-hen 15-level HP upgrade formula (Lv.0..15) */
    int lv = sc->upgrade_lv;
    if (lv < 0) lv = 0;
    if (lv > 15) lv = 15;
    int step = (base >= 7500) ? 350 : (base >= 5500) ? 300 : 250;
    return base + lv * step;
}

int psp_sandbox_calc_max_en(const SandboxSideConfig *sc) {
    const SandboxMechInfo *m = psp_sandbox_find_mech(sc->mech_id);
    int base = m ? (int)m->base_en : 150;
    if (base <= 0) base = 150;
    /* SRW Z2 Saisei-hen 15-level EN upgrade formula (Lv.0..15) */
    int lv = sc->upgrade_lv;
    if (lv < 0) lv = 0;
    if (lv > 15) lv = 15;
    return base + lv * 10;
}

/* ---- BattleStruct Builder & State Machine Hooks -------------------------- */

void psp_sandbox_request_launch(void) {
    uint32_t gs = psp_read32(Z2_GAME_STATE_ADDR);
    if (gs != 7 && gs != 36 && gs != 31) {
        printf("[SANDBOX] Launch ignored (requires Title=7, DataInstall=36, or Demo=31; current=%u)\n", gs);
        return;
    }
    psp_overlay_close_sandbox();
    if (gs == 31) {
        /* Exit active Battle Demo back to Title, then auto-launch Sandbox battle */
        g_sb_phase = SB_WAIT_TITLE_FOR_LAUNCH;
        g_blackout_frames = 30;
        psp_write32(Z2_DEMO_EXIT_ADDR, 1u);
        psp_write32(Z2_GAME_STATE_ADDR, 33u);
        printf("[SANDBOX] Launch requested during Demo (State 31) -> exiting Demo to Title...\n");
    } else if (gs == 36) {
        g_sb_phase = SB_WAIT_TITLE_FOR_LAUNCH;
        g_blackout_frames = 30;
        printf("[SANDBOX] Launch requested from DataInstall (State 36) -> blacking out & waiting for Title...\n");
    } else {
        /* Hold clean 0.5s (30 frames) black screen before triggering Title -> State 29 -> 30 */
        g_sb_phase = SB_BLACKOUT_HOLD;
        g_blackout_frames = 30;
        psp_write16(Z2_TITLE_IDLE_ADDR, 1800u);
        printf("[SANDBOX] Launch requested from Title (State 7)! 0.5s blackout -> Left=Mech %d vs Right=Mech %d | BGM=%d\n",
               g_cfg.side[0].mech_id, g_cfg.side[1].mech_id, g_cfg.bgm_id);
    }
}

void psp_sandbox_tick(void) {
    uint32_t gs = psp_read32(Z2_GAME_STATE_ADDR);

    /* Automated real-engine TBG capture loop (--capture-tbg) */
    if (g_tbg_cap_active) {
        if (gs == 10u && g_sb_phase == SB_IDLE) {
            psp_write32(Z2_GAME_STATE_ADDR, 7u);
            gs = 7u;
        }
        if (gs == 7 && g_sb_phase == SB_IDLE) {
            psp_sandbox_db_ensure_loaded();
            while (g_tbg_cap_cur <= g_tbg_cap_end) {
                char chk[260];
                snprintf(chk, sizeof(chk), "extracted_assets/tbg_previews/tbg_%03d.png", g_tbg_cap_cur);
#ifdef _WIN32
                if (GetFileAttributesA(chk) != INVALID_FILE_ATTRIBUTES) {
                    g_tbg_cap_cur++;
                    continue;
                }
#endif
                break;
            }
            if (g_tbg_cap_cur > g_tbg_cap_end) {
                printf("[TBG-CAP] ALL DONE! Captured up to TBG #%d.\n", g_tbg_cap_end);
                fflush(stdout);
                g_tbg_cap_active = 0;
#ifdef _WIN32
                ExitProcess(0);
#endif
                return;
            }
            int tid = g_tbg_cap_cur;
            g_cfg.terrain_idx     = (tid == 0) ? 2 : 0;
            g_cfg.tbg_air         = (tid == 0) ? 12 : tid;
            g_cfg.tbg_ground      = (tid == 0) ? 67 : tid;
            g_cfg.tbg_water       = (tid == 0) ? 15 : tid;
            g_cfg.tbg_space       = (tid == 0) ? 1  : tid;
            g_cfg.hide_hud        = 1;
            g_cfg.bgm_id          = -1;
            g_cfg.counter_enabled = 0;
            g_cfg.first_attacker  = 1;
            g_cfg.side[0].altitude = 1; /* Air = no ground shadow */
            g_cfg.side[1].altitude = 1;
            g_tbg_cap_s31_frames = 0;
            g_tbg_cap_want_exit = 0;
            g_sb_phase = SB_LAUNCH_PENDING;
            psp_write32(Z2_DEMO_EXIT_ADDR, 0u);
            psp_write16(Z2_TITLE_SUB_ADDR, 0u);
            psp_write16(Z2_TITLE_IDLE_ADDR, 1u);
            printf("[TBG-CAP] Launching TBG #%03d / %03d...\n", tid, g_tbg_cap_end);
            fflush(stdout);
        } else if (gs == 31 && g_sb_phase == SB_IN_BATTLE) {
            /* handled per-frame in psp_sandbox_poll_tbg_capture_frame() */
        }
        return;
    }

    /* Prevent Title screen from ever auto-launching Battle Demo (State 31) while Sandbox/Overlay is open */
    if (g_sb_phase == SB_IDLE && gs == 7 && psp_overlay_is_open()) {
        psp_write16(Z2_TITLE_IDLE_ADDR, 1800u);
    }

    if (g_sb_phase == SB_WAIT_TITLE_FOR_LAUNCH) {
        if (g_blackout_frames > 0) g_blackout_frames--;
        if (gs == 7) {
            uint16_t sub = psp_read16(Z2_TITLE_SUB_ADDR);
            if (sub == 0 || sub == 2) {
                if (g_blackout_frames > 0) {
                    g_sb_phase = SB_BLACKOUT_HOLD;
                    psp_write16(Z2_TITLE_IDLE_ADDR, 1800u);
                } else {
                    g_sb_phase = SB_LAUNCH_PENDING;
                    psp_write16(Z2_TITLE_SUB_ADDR, 0u);
                    psp_write16(Z2_TITLE_IDLE_ADDR, 1u);
                    printf("[SANDBOX] Reached Title (State 7) -> launching Battle (blackout active)!\n");
                }
            }
        }
    } else if (g_sb_phase == SB_BLACKOUT_HOLD) {
        if (gs == 7) psp_write16(Z2_TITLE_IDLE_ADDR, 1800u);
        if (g_blackout_frames > 0) {
            g_blackout_frames--;
        } else {
            g_sb_phase = SB_LAUNCH_PENDING;
            psp_write16(Z2_TITLE_SUB_ADDR, 0u);
            psp_write16(Z2_TITLE_IDLE_ADDR, 1u);
            printf("[SANDBOX] 0.5s blackout complete -> launching Battle!\n");
        }
    } else if (g_sb_phase == SB_RETURNING) {
        if (gs == 7) {
            /* Follow the exact native Main Menu -> DataInstall path:
             * Stop Title BGM, select Menu[4] (DataInstall), set TitleSub=3 -> Sub=13 -> State=36 Sub=13! */
            g_stop_bgm_req = 1;
            psp_write16(Z2_TITLE_CURSOR_ADDR, 4u);
            psp_write16(Z2_TITLE_ANIM_ADDR, 816u);
            psp_write16(Z2_TITLE_SUB_ADDR, 3u);
            psp_write16(Z2_TITLE_IDLE_ADDR, 1800u);
            g_sb_phase = SB_WAIT_S36_RETURN;
            g_return_delay = 0;
            printf("[SANDBOX] Returned to Title (State 7) -> triggering native DataInstall transition (Sub=3 -> State=36 Sub=13).\n");
        }
    } else if (g_sb_phase == SB_WAIT_S36_RETURN) {
        if (gs == 36 && psp_read16(Z2_TITLE_SUB_ADDR) == 13u) {
            g_return_delay++;
            if (g_return_delay >= 2) {
                g_sb_phase = SB_IDLE;
                g_return_delay = 0;
                psp_overlay_open_sandbox();
                printf("[SANDBOX] Reached native State=36 Sub=13 -> reopened Sandbox UI cleanly.\n");
            }
        }
    }
}

int psp_sandbox_consume_stop_bgm(void) {
    if (g_stop_bgm_req) {
        g_stop_bgm_req = 0;
        return 1;
    }
    return 0;
}

int psp_sandbox_is_launching(void) {
    return g_sb_phase == SB_LAUNCH_PENDING;
}

int psp_sandbox_is_in_battle(void) {
    return g_sb_phase == SB_IN_BATTLE;
}

int psp_sandbox_is_blackout(void) {
    return (g_sb_phase == SB_WAIT_TITLE_FOR_LAUNCH ||
            g_sb_phase == SB_BLACKOUT_HOLD ||
            g_sb_phase == SB_LAUNCH_PENDING ||
            g_sb_phase == SB_RETURNING ||
            g_sb_phase == SB_WAIT_S36_RETURN) ? 1 : 0;
}

void psp_sandbox_enter_s30(void) {
    g_sb_phase = SB_IN_BATTLE;
    if (g_tbg_cap_active) {
        g_tbg_cap_s31_frames = 0;
        g_tbg_cap_want_exit = 0;
        psp_write32(Z2_DEMO_EXIT_ADDR, 0u);
    }
}

int psp_sandbox_get_launch_bgm(void) {
    return g_cfg.bgm_id;
}

/* Helper: lookup sub-pilots from Banpresto's 0x08CBCC68 table for a given main pilot_id */
static int lookup_subpilots_for_pid(int target_pid, int out_subs[6]) {
    int best_cnt = 0;
    for (int i = 0; i < Z2_SUBPILOT_COUNT; i++) {
        uint32_t ea = Z2_SUBPILOT_TABLE_ADDR + (uint32_t)i * 26u;
        int16_t mp = (int16_t)psp_read16(ea);
        if (mp != (int16_t)target_pid) continue;
        int tmp[6];
        int cnt = 0;
        for (int k = 0; k < 6; k++) {
            int16_t sp = (int16_t)psp_read16(ea + 2u + (uint32_t)k * 2u);
            if (sp <= 0 || sp >= Z2_PILOT_COUNT) break;
            tmp[cnt++] = (int)sp;
        }
        if (cnt > best_cnt) {
            best_cnt = cnt;
            for (int k = 0; k < cnt; k++) out_subs[k] = tmp[k];
        }
    }
    return best_cnt;
}

static void fill_unit_slot(uint32_t slot_addr, int unit_idx, const SandboxSideConfig *sc) {
    for (uint32_t i = 0; i < 208u; i++) psp_write8(slot_addr + i, 0);

    int max_hp = psp_sandbox_calc_max_hp(sc);
    int hp_pct = (sc->hp_pct < 1) ? 1 : (sc->hp_pct > 100 ? 100 : sc->hp_pct);
    int cur_hp = (max_hp * hp_pct) / 100;
    if (cur_hp < 1) cur_hp = 1;
    int max_en = psp_sandbox_calc_max_en(sc);
    int en_pct = (sc->en_pct < 0) ? 0 : (sc->en_pct > 100 ? 100 : sc->en_pct);
    int cur_en = (max_en * en_pct) / 100;

    /* Collect main pilot + canonical sub-pilots (3-tier zero-hardcode lookup in 0x08CBCC68):
     * Tier 1: exact pilot_id match
     * Tier 2: same-name pilot variant match (e.g. Setsuna S1/S2, Ryoma variants)
     * Tier 3: same-name Mech variant pilot match (e.g. Shinkirou #556 Lelouch -> Shinkirou #555 Zero -> C.C. #574!) */
    int pilots[7];
    int num_pilots = 0;
    pilots[num_pilots++] = sc->pilot_id;

    int best_subs[6];
    int best_sub_cnt = lookup_subpilots_for_pid(sc->pilot_id, best_subs);

    if (best_sub_cnt == 0) {
        const SandboxPilotInfo *cur_p = psp_sandbox_find_pilot(sc->pilot_id);
        if (cur_p) {
            for (int i = 0; i < g_pilot_count && best_sub_cnt == 0; i++) {
                if (g_pilots[i].pilot_id != sc->pilot_id &&
                    strcmp(g_pilots[i].name, cur_p->name) == 0) {
                    best_sub_cnt = lookup_subpilots_for_pid(g_pilots[i].pilot_id, best_subs);
                }
            }
        }
    }

    if (best_sub_cnt == 0 && sc->mech_id >= 1 && sc->mech_id < Z2_MECH_COUNT) {
        char cur_mnm[64];
        uint32_t ma0 = Z2_MECH_TABLE_ADDR + (uint32_t)sc->mech_id * 72u;
        read_z2_sjis_to_ascii(psp_read32(ma0 + 4u), cur_mnm, sizeof(cur_mnm), 48);
        if (cur_mnm[0] != '\0') {
            for (int m = 1; m < Z2_MECH_COUNT && best_sub_cnt == 0; m++) {
                if (m == sc->mech_id || g_z2_mech_default_pilot[m] == 0) continue;
                char omnm[64];
                uint32_t ma = Z2_MECH_TABLE_ADDR + (uint32_t)m * 72u;
                read_z2_sjis_to_ascii(psp_read32(ma + 4u), omnm, sizeof(omnm), 48);
                if (strcmp(omnm, cur_mnm) == 0) {
                    best_sub_cnt = lookup_subpilots_for_pid((int)g_z2_mech_default_pilot[m], best_subs);
                }
            }
        }
    }

    for (int k = 0; k < best_sub_cnt && num_pilots < 6; k++) {
        int sp = best_subs[k];
        int dup = 0;
        for (int j = 0; j < num_pilots; j++) {
            if (pilots[j] == sp) { dup = 1; break; }
        }
        if (!dup) pilots[num_pilots++] = sp;
    }

    /* Initialize empty pilot sentinels across all 7 slots (matches battle_dump.bin) */
    psp_write16(slot_addr + 16u, 0xFFFFu);
    for (int p = 0; p < 7; p++) {
        uint32_t pslot = slot_addr + 32u + (uint32_t)p * 24u;
        if (p < num_pilots) {
            uint32_t pilot_struct_ptr = Z2_PILOT_TABLE_ADDR + (uint32_t)pilots[p] * 74u;
            psp_write16(pslot + 0u, (uint16_t)pilots[p]);
            psp_write8(pslot + 2u, 0u);
            psp_write32(pslot + 4u, pilot_struct_ptr);
            psp_write16(pslot + 8u, 0xFFFFu);
        } else {
            psp_write16(pslot + 0u, 0xFFFFu);
            if (pslot + 8u < slot_addr + 184u) psp_write16(pslot + 8u, 0xFFFFu);
        }
    }

    psp_write32(slot_addr + 184u, (uint32_t)cur_hp);
    psp_write32(slot_addr + 188u, (uint32_t)max_hp);
    psp_write16(slot_addr + 192u, (uint16_t)cur_en);
    psp_write16(slot_addr + 194u, (uint16_t)max_en);
    psp_write16(slot_addr + 196u, (uint16_t)sc->mech_id);
    psp_write16(slot_addr + 198u, 0u);
    psp_write8(slot_addr + 200u, (uint8_t)num_pilots); /* 0x089BF6B8 will also append Add-pilots (Haro/Nishiki/etc.) */
    psp_write8(slot_addr + 201u, (uint8_t)unit_idx);   /* Unit slot index (matches 0x089B10D4) */
}

/* Auto-populate Combination Attack partner units directly from EBOOT weapon table (100% zero-hardcode) */
static int populate_combo_partners(uint32_t base, uint32_t act_addr,
                                   const SandboxMechInfo *am, const SandboxWeaponInfo *aw,
                                   const SandboxSideConfig *atk_cfg, uint8_t atk_alt_z2, int *io_num_units) {
    if (!am || !aw || !aw->is_combo) return 0;

    /* Extract raw weapon name without " [Hợp thể]" suffix */
    char target_wnm[64];
    snprintf(target_wnm, sizeof(target_wnm), "%s", aw->name);
    char *tag = strstr(target_wnm, " [");
    if (tag) *tag = '\0';

    /* Collect up to 2 unique partner mechs (by name) that share this combo weapon (Weapon+30 != 0) */
    int partner_mechs[2];
    uint8_t partner_anims[2];
    uint16_t partner_ens[2];
    char seen_names[3][64];
    int seen_cnt = 0;
    snprintf(seen_names[seen_cnt++], 64, "%s", am->name);
    int found = 0;

    /* Pass 0: prefer visible deduplicated roster; Pass 1: also check non-visible special/ship mechs (e.g. #292, #418) */
    for (int pass = 0; pass < 2 && found < 2; pass++) {
        for (int m = 1; m < Z2_MECH_COUNT && found < 2; m++) {
            if (m == am->mech_id) continue;
            if (pass == 0 && !g_z2_mech_visible[m]) continue;
            if (pass == 1 && g_z2_mech_visible[m]) continue;

            uint32_t wcnt = psp_read32(Z2_WEAPON_LINK_ADDR + (uint32_t)m * 8u);
            uint32_t wptr = psp_read32(Z2_WEAPON_LINK_ADDR + (uint32_t)m * 8u + 4u);
            if (wcnt == 0 || wcnt > 32 || wptr < 0x08800000u) continue;

            int matched_w = -1;
            uint8_t matched_anim = 0;
            uint16_t matched_en = 0;
            for (uint32_t w = 0; w < wcnt; w++) {
                uint32_t wa = wptr + w * 44u;
                if (psp_read8(wa + 30u) == 0u || psp_read8(wa + 31u) != 0u) continue;
                char wnm[64];
                read_z2_sjis_to_ascii(psp_read32(wa + 4u), wnm, sizeof(wnm), 48);
                if (strcmp(wnm, target_wnm) == 0) {
                    matched_w = (int)w;
                    matched_anim = (uint8_t)psp_read16(wa + 0u);
                    matched_en = psp_read8(wa + 23u);
                    break;
                }
            }
            if (matched_w < 0) continue;

            char mnm[64];
            uint32_t ma = Z2_MECH_TABLE_ADDR + (uint32_t)m * 72u;
            read_z2_sjis_to_ascii(psp_read32(ma + 4u), mnm, sizeof(mnm), 48);
            if (mnm[0] == '\0') continue;

            /* Avoid adding duplicate variants of the same partner mech (unless GrapearlFormation) */
            int dup = 0;
            if (strcmp(target_wnm, "GrapearlFormation") != 0) {
                for (int s = 0; s < seen_cnt; s++) {
                    if (strcmp(seen_names[s], mnm) == 0) { dup = 1; break; }
                }
            }
            if (dup) continue;

            if (seen_cnt < 3) snprintf(seen_names[seen_cnt++], 64, "%s", mnm);
            partner_mechs[found] = m;
            partner_anims[found] = matched_anim;
            partner_ens[found]   = matched_en;
            found++;
        }
    }

    int added = 0;
    for (int k = 0; k < found && *io_num_units < 10; k++) {
        int u_idx = (*io_num_units)++;
        uint32_t p_slot = base + (uint32_t)u_idx * 208u;

        SandboxSideConfig pcfg = *atk_cfg;
        pcfg.mech_id = partner_mechs[k];
        int dp = (partner_mechs[k] >= 1 && partner_mechs[k] < Z2_MECH_COUNT)
                 ? (int)g_z2_mech_default_pilot[partner_mechs[k]] : 1;
        pcfg.pilot_id = (dp > 0) ? dp : 1;
        pcfg.hp_pct = 100;
        fill_unit_slot(p_slot, u_idx, &pcfg);

        /* Write 16-byte Combo Partner Attacker Entry at act_addr + 16 + k*16 (matches 0x089B1158) */
        uint32_t c_ent = act_addr + 16u + (uint32_t)added * 16u;
        psp_write32(c_ent + 0u, p_slot);
        psp_write8(c_ent + 4u, 0u);
        psp_write16(c_ent + 6u, partner_ens[k]);
        psp_write8(c_ent + 8u, partner_anims[k]);
        psp_write8(c_ent + 14u, atk_alt_z2);
        psp_write8(c_ent + 15u, 2u);
        added++;
        printf("[SANDBOX] Combo '%s': auto-added Partner Unit[%d] Mech=#%d Pilot=#%d Anim=%u\n",
               target_wnm, u_idx, pcfg.mech_id, pcfg.pilot_id, (unsigned)partner_anims[k]);
    }
    return added;
}

static uint8_t map_altitude_to_z2(int alt, uint8_t is_space) {
    if (is_space) return 0u; /* Space */
    /* Matches native 0x0899AD18: 0=Air/Space, 1=Ground, 2=Water */
    if (alt == 1) return 0u; /* Air */
    if (alt == 3) return 2u; /* Water */
    return 1u;               /* Ground */
}

static int fill_action_slot(uint32_t base, uint32_t act_addr,
                            uint32_t atk_slot, const SandboxSideConfig *atk_cfg,
                            uint32_t actual_def_slot, uint32_t orig_def_slot,
                            const SandboxSideConfig *def_cfg,
                            uint8_t side_flag, uint8_t act_type, uint8_t is_space,
                            uint8_t def_guard, uint8_t counter_first_flag,
                            int *out_disabled, int *io_num_units) {
    for (uint32_t i = 0; i < 160u; i++) psp_write8(act_addr + i, 0);

    const SandboxMechInfo *am = psp_sandbox_find_mech(atk_cfg->mech_id);
    int widx = atk_cfg->weapon_idx;
    if (am && widx >= am->weapon_count) widx = 0;
    const SandboxWeaponInfo *aw = (am && am->weapon_count > 0) ? &am->weapons[widx] : NULL;
    uint16_t en_cost = aw ? aw->en_cost : 10;
    uint8_t  anim_id = aw ? (uint8_t)aw->index : (uint8_t)widx;

    uint8_t ater = map_altitude_to_z2(atk_cfg->altitude, is_space);
    psp_write32(act_addr + 0u, atk_slot);
    psp_write8(act_addr + 4u, 0u);
    psp_write16(act_addr + 6u, en_cost);
    psp_write8(act_addr + 8u, anim_id); /* True Weapon/Animation ID (Weapon+0) */
    psp_write8(act_addr + 14u, ater);   /* Attacker altitude (0=Air/Space, 1=Ground, 2=Water) */
    psp_write8(act_addr + 15u, 2u);

    /* If Combination Attack on Main/Counter (Support/Re-Attack is single-target only) */
    int combo_cnt = 0;
    if (act_type == 0u || act_type == 1u) {
        combo_cnt = populate_combo_partners(base, act_addr, am, aw, atk_cfg, ater, io_num_units);
    }

    /* Original Defender (+48) & Actual Target / Support Defender (+96, base of r_s0!)
     * Verified in srwz2_funcs_255.c: r_s0 = Action+96 holds damage/DEFENSE/passive -> MUST be actual_def_slot! */
    psp_write32(act_addr + 48u, orig_def_slot);
    psp_write32(act_addr + 96u, actual_def_slot);

    /* Defender terrain/altitude */
    uint8_t dter = map_altitude_to_z2(def_cfg->altitude, is_space);
    psp_write8(act_addr + 108u, dter);

    /* Outcome, Weapon Debuffs, Defensive Passives & Damage
     * 100% verified against COMMON_Gim2_512x256.png & srwz2_funcs_255.c:
     *   Action+100/+102/+103 = Barrier (EN cost, type, active)
     *   Action+104/+105      = Afterimage / Quantization / Hyper Jammer (+105=1, +104=0..5)
     *   Action+106/+107      = VPS Armor (+107=0) / Beam Coat (+107=1)
     *   Action+109/+110      = 0/1 = DEFENSE (防御), 1/1 = SHIELD DEF
     *   Action+111/+112      = Debuff popup (+111=1, +112: 0=STAT HALVED, 1=DISABLED, 2=WILL DOWN, 3=SP DOWN, 4=EN DOWN, 5=MOBILITY DOWN, 6=ACCURACY DOWN, 7=ARMOR DOWN)
     *   Action+116           = 0=Hit (dmg>0), 1=0-dmg Hit, 2=Evade/MISS/Afterimage
     *   Action+120           = damage (uint32)
     *   Action+124           = 1=Critical, Action+125 = 1=PARRY */
    int def_cur_hp = (int)psp_read32(actual_def_slot + 184u);
    int outcome = atk_cfg->outcome % 3; /* 0=Hit, 1=Crit, 2=Miss */
    int passive = def_cfg->passive % 7;
    int dmg = 0;
    uint8_t hit_res = 0;
    uint8_t def_stance = 0;
    uint8_t shield_flag = 0;
    uint8_t armor_flag = 0;
    uint8_t armor_type = 0;
    uint8_t barrier_flag = 0;
    uint8_t afterimg_flag = 0;
    uint8_t parry_flag = 0;
    uint8_t debuff_active = 0;
    uint8_t debuff_id = 0;
    uint8_t crit = 0;
    uint8_t kill = 0;
    int did_disable = 0;

    if (outcome == 2) {
        /* Normal Miss / Evade */
        hit_res = 2;
        dmg = 0;
    } else if (passive == 2) {
        /* Afterimage / Double Image (Action+105=1, Action+104=0, Action+116=2) */
        afterimg_flag = 1;
        hit_res = 2;
        dmg = 0;
    } else if (passive == 1) {
        /* Parry / Sword Cut (Action+125=1, Action+116=1) */
        parry_flag = 1;
        hit_res = 1;
        dmg = 0;
    } else {
        if (atk_cfg->dmg_exact >= 0) {
            dmg = atk_cfg->dmg_exact;
            if (dmg > 999999) dmg = 999999;
        } else {
            int pct = atk_cfg->dmg_pct;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            dmg = (def_cur_hp * pct) / 100;
        }
        if (passive == 3) {
            /* Shield Defense */
            shield_flag = 1;
            def_stance = 1;
            dmg = dmg / 2;
        } else if (def_guard) {
            /* Defend Command (防御) or Support Defend */
            def_stance = 1;
            dmg = dmg / 2;
        }
        if (passive == 4) {
            /* VPS Armor */
            armor_flag = 1;
            armor_type = 0;
            dmg = (dmg > 1500) ? (dmg - 1500) : 0;
        } else if (passive == 5) {
            /* Beam Coat */
            armor_flag = 1;
            armor_type = 1;
            dmg = (dmg > 1500) ? (dmg - 1500) : 0;
        } else if (passive == 6) {
            /* Barrier */
            barrier_flag = 1;
            dmg = (dmg > 1500) ? (dmg - 1500) : 0;
        }
        hit_res = (dmg > 0) ? 0u : 1u;
        if (outcome == 1 && dmg > 0) crit = 1;
        if (dmg >= def_cur_hp && def_cur_hp > 0) {
            kill = 1;
        }
        /* Exact COMMON_Gim2_512x256.png debuff IDs:
         * 1=ArmorDown(7), 2=MobDown(5), 3=AccDown(6), 4=WillDown(2), 5=ENDown(4), 6=SPDown(3), 7=StatHalved(0), 8=Disabled(1) */
        if (atk_cfg->debuff >= 1 && atk_cfg->debuff <= 8) {
            static const uint8_t kDebuffMap[9] = { 0, 7, 5, 6, 2, 4, 3, 0, 1 };
            debuff_active = 1;
            debuff_id = kDebuffMap[atk_cfg->debuff];
            if (atk_cfg->debuff == 8) did_disable = 1;
        }
    }

    if (out_disabled) *out_disabled = did_disable;

    if (barrier_flag) {
        psp_write16(act_addr + 100u, 10u);
        psp_write8(act_addr + 102u, 7u); /* Barrier Field */
        psp_write8(act_addr + 103u, 1u);
    }
    if (afterimg_flag) {
        psp_write8(act_addr + 104u, 0u); /* 0 = AFTERIMAGE */
        psp_write8(act_addr + 105u, 1u);
    }
    psp_write8(act_addr + 106u, armor_flag);
    psp_write8(act_addr + 107u, armor_type);
    psp_write8(act_addr + 109u, shield_flag);
    psp_write8(act_addr + 110u, def_stance);
    psp_write8(act_addr + 111u, debuff_active);
    psp_write8(act_addr + 112u, debuff_id);
    psp_write8(act_addr + 115u, (debuff_active && debuff_id == 2u) ? (uint8_t)(-10) : 0u);
    psp_write8(act_addr + 116u, hit_res);
    psp_write32(act_addr + 120u, (uint32_t)dmg);
    psp_write8(act_addr + 124u, crit);
    psp_write8(act_addr + 125u, parry_flag);

    psp_write8(act_addr + 144u, side_flag);          /* 0=Right attacks, 1=Left attacks */
    psp_write8(act_addr + 145u, act_type);           /* 0=Main, 1=Counter, 2=SupportAtk, 3=ReAttack */
    psp_write8(act_addr + 146u, (uint8_t)combo_cnt); /* Number of Combination Attack partners */
    psp_write8(act_addr + 147u, counter_first_flag); /* 1 = COUNTER banner (Counter-First skill) */

    /* Update defender's remaining HP in BattleStruct for subsequent actions (Support/Re-Attack) */
    if (dmg > 0) {
        int rem_hp = def_cur_hp - dmg;
        if (rem_hp < 0) rem_hp = 0;
        /* Note: engine subtracts Action+120 itself during playback; we only return kill state */
    }
    return kill ? 1 : 0;
}

static uint16_t select_tbg_for_side(int alt) {
    if (g_cfg.terrain_idx == 2) return 0u; /* Special SRW Z2 Simulator Room (#0) */
    if (g_cfg.terrain_idx == 1) return (uint16_t)((g_cfg.tbg_space >= 1 && g_cfg.tbg_space < Z2_TBG_COUNT) ? g_cfg.tbg_space : 1);
    if (alt == 1) return (uint16_t)((g_cfg.tbg_air >= 1 && g_cfg.tbg_air < Z2_TBG_COUNT) ? g_cfg.tbg_air : 12);
    if (alt == 3) return (uint16_t)((g_cfg.tbg_water >= 1 && g_cfg.tbg_water < Z2_TBG_COUNT) ? g_cfg.tbg_water : 15);
    return (uint16_t)((g_cfg.tbg_ground >= 1 && g_cfg.tbg_ground < Z2_TBG_COUNT) ? g_cfg.tbg_ground : 67);
}

int psp_sandbox_build_battle(void) {
    uint32_t base = psp_read32(Z2_BATTLE_STRUCT_PTR);
    if (base == 0) base = Z2_BATTLE_STRUCT_ADDR;

    /* Clear entire 2,632-byte BattleStruct and mark all 10 unit slots empty (-1) */
    for (uint32_t i = 0; i < Z2_BATTLE_STRUCT_SIZE; i++) psp_write8(base + i, 0);
    for (uint32_t u = 0; u < 10u; u++) psp_write16(base + u * 208u + 196u, 0xFFFFu);

    /* Unit[0] = Phe Phai (Right/Ally), Unit[1] = Phe Trai (Left/Enemy) */
    uint32_t right_slot = base + 0u;
    uint32_t left_slot  = base + 208u;
    fill_unit_slot(right_slot, 0, &g_cfg.side[1]);
    fill_unit_slot(left_slot,  1, &g_cfg.side[0]);
    int num_units = 2;

    const SandboxTerrainInfo *ter = psp_sandbox_terrain_at(g_cfg.terrain_idx);

    /* Real TBG.BIN background structs at +2082 (Right, 12B) & +2094 (Left, 12B)
     * Matches Banpresto native 0x0899AD18 & battle_dump.bin:
     *   Space/Air -> +10 = 0 (NO ground shadow)
     *   Ground/Water -> +10 = 1 (HAS ground/water shadow) */
    uint16_t tbg_right = select_tbg_for_side(g_cfg.side[1].altitude);
    uint16_t tbg_left  = select_tbg_for_side(g_cfg.side[0].altitude);
    uint8_t  flag_r    = (!ter->is_space && (g_cfg.side[1].altitude == 2 || g_cfg.side[1].altitude == 3)) ? 1u : 0u;
    uint8_t  flag_l    = (!ter->is_space && (g_cfg.side[0].altitude == 2 || g_cfg.side[0].altitude == 3)) ? 1u : 0u;
    psp_write16(base + 2090u, tbg_right);
    psp_write8(base + 2092u, flag_r);
    psp_write8(base + 2093u, 0u); /* Side 0 = Right */
    psp_write16(base + 2102u, tbg_left);
    psp_write8(base + 2104u, flag_l);
    psp_write8(base + 2105u, 1u); /* Side 1 = Left */

    /* Build Actions in EXACT SRW Z2 sequence:
     *   Normal (counter_enabled != 3):
     *     Action 0: Main Attack (+ Support Defend absorbs if enabled)
     *     Action 1: Counterattack (if counter_enabled == 1 and orig defender alive)
     *     Action 2: Support Attack (2) or Re-Attack (3) (if orig defender alive)
     *   Counter-First (counter_enabled == 3):
     *     Action 0: Defender Counterattacks FIRST!
     *     Action 1: Attacker Main Attack (+ Support Defend if enabled, if attacker alive)
     *     Action 2: Support Attack (2) or Re-Attack (3) (if orig defender alive) */
    uint8_t num_actions = 0;
    int atk_idx = g_cfg.first_attacker ? 1 : 0;
    int def_idx = 1 - atk_idx;
    uint32_t atk_slot = (atk_idx == 1) ? right_slot : left_slot;
    uint32_t def_slot = (def_idx == 1) ? right_slot : left_slot;
    uint8_t  atk_side_flag = (atk_idx == 1) ? 0u : 1u;
    uint8_t  def_side_flag = (def_idx == 1) ? 0u : 1u;

    /* Optional Support Defender unit (per authentic SRW Z2 rules: only triggers when Main Attack does NOT Miss!) */
    int sup_def_active = (g_cfg.sup_def.enabled && (g_cfg.side[atk_idx].outcome % 3) != 2) ? 1 : 0;
    uint8_t def_guard = (g_cfg.counter_enabled == 2 || sup_def_active) ? 1u : 0u;
    uint32_t actual_def_slot = def_slot;
    SandboxSideConfig sdef_side;
    const SandboxSideConfig *act_main_def_cfg = &g_cfg.side[def_idx];
    if (sup_def_active && num_units < 10) {
        static const int kSupDefPassiveMap[5] = { 0, 3, 4, 5, 6 }; /* None, ShieldDef, VPS, BeamCoat, Barrier */
        int u_idx = num_units++;
        actual_def_slot = base + (uint32_t)u_idx * 208u;
        memset(&sdef_side, 0, sizeof(sdef_side));
        sdef_side.mech_id    = g_cfg.sup_def.mech_id;
        sdef_side.pilot_id   = g_cfg.sup_def.pilot_id;
        sdef_side.upgrade_lv = g_cfg.sup_def.upgrade_lv;
        sdef_side.hp_pct     = g_cfg.sup_def.hp_pct;
        sdef_side.en_pct     = g_cfg.sup_def.en_pct;
        sdef_side.altitude   = g_cfg.sup_def.altitude;
        sdef_side.passive    = kSupDefPassiveMap[(g_cfg.sup_def.passive >= 0 && g_cfg.sup_def.passive < 5) ? g_cfg.sup_def.passive : 0];
        fill_unit_slot(actual_def_slot, u_idx, &sdef_side);
        act_main_def_cfg = &sdef_side;
    }

    int atk_killed = 0;
    int atk_disabled = 0;
    int orig_def_killed = 0;
    int orig_def_disabled = 0;

    if (g_cfg.counter_enabled == 3) {
        /* Counter-First: Defender strikes FIRST (Action 0, Action+147=1 shows COUNTER banner!) */
        atk_killed = fill_action_slot(base, base + 2112u + (uint32_t)num_actions * 160u,
                                      def_slot, &g_cfg.side[def_idx],
                                      atk_slot, atk_slot, &g_cfg.side[atk_idx],
                                      def_side_flag, 1u, ter->is_space, 0u, 1u, &atk_disabled, &num_units);
        num_actions++;

        /* Action 1: Attacker Main Attack (+ Support Defend) if attacker survived & NOT Disabled! */
        if (!atk_killed && !atk_disabled && num_actions < 3) {
            int act_dis = 0;
            int mk = fill_action_slot(base, base + 2112u + (uint32_t)num_actions * 160u,
                                      atk_slot, &g_cfg.side[atk_idx],
                                      actual_def_slot, def_slot, act_main_def_cfg,
                                      atk_side_flag, 0u, ter->is_space, def_guard, 0u, &act_dis, &num_units);
            num_actions++;
            orig_def_killed = (actual_def_slot == def_slot) ? mk : 0;
            orig_def_disabled = (actual_def_slot == def_slot) ? act_dis : 0;
        }
    } else {
        /* Standard SRW Order: Action 0 Main Attack (+ Support Defend) */
        int act_dis = 0;
        int mk = fill_action_slot(base, base + 2112u + (uint32_t)num_actions * 160u,
                                  atk_slot, &g_cfg.side[atk_idx],
                                  actual_def_slot, def_slot, act_main_def_cfg,
                                  atk_side_flag, 0u, ter->is_space, def_guard, 0u, &act_dis, &num_units);
        num_actions++;
        orig_def_killed = (actual_def_slot == def_slot) ? mk : 0;
        orig_def_disabled = (actual_def_slot == def_slot) ? act_dis : 0;

        /* Action 1: Counterattack BEFORE Support/Re-Attack (only if defender alive & NOT Disabled!) */
        if (!orig_def_killed && !orig_def_disabled && g_cfg.counter_enabled == 1 && num_actions < 3) {
            atk_killed = fill_action_slot(base, base + 2112u + (uint32_t)num_actions * 160u,
                                          def_slot, &g_cfg.side[def_idx],
                                          atk_slot, atk_slot, &g_cfg.side[atk_idx],
                                          def_side_flag, 1u, ter->is_space, 0u, 0u, &atk_disabled, &num_units);
            num_actions++;
        }
    }

    /* Final Action (Action 1 or 2): Support Attack (2) or Re-Attack (3) AFTER Counterattack! */
    if (!orig_def_killed && g_cfg.sup_atk.enabled && num_actions < 3) {
        int is_re = psp_sandbox_is_reattack();
        if (!(is_re && (atk_killed || atk_disabled))) {
            uint32_t satk_slot = atk_slot;
            SandboxSideConfig satk_side;
            memset(&satk_side, 0, sizeof(satk_side));
            satk_side.mech_id    = g_cfg.sup_atk.mech_id;
            satk_side.weapon_idx = g_cfg.sup_atk.weapon_idx;
            satk_side.pilot_id   = g_cfg.sup_atk.pilot_id;
            satk_side.upgrade_lv = g_cfg.sup_atk.upgrade_lv;
            satk_side.hp_pct     = g_cfg.sup_atk.hp_pct;
            satk_side.en_pct     = g_cfg.sup_atk.en_pct;
            satk_side.altitude   = g_cfg.sup_atk.altitude;
            satk_side.outcome    = g_cfg.sup_atk.outcome;
            satk_side.debuff     = g_cfg.sup_atk.debuff;
            satk_side.dmg_pct    = g_cfg.sup_atk.dmg_pct;
            satk_side.dmg_exact  = g_cfg.sup_atk.dmg_exact;
            if (!is_re && num_units < 10) {
                int u_idx = num_units++;
                satk_slot = base + (uint32_t)u_idx * 208u;
                fill_unit_slot(satk_slot, u_idx, &satk_side);
            }
            fill_action_slot(base, base + 2112u + (uint32_t)num_actions * 160u,
                             satk_slot, &satk_side,
                             def_slot, def_slot, &g_cfg.side[def_idx],
                             atk_side_flag, is_re ? 3u : 2u, ter->is_space,
                             (g_cfg.counter_enabled == 2) ? 1u : 0u, 0u, NULL, &num_units);
            num_actions++;
        }
    }

    psp_write8(base + 2080u, (uint8_t)num_units); /* Total units including Combo Attack partners */

    /* Copy 18-byte default camera/stage block from ROM 0x089E8320 */
    for (uint32_t i = 0; i < 18u; i++) {
        psp_write8(base + 2592u + i, psp_read8(Z2_CAM_DEFAULT_ADDR + i));
    }

    psp_write8(base + 2624u, num_actions);
    psp_write8(base + 2625u, 0u); /* orient = 0 (Right=Ally, Left=Enemy) */
    psp_write8(base + 2626u, (uint8_t)(g_cfg.hide_hud ? 1 : 0));
    psp_write8(base + 2627u, ter->bg_special);
    psp_write8(base + 2628u, ter->bg_id);
    psp_write8(base + 2629u, 0u);
    psp_write8(base + 2630u, 0u);
    psp_write8(base + 2631u, 0u);

    printf("[SANDBOX] Built BattleStruct @0x%08X: Left(Mech=%d,Wpn=%d) vs Right(Mech=%d,Wpn=%d) | Acts=%u TBG=%u/%u BG=%u HUD=%u\n",
           base, g_cfg.side[0].mech_id, g_cfg.side[0].weapon_idx,
           g_cfg.side[1].mech_id, g_cfg.side[1].weapon_idx,
           num_actions, (unsigned)tbg_left, (unsigned)tbg_right, ter->bg_id, g_cfg.hide_hud ? 0u : 1u);
    return 1;
}

int psp_sandbox_on_battle_end(void) {
    if (g_sb_phase != SB_IN_BATTLE) return 0;
    if (g_tbg_cap_active) {
        g_sb_phase = SB_IDLE;
        g_tbg_cap_want_exit = 0;
        g_tbg_cap_cur++;
        psp_write32(Z2_DEMO_EXIT_ADDR, 1u);
        psp_write32(Z2_GAME_STATE_ADDR, 32u); /* State 32 (0x089BF634) teardown -> State 33 -> State 7! */
        return 1;
    }
    printf("[SANDBOX] Battle finished -> routing via State 33 back to Title & Sandbox UI.\n");
    g_sb_phase = SB_RETURNING;
    g_return_delay = 0;
    psp_write32(Z2_DEMO_EXIT_ADDR, 1u);
    psp_write32(Z2_GAME_STATE_ADDR, 33u);
    return 1;
}

/* Native 32x32 SRW Z2 Mech Icon decoder directly from guest RAM:
 *   0x08BABC68 (psp_func_088A3D78): int16_t icon_idx = map[mech_id]
 *   0x08BADA50 (psp_func_088AA314): uint32_t count = 456
 *   0x08BADA60 (psp_func_088AA2BC): 456 entries * 1280B (1024B PSP GE swizzled T8 + 128B RGBA5551 CLUT) */
int psp_sandbox_decode_mech_icon_rgba(int mech_id, uint32_t *out_rgba_32x32) {
    if (!out_rgba_32x32 || mech_id < 1 || mech_id >= Z2_MECH_COUNT) return 0;
    uint32_t icon_cnt = psp_read32(0x08BADA50u);
    if (icon_cnt == 0u || icon_cnt > 1024u) return 0;
    int16_t icon_idx = (int16_t)psp_read16(0x08BABC68u + (uint32_t)mech_id * 2u);
    if (icon_idx < 0 || (uint32_t)icon_idx >= icon_cnt) return 0;

    uint32_t base = 0x08BADA60u + (uint32_t)icon_idx * 1280u;
    uint32_t clut[64];
    for (int i = 0; i < 64; i++) {
        uint16_t c16 = psp_read16(base + 1024u + (uint32_t)i * 2u);
        uint32_t r = ((c16 & 0x1Fu) * 255u) / 31u;
        uint32_t g = (((c16 >> 5) & 0x1Fu) * 255u) / 31u;
        uint32_t b = (((c16 >> 10) & 0x1Fu) * 255u) / 31u;
        uint32_t a = (i == 0 || (c16 & 0x8000u) == 0u) ? 0u : 255u;
        clut[i] = r | (g << 8) | (b << 16) | (a << 24);
    }

    for (int y = 0; y < 32; y++) {
        int ty = y >> 3;
        int ly = y & 7;
        for (int x = 0; x < 32; x++) {
            int tx = x >> 4;
            int lx = x & 15;
            uint32_t pix_off = (uint32_t)((ty * 2 + tx) * 128 + ly * 16 + lx);
            uint8_t ci = psp_read8(base + pix_off) & 0x3Fu;
            out_rgba_32x32[y * 32 + x] = clut[ci];
        }
    }
    return 1;
}
