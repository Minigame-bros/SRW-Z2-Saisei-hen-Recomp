#include "psprecomp/text_hook.h"
#include "psprecomp/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

typedef struct {
    char *src;
    char *dst;
} text_entry;

static text_entry *g_entries = NULL;
static int         g_entry_count = 0;
static int         g_entry_cap = 0;
static char        g_loaded_pack[64] = "";

/* Per-frame double-buffered queue (game thread writes -> UI thread reads) */
static psp_hd_text_item g_front_items[PSP_TEXT_HOOK_MAX_ITEMS];
static int              g_front_count = 0;
static psp_hd_text_item g_back_items[PSP_TEXT_HOOK_MAX_ITEMS];
static int              g_back_count = 0;
static int              g_preview_frames = 0;

/* Simple deduplication table for dump_text.tsv */
#define DUMP_HASH_CAP 2048
static uint64_t g_dump_hashes[DUMP_HASH_CAP];
static int      g_dump_count = 0;

#ifdef _WIN32
static CRITICAL_SECTION g_th_cs;
static int g_th_cs_init = 0;
static void th_lock(void) {
    if (!g_th_cs_init) { InitializeCriticalSection(&g_th_cs); g_th_cs_init = 1; }
    EnterCriticalSection(&g_th_cs);
}
static void th_unlock(void) {
    if (g_th_cs_init) LeaveCriticalSection(&g_th_cs);
}
#else
static void th_lock(void) {}
static void th_unlock(void) {}
#endif

static uint64_t fnv1a_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static char *dup_str(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void unescape_tsv_inplace(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (r[0] == '\\' && r[1] == 'n') {
            *w++ = '\n';
            r += 2;
        } else if (r[0] == '\\' && r[1] == 't') {
            *w++ = '\t';
            r += 2;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

/* Convert guest Shift-JIS/ASCII string to UTF-8 (if already valid UTF-8, keep as-is). */
static void guest_to_utf8(const char *in, char *out, size_t cap) {
    if (!in || !out || cap == 0) return;
#ifdef _WIN32
    /* Check if pure ASCII first */
    int ascii_only = 1;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p >= 0x80) { ascii_only = 0; break; }
    }
    if (ascii_only) {
        snprintf(out, cap, "%s", in);
        return;
    }
    /* Try strict UTF-8 first; if invalid UTF-8, decode as Japanese Shift-JIS (CP 932) */
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, NULL, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0) {
        cp = 932; /* Shift-JIS */
        wlen = MultiByteToWideChar(cp, 0, in, -1, NULL, 0);
    }
    if (wlen > 0 && wlen < 1024) {
        wchar_t wbuf[1024];
        MultiByteToWideChar(cp, 0, in, -1, wbuf, wlen);
        int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out, (int)cap, NULL, NULL);
        if (ulen > 0) return;
    }
#endif
    snprintf(out, cap, "%s", in);
}

static void clear_entries_locked(void) {
    for (int i = 0; i < g_entry_count; i++) {
        free(g_entries[i].src);
        free(g_entries[i].dst);
    }
    g_entry_count = 0;
}

void psp_text_hook_init(void) {
    th_lock();
    g_front_count = 0;
    g_back_count = 0;
    g_preview_frames = 0;
    th_unlock();
    psp_text_hook_load_pack(psp_config_get()->game_pack);
}

void psp_text_hook_shutdown(void) {
    th_lock();
    clear_entries_locked();
    free(g_entries);
    g_entries = NULL;
    g_entry_cap = 0;
    g_front_count = 0;
    g_back_count = 0;
    th_unlock();
}

int psp_text_hook_load_pack(const char *pack) {
    th_lock();
    clear_entries_locked();
    if (!pack || !pack[0] || strcmp(pack, "default") == 0) {
        snprintf(g_loaded_pack, sizeof(g_loaded_pack), "default");
        th_unlock();
        return 0;
    }
    snprintf(g_loaded_pack, sizeof(g_loaded_pack), "%s", pack);

    char path[512];
    snprintf(path, sizeof(path), "mods/lang/%s/text_hook.tsv", pack);
    FILE *f = fopen(path, "r");
    if (!f) {
        th_unlock();
        return -1;
    }

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        /* Strip trailing CR/LF */
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
            line[--len] = '\0';
        }
        /* Skip UTF-8 BOM if present on first line */
        char *p = line;
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
            p += 3;
        }
        if (p[0] == '\0' || p[0] == '#' || p[0] == ';') continue;

        char *tab = strchr(p, '\t');
        if (!tab) continue;
        *tab = '\0';
        char *src = p;
        char *dst = tab + 1;
        if (!src[0] || !dst[0]) continue;

        unescape_tsv_inplace(src);
        unescape_tsv_inplace(dst);

        if (g_entry_count >= g_entry_cap) {
            int ncap = g_entry_cap ? g_entry_cap * 2 : 128;
            text_entry *ne = (text_entry *)realloc(g_entries, (size_t)ncap * sizeof(text_entry));
            if (!ne) break;
            g_entries = ne;
            g_entry_cap = ncap;
        }
        g_entries[g_entry_count].src = dup_str(src);
        g_entries[g_entry_count].dst = dup_str(dst);
        if (g_entries[g_entry_count].src && g_entries[g_entry_count].dst) {
            g_entry_count++;
        }
    }
    fclose(f);
    fprintf(stderr, "[TEXT-HOOK] Loaded %d translation entries from %s\n", g_entry_count, path);
    th_unlock();
    return g_entry_count;
}

int psp_text_hook_entry_count(void) {
    th_lock();
    int n = g_entry_count;
    th_unlock();
    return n;
}

void psp_text_hook_begin_frame(void) {
    th_lock();
    g_front_count = g_back_count;
    if (g_front_count > 0) {
        memcpy(g_front_items, g_back_items, (size_t)g_front_count * sizeof(psp_hd_text_item));
    }
    g_back_count = 0;
    th_unlock();
}

static void dump_unique_string_locked(const char *utf8) {
    uint64_t h = fnv1a_str(utf8);
    for (int i = 0; i < g_dump_count; i++) {
        if (g_dump_hashes[i] == h) return;
    }
    if (g_dump_count < DUMP_HASH_CAP) {
        g_dump_hashes[g_dump_count++] = h;
    }
#ifdef _WIN32
    CreateDirectoryA("mods", NULL);
    CreateDirectoryA("mods\\lang", NULL);
#endif
    FILE *f = fopen("mods/lang/dump_text.tsv", "a");
    if (!f) return;
    for (const char *p = utf8; *p; p++) {
        if (*p == '\n') fputs("\\n", f);
        else if (*p == '\t') fputs("\\t", f);
        else fputc(*p, f);
    }
    fputs("\t\n", f);
    fclose(f);
}

int psp_text_hook_submit(const char *guest_str, float psp_x, float psp_y,
                         uint32_t rgba, float font_px, int max_w, int force_hd) {
    if (!guest_str || !guest_str[0]) return 0;

    char utf8[PSP_TEXT_HOOK_MAX_LEN];
    guest_to_utf8(guest_str, utf8, sizeof(utf8));

    const psp_pc_config *cfg = psp_config_get();
    th_lock();

    if (cfg->dump_text) {
        dump_unique_string_locked(utf8);
    }

    if (!cfg->hd_text_hook && !force_hd) {
        th_unlock();
        return 0;
    }

    const char *out_text = NULL;
    for (int i = 0; i < g_entry_count; i++) {
        if (strcmp(g_entries[i].src, utf8) == 0) {
            out_text = g_entries[i].dst;
            break;
        }
    }
    if (!out_text && force_hd) {
        out_text = utf8;
    }
    if (!out_text) {
        th_unlock();
        return 0;
    }

    if (g_back_count < PSP_TEXT_HOOK_MAX_ITEMS) {
        psp_hd_text_item *it = &g_back_items[g_back_count++];
        snprintf(it->utf8, sizeof(it->utf8), "%s", out_text);
        it->psp_x = psp_x;
        it->psp_y = psp_y;
        it->rgba = rgba ? rgba : 0xFFFFFFFFu;
        it->font_px = (font_px > 4.0f) ? font_px : 14.0f;
        it->max_w = max_w;
    }

    th_unlock();
    return 1;
}

void psp_text_hook_trigger_preview(int frames) {
    th_lock();
    g_preview_frames = frames;
    th_unlock();
}

int psp_text_hook_snapshot(psp_hd_text_item *out_items, int max_items) {
    if (!out_items || max_items <= 0) return 0;
    th_lock();
    int n = g_front_count;
    if (n > max_items) n = max_items;
    if (n > 0) {
        memcpy(out_items, g_front_items, (size_t)n * sizeof(psp_hd_text_item));
    }
    if (g_preview_frames > 0 && n < max_items) {
        g_preview_frames--;
        psp_hd_text_item *pv = &out_items[n++];
        snprintf(pv->utf8, sizeof(pv->utf8),
                 "[HD Text Hook Active] Tiếng Việt có dấu • 日本語 • English (%d entries)",
                 g_entry_count);
        pv->psp_x = 24.0f;
        pv->psp_y = 242.0f;
        pv->rgba = 0xFFFFF570u; /* Cyan-white ABGR */
        pv->font_px = 13.0f;
        pv->max_w = 432;
    }
    th_unlock();
    return n;
}
