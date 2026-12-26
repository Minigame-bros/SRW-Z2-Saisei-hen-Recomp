/* SRW Z2 Saisei-hen — Native PC Battle Sandbox Engine API */
#ifndef PSPRECOMP_SANDBOX_H
#define PSPRECOMP_SANDBOX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SANDBOX_MAX_WEAPONS 16

typedef struct {
    int      index;
    char     name[64];
    uint16_t power;
    uint8_t  en_cost;
    uint8_t  will_req;
    uint8_t  is_combo;  /* Weapon+30 != 0: Combination Attack (Chiêu hợp thể) */
} SandboxWeaponInfo;

typedef struct {
    int               mech_id;
    char              name[64];
    uint16_t          series_id;
    uint32_t          base_hp;
    uint16_t          base_en;
    uint8_t           size;
    uint8_t           norikae_group;    /* Mech+49: 0=Locked to canonical pilot, >0=Swappable group */
    uint8_t           terrain_ranks[4]; /* Air, Ground, Water, Space */
    int               default_pilot_id;
    int               weapon_count;
    SandboxWeaponInfo weapons[SANDBOX_MAX_WEAPONS];
} SandboxMechInfo;

typedef struct {
    int      pilot_id;
    char     name[48];
    uint8_t  series_id;
    uint16_t norikae_mask;  /* P62+20: Banpresto native Norikae bitmask (1 << (Mech+49 - 1)) */
} SandboxPilotInfo;

typedef struct {
    uint16_t bgm_id;
    uint16_t series_id;
    char     name[80];      /* UTF-8 converted from EBOOT Shift-JIS table @ 0x08C5C950 */
} SandboxBgmInfo;

typedef struct {
    uint16_t    tbg_ground; /* TBG.BIN index (0..202) for Ground/Space (BattleStruct +2090/+2102) */
    uint16_t    tbg_air;    /* TBG.BIN index for Air (0 = same as tbg_ground) */
    uint16_t    tbg_water;  /* TBG.BIN index for Water (0 = same as tbg_ground) */
    uint8_t     bg_id;      /* BattleStruct +2628 stage/variant ID */
    uint8_t     bg_special; /* BattleStruct +2627 */
    uint8_t     is_space;   /* 1 = Space only */
    uint8_t     has_water;  /* 1 = Sea/Water available */
    char        name[64];
} SandboxTerrainInfo;

typedef struct {
    int mech_id;
    int weapon_idx;
    int pilot_id;
    int upgrade_lv;  /* 0..15 (SRW Z2 15-level HP/EN upgrade formula) */
    int hp_pct;      /* 5..100 */
    int en_pct;      /* 0..100 */
    int will;        /* 100..150 */
    int altitude;    /* 0=Space, 1=Air, 2=Ground, 3=Water */
    int outcome;     /* 0=Hit, 1=Crit, 2=Miss */
    int debuff;      /* 0=None, 1=ArmorDown, 2=MobDown, 3=AccDown, 4=WillDown, 5=ENDown, 6=SPDown, 7=StatHalved, 8=Disabled */
    int passive;     /* 0=None, 1=Parry, 2=Afterimage, 3=ShieldDef, 4=VPSArmor, 5=BeamCoat, 6=Barrier */
    int dmg_pct;     /* 0..100 (100 = Dynamic Kill!) when dmg_exact < 0 */
    int dmg_exact;   /* -1 = use dmg_pct, >= 0 = exact custom damage (0..999999) */
} SandboxSideConfig;

typedef struct {
    int enabled;     /* 0=OFF, 1=ON */
    int mech_id;
    int weapon_idx;  /* Single-target non-combo weapon only */
    int pilot_id;
    int upgrade_lv;  /* 0..15 */
    int hp_pct;      /* 5..100 */
    int en_pct;      /* 0..100 */
    int altitude;    /* 0=Space, 1=Air, 2=Ground, 3=Water */
    int outcome;     /* 0=Hit, 1=Crit, 2=Miss */
    int debuff;      /* 0..8 (Support Attack) */
    int passive;     /* 0=None(DEFENSE), 1=ShieldDef, 2=VPSArmor, 3=BeamCoat, 4=Barrier (Support Defend) */
    int dmg_pct;     /* 0..100 */
    int dmg_exact;   /* -1 or 0..999999 */
} SandboxSupportConfig;

typedef struct {
    int terrain_idx;      /* 0 = Mat dat (3-layer), 1 = Vu tru (1-layer), 2 = Gia lap Z2 (#0) */
    int tbg_air;          /* TBG ID (1..202) for Air when terrain_idx == 0 */
    int tbg_ground;       /* TBG ID (1..202) for Ground when terrain_idx == 0 */
    int tbg_water;        /* TBG ID (1..202) for Water when terrain_idx == 0 */
    int tbg_space;        /* TBG ID (1..202) for Space when terrain_idx == 1 */
    int bgm_id;           /* -1 = Mute, 0..134 (0 = Zambot 3!) */
    int first_attacker;   /* 0 = Left attacks first, 1 = Right attacks first */
    int counter_enabled;  /* 0=Khong phan cong, 1=Phan cong, 2=Phong thu, 3=Phan cong truoc (Counter-First) */
    int hide_hud;         /* 0 = Show HP/EN HUD, 1 = Hide HUD */
    int unlock_all_pilots;/* 0 = Enforce SRW Mech-Pilot rules (default), 1 = Free crossover */
    SandboxSideConfig    side[2]; /* 0 = Phe Trai (Enemy), 1 = Phe Phai (Ally) */
    SandboxSupportConfig sup_atk; /* V2: Support Attack (or Re-Attack if same Mech+Pilot as attacker!) */
    SandboxSupportConfig sup_def; /* V2: Support Defend (absorbs Action 0 with DEFENSE banner) */
} SandboxConfig;

/* Database queries (reads directly from guest RAM once ELF is loaded) */
void                      psp_sandbox_db_ensure_loaded(void);
int                       psp_sandbox_mech_count(void);
const SandboxMechInfo    *psp_sandbox_mech_at(int list_idx);
const SandboxMechInfo    *psp_sandbox_find_mech(int mech_id);
int                       psp_sandbox_pilot_count(void);
const SandboxPilotInfo   *psp_sandbox_pilot_at(int list_idx);
const SandboxPilotInfo   *psp_sandbox_find_pilot(int pilot_id);
int                       psp_sandbox_terrain_count(void);
const SandboxTerrainInfo *psp_sandbox_terrain_at(int idx);
uint8_t                   psp_sandbox_tbg_cat_mask(int tbg_id);
const char               *psp_sandbox_tbg_label(int tbg_id);
const char               *psp_sandbox_series_name(uint16_t series_id);
int                       psp_sandbox_bgm_count(void);
const SandboxBgmInfo     *psp_sandbox_bgm_at(int idx);
const SandboxBgmInfo     *psp_sandbox_find_bgm(int bgm_id);
int                       psp_sandbox_is_pilot_compatible(int mech_id, int pilot_id);
int                       psp_sandbox_mech_pilot_locked(int mech_id);

/* Live config access & helpers */
SandboxConfig            *psp_sandbox_config(void);
void                      psp_sandbox_select_mech(int side_idx, int mech_id);
void                      psp_sandbox_select_support_mech(int is_def, int mech_id);
int                       psp_sandbox_is_reattack(void);
void                      psp_sandbox_swap_sides(void);
void                      psp_sandbox_randomize(void);
int                       psp_sandbox_calc_max_hp(const SandboxSideConfig *sc);
int                       psp_sandbox_calc_max_en(const SandboxSideConfig *sc);

/* Decode native 32x32 SRW Z2 tactical Mech Icon directly from guest RAM (0x08BABC68 + 0x08BADA60).
 * Returns 1 on success (fills out_rgba_32x32 with 32*32 R8G8B8A8 pixels), 0 if unavailable. */
int                       psp_sandbox_decode_mech_icon_rgba(int mech_id, uint32_t *out_rgba_32x32);

/* V2 Preset Save / Load (stored in sandbox_presets.dat) */
int                       psp_sandbox_preset_count(void);
const char               *psp_sandbox_preset_name(int idx);
int                       psp_sandbox_preset_save(const char *name);
int                       psp_sandbox_preset_load(int idx);
int                       psp_sandbox_preset_delete(int idx);

/* Launch & state-machine hooks (called from overlay.cpp & srwz2_funcs_032/033.c) */
void psp_sandbox_request_launch(void);
void psp_sandbox_tick(void);
int  psp_sandbox_consume_stop_bgm(void);
int  psp_sandbox_is_launching(void);
int  psp_sandbox_is_in_battle(void);
int  psp_sandbox_is_blackout(void);
void psp_sandbox_enter_s30(void);
int  psp_sandbox_build_battle(void);
int  psp_sandbox_get_launch_bgm(void);
int  psp_sandbox_on_battle_end(void);

/* Automated TBG 0..202 real in-game background capture (--capture-tbg) */
void psp_sandbox_start_tbg_capture(int start_id, int end_id);
int  psp_sandbox_is_tbg_capturing(void);
int  psp_sandbox_poll_tbg_capture_frame(void);
int  psp_sandbox_tbg_capture_wants_exit(void);

/* Implemented in overlay.cpp to open/close the Sandbox tab */
void psp_overlay_open_sandbox(void);
void psp_overlay_close_sandbox(void);

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_SANDBOX_H */
