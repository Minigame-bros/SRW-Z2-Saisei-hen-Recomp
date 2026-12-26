/* psprecomp — IoFileMgrForUser.
 *
 * The PSP's file API, mapped onto a host directory. Games address the UMD as
 * `disc0:/` and the Memory Stick as `ms0:/`, so those prefixes are rewritten to
 * subdirectories of a root the host chooses.
 *
 * Reads go straight into guest memory, which means a game loading assets is
 * doing the real thing -- and a texture or model that arrives byte-correct is
 * strong evidence the recompiled code around it is behaving too.
 */

#include "psprecomp/hle.h"
#include "psprecomp/config.h"
#include "psprecomp/iso_fs.h"
#include "psprecomp/overlay.h"
#include "pgd.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <io.h>
#  include <sys/stat.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#endif

#define MAX_FILES 64
#define MAX_DIRS  16

/* Open flags, as the guest passes them. */
#define PSP_O_RDONLY 0x0001
#define PSP_O_WRONLY 0x0002
#define PSP_O_RDWR   0x0003
#define PSP_O_APPEND 0x0100
#define PSP_O_CREAT  0x0200
#define PSP_O_TRUNC  0x0400

typedef struct {
    FILE *f;
    int used;
    int is_sector_mode;
    int is_iso_virtual;
    int is_pgd;
    psp_pgd_ctx pgd;
    int64_t iso_base;
    int64_t iso_size;
    int64_t iso_pos;
    int64_t last_async_result;
    char name[256];
} io_file;

typedef struct {
    int used;
    int is_iso_dir;
    char iso_parent[256];
    int iso_idx;
#ifdef _WIN32
    intptr_t handle;
    struct _finddata_t data;
    int first;
    int done;
#else
    DIR *dir;
#endif
} io_dir;

static io_file g_file[MAX_FILES];
static io_dir  g_dir[MAX_DIRS];
static char    g_root[512];
static char    g_disc_root[512] = "";
static int     g_use_iso_mount = 0;
static uint32_t g_install_bg_lba = 779328u;
static char    g_ms_root[512] = "";
static char    g_savedata_root[512] = "";
static char    g_lang_pack[64] = "default";
static uint64_t g_bytes_read;

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int host_file_exists(const char *path) {
    struct stat st;
    return (path && stat(path, &st) == 0 && !(st.st_mode & S_IFDIR));
}

static int str_istarts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return 0;
        s++;
        prefix++;
    }
    return 1;
}

void psp_io_set_lang_pack(const char *pack) {
    if (!pack || !pack[0]) {
        snprintf(g_lang_pack, sizeof g_lang_pack, "default");
    } else {
        snprintf(g_lang_pack, sizeof g_lang_pack, "%s", pack);
    }
}

const char *psp_io_get_lang_pack(void) {
    return g_lang_pack;
}

void psp_io_set_root(const char *root) {
    snprintf(g_root, sizeof g_root, "%s", root ? root : ".");
}

void psp_io_set_disc_root(const char *path) {
    snprintf(g_disc_root, sizeof g_disc_root, "%s", path ? path : "");
    if (path && path[0]) {
        g_use_iso_mount = 0;
    }
}

int psp_io_set_disc_iso(const char *iso_path) {
    if (!iso_path || !iso_path[0]) {
        psp_iso_unmount();
        g_use_iso_mount = 0;
        return -1;
    }
    if (psp_iso_mount(iso_path) != 0) {
        g_use_iso_mount = 0;
        return -1;
    }
    g_use_iso_mount = 1;
    const psp_iso_entry *bg = psp_iso_find("/PSP_GAME/USRDIR/HIYAMA/INSTALL_BG.BN");
    if (!bg) bg = psp_iso_find("/PSP_GAME/USRDIR/INSTALL_BG.BN");
    if (bg && !bg->is_dir) {
        g_install_bg_lba = bg->lba;
    }
    return 0;
}

void psp_io_set_ms_root(const char *path) {
    snprintf(g_ms_root, sizeof g_ms_root, "%s", path ? path : "");
}

const char *psp_io_get_ms_root(void) {
    return g_ms_root;
}

void psp_io_set_savedata_root(const char *path) {
    if (!path || !path[0]) {
        g_savedata_root[0] = '\0';
        return;
    }
    snprintf(g_savedata_root, sizeof g_savedata_root, "%s", path);
}

const char *psp_io_get_savedata_root(void) {
    return g_savedata_root[0] ? g_savedata_root : g_ms_root;
}

void psp_io_reset(void) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_file[i].used && g_file[i].f) fclose(g_file[i].f);
        g_file[i].used = 0;
        g_file[i].f = NULL;
    }
    memset(g_dir, 0, sizeof g_dir);
    g_bytes_read = 0;
    if (!g_root[0]) psp_io_set_root(".");
}

void psp_io_init(void) { g_root[0] = '\0'; psp_io_reset(); }

uint64_t psp_io_bytes_read(void) { return g_bytes_read; }

/* Rewrite a PSP path into a host path. The device prefix becomes a
 * subdirectory so a disc image and a memory-stick image can coexist under one
 * root without colliding. */
static void map_path(const char *guest, char *out, size_t cap) {
    const char *p = guest;

    /* Raw UMD access without a relative file path maps to the mounted ISO image */
    if (!strcmp(p, "umd1:") || !strcmp(p, "umd0:") || !strcmp(p, "umd:") ||
        !strcmp(p, "umd1:/") || !strcmp(p, "umd0:/") || !strcmp(p, "umd:/")) {
        if (psp_iso_is_mounted()) {
            snprintf(out, cap, "%s", psp_iso_get_path());
        } else {
            snprintf(out, cap, "%s", psp_config_get()->iso_path);
        }
        return;
    }

    if (!strncmp(p, "disc0:", 6) || !strncmp(p, "umd0:", 5) || !strncmp(p, "umd1:", 5) || !strncmp(p, "umd:", 4)) {
        if (!strncmp(p, "disc0:", 6)) p += 6;
        else if (!strncmp(p, "umd0:", 5) || !strncmp(p, "umd1:", 5)) p += 5;
        else p += 4;
        while (*p == '/' || *p == '\\') p++;
        if (*p == '\0') {
            snprintf(out, cap, "%s", g_disc_root);
        } else {
            /* 1. Language Pack override: mods/lang/<pack>/<rel_path> */
            const char *pack = g_lang_pack;
            if (!pack[0] || strcmp(pack, "default") == 0) {
                pack = psp_config_get()->game_pack;
            }
            if (pack && pack[0] && strcmp(pack, "default") != 0) {
                char cand[1024];
                snprintf(cand, sizeof cand, "mods/lang/%s/%s", pack, p);
                if (host_file_exists(cand)) {
                    snprintf(out, cap, "%s", cand);
                    return;
                }
            }
            /* 2. PC UI asset override: mods/pc_ui/<rel_path> */
            {
                char cand[1024];
                snprintf(cand, sizeof cand, "mods/pc_ui/%s", p);
                if (host_file_exists(cand)) {
                    snprintf(out, cap, "%s", cand);
                    return;
                }
            }
            /* 3. Fallback to extracted ISO */
            snprintf(out, cap, "%s/%s", g_disc_root, p);
        }
        return;
    }
    if (!strncmp(p, "ms0:", 4)) {
        p += 4;
        while (*p == '/' || *p == '\\') p++;
        /* Virtual Data Install: redirect ULJS00460DAT/DATA*.BIN to extracted_iso/PSP_GAME/INSDIR/ */
        if (str_istarts_with(p, "PSP/SAVEDATA/ULJS00460DAT/")) {
            if (psp_config_get()->virtual_data_install) {
                const char *fname = p + strlen("PSP/SAVEDATA/ULJS00460DAT/");
                if (str_istarts_with(fname, "DATA")) {
                    char cand[1024];
                    snprintf(cand, sizeof cand, "%s/PSP_GAME/INSDIR/%s", g_disc_root, fname);
                    if (host_file_exists(cand)) {
                        snprintf(out, cap, "%s", cand);
                        return;
                    }
                }
            }
            /* Check savedata_root first, then fall back to ms_root for Data Install */
            if (g_savedata_root[0]) {
                char cand[1024];
                snprintf(cand, sizeof cand, "%s/%s", g_savedata_root, p);
                if (host_file_exists(cand)) {
                    snprintf(out, cap, "%s", cand);
                    return;
                }
            }
            snprintf(out, cap, "%s/%s", g_ms_root, p);
            return;
        }
        if (g_savedata_root[0] && str_istarts_with(p, "PSP/SAVEDATA")) {
            snprintf(out, cap, "%s/%s", g_savedata_root, p);
            return;
        }
        snprintf(out, cap, "%s/%s", g_ms_root, p);
        return;
    }

    const char *sub = "host";
    if      (!strncmp(p, "flash0:",7)) { p += 7; sub = "flash";}
    else if (!strncmp(p, "host0:", 6)) { p += 6; sub = "host"; }

    while (*p == '/' || *p == '\\') p++;
    snprintf(out, cap, "%s/%s/%s", g_root, sub, p);
}

static int io_trace_enabled(void) {
    static int s_on = -1;
    if (s_on < 0) {
        const char *e = getenv("PSPRECOMP_TRACE_IO");
        s_on = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return s_on;
}

static int io_trace_voice_enabled(void) {
    static int s_on = -1;
    if (s_on < 0) {
        const char *e = getenv("PSPRECOMP_TRACE_VOICE_CALL");
        s_on = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return s_on;
}

static int extract_disc_rel_path(const char *guest, char *rel, size_t cap) {
    const char *p = guest;
    if (!strncmp(p, "disc0:", 6)) p += 6;
    else if (!strncmp(p, "umd0:", 5) || !strncmp(p, "umd1:", 5)) p += 5;
    else if (!strncmp(p, "umd:", 4)) p += 4;
    else return 0;
    while (*p == '/' || *p == '\\') p++;
    snprintf(rel, cap, "%s", p);
    return 1;
}

static int find_disc_mod_override(const char *rel, char *out, size_t cap) {
    if (!rel || !rel[0]) return 0;
    const char *pack = g_lang_pack;
    if (!pack[0] || strcmp(pack, "default") == 0) {
        pack = psp_config_get()->game_pack;
    }
    if (pack && pack[0] && strcmp(pack, "default") != 0) {
        char cand[1024];
        snprintf(cand, sizeof cand, "mods/lang/%s/%s", pack, rel);
        if (host_file_exists(cand)) {
            snprintf(out, cap, "%s", cand);
            return 1;
        }
    }
    {
        char cand[1024];
        snprintf(cand, sizeof cand, "mods/pc_ui/%s", rel);
        if (host_file_exists(cand)) {
            snprintf(out, cap, "%s", cand);
            return 1;
        }
    }
    return 0;
}

static void hle_Open(void) {
    char guest[512], host[1024];
    psp_str(psp_arg(0), guest, sizeof guest);
    uint32_t flags = psp_arg(1);

    int is_sec = 0;
    if (!strcmp(guest, "umd1:") || !strcmp(guest, "umd0:") || !strcmp(guest, "umd:") ||
        !strcmp(guest, "umd1:/") || !strcmp(guest, "umd0:/") || !strcmp(guest, "umd:/") ||
        !strncmp(guest, "/sce_lbn", 8)) {
        is_sec = 1;
    }

    FILE *f = NULL;
    int is_iso_virtual = 0;
    int64_t iso_base = 0;
    int64_t iso_size = 0;
    host[0] = '\0';

    /* 1. Raw UMD sector mode directly on mounted ISO */
    if (is_sec && psp_iso_is_mounted()) {
        f = psp_iso_open_raw();
        snprintf(host, sizeof host, "[ISO RAW] %s", psp_iso_get_path());
    }
    /* 2. Virtual ISO9660 file open (for disc0:/... or Virtual Data Install) */
    if (!f && !is_sec && g_use_iso_mount && psp_iso_is_mounted() && !(flags & (PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC))) {
        char rel[512];
        const char *iso_lookup = NULL;
        char vdi_path[512];

        if (extract_disc_rel_path(guest, rel, sizeof rel) && rel[0]) {
            if (!find_disc_mod_override(rel, host, sizeof host)) {
                iso_lookup = rel;
            }
        } else if (!strncmp(guest, "ms0:", 4)) {
            const char *mp = guest + 4;
            while (*mp == '/' || *mp == '\\') mp++;
            if (psp_config_get()->virtual_data_install &&
                str_istarts_with(mp, "PSP/SAVEDATA/ULJS00460DAT/")) {
                const char *fname = mp + strlen("PSP/SAVEDATA/ULJS00460DAT/");
                if (str_istarts_with(fname, "DATA")) {
                    snprintf(vdi_path, sizeof vdi_path, "PSP_GAME/INSDIR/%s", fname);
                    iso_lookup = vdi_path;
                }
            }
        }

        if (iso_lookup) {
            const psp_iso_entry *e = psp_iso_find(iso_lookup);
            if (e && !e->is_dir) {
                f = psp_iso_open_raw();
                if (f) {
                    iso_base = (int64_t)e->lba * (int64_t)PSP_ISO_SECTOR;
                    iso_size = (int64_t)e->size;
                    is_iso_virtual = 1;
#ifdef _WIN32
                    _fseeki64(f, iso_base, SEEK_SET);
#else
                    fseeko(f, (off_t)iso_base, SEEK_SET);
#endif
                    snprintf(host, sizeof host, "[ISO]%s", e->path);
                }
            }
        }
    }

    /* 3. Standard host filesystem open (mods, saves, or --disc-root directory mode) */
    if (!f) {
        map_path(guest, host, sizeof host);
        const char *mode = "rb";
        if (flags & PSP_O_TRUNC)                  mode = (flags & PSP_O_RDWR) == PSP_O_RDWR ? "w+b" : "wb";
        else if (flags & PSP_O_APPEND)            mode = "ab";
        else if ((flags & PSP_O_RDWR) == PSP_O_RDWR) mode = "r+b";
        else if (flags & PSP_O_WRONLY)            mode = (flags & PSP_O_CREAT) ? "wb" : "r+b";

        f = psp_fopen_utf8(host, mode);
        if (!f && (flags & PSP_O_CREAT)) f = psp_fopen_utf8(host, "w+b");
    }

    if (io_trace_voice_enabled() && strstr(guest, "DATA017")) {
        fprintf(stderr, "[TRACE-VOICE-IO] sceIoOpen('%s', 0x%X) RA=0x%08X\n",
                guest, flags, psp_cpu.r[PSP_REG_RA]);
    }
#ifdef _WIN32
    if (f && psp_config_get()->intercept_datainstall && strstr(guest, "INSTALL_BG")) {
        fprintf(stderr, "[PC-SETTINGS] Intercepted DataInstall asset '%s' -> opening PC Settings Hub\n", guest);
        psp_overlay_open_from_datainstall();
    }
#endif
    if (io_trace_enabled())
        fprintf(stderr, "io: open \"%s\" -> \"%s\" flags 0x%X: %s\n",
                guest, host, flags, f ? "ok" : "not found");
    if (!f) {
        psp_ret(0x80010002);          /* ENOENT */
        return;
    }

    /* Detect \0PGD encrypted PSP Data Install containers and enable transparent on-the-fly decryption */
    int is_pgd = 0;
    psp_pgd_ctx pgd_ctx;
    memset(&pgd_ctx, 0, sizeof pgd_ctx);
    if (f && !is_sec && !(flags & (PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC))) {
        int64_t base_off = is_iso_virtual ? iso_base : 0;
        uint8_t hdr[0x90];
#ifdef _WIN32
        _fseeki64(f, base_off, SEEK_SET);
#else
        fseeko(f, (off_t)base_off, SEEK_SET);
#endif
        if (fread(hdr, 1, sizeof hdr, f) == sizeof hdr &&
            memcmp(hdr, "\0PGD", 4) == 0 &&
            psp_pgd_open(&pgd_ctx, hdr) == 0) {
            is_pgd = 1;
            is_iso_virtual = 1;
            iso_base = base_off;
            iso_size = (int64_t)pgd_ctx.data_size;
        } else {
#ifdef _WIN32
            _fseeki64(f, base_off, SEEK_SET);
#else
            fseeko(f, (off_t)base_off, SEEK_SET);
#endif
        }
    }

    for (int i = 0; i < MAX_FILES; i++) {
        if (g_file[i].used) continue;
        g_file[i].f = f;
        g_file[i].used = 1;
        g_file[i].is_sector_mode = is_sec;
        g_file[i].is_iso_virtual = is_iso_virtual;
        g_file[i].is_pgd = is_pgd;
        g_file[i].pgd = pgd_ctx;
        g_file[i].iso_base = iso_base;
        g_file[i].iso_size = iso_size;
        g_file[i].iso_pos = 0;
        g_file[i].last_async_result = (int64_t)(i + 3);
        snprintf(g_file[i].name, sizeof(g_file[i].name), "%s", guest);
        if (io_trace_enabled())
            fprintf(stderr, "io: open fd=%d \"%s\" -> \"%s\" (sector=%d iso_v=%d pgd=%d)\n",
                    i + 3, guest, host, is_sec, is_iso_virtual, is_pgd);
        psp_ret((uint32_t)(i + 3));   /* 0-2 are reserved for the std streams */
        return;
    }
    fclose(f);
    psp_ret(0x80010018);              /* too many open files */
}

static io_file *fd_arg(void) {
    int32_t fd = (int32_t)psp_arg(0) - 3;
    if (fd < 0 || fd >= MAX_FILES || !g_file[fd].used) return NULL;
    return &g_file[fd];
}

static void hle_Close(void) {
    io_file *h = fd_arg();
    if (!h) { psp_ret(0x80020323); return; }
    if (io_trace_enabled())
        fprintf(stderr, "io: close fd=%d (%s)\n", (int)psp_arg(0), h->name);
    fclose(h->f);
    h->f = NULL;
    h->used = 0;
    psp_ret(0);
}

static void hle_Read(void) {
    io_file *h = fd_arg();
    uint32_t dst = psp_arg(1), size = psp_arg(2);
    if (!h) { psp_ret(0x80020323); return; }
    if (!size) { psp_ret(0); return; }

    uint32_t byte_size = size;
    if (h->is_sector_mode) {
        byte_size = size * 2048;
    }
    if (h->is_iso_virtual) {
        if (h->iso_pos >= h->iso_size) {
            h->last_async_result = 0;
            psp_ret(0);
            return;
        }
        int64_t rem = h->iso_size - h->iso_pos;
        if ((int64_t)byte_size > rem) {
            byte_size = (uint32_t)rem;
        }
    }

#ifdef _WIN32
    int64_t cur_pos = h->is_iso_virtual ? h->iso_pos : _ftelli64(h->f);
#else
    int64_t cur_pos = h->is_iso_virtual ? h->iso_pos : ftello(h->f);
#endif

    /* Zero-copy direct read into guest RAM when the destination is contiguous;
     * fall back to a host staging buffer if it straddles a region boundary. */
    size_t got = 0;
    const uint8_t *first_bytes = NULL;
    uint8_t *tmp = NULL;
    void *direct = psp_mem_ptr(dst, byte_size);
    if (direct) {
        got = h->is_pgd
            ? psp_pgd_read(&h->pgd, h->f, h->iso_base, h->iso_pos, (uint8_t *)direct, byte_size)
            : fread(direct, 1, byte_size, h->f);
        first_bytes = (const uint8_t *)direct;
    } else {
        tmp = (uint8_t *)malloc(byte_size);
        if (!tmp) { psp_ret(0x80020190); return; }
        got = h->is_pgd
            ? psp_pgd_read(&h->pgd, h->f, h->iso_base, h->iso_pos, tmp, byte_size)
            : fread(tmp, 1, byte_size, h->f);
        if (got && psp_mem_write_block(dst, tmp, (uint32_t)got) != 0) {
            /* Fall back to byte-at-a-time so a partially mapped destination still
             * gets what fits, and the bad-access counter records the rest. */
            for (size_t i = 0; i < got; i++) psp_write8(dst + (uint32_t)i, tmp[i]);
        }
        first_bytes = tmp;
    }

    uint32_t ret_val = (uint32_t)got;
    if (h->is_sector_mode) {
        ret_val = (uint32_t)(got / 2048);
    }

    if (io_trace_enabled())
        fprintf(stderr, "io: read fd=%d (%s) byte_pos=%lld req_units=%u (bytes=%u) -> got_bytes=%zu (ret_units=%u) dst=0x%08X (first=0x%02X 0x%02X 0x%02X 0x%02X)\n",
                (int)psp_arg(0), h->name, (long long)cur_pos, size, byte_size, got, ret_val, dst,
                got > 0 ? first_bytes[0] : 0, got > 1 ? first_bytes[1] : 0,
                got > 2 ? first_bytes[2] : 0, got > 3 ? first_bytes[3] : 0);
    if (h->is_iso_virtual) {
        h->iso_pos += (int64_t)got;
    }
    if (tmp) free(tmp);
    g_bytes_read += got;
    h->last_async_result = (int64_t)ret_val;
    psp_ret(ret_val);
}

static void hle_ReadAsync(void) {
    hle_Read();
    psp_ret(0);
}

static void hle_Write(void) {
    io_file *h = fd_arg();
    uint32_t src = psp_arg(1), size = psp_arg(2);

    /* fd 1 and 2 are stdout/stderr: a game writing there is talking to us. */
    int32_t fd = (int32_t)psp_arg(0);
    if (fd == 1 || fd == 2) {
        for (uint32_t i = 0; i < size; i++) fputc(psp_read8(src + i), stderr);
        psp_ret(size);
        return;
    }
    if (!h) { psp_ret(0x80020323); return; }

    uint8_t *tmp = (uint8_t *)malloc(size ? size : 1);
    if (!tmp) { psp_ret(0x80020190); return; }
    for (uint32_t i = 0; i < size; i++) tmp[i] = psp_read8(src + i);
    size_t put = fwrite(tmp, 1, size, h->f);
    free(tmp);
    psp_ret((uint32_t)put);
}

/* sceIoLseek takes a 64-bit offset and returns one. Under o32 a 64-bit
 * argument is register-aligned, so it lands in $a2:$a3 rather than $a1:$a2 --
 * and the result comes back in $v0:$v1. Getting either wrong makes every seek
 * land somewhere plausible but wrong. */
static void hle_Lseek(void) {
    io_file *h = fd_arg();
    int64_t off = (int64_t)((uint64_t)psp_arg(2) | ((uint64_t)psp_arg(3) << 32));
    uint32_t whence = psp_arg(4);
    if (!h) { psp_ret(0x80020323); return; }

    if (h->is_iso_virtual) {
        int64_t new_pos = h->iso_pos;
        if (whence == 0) new_pos = off;
        else if (whence == 1) new_pos = h->iso_pos + off;
        else if (whence == 2) new_pos = h->iso_size + off;
        if (new_pos < 0) new_pos = 0;
        if (new_pos > h->iso_size) new_pos = h->iso_size;
        if (!h->is_pgd) {
#ifdef _WIN32
            if (_fseeki64(h->f, h->iso_base + new_pos, SEEK_SET) != 0) { psp_ret(0xFFFFFFFFu); return; }
#else
            if (fseeko(h->f, (off_t)(h->iso_base + new_pos), SEEK_SET) != 0) { psp_ret(0xFFFFFFFFu); return; }
#endif
        }
        h->iso_pos = new_pos;
        h->last_async_result = new_pos;
        psp_cpu.r[PSP_REG_V0] = (uint32_t)(new_pos & 0xFFFFFFFF);
        psp_cpu.r[PSP_REG_V1] = (uint32_t)((new_pos >> 32) & 0xFFFFFFFF);
        return;
    }

    int64_t byte_off = off;
    if (h->is_sector_mode) {
        byte_off = off * 2048;
#ifdef _WIN32
        if (whence == 0 && (uint32_t)off == g_install_bg_lba && psp_config_get()->intercept_datainstall) {
            fprintf(stderr, "[PC-SETTINGS] Intercepted DataInstall UMD LBA %u (INSTALL_BG.BN) -> opening PC Settings Hub\n",
                    g_install_bg_lba);
            psp_overlay_open_from_datainstall();
        }
#endif
    }

    int w = (whence == 1) ? SEEK_CUR : (whence == 2) ? SEEK_END : SEEK_SET;
#ifdef _WIN32
    if (_fseeki64(h->f, byte_off, w) != 0) { psp_ret(0xFFFFFFFFu); return; }
    int64_t pos = _ftelli64(h->f);
#else
    if (fseeko(h->f, byte_off, w) != 0) { psp_ret(0xFFFFFFFFu); return; }
    int64_t pos = ftello(h->f);
#endif

    int64_t ret_pos = pos;
    if (h->is_sector_mode) {
        ret_pos = pos / 2048;
    }

    if (io_trace_enabled())
        fprintf(stderr, "io: lseek fd=%d (%s) off=%lld (byte_off=%lld) w=%u -> byte_pos=%lld (ret_sector=%lld)\n",
                (int)psp_arg(0), h->name, (long long)off, (long long)byte_off, whence, (long long)pos, (long long)ret_pos);

    h->last_async_result = ret_pos;
    psp_cpu.r[PSP_REG_V0] = (uint32_t)(ret_pos & 0xFFFFFFFF);
    psp_cpu.r[PSP_REG_V1] = (uint32_t)((ret_pos >> 32) & 0xFFFFFFFF);
}

static void hle_LseekAsync(void) {
    hle_Lseek();
    psp_ret(0);
}

static void hle_Rename(void) {
    char a[512], b[512], ha[1024], hb[1024];
    psp_str(psp_arg(0), a, sizeof a);
    psp_str(psp_arg(1), b, sizeof b);
    map_path(a, ha, sizeof ha);
    map_path(b, hb, sizeof hb);
    psp_ret(rename(ha, hb) == 0 ? 0 : 0x80010002);
}

/* ---- directories --------------------------------------------------------- */

static void hle_Dopen(void) {
    char guest[512], host[1024];
    psp_str(psp_arg(0), guest, sizeof guest);

    if (g_use_iso_mount && psp_iso_is_mounted()) {
        char rel[512];
        if (extract_disc_rel_path(guest, rel, sizeof rel)) {
            char parent[256];
            if (!rel[0]) {
                parent[0] = '\0';
            } else {
                snprintf(parent, sizeof parent, "/%s", rel);
                for (char *q = parent; *q; q++) if (*q == '\\') *q = '/';
                size_t pl = strlen(parent);
                while (pl > 1 && parent[pl - 1] == '/') parent[--pl] = '\0';
                const psp_iso_entry *de = psp_iso_find(parent);
                if (!de || !de->is_dir) {
                    psp_ret(0x80010002);
                    return;
                }
                snprintf(parent, sizeof parent, "%s", de->path);
            }
            for (int i = 0; i < MAX_DIRS; i++) {
                if (g_dir[i].used) continue;
                memset(&g_dir[i], 0, sizeof g_dir[i]);
                g_dir[i].used = 1;
                g_dir[i].is_iso_dir = 1;
                snprintf(g_dir[i].iso_parent, sizeof g_dir[i].iso_parent, "%s", parent);
                g_dir[i].iso_idx = 0;
                psp_ret((uint32_t)(i + 1));
                return;
            }
            psp_ret(0x80010018);
            return;
        }
    }

    map_path(guest, host, sizeof host);

    for (int i = 0; i < MAX_DIRS; i++) {
        if (g_dir[i].used) continue;
        memset(&g_dir[i], 0, sizeof g_dir[i]);
#ifdef _WIN32
        char pattern[1088];
        snprintf(pattern, sizeof pattern, "%s/*", host);
        g_dir[i].handle = _findfirst(pattern, &g_dir[i].data);
        if (g_dir[i].handle == -1) { psp_ret(0x80010002); return; }
        g_dir[i].first = 1;
        g_dir[i].done = 0;
#else
        g_dir[i].dir = opendir(host);
        if (!g_dir[i].dir) { psp_ret(0x80010002); return; }
#endif
        g_dir[i].used = 1;
        psp_ret((uint32_t)(i + 1));
        return;
    }
    psp_ret(0x80010018);
}

/* Fill a SceIoDirent. In Sony PSP SDK:
 * SceIoDirent contains:
 *   SceIoStat d_stat (88 bytes)
 *   char      d_name[256] (at offset 88)
 *   uint32_t  d_private (at offset 344)
 * Inside SceIoStat:
 *   st_mode at offset 0 (0x1000 | 0x1FF for regular files, 0x2000 | 0x1FF for dirs)
 *   st_size at offset 8 (file size)
 *   st_private[0] at offset 64 (starting LBA on UMD disc)
 */
struct disc_file_info {
    const char *name;
    uint32_t lba;
    uint32_t size;
};

static const struct disc_file_info s_disc_files[] = {
    { "PSP_GAME", 23, 2048 },
    { "INSDIR", 24, 2048 },
    { "SYSDIR", 25, 2048 },
    { "USRDIR", 26, 2048 },
    { "UPDATE", 27, 2048 },
    { "BTL3", 28, 2048 },
    { "HIYAMA", 29, 2048 },
    { "KURO", 30, 2048 },
    { "00001.PMF", 755600, 48566272 },
    { "VEFF2DX.BIN", 835688, 31129158 },
    { "Z2DATA.BIN", 850888, 14334480 },
    { "EVENTBIN.BIN", 830232, 11172701 },
    { "EVENTBINBDY.BIN", 780944, 672 },
    { "EVENTBINHED.BIN", 780960, 672 },
    { "COMMON.BIN", 780976, 198080 },
    { "OP.BIN", 781088, 544048 },
    { "SRVC.BIN", 781360, 2761376 },
    { "TBA.BIN", 782720, 763968 },
    { "TBG.BIN", 783104, 23627760 },
    { "TCI.BIN", 794656, 18543088 },
    { "TRB.BIN", 806160, 32606144 },
    { "TXP.BIN", 803712, 4986624 },
    { "HT_NAMEENTRYDATALATE.BIN", 779520, 108816 },
    { "INSTALL_BG.BN", 779328, 382694 },
    { "DATA000.BIN", 58464, 1759152 },
    { "DATA001.BIN", 59328, 150662976 },
    { "DATA002.BIN", 132896, 87658480 },
    { "DATA003.BIN", 175712, 576114304 },
    { "DATA004.BIN", 457024, 552704 },
    { "DATA005.BIN", 457296, 201328 },
    { "DATA006.BIN", 457408, 2804672 },
    { "DATA007.BIN", 458784, 776064 },
    { "DATA008.BIN", 459168, 23997088 },
    { "DATA009.BIN", 470896, 18832976 },
    { "DATA010.BIN", 480096, 33115760 },
    { "DATA011.BIN", 496272, 5064688 },
    { "DATA012.BIN", 498752, 23818752 },
    { "DATA013.BIN", 510384, 641088 },
    { "DATA014.BIN", 510704, 306912 },
    { "DATA015.BIN", 510864, 52720 },
    { "DATA016.BIN", 510896, 64960880 },
    { "DATA017.BIN", 542624, 389718608 },
    { "DATA018.BIN", 732928, 20928 },
    { "DATA019.BIN", 732944, 41616 },
    { "DATA020.BIN", 732976, 365440 },
    { "DATA021.BIN", 733168, 249568 },
    { "DATA022.BIN", 822096, 2486032 },
    { "DATA023.BIN", 823312, 3953680 },
    { "BOOT.BIN", 55792, 5083508 },
    { "EBOOT.BIN", 825248, 10205680 },
    { "PARAM.SFO", 58288, 560 },
    { "ICON0.PNG", 58304, 25452 },
    { "PIC1.PNG", 58320, 276368 },
    { NULL, 0, 0 }
};

static void hle_Dread(void) {
    int32_t id = (int32_t)psp_arg(0) - 1;
    uint32_t dirent = psp_arg(1);
    if (id < 0 || id >= MAX_DIRS || !g_dir[id].used) { psp_ret(0x80020323); return; }

    const char *name = NULL;
    int is_dir = 0;
    uint32_t file_size = 0;
    uint32_t iso_lba = 0;
    int has_iso_lba = 0;

    if (g_dir[id].is_iso_dir) {
        int total = psp_iso_entry_count();
        const psp_iso_entry *found = NULL;
        while (g_dir[id].iso_idx < total) {
            const psp_iso_entry *e = psp_iso_entry_at(g_dir[id].iso_idx++);
            if (e && str_ieq(e->parent, g_dir[id].iso_parent)) {
                found = e;
                break;
            }
        }
        if (!found) {
            psp_ret(0);
            return;
        }
        name = found->name;
        is_dir = found->is_dir;
        file_size = found->size;
        iso_lba = found->lba;
        has_iso_lba = 1;
    } else {
#ifdef _WIN32
    if (g_dir[id].done) { psp_ret(0); return; }
    if (g_dir[id].first) {
        g_dir[id].first = 0;
        name = g_dir[id].data.name;
        is_dir = (g_dir[id].data.attrib & _A_SUBDIR) ? 1 : 0;
        file_size = (uint32_t)g_dir[id].data.size;
    } else if (_findnext(g_dir[id].handle, &g_dir[id].data) == 0) {
        name = g_dir[id].data.name;
        is_dir = (g_dir[id].data.attrib & _A_SUBDIR) ? 1 : 0;
        file_size = (uint32_t)g_dir[id].data.size;
    } else {
        g_dir[id].done = 1;
        psp_ret(0);
        return;
    }

    /* Skip "." and ".." */
    while (name && (!strcmp(name, ".") || !strcmp(name, ".."))) {
        if (_findnext(g_dir[id].handle, &g_dir[id].data) == 0) {
            name = g_dir[id].data.name;
            is_dir = (g_dir[id].data.attrib & _A_SUBDIR) ? 1 : 0;
            file_size = (uint32_t)g_dir[id].data.size;
        } else {
            g_dir[id].done = 1;
            psp_ret(0);
            return;
        }
    }
#else
    struct dirent *de = readdir(g_dir[id].dir);
    if (!de) { psp_ret(0); return; }
    name = de->d_name;
#endif
    }

    /* Zero the entire 88-byte SceIoStat */
    for (int i = 0; i < 88; i++) psp_write8(dirent + (uint32_t)i, 0);

    /* Use real ISO9660 LBA when mounted, else fallback table for --disc-root */
    uint32_t lba = has_iso_lba ? iso_lba : 0;
    if (!has_iso_lba) {
        for (int k = 0; s_disc_files[k].name; k++) {
            if (!_stricmp(name, s_disc_files[k].name)) {
                lba = s_disc_files[k].lba;
                if (s_disc_files[k].size) file_size = s_disc_files[k].size;
                break;
            }
        }
    }

    /* PSP FIO file mode: directory = 0x1000 | 0x1FF (FIO_S_IFDIR), regular file = 0x2000 | 0x1FF (FIO_S_IFREG) */
    uint32_t mode = is_dir ? (0x1000 | 0x1FF) : (0x2000 | 0x1FF);
    psp_write32(dirent + 0, mode);               /* st_mode */
    psp_write32(dirent + 4, 0);                  /* st_attr */
    psp_write32(dirent + 8, file_size);          /* st_size low 32 bits */
    psp_write32(dirent + 12, 0);                 /* st_size high 32 bits */
    psp_write32(dirent + 64, lba);               /* st_private[0] = starting LBA on UMD disc! */

    /* d_name starts at offset 88 in Sony PSP SDK */
    uint32_t at = dirent + 88;
    for (uint32_t i = 0; i < 255 && name[i]; i++) psp_write8(at + i, (uint8_t)name[i]);
    psp_write8(at + (uint32_t)strlen(name), 0);

    if (io_trace_enabled()) {
        fprintf(stderr, "io: dread \"%s\" -> lba=%u size=%u is_dir=%d mode=0x%X\n",
                name, lba, file_size, is_dir, mode);
    }

    psp_ret(1);                       /* more entries may follow */
}

static void hle_Dclose(void) {
    int32_t id = (int32_t)psp_arg(0) - 1;
    if (id < 0 || id >= MAX_DIRS || !g_dir[id].used) { psp_ret(0x80020323); return; }
    if (!g_dir[id].is_iso_dir) {
#ifdef _WIN32
        if (g_dir[id].handle != -1) _findclose(g_dir[id].handle);
#else
        if (g_dir[id].dir) closedir(g_dir[id].dir);
#endif
    }
    g_dir[id].used = 0;
    g_dir[id].is_iso_dir = 0;
    psp_ret(0);
}

static void hle_WaitAsync(void) {
    io_file *h = fd_arg();
    uint32_t res_ptr = psp_arg(1);
    if (res_ptr && h) {
        psp_write32(res_ptr, (uint32_t)(h->last_async_result & 0xFFFFFFFF));
        psp_write32(res_ptr + 4, (uint32_t)((h->last_async_result >> 32) & 0xFFFFFFFF));
    }
    psp_ret(0);
}

static void hle_Devctl(void) {
    uint32_t cmd     = psp_arg(1);
    uint32_t indata  = psp_arg(2);
    int32_t  inlen   = (int32_t)psp_arg(3);
    uint32_t outdata = psp_arg(4);
    int32_t  outlen  = (int32_t)psp_arg(5);

    switch (cmd) {
    case 0x02025806u: /* mscmhc0: Memory Stick inserted status (1 = inserted) */
    case 0x02425823u: /* fatms0:  Memory Stick ready status */
        if (outdata && outlen >= 4) {
            psp_write32(outdata, 1u);
        }
        break;
    case 0x02425818u: /* ms0:/fatms0: free space info */
        if (indata && inlen >= 4) {
            uint32_t info = psp_read32(indata);
            if (info) {
                psp_write32(info + 0,  32768u); /* maxClusters */
                psp_write32(info + 4,  16384u); /* freeClusters */
                psp_write32(info + 8,  16384u); /* maxSectors */
                psp_write32(info + 12, 512u);   /* sectorSize */
                psp_write32(info + 16, 64u);    /* sectorCount */
            }
        }
        break;
    default:
        break;
    }
    psp_ret(0);
}

static void hle_Ioctl(void) {
    psp_ret(0);
}

void psp_io_register(void) {
    psp_hle_register(0x109F50BC, "IoFileMgrForUser", "sceIoOpen",         hle_Open);
    psp_hle_register(0x89AA9906, "IoFileMgrForUser", "sceIoOpenAsync",    hle_Open);
    psp_hle_register(0x810C4BC3, "IoFileMgrForUser", "sceIoClose",        hle_Close);
    psp_hle_register(0xA174F633, "IoFileMgrForUser", "sceIoCloseAsync",   hle_Close);
    psp_hle_register(0x6A638D83, "IoFileMgrForUser", "sceIoRead",         hle_Read);
    psp_hle_register(0xA0B5A7C2, "IoFileMgrForUser", "sceIoReadAsync",    hle_ReadAsync);
    psp_hle_register(0x42EC03AC, "IoFileMgrForUser", "sceIoWrite",        hle_Write);
    psp_hle_register(0x27EB27B8, "IoFileMgrForUser", "sceIoLseek",        hle_Lseek);
    psp_hle_register(0x71B19E77, "IoFileMgrForUser", "sceIoLseekAsync",   hle_LseekAsync);
    psp_hle_register(0x35DBD746, "IoFileMgrForUser", "sceIoWaitAsyncCB",  hle_WaitAsync);
    psp_hle_register(0xE23EEC33, "IoFileMgrForUser", "sceIoWaitAsync",    hle_WaitAsync);
    psp_hle_register(0x3251EA56, "IoFileMgrForUser", "sceIoPollAsync",    hle_WaitAsync);
    psp_hle_register(0x54F5FB11, "IoFileMgrForUser", "sceIoDevctl",       hle_Devctl);
    psp_hle_register(0x63632449, "IoFileMgrForUser", "sceIoIoctl",        hle_Ioctl);
    psp_hle_register(0x779103A0, "IoFileMgrForUser", "sceIoRename",       hle_Rename);
    psp_hle_register(0xB29DDF9C, "IoFileMgrForUser", "sceIoDopen",        hle_Dopen);
    psp_hle_register(0xE3EB004C, "IoFileMgrForUser", "sceIoDread",        hle_Dread);
    psp_hle_register(0xEB092469, "IoFileMgrForUser", "sceIoDclose",       hle_Dclose);
}
