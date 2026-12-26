#include "psprecomp/config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static psp_pc_config g_cfg = {
    /* Graphics */
    1,    /* use_gpu */
    4,    /* gpu_scale */
    4,    /* filter_mode (FSR+RCAS) */
    0,    /* fullscreen */
    0,    /* vsync */
    /* Audio */
    1.0f, /* master_vol */
    1.0f, /* bgm_vol */
    1.0f, /* se_vol */
    0,    /* muted */
    /* Language */
    "en",      /* ui_lang */
    "default", /* game_pack */
    /* System */
    "",     /* iso_path */
    "",     /* eboot_path */
    1,      /* virtual_data_install */
    1,      /* intercept_datainstall */
    1,      /* hd_textures */
    0,      /* dump_textures */
    1,      /* hd_text_hook */
    0,      /* dump_text */
    "S001", /* default_save_slot */
    /* Mouse */
    1,      /* mouse_enabled */
    1.0f,   /* mouse_sensitivity */
    0,      /* mouse_invert_drag */
    0,      /* mouse_confirm_cross (0 = Circle, 1 = Cross) */
    0       /* mouse_drag_button (0 = Left, 1 = Right, 2 = Middle) */
};

static char g_cfg_path[512] = "srwz2_pc.ini";
static int  g_cfg_loaded = 0;

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void trim_inplace(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
}

static int parse_filter_name(const char *val) {
    if (!val) return 4;
    if (strcmp(val, "sharp") == 0 || strcmp(val, "0") == 0) return 0;
    if (strcmp(val, "nearest") == 0 || strcmp(val, "1") == 0) return 1;
    if (strcmp(val, "bilinear") == 0 || strcmp(val, "2") == 0) return 2;
    if (strcmp(val, "xbrz") == 0 || strcmp(val, "3") == 0) return 3;
    if (strcmp(val, "fsr") == 0 || strcmp(val, "4") == 0) return 4;
    return 4;
}

static const char *filter_id_name(int mode) {
    switch (mode) {
    case 0: return "sharp";
    case 1: return "nearest";
    case 2: return "bilinear";
    case 3: return "xbrz";
    default: return "fsr";
    }
}

psp_pc_config *psp_config_get(void) {
    if (!g_cfg_loaded) {
        psp_config_load(NULL);
    }
    return &g_cfg;
}

int psp_config_load(const char *path) {
    if (path && path[0]) {
        snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", path);
    }
    g_cfg_loaded = 1;

    FILE *f = fopen(g_cfg_path, "r");
    if (!f) {
        return -1;
    }

    char section[64] = "";
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        trim_inplace(line);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            char *end = strchr(line, ']');
            if (end) {
                *end = '\0';
                snprintf(section, sizeof(section), "%s", line + 1);
                trim_inplace(section);
            }
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);

        if (strcmp(section, "Graphics") == 0) {
            if (strcmp(key, "backend") == 0) {
                g_cfg.use_gpu = (strcmp(val, "software") == 0 || strcmp(val, "cpu") == 0 || strcmp(val, "0") == 0) ? 0 : 1;
            } else if (strcmp(key, "gpu_scale") == 0) {
                g_cfg.gpu_scale = clampi(atoi(val), 1, 4);
            } else if (strcmp(key, "filter") == 0) {
                g_cfg.filter_mode = parse_filter_name(val);
            } else if (strcmp(key, "fullscreen") == 0) {
                g_cfg.fullscreen = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "vsync") == 0) {
                g_cfg.vsync = atoi(val) ? 1 : 0;
            }
        } else if (strcmp(section, "Audio") == 0) {
            if (strcmp(key, "master_vol") == 0) {
                g_cfg.master_vol = clampf((float)atof(val), 0.0f, 1.0f);
            } else if (strcmp(key, "bgm_vol") == 0) {
                g_cfg.bgm_vol = clampf((float)atof(val), 0.0f, 1.0f);
            } else if (strcmp(key, "se_vol") == 0) {
                g_cfg.se_vol = clampf((float)atof(val), 0.0f, 1.0f);
            } else if (strcmp(key, "muted") == 0) {
                g_cfg.muted = atoi(val) ? 1 : 0;
            }
        } else if (strcmp(section, "Language") == 0) {
            if (strcmp(key, "ui_lang") == 0 && val[0]) {
                snprintf(g_cfg.ui_lang, sizeof(g_cfg.ui_lang), "%s", val);
            } else if (strcmp(key, "game_pack") == 0 && val[0]) {
                snprintf(g_cfg.game_pack, sizeof(g_cfg.game_pack), "%s", val);
            }
        } else if (strcmp(section, "System") == 0) {
            if (strcmp(key, "iso_path") == 0) {
                snprintf(g_cfg.iso_path, sizeof(g_cfg.iso_path), "%s", val);
            } else if (strcmp(key, "eboot_path") == 0) {
                snprintf(g_cfg.eboot_path, sizeof(g_cfg.eboot_path), "%s", val);
            } else if (strcmp(key, "virtual_data_install") == 0) {
                g_cfg.virtual_data_install = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "intercept_datainstall") == 0) {
                g_cfg.intercept_datainstall = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "hd_textures") == 0) {
                g_cfg.hd_textures = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "dump_textures") == 0) {
                g_cfg.dump_textures = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "hd_text_hook") == 0) {
                g_cfg.hd_text_hook = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "dump_text") == 0) {
                g_cfg.dump_text = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "default_save_slot") == 0 && val[0]) {
                snprintf(g_cfg.default_save_slot, sizeof(g_cfg.default_save_slot), "%s", val);
            }
        } else if (strcmp(section, "Mouse") == 0) {
            if (strcmp(key, "enabled") == 0 || strcmp(key, "mouse_enabled") == 0) {
                g_cfg.mouse_enabled = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "sensitivity") == 0 || strcmp(key, "mouse_sensitivity") == 0) {
                g_cfg.mouse_sensitivity = clampf((float)atof(val), 0.2f, 3.0f);
            } else if (strcmp(key, "invert_drag") == 0 || strcmp(key, "mouse_invert_drag") == 0) {
                g_cfg.mouse_invert_drag = atoi(val) ? 1 : 0;
            } else if (strcmp(key, "confirm_button") == 0 || strcmp(key, "mouse_confirm_button") == 0) {
                g_cfg.mouse_confirm_cross = (strcmp(val, "cross") == 0 || strcmp(val, "x") == 0 || strcmp(val, "1") == 0) ? 1 : 0;
            } else if (strcmp(key, "drag_button") == 0 || strcmp(key, "mouse_drag_button") == 0) {
                if (strcmp(val, "right") == 0 || strcmp(val, "1") == 0) g_cfg.mouse_drag_button = 1;
                else if (strcmp(val, "middle") == 0 || strcmp(val, "2") == 0) g_cfg.mouse_drag_button = 2;
                else g_cfg.mouse_drag_button = 0;
            }
        }
    }
    fclose(f);
    return 0;
}

int psp_config_save(const char *path) {
    if (path && path[0]) {
        snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", path);
    }
    FILE *f = fopen(g_cfg_path, "w");
    if (!f) {
        return -1;
    }

    fprintf(f, "; SRW Z2 Saisei-hen Native PC Configuration\n\n");
    fprintf(f, "[Graphics]\n");
    fprintf(f, "backend=%s\n", g_cfg.use_gpu ? "d3d11" : "software");
    fprintf(f, "gpu_scale=%d\n", clampi(g_cfg.gpu_scale, 1, 4));
    fprintf(f, "filter=%s\n", filter_id_name(g_cfg.filter_mode));
    fprintf(f, "fullscreen=%d\n", g_cfg.fullscreen ? 1 : 0);
    fprintf(f, "vsync=%d\n\n", g_cfg.vsync ? 1 : 0);

    fprintf(f, "[Audio]\n");
    fprintf(f, "master_vol=%.2f\n", clampf(g_cfg.master_vol, 0.0f, 1.0f));
    fprintf(f, "bgm_vol=%.2f\n", clampf(g_cfg.bgm_vol, 0.0f, 1.0f));
    fprintf(f, "se_vol=%.2f\n", clampf(g_cfg.se_vol, 0.0f, 1.0f));
    fprintf(f, "muted=%d\n\n", g_cfg.muted ? 1 : 0);

    fprintf(f, "[Language]\n");
    fprintf(f, "ui_lang=%s\n", g_cfg.ui_lang[0] ? g_cfg.ui_lang : "en");
    fprintf(f, "game_pack=%s\n\n", g_cfg.game_pack[0] ? g_cfg.game_pack : "default");

    fprintf(f, "[System]\n");
    fprintf(f, "iso_path=%s\n", g_cfg.iso_path);
    fprintf(f, "eboot_path=%s\n", g_cfg.eboot_path);
    fprintf(f, "virtual_data_install=%d\n", g_cfg.virtual_data_install ? 1 : 0);
    fprintf(f, "intercept_datainstall=%d\n", g_cfg.intercept_datainstall ? 1 : 0);
    fprintf(f, "hd_textures=%d\n", g_cfg.hd_textures ? 1 : 0);
    fprintf(f, "dump_textures=%d\n", g_cfg.dump_textures ? 1 : 0);
    fprintf(f, "hd_text_hook=%d\n", g_cfg.hd_text_hook ? 1 : 0);
    fprintf(f, "dump_text=%d\n", g_cfg.dump_text ? 1 : 0);
    fprintf(f, "default_save_slot=%s\n\n", g_cfg.default_save_slot[0] ? g_cfg.default_save_slot : "S001");

    fprintf(f, "[Mouse]\n");
    fprintf(f, "enabled=%d\n", g_cfg.mouse_enabled ? 1 : 0);
    fprintf(f, "sensitivity=%.2f\n", clampf(g_cfg.mouse_sensitivity, 0.2f, 3.0f));
    fprintf(f, "invert_drag=%d\n", g_cfg.mouse_invert_drag ? 1 : 0);
    fprintf(f, "confirm_button=%s\n", g_cfg.mouse_confirm_cross ? "cross" : "circle");
    fprintf(f, "drag_button=%s\n",
            g_cfg.mouse_drag_button == 1 ? "right" :
            (g_cfg.mouse_drag_button == 2 ? "middle" : "left"));

    fclose(f);
    return 0;
}
