/* psprecomp -- Virtual ISO9660 filesystem for direct UMD .iso mounting. */

#include "psprecomp/iso_fs.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

static psp_iso_entry *g_entries = NULL;
static int            g_count = 0;
static int            g_cap = 0;
static char           g_iso_path[512] = "";
static int            g_mounted = 0;

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int iso_seek64(FILE *f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

FILE *psp_fopen_utf8(const char *path, const char *mode) {
    if (!path || !path[0] || !mode) return NULL;
#ifdef _WIN32
    wchar_t wpath[1024];
    wchar_t wmode[16];
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath,
                                (int)(sizeof(wpath) / sizeof(wpath[0])));
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, path, -1, wpath,
                                (int)(sizeof(wpath) / sizeof(wpath[0])));
    }
    if (n <= 0) return NULL;
    int m = MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode,
                                (int)(sizeof(wmode) / sizeof(wmode[0])));
    if (m <= 0) return NULL;
    return _wfopen(wpath, wmode);
#else
    return fopen(path, mode);
#endif
}

static int push_entry(const char *parent, const char *name,
                      uint32_t lba, uint32_t size, int is_dir) {
    if (g_count >= g_cap) {
        int new_cap = g_cap ? g_cap * 2 : 256;
        psp_iso_entry *grown = (psp_iso_entry *)realloc(
            g_entries, (size_t)new_cap * sizeof(psp_iso_entry));
        if (!grown) return -1;
        g_entries = grown;
        g_cap = new_cap;
    }
    psp_iso_entry *e = &g_entries[g_count++];
    memset(e, 0, sizeof *e);
    snprintf(e->parent, sizeof e->parent, "%s", parent);
    snprintf(e->name, sizeof e->name, "%s", name);
    snprintf(e->path, sizeof e->path, "%s/%s", parent, name);
    e->lba = lba;
    e->size = size;
    e->is_dir = is_dir;
    return 0;
}

static int iso_walk_dir(FILE *f, uint32_t lba, uint32_t size,
                        const char *prefix, int depth) {
    if (depth > 16 || size == 0 || size > 4u * 1024u * 1024u) return -1;

    uint32_t nsec = (size + PSP_ISO_SECTOR - 1) / PSP_ISO_SECTOR;
    uint32_t total = nsec * PSP_ISO_SECTOR;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;

    if (iso_seek64(f, (int64_t)lba * PSP_ISO_SECTOR) != 0 ||
        fread(buf, 1, total, f) != total) {
        free(buf);
        return -1;
    }

    uint32_t off = 0;
    while (off < total) {
        uint8_t rlen = buf[off];
        if (rlen == 0) {
            off = (off / PSP_ISO_SECTOR + 1) * PSP_ISO_SECTOR;
            continue;
        }
        if (off + rlen > total || rlen < 34) break;

        const uint8_t *rec = buf + off;
        uint32_t ext_lba  = rd32(rec + 2);
        uint32_t ext_size = rd32(rec + 10);
        uint8_t  flags    = rec[25];
        uint8_t  namelen  = rec[32];
        off += rlen;

        if (namelen == 0 || 33 + namelen > rlen) continue;
        /* Skip '.' (0x00) and '..' (0x01) */
        if (namelen == 1 && (rec[33] == 0x00 || rec[33] == 0x01)) continue;
        if (namelen >= 127) continue;

        char name[128];
        memcpy(name, rec + 33, namelen);
        name[namelen] = '\0';
        char *semi = strchr(name, ';');
        if (semi) *semi = '\0';
        /* Strip trailing dot if present (some ISO9660 writers emit "FILE.") */
        size_t nl = strlen(name);
        if (nl > 0 && name[nl - 1] == '.') name[nl - 1] = '\0';
        if (!name[0]) continue;

        int is_dir = (flags & 0x02) != 0;
        if (push_entry(prefix, name, ext_lba, ext_size, is_dir) != 0) {
            free(buf);
            return -1;
        }

        if (is_dir) {
            char sub[256];
            snprintf(sub, sizeof sub, "%s/%s", prefix, name);
            iso_walk_dir(f, ext_lba, ext_size, sub, depth + 1);
        }
    }

    free(buf);
    return 0;
}

void psp_iso_unmount(void) {
    free(g_entries);
    g_entries = NULL;
    g_count = 0;
    g_cap = 0;
    g_iso_path[0] = '\0';
    g_mounted = 0;
}

int psp_iso_mount(const char *iso_path) {
    psp_iso_unmount();
    if (!iso_path || !iso_path[0]) return -1;

    FILE *f = psp_fopen_utf8(iso_path, "rb");
    if (!f) {
        fprintf(stderr, "[ISO] Cannot open ISO file: %s\n", iso_path);
        return -1;
    }

    uint8_t pvd[PSP_ISO_SECTOR];
    if (iso_seek64(f, (int64_t)16 * PSP_ISO_SECTOR) != 0 ||
        fread(pvd, 1, PSP_ISO_SECTOR, f) != PSP_ISO_SECTOR ||
        pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) {
        fclose(f);
        fprintf(stderr, "[ISO] Not a valid ISO9660 image: %s\n", iso_path);
        return -1;
    }

    uint32_t root_lba  = rd32(pvd + 156 + 2);
    uint32_t root_size = rd32(pvd + 156 + 10);

    if (iso_walk_dir(f, root_lba, root_size, "", 0) != 0) {
        fclose(f);
        psp_iso_unmount();
        fprintf(stderr, "[ISO] Failed to parse ISO9660 directory tree: %s\n", iso_path);
        return -1;
    }

    fclose(f);
    snprintf(g_iso_path, sizeof g_iso_path, "%s", iso_path);
    g_mounted = 1;
    fprintf(stderr, "[ISO] Mounted '%s' (%d entries indexed)\n", g_iso_path, g_count);
    return 0;
}

int psp_iso_is_mounted(void) {
    return g_mounted;
}

const char *psp_iso_get_path(void) {
    return g_iso_path;
}

static void normalize_iso_path(const char *in, char *out, size_t cap) {
    if (!in || !in[0]) {
        out[0] = '\0';
        return;
    }
    size_t w = 0;
    if (in[0] != '/' && in[0] != '\\' && w + 1 < cap) {
        out[w++] = '/';
    }
    for (const char *p = in; *p && w + 1 < cap; p++) {
        char c = (*p == '\\') ? '/' : *p;
        if (c == '/' && w > 0 && out[w - 1] == '/') continue;
        out[w++] = c;
    }
    while (w > 1 && out[w - 1] == '/') w--;
    out[w] = '\0';
}

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

const psp_iso_entry *psp_iso_find(const char *path) {
    if (!g_mounted || !path || !path[0]) return NULL;
    char norm[256];
    normalize_iso_path(path, norm, sizeof norm);
    for (int i = 0; i < g_count; i++) {
        if (str_ieq(g_entries[i].path, norm)) {
            return &g_entries[i];
        }
    }
    return NULL;
}

int psp_iso_entry_count(void) {
    return g_count;
}

const psp_iso_entry *psp_iso_entry_at(int index) {
    if (index < 0 || index >= g_count) return NULL;
    return &g_entries[index];
}

FILE *psp_iso_open_raw(void) {
    if (!g_mounted || !g_iso_path[0]) return NULL;
    return psp_fopen_utf8(g_iso_path, "rb");
}

int psp_iso_read_file(const char *path, uint8_t **out_buf, size_t *out_size) {
    if (out_buf) *out_buf = NULL;
    if (out_size) *out_size = 0;
    const psp_iso_entry *e = psp_iso_find(path);
    if (!e || e->is_dir) return -1;

    FILE *f = psp_iso_open_raw();
    if (!f) return -1;
    uint8_t *buf = (uint8_t *)malloc(e->size ? e->size : 1);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (e->size > 0 &&
        (iso_seek64(f, (int64_t)e->lba * PSP_ISO_SECTOR) != 0 ||
         fread(buf, 1, e->size, f) != e->size)) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    if (out_buf) *out_buf = buf;
    else free(buf);
    if (out_size) *out_size = e->size;
    return 0;
}

int psp_sfo_get_string(const uint8_t *d, size_t len, const char *key,
                       char *out, size_t cap) {
    if (!d || !key || !out || cap == 0) return -1;
    out[0] = '\0';
    if (len < 0x14 || rd32(d) != 0x46535000u /* "\0PSF" */) return -1;

    uint32_t key_off  = rd32(d + 0x08);
    uint32_t data_off = rd32(d + 0x0C);
    uint32_t count    = rd32(d + 0x10);
    if (count > 256) return -1;

    for (uint32_t i = 0; i < count; i++) {
        size_t e = 0x14 + (size_t)i * 16;
        if (e + 16 > len) break;
        uint16_t ko   = rd16(d + e);
        uint16_t fmt  = rd16(d + e + 2);
        uint32_t dlen = rd32(d + e + 4);
        uint32_t dof  = rd32(d + e + 12);

        if (key_off + ko >= len) break;
        const char *k = (const char *)(d + key_off + ko);
        if (strcmp(k, key) != 0) continue;

        if ((size_t)data_off + dof + dlen > len) return -1;
        const uint8_t *val = d + data_off + dof;
        if (fmt == 0x0404 && dlen >= 4) {
            snprintf(out, cap, "%u", rd32(val));
        } else {
            size_t n = dlen < cap - 1 ? dlen : cap - 1;
            memcpy(out, val, n);
            out[n] = '\0';
        }
        return 0;
    }
    return -1;
}
