/* psprecomp — sceUtilitySavedata HLE (headless / fixed-slot backend). */

#include "psprecomp/hle.h"
#include "psprecomp/overlay.h"
#include "savedata_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

/* SceUtilitySavedataMode */
enum {
    SAVEDATA_MODE_AUTOLOAD         = 0,
    SAVEDATA_MODE_AUTOSAVE         = 1,
    SAVEDATA_MODE_LOAD             = 2,
    SAVEDATA_MODE_SAVE             = 3,
    SAVEDATA_MODE_LISTLOAD         = 4,
    SAVEDATA_MODE_LISTSAVE         = 5,
    SAVEDATA_MODE_LISTDELETE       = 6,
    SAVEDATA_MODE_DELETE           = 7,
    SAVEDATA_MODE_SIZES            = 8,
    SAVEDATA_MODE_AUTODELETE       = 9,
    SAVEDATA_MODE_SINGLEDELETE     = 10,
    SAVEDATA_MODE_LIST             = 11,
    SAVEDATA_MODE_FILES            = 12,
    SAVEDATA_MODE_MAKEDATASECURE   = 13,
    SAVEDATA_MODE_MAKEDATA         = 14,
    SAVEDATA_MODE_READDATASECURE   = 15,
    SAVEDATA_MODE_READDATA         = 16,
    SAVEDATA_MODE_WRITEDATASECURE  = 17,
    SAVEDATA_MODE_WRITEDATA        = 18,
    SAVEDATA_MODE_ERASESECURE      = 19,
    SAVEDATA_MODE_ERASE            = 20,
    SAVEDATA_MODE_DELETEDATA       = 21,
    SAVEDATA_MODE_GETSIZE          = 22
};

/* PSP utility dialog states */
enum {
    DIALOG_NONE    = 0,
    DIALOG_INIT    = 1,
    DIALOG_VISIBLE = 2,
    DIALOG_QUIT    = 3
};

/* SceUtilitySavedataParam field offsets (32-bit MIPS ABI) */
#define OFF_BASE_RESULT     28
#define OFF_MODE            48
#define OFF_GAME_NAME       60
#define OFF_SAVE_NAME       76
#define OFF_SAVE_NAME_LIST  96
#define OFF_FILE_NAME       100
#define OFF_DATA_BUF        116
#define OFF_DATA_BUF_SIZE   120
#define OFF_DATA_SIZE       124
#define OFF_SFO_TITLE       128
#define OFF_SFO_SD_TITLE    256
#define OFF_SFO_DETAIL      384
#define OFF_SFO_PARENTAL    1408
#define OFF_ICON0_BUF       1412
#define OFF_ICON0_SIZE      1420
#define OFF_PIC1_BUF        1444
#define OFF_PIC1_SIZE       1452
#define OFF_MS_FREE         1488
#define OFF_UTILITY_DATA    1496
#define OFF_KEY             1500
#define OFF_SECURE_VERSION  1516
#define OFF_ID_LIST         1524
#define OFF_FILE_LIST       1528
#define OFF_SIZE_INFO       1532

#define ERR_LOAD_NO_DATA    0x80110307u
#define ERR_LOAD_ACCESS     0x80110308u
#define ERR_RW_NO_DATA      0x80110327u
#define ERR_SAVE_ACCESS     0x80110388u
#define ERR_DELETE_NO_DATA  0x801103C7u

typedef struct {
    int      active;
    uint32_t param;
    int32_t  mode;
    char     game_name[16];
    char     file_name[16];
} sd_pending_req;

static int g_savedata_status = DIALOG_NONE;
static char g_default_slot[20] = "";
static sd_pending_req g_sd_pending;

void psp_savedata_set_default_slot(const char *slot) {
    if (!slot || slot[0] == '\0') {
        g_default_slot[0] = '\0';
        return;
    }
    snprintf(g_default_slot, sizeof(g_default_slot), "%s", slot);
}

const char *psp_savedata_get_default_slot(void) {
    if (g_default_slot[0] != '\0') return g_default_slot;
    const char *env_slot = getenv("SRWZ2_SAVE_SLOT");
    if (env_slot && env_slot[0] != '\0') return env_slot;
    return "S001";
}

static void read_guest_str(uint32_t addr, char *dst, size_t cap) {
    if (!addr || !cap) {
        if (cap) dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < cap; i++) {
        uint8_t c = psp_read8(addr + (uint32_t)i);
        dst[i] = (char)c;
        if (c == '\0') return;
    }
    dst[i] = '\0';
}

static void write_guest_str(uint32_t addr, const char *src, size_t cap) {
    if (!addr || !cap) return;
    size_t len = src ? strlen(src) : 0;
    if (len >= cap) len = cap - 1;
    for (size_t i = 0; i < len; i++) {
        psp_write8(addr + (uint32_t)i, (uint8_t)src[i]);
    }
    for (size_t i = len; i < cap; i++) {
        psp_write8(addr + (uint32_t)i, 0);
    }
}

static void ensure_dir_recursive(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
#ifdef _WIN32
            CreateDirectoryA(tmp, NULL);
#else
            mkdir(tmp, 0755);
#endif
            *p = saved;
        }
    }
#ifdef _WIN32
    CreateDirectoryA(tmp, NULL);
#else
    mkdir(tmp, 0755);
#endif
}

static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static void build_save_dir(char *out, size_t cap, const char *game_name,
                           const char *save_name) {
    const char *sd_root = psp_io_get_savedata_root();
    snprintf(out, cap, "%s/PSP/SAVEDATA/%s%s", sd_root, game_name, save_name);
}

static void resolve_save_name(uint32_t param, const char *game_name,
                              const char *file_name, int is_load,
                              char *save_name, size_t cap) {
    if (save_name[0] != '\0' && strcmp(save_name, "<>") != 0) {
        return;
    }
    if (g_default_slot[0] != '\0') {
        snprintf(save_name, cap, "%s", g_default_slot);
        return;
    }
    const char *env_slot = getenv("SRWZ2_SAVE_SLOT");
    if (env_slot && env_slot[0] != '\0') {
        snprintf(save_name, cap, "%s", env_slot);
        return;
    }

    uint32_t list_ptr = psp_read32(param + OFF_SAVE_NAME_LIST);
    if (list_ptr) {
        char first_valid[20] = {0};
        for (int i = 0; i < 64; i++) {
            char cand[20];
            read_guest_str(list_ptr + (uint32_t)(i * 20), cand, sizeof(cand));
            if (cand[0] == '\0') break;
            if (strcmp(cand, "<>") == 0) continue;
            if (first_valid[0] == '\0') {
                snprintf(first_valid, sizeof(first_valid), "%s", cand);
            }
            if (is_load) {
                char probe[512];
                char dir[512];
                build_save_dir(dir, sizeof(dir), game_name, cand);
                snprintf(probe, sizeof(probe), "%s/%s", dir,
                         file_name[0] ? file_name : "STAGE.BIN");
                if (file_exists(probe)) {
                    snprintf(save_name, cap, "%s", cand);
                    return;
                }
            } else {
                snprintf(save_name, cap, "%s", cand);
                return;
            }
        }
        if (first_valid[0] != '\0') {
            snprintf(save_name, cap, "%s", first_valid);
            return;
        }
    }

    snprintf(save_name, cap, "S001");
}

static uint32_t do_load_file(uint32_t param, const char *dir,
                             const char *file_name, int mode) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir,
             file_name[0] ? file_name : "STAGE.BIN");

    FILE *f = fopen(path, "rb");
    if (!f) {
        return (mode == SAVEDATA_MODE_READDATA ||
                mode == SAVEDATA_MODE_READDATASECURE)
                   ? ERR_RW_NO_DATA
                   : ERR_LOAD_NO_DATA;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 0) {
        fclose(f);
        return ERR_LOAD_ACCESS;
    }

    const char *fname = file_name[0] ? file_name : "STAGE.BIN";
    uint32_t data_buf = psp_read32(param + OFF_DATA_BUF);
    uint32_t buf_size = psp_read32(param + OFF_DATA_BUF_SIZE);
    size_t raw_size = (size_t)fsize;

    uint8_t *tmp = (uint8_t *)malloc(raw_size > 0 ? raw_size : 1);
    if (!tmp) {
        fclose(f);
        return ERR_LOAD_ACCESS;
    }
    size_t got = fread(tmp, 1, raw_size, f);
    fclose(f);

    uint32_t param_size = psp_read32(param + 0);
    uint32_t sec_ver = (param_size >= 1520) ? psp_read32(param + OFF_SECURE_VERSION) : 0;
    uint8_t key[16] = {0};
    if (param_size >= 1516) {
        for (int i = 0; i < 16; i++) key[i] = psp_read8(param + OFF_KEY + (uint32_t)i);
    }

    char sfo_path[512];
    snprintf(sfo_path, sizeof(sfo_path), "%s/PARAM.SFO", dir);
    int sfo_mode = psp_sd_determine_mode(param_size, sec_ver, key);
    uint8_t expected_hash[16];
    int has_sfo_hash = (psp_sfo_read_crypto_info(sfo_path, fname, &sfo_mode,
                                                 expected_hash) == 0);

    size_t out_len = got;
    int decrypted = 0;
    size_t aligned_buf = (buf_size > 0) ? (((size_t)buf_size + 15u) & ~15u) : 0;
    int size_looks_encrypted = (buf_size > 0 &&
                                (got == (size_t)buf_size + 16u ||
                                 got == aligned_buf + 16u));
    if (got > 16 && (has_sfo_hash || size_looks_encrypted)) {
        size_t dec_len = 0;
        if (has_sfo_hash &&
            psp_sd_decrypt_buffer(sfo_mode, tmp, got, key, expected_hash,
                                  &dec_len) == 0) {
            out_len = dec_len;
            decrypted = 1;
        } else if (size_looks_encrypted &&
                   psp_sd_decrypt_buffer(sfo_mode, tmp, got, key, NULL,
                                         &dec_len) == 0) {
            out_len = dec_len;
            decrypted = 1;
        }
    }
    if (decrypted) {
        printf("[SAVEDATA] Decrypted %s (mode=%d, raw=%zu -> plain=%zu)\n",
               fname, sfo_mode, got, out_len);
    }

    uint32_t to_copy = (uint32_t)out_len;
    if (buf_size > 0 && to_copy > buf_size) {
        to_copy = buf_size;
    }
    if (data_buf && to_copy > 0) {
        for (uint32_t i = 0; i < to_copy; i++) {
            psp_write8(data_buf + i, tmp[i]);
        }
    }
    free(tmp);
    psp_write32(param + OFF_DATA_SIZE, to_copy);
    return 0;
}

static void write_optional_asset(const char *dir, const char *name,
                                 uint32_t buf_addr, uint32_t size) {
    if (!buf_addr || size == 0 || size > 4 * 1024 * 1024) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint8_t *tmp = (uint8_t *)malloc(size);
    if (tmp) {
        for (uint32_t i = 0; i < size; i++) {
            tmp[i] = psp_read8(buf_addr + i);
        }
        fwrite(tmp, 1, size, f);
        free(tmp);
    }
    fclose(f);
}

static uint32_t do_save_file(uint32_t param, const char *dir,
                             const char *dir_name, const char *file_name,
                             int mode) {
    ensure_dir_recursive(dir);

    const char *fname = file_name[0] ? file_name : "STAGE.BIN";
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, fname);

    uint32_t data_buf = psp_read32(param + OFF_DATA_BUF);
    uint32_t data_size = psp_read32(param + OFF_DATA_SIZE);
    uint8_t file_hash[16] = {0};
    uint32_t param_size = psp_read32(param + 0);
    uint32_t sec_ver = (param_size >= 1520) ? psp_read32(param + OFF_SECURE_VERSION) : 0;
    uint8_t key[16] = {0};
    if (param_size >= 1516) {
        for (int i = 0; i < 16; i++) key[i] = psp_read8(param + OFF_KEY + (uint32_t)i);
    }
    int crypt_mode = psp_sd_determine_mode(param_size, sec_ver, key);
    int use_encrypt = (mode != SAVEDATA_MODE_MAKEDATA &&
                       mode != SAVEDATA_MODE_WRITEDATA);

    if (data_buf && data_size > 0) {
        uint8_t *plain = (uint8_t *)malloc(data_size);
        if (!plain) return ERR_SAVE_ACCESS;
        for (uint32_t i = 0; i < data_size; i++) {
            plain[i] = psp_read8(data_buf + i);
        }

        uint8_t *write_ptr = plain;
        size_t write_len = data_size;
        uint8_t *enc_buf = NULL;
        if (use_encrypt &&
            psp_sd_encrypt_buffer(crypt_mode, plain, data_size, key,
                                  &enc_buf, &write_len, file_hash) == 0) {
            write_ptr = enc_buf;
            printf("[SAVEDATA] Encrypted %s (mode=%d, plain=%u -> enc=%zu)\n",
                   fname, crypt_mode, data_size, write_len);
        }

        FILE *f = fopen(path, "wb");
        if (!f) {
            free(enc_buf);
            free(plain);
            return ERR_SAVE_ACCESS;
        }
        size_t written = fwrite(write_ptr, 1, write_len, f);
        fclose(f);
        free(enc_buf);
        free(plain);
        if (written != write_len) return ERR_SAVE_ACCESS;
    }

    if (use_encrypt) {
        char sfo_path[512];
        char title[128], sd_title[128], detail[1024];
        read_guest_str(param + OFF_SFO_TITLE, title, sizeof(title));
        read_guest_str(param + OFF_SFO_SD_TITLE, sd_title, sizeof(sd_title));
        read_guest_str(param + OFF_SFO_DETAIL, detail, sizeof(detail));
        uint8_t parental = psp_read8(param + OFF_SFO_PARENTAL);
        snprintf(sfo_path, sizeof(sfo_path), "%s/PARAM.SFO", dir);
        psp_sfo_write_or_update(sfo_path, dir_name, title, sd_title, detail,
                                parental, fname, file_hash, crypt_mode);
    }

    write_optional_asset(dir, "ICON0.PNG", psp_read32(param + OFF_ICON0_BUF),
                         psp_read32(param + OFF_ICON0_SIZE));
    write_optional_asset(dir, "PIC1.PNG", psp_read32(param + OFF_PIC1_BUF),
                         psp_read32(param + OFF_PIC1_SIZE));
    return 0;
}

static void write_psp_datetime(uint32_t addr, const FILETIME *ft) {
#ifdef _WIN32
    SYSTEMTIME st;
    FILETIME lft;
    if (ft && FileTimeToLocalFileTime(ft, &lft) &&
        FileTimeToSystemTime(&lft, &st)) {
        psp_write16(addr + 0, (uint16_t)st.wYear);
        psp_write16(addr + 2, (uint16_t)st.wMonth);
        psp_write16(addr + 4, (uint16_t)st.wDay);
        psp_write16(addr + 6, (uint16_t)st.wHour);
        psp_write16(addr + 8, (uint16_t)st.wMinute);
        psp_write16(addr + 10, (uint16_t)st.wSecond);
        psp_write32(addr + 12, (uint32_t)st.wMilliseconds * 1000u);
        return;
    }
#endif
    psp_write16(addr + 0, 2026);
    psp_write16(addr + 2, 1);
    psp_write16(addr + 4, 1);
    psp_write16(addr + 6, 0);
    psp_write16(addr + 8, 0);
    psp_write16(addr + 10, 0);
    psp_write32(addr + 12, 0);
}

static int wildcard_match(const char *pat, const char *str) {
    if (!pat || pat[0] == '\0' || strcmp(pat, "<>") == 0) return 1;
    while (*pat && *str) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (*pat == '\0') return 1;
            while (*str) {
                if (wildcard_match(pat, str)) return 1;
                str++;
            }
            return 0;
        }
        if (*pat != '?' && *pat != *str) return 0;
        pat++;
        str++;
    }
    while (*pat == '*') pat++;
    return *pat == '\0' && *str == '\0';
}

static uint32_t do_list_saves(uint32_t param, const char *game_name,
                              const char *save_filter) {
    uint32_t id_list = psp_read32(param + OFF_ID_LIST);
    if (!id_list) return 0;

    uint32_t max_count = psp_read32(id_list + 0);
    uint32_t entries = psp_read32(id_list + 8);
    uint32_t count = 0;

#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/PSP/SAVEDATA/%s*",
             psp_io_get_savedata_root(), game_name);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    size_t g_len = strlen(game_name);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (strcmp(fd.cFileName, ".") == 0 ||
                strcmp(fd.cFileName, "..") == 0)
                continue;
            if (strncmp(fd.cFileName, game_name, g_len) != 0) continue;
            const char *sname = fd.cFileName + g_len;
            if (sname[0] == '\0') continue;
            if (!wildcard_match(save_filter, sname)) continue;

            if (entries && count < max_count) {
                uint32_t ent = entries + count * 72u;
                psp_write32(ent + 0, 0x11FFu);
                write_psp_datetime(ent + 4, &fd.ftCreationTime);
                write_psp_datetime(ent + 20, &fd.ftLastAccessTime);
                write_psp_datetime(ent + 36, &fd.ftLastWriteTime);
                write_guest_str(ent + 52, sname, 20);
            }
            count++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#endif

    psp_write32(id_list + 4, count);
    printf("[SAVEDATA] LIST filter='%s' -> found %u entries (max=%u)\n",
           save_filter, count, max_count);
    return 0;
}

static int is_system_save_file(const char *name) {
    return strcmp(name, "PARAM.SFO") == 0 ||
           strcmp(name, "ICON0.PNG") == 0 ||
           strcmp(name, "ICON1.PMF") == 0 ||
           strcmp(name, "PIC1.PNG") == 0 ||
           strcmp(name, "SND0.AT3") == 0;
}

static uint32_t do_list_files(uint32_t param, const char *dir) {
    uint32_t flist = psp_read32(param + OFF_FILE_LIST);
    if (!flist) return 0;

    uint32_t max_sec = psp_read32(flist + 0);
    uint32_t max_nor = psp_read32(flist + 4);
    uint32_t max_sys = psp_read32(flist + 8);
    uint32_t ent_sec = psp_read32(flist + 24);
    uint32_t ent_nor = psp_read32(flist + 28);
    uint32_t ent_sys = psp_read32(flist + 32);

    uint32_t n_sec = 0, n_nor = 0, n_sys = 0;

#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            uint32_t target_ent = 0;
            uint64_t fsize = ((uint64_t)fd.nFileSizeHigh << 32) |
                             (uint64_t)fd.nFileSizeLow;
            if (is_system_save_file(fd.cFileName)) {
                if (ent_sys && n_sys < max_sys) target_ent = ent_sys + n_sys * 80u;
                n_sys++;
            } else if (ent_sec) {
                if (n_sec < max_sec) target_ent = ent_sec + n_sec * 80u;
                n_sec++;
            } else {
                if (ent_nor && n_nor < max_nor) target_ent = ent_nor + n_nor * 80u;
                n_nor++;
            }
            if (target_ent) {
                psp_write32(target_ent + 0, 0x21FFu);
                psp_write32(target_ent + 4, 0u);
                psp_write32(target_ent + 8, (uint32_t)fsize);
                psp_write32(target_ent + 12, (uint32_t)(fsize >> 32));
                write_psp_datetime(target_ent + 16, &fd.ftCreationTime);
                write_psp_datetime(target_ent + 32, &fd.ftLastAccessTime);
                write_psp_datetime(target_ent + 48, &fd.ftLastWriteTime);
                write_guest_str(target_ent + 64, fd.cFileName, 16);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#endif

    psp_write32(flist + 12, n_sec);
    psp_write32(flist + 16, n_nor);
    psp_write32(flist + 20, n_sys);
    return (n_sec + n_nor + n_sys) > 0 ? 0u : ERR_LOAD_NO_DATA;
}

static void fill_size_info(uint32_t param) {
    uint32_t ms_free = psp_read32(param + OFF_MS_FREE);
    if (ms_free) {
        psp_write32(ms_free + 0, 32768u);
        psp_write32(ms_free + 4, 16384u);
        psp_write32(ms_free + 8, 524288u);
        write_guest_str(ms_free + 12, "512 MB", 8);
    }
    uint32_t util_data = psp_read32(param + OFF_UTILITY_DATA);
    if (util_data) {
        psp_write32(util_data + 0, 16u);
        psp_write32(util_data + 4, 512u);
        write_guest_str(util_data + 8, "512 KB", 8);
        psp_write32(util_data + 16, 512u);
        write_guest_str(util_data + 20, "512 KB", 8);
    }
    uint32_t size_info = psp_read32(param + OFF_SIZE_INFO);
    if (size_info) {
        uint32_t data_size = psp_read32(param + OFF_DATA_SIZE);
        psp_write32(size_info + 0, 1u);
        psp_write32(size_info + 4, 0u);
        psp_write32(size_info + 8, 0u);
        psp_write32(size_info + 12, 0u);
        psp_write32(size_info + 16, data_size);
        psp_write32(size_info + 20, data_size);
    }
}

static uint32_t do_delete_dir(const char *dir) {
#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return ERR_DELETE_NO_DATA;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char fp[512];
        snprintf(fp, sizeof(fp), "%s/%s", dir, fd.cFileName);
        DeleteFileA(fp);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    RemoveDirectoryA(dir);
    return 0;
#else
    (void)dir;
    return 0;
#endif
}

static void hle_UtilitySavedataInitStart(void) {
    uint32_t param = psp_arg(0);
    if (!param) {
        g_savedata_status = DIALOG_QUIT;
        psp_ret(0);
        return;
    }

    int32_t mode = (int32_t)psp_read32(param + OFF_MODE);
    char game_name[16];
    char save_name[24];
    char file_name[16];
    read_guest_str(param + OFF_GAME_NAME, game_name, sizeof(game_name));
    read_guest_str(param + OFF_SAVE_NAME, save_name, sizeof(save_name));
    read_guest_str(param + OFF_FILE_NAME, file_name, sizeof(file_name));

    /* Interactive slot-selection modes: open Overlay UI and wait in DIALOG_VISIBLE */
    if (mode == SAVEDATA_MODE_LISTLOAD ||
        mode == SAVEDATA_MODE_LISTSAVE ||
        mode == SAVEDATA_MODE_LISTDELETE) {
        char suggested[24];
        snprintf(suggested, sizeof(suggested), "%s", save_name);
        resolve_save_name(param, game_name, file_name,
                          mode != SAVEDATA_MODE_LISTSAVE,
                          suggested, sizeof(suggested));
        if (psp_overlay_sd_begin(mode, game_name, suggested, file_name)) {
            g_sd_pending.active = 1;
            g_sd_pending.param = param;
            g_sd_pending.mode = mode;
            snprintf(g_sd_pending.game_name, sizeof(g_sd_pending.game_name),
                     "%s", game_name);
            snprintf(g_sd_pending.file_name, sizeof(g_sd_pending.file_name),
                     "%s", file_name);
            g_savedata_status = DIALOG_VISIBLE;
            printf("[SAVEDATA] mode=%d game=%s waiting for Overlay UI...\n",
                   mode, game_name);
            psp_ret(0);
            return;
        }
    }

    uint32_t result = 0;
    char dir[512];

    switch (mode) {
    case SAVEDATA_MODE_AUTOLOAD:
    case SAVEDATA_MODE_LOAD:
    case SAVEDATA_MODE_LISTLOAD:
    case SAVEDATA_MODE_READDATASECURE:
    case SAVEDATA_MODE_READDATA:
        resolve_save_name(param, game_name, file_name, 1, save_name,
                          sizeof(save_name));
        write_guest_str(param + OFF_SAVE_NAME, save_name, 20);
        build_save_dir(dir, sizeof(dir), game_name, save_name);
        result = do_load_file(param, dir, file_name, mode);
        break;

    case SAVEDATA_MODE_AUTOSAVE:
    case SAVEDATA_MODE_SAVE:
    case SAVEDATA_MODE_LISTSAVE:
    case SAVEDATA_MODE_MAKEDATASECURE:
    case SAVEDATA_MODE_MAKEDATA:
    case SAVEDATA_MODE_WRITEDATASECURE:
    case SAVEDATA_MODE_WRITEDATA:
        resolve_save_name(param, game_name, file_name, 0, save_name,
                          sizeof(save_name));
        write_guest_str(param + OFF_SAVE_NAME, save_name, 20);
        build_save_dir(dir, sizeof(dir), game_name, save_name);
        {
            char dir_name[48];
            snprintf(dir_name, sizeof(dir_name), "%s%s", game_name, save_name);
            result = do_save_file(param, dir, dir_name, file_name, mode);
        }
        break;

    case SAVEDATA_MODE_LIST:
        result = do_list_saves(param, game_name, save_name);
        break;

    case SAVEDATA_MODE_FILES:
        build_save_dir(dir, sizeof(dir), game_name, save_name);
        result = do_list_files(param, dir);
        break;

    case SAVEDATA_MODE_SIZES:
    case SAVEDATA_MODE_GETSIZE:
        fill_size_info(param);
        result = 0;
        break;

    default:
        result = 0;
        break;
    }

    psp_write32(param + OFF_BASE_RESULT, result);
    printf("[SAVEDATA] mode=%d game=%s save=%s file=%s dataSize=%u -> result=0x%08X\n",
           mode, game_name, save_name, file_name,
           psp_read32(param + OFF_DATA_SIZE), result);

    g_savedata_status = DIALOG_QUIT;
    psp_ret(0);
}

static void hle_UtilitySavedataGetStatus(void) {
    psp_ret((uint32_t)g_savedata_status);
}

static void hle_UtilitySavedataShutdownStart(void) {
    g_sd_pending.active = 0;
    psp_overlay_sd_end();
    g_savedata_status = DIALOG_NONE;
    psp_ret(0);
}

static void hle_UtilitySavedataUpdate(void) {
    if (g_savedata_status == DIALOG_VISIBLE && g_sd_pending.active) {
        char chosen[24] = {0};
        int st = psp_overlay_sd_poll(chosen, sizeof(chosen));
        if (st == PSP_SD_DIALOG_PENDING) {
            psp_ret(0);
            return;
        }

        uint32_t param = g_sd_pending.param;
        uint32_t result = 1; /* PSP_UTILITY_DIALOG_RESULT_CANCEL */
        if (st == PSP_SD_DIALOG_CONFIRMED) {
            char dir[512];
            write_guest_str(param + OFF_SAVE_NAME, chosen, 20);
            build_save_dir(dir, sizeof(dir), g_sd_pending.game_name, chosen);
            if (g_sd_pending.mode == SAVEDATA_MODE_LISTLOAD) {
                result = do_load_file(param, dir, g_sd_pending.file_name,
                                      g_sd_pending.mode);
            } else if (g_sd_pending.mode == SAVEDATA_MODE_LISTSAVE) {
                char dir_name[48];
                snprintf(dir_name, sizeof(dir_name), "%s%s",
                         g_sd_pending.game_name, chosen);
                result = do_save_file(param, dir, dir_name,
                                      g_sd_pending.file_name,
                                      g_sd_pending.mode);
            } else if (g_sd_pending.mode == SAVEDATA_MODE_LISTDELETE) {
                result = do_delete_dir(dir);
            }
            printf("[SAVEDATA] UI Confirmed mode=%d slot=%s -> result=0x%08X\n",
                   g_sd_pending.mode, chosen, result);
        } else {
            printf("[SAVEDATA] UI Cancelled mode=%d -> result=1\n",
                   g_sd_pending.mode);
        }

        psp_write32(param + OFF_BASE_RESULT, result);
        g_sd_pending.active = 0;
        psp_overlay_sd_end();
        g_savedata_status = DIALOG_QUIT;
        psp_ret(0);
        return;
    }

    if (g_savedata_status == DIALOG_INIT || g_savedata_status == DIALOG_VISIBLE) {
        g_savedata_status = DIALOG_QUIT;
    }
    psp_ret(0);
}

void psp_savedata_reset(void) {
    g_sd_pending.active = 0;
    psp_overlay_sd_end();
    g_savedata_status = DIALOG_NONE;
}

void psp_savedata_register(void) {
    psp_hle_register(0x50C4CD57, "sceUtility", "sceUtilitySavedataInitStart",
                     hle_UtilitySavedataInitStart);
    psp_hle_register(0x8874DBE0, "sceUtility", "sceUtilitySavedataGetStatus",
                     hle_UtilitySavedataGetStatus);
    psp_hle_register(0x9790B33C, "sceUtility", "sceUtilitySavedataShutdownStart",
                     hle_UtilitySavedataShutdownStart);
    psp_hle_register(0xD4B95FFB, "sceUtility", "sceUtilitySavedataUpdate",
                     hle_UtilitySavedataUpdate);
}
