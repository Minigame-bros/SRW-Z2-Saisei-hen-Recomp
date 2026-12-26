#ifndef PSPRECOMP_CONFIG_H
#define PSPRECOMP_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* [Graphics] */
    int   use_gpu;        /* 1 = d3d11, 0 = software */
    int   gpu_scale;      /* 1..4 */
    int   filter_mode;    /* 0=sharp, 1=nearest, 2=bilinear, 3=xbrz, 4=fsr */
    int   fullscreen;     /* 0 = windowed, 1 = borderless fullscreen */
    int   vsync;          /* 0 = off, 1 = on */

    /* [Audio] */
    float master_vol;     /* 0.0 .. 1.0 */
    float bgm_vol;        /* 0.0 .. 1.0 */
    float se_vol;         /* 0.0 .. 1.0 */
    int   muted;          /* 0 / 1 */

    /* [Language] */
    char  ui_lang[32];    /* "en", "vi", "ja", ... */
    char  game_pack[64];  /* "default" or folder under mods/lang/ */

    /* [System] */
    char  iso_path[512];         /* path to user-provided ULJS00460 .iso */
    char  eboot_path[512];       /* optional external decrypted EBOOT.BIN ELF */
    int   virtual_data_install;  /* 1 = map ULJS00460DAT -> INSDIR */
    int   intercept_datainstall; /* 1 = DataInstall button opens PC Settings */
    int   hd_textures;           /* 1 = load mods/hd_tex/<hash>.png overrides */
    int   dump_textures;         /* 1 = dump decoded PSP textures to mods/hd_tex/dump/ */
    int   hd_text_hook;          /* 1 = enable HD TrueType UTF-8 text hook */
    int   dump_text;             /* 1 = log unique game strings to mods/lang/dump_text.tsv */
    char  default_save_slot[24]; /* e.g. "S001" */

    /* [Mouse] */
    int   mouse_enabled;         /* 1 = enable native PC mouse input */
    float mouse_sensitivity;     /* 0.2 .. 3.0 drag/pan sensitivity */
    int   mouse_invert_drag;     /* 0 = natural/grab, 1 = inverted */
    int   mouse_confirm_cross;   /* 0 = Left Click is Circle (JPN), 1 = Left Click is Cross (ENG) */
    int   mouse_drag_button;     /* 0 = Left (smart click/drag), 1 = Right, 2 = Middle */
} psp_pc_config;

/* Load configuration from INI file (defaults to "srwz2_pc.ini" if path is NULL). */
int psp_config_load(const char *path);

/* Save current configuration to INI file (defaults to last loaded or "srwz2_pc.ini"). */
int psp_config_save(const char *path);

/* Mutable pointer to the global configuration singleton. */
psp_pc_config *psp_config_get(void);

#ifdef __cplusplus
}
#endif

#endif
