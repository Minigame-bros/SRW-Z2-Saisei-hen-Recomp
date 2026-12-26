#include "iso_setup.h"
#include "psprecomp/config.h"
#include "psprecomp/hle.h"
#include "psprecomp/iso_fs.h"
#include "crypto/sha1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <commdlg.h>
#  include <shellapi.h>
#endif

/* Verified (ISO EBOOT ~PSP, Decrypted ELF) pairs compatible with srwz2_pc.exe. */
typedef struct {
    const char *label;
    const char *iso_eboot_sha1;
    const char *elf_sha1;
} srwz2_known_version;

static const srwz2_known_version k_known_versions[] = {
    {
        "English v0.8",
        "61EFFFDECFDBB25EB53F8E5CAF25D3F3118341E1",
        "206903D2ECAF847F686877B5D4ABE229B9DCA307"
    },
    {
        "Japan Original (ULJS00460)",
        "FA09A0ACA10134886FA625D338239D75871FF1ED",
        "1D42135E2B0C41BE4A0F1139B37F8E6A2CC7E293"
    },
    { NULL, NULL, NULL }
};

static void bytes_to_hex_upper(const uint8_t *in, size_t len, char *out) {
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = hex[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static int find_version_by_iso_sha1(const char *hex) {
    for (int i = 0; k_known_versions[i].label; i++) {
        if (_stricmp(hex, k_known_versions[i].iso_eboot_sha1) == 0 ||
            _stricmp(hex, k_known_versions[i].elf_sha1) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_version_by_elf_sha1(const char *hex) {
    for (int i = 0; k_known_versions[i].label; i++) {
        if (_stricmp(hex, k_known_versions[i].elf_sha1) == 0) {
            return i;
        }
    }
    return -1;
}

static int read_host_file_all(const char *path, uint8_t **out_buf, size_t *out_size) {
    *out_buf = NULL;
    *out_size = 0;
    FILE *f = psp_fopen_utf8(path, "rb");
    if (!f) return -1;
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END);
    int64_t sz = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
#else
    fseeko(f, 0, SEEK_END);
    int64_t sz = (int64_t)ftello(f);
    fseeko(f, 0, SEEK_SET);
#endif
    if (sz <= 52 || sz > 64 * 1024 * 1024) {
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out_buf = buf;
    *out_size = (size_t)sz;
    return 0;
}

void srwz2_iso_result_free(srwz2_iso_result *res) {
    if (!res) return;
    free(res->elf_buf);
    res->elf_buf = NULL;
    res->elf_size = 0;
}

/* Try to auto-locate a decrypted EBOOT ELF next to the ISO or executable. */
static int try_find_nearby_eboot(const char *iso_path, char *out, size_t cap) {
    static const char *const names[] = {
        "ULJS00460_EBOOT.BIN",
        "EBOOT.ELF",
        "eboot.elf",
        NULL
    };
    char dir[512];
    snprintf(dir, sizeof dir, "%s", iso_path ? iso_path : "");
    char *slash = strrchr(dir, '\\');
    char *fslash = strrchr(dir, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    if (slash) {
        *slash = '\0';
        for (int i = 0; names[i]; i++) {
            char cand[600];
            snprintf(cand, sizeof cand, "%s/%s", dir, names[i]);
            FILE *f = psp_fopen_utf8(cand, "rb");
            if (f) {
                uint8_t magic[4] = {0};
                int ok = (fread(magic, 1, 4, f) == 4 && memcmp(magic, "\x7F""ELF", 4) == 0);
                fclose(f);
                if (ok) {
                    snprintf(out, cap, "%s", cand);
                    return 1;
                }
            }
        }
    }
    return 0;
}

int srwz2_validate_iso(const char *iso_path, const char *eboot_path,
                       srwz2_iso_result *out, char *status_msg, size_t status_cap) {
    srwz2_iso_result_free(out);
    memset(out, 0, sizeof *out);

    if (!iso_path || !iso_path[0]) {
        snprintf(status_msg, status_cap, "Please select your SRW Z2 Saisei-hen (.iso) file.");
        return -1;
    }

    if (psp_io_set_disc_iso(iso_path) != 0) {
        snprintf(status_msg, status_cap,
                 "Invalid or unreadable ISO9660 image.\r\nMake sure it is an uncompressed .iso (not .cso).");
        return -1;
    }
    snprintf(out->iso_path, sizeof out->iso_path, "%s", iso_path);

    /* 1. Verify PARAM.SFO */
    uint8_t *sfo = NULL;
    size_t sfo_sz = 0;
    if (psp_iso_read_file("/PSP_GAME/PARAM.SFO", &sfo, &sfo_sz) != 0) {
        snprintf(status_msg, status_cap,
                 "Missing /PSP_GAME/PARAM.SFO inside ISO. Not a valid PSP UMD image.");
        return -1;
    }
    psp_sfo_get_string(sfo, sfo_sz, "DISC_ID", out->disc_id, sizeof out->disc_id);
    psp_sfo_get_string(sfo, sfo_sz, "TITLE", out->title, sizeof out->title);
    free(sfo);

    if (_stricmp(out->disc_id, "ULJS00460") != 0) {
        snprintf(status_msg, status_cap,
                 "Wrong PSP game detected!\r\nExpected DISC_ID: ULJS00460\r\nFound: %s (%s)",
                 out->disc_id[0] ? out->disc_id : "(unknown)",
                 out->title[0] ? out->title : "?");
        return -1;
    }

    /* 2. Inspect EBOOT.BIN inside ISO */
    uint8_t *iso_eboot = NULL;
    size_t iso_eboot_sz = 0;
    if (psp_iso_read_file("/PSP_GAME/SYSDIR/EBOOT.BIN", &iso_eboot, &iso_eboot_sz) != 0 ||
        iso_eboot_sz < 52) {
        free(iso_eboot);
        snprintf(status_msg, status_cap,
                 "ISO verified (ULJS00460), but /PSP_GAME/SYSDIR/EBOOT.BIN is missing.");
        return -1;
    }

    /* Identify ISO version by its own EBOOT.BIN SHA-1 */
    uint8_t iso_digest[SHA1_DIGEST_SIZE];
    char iso_eboot_hex[41];
    sha1(iso_eboot, iso_eboot_sz, iso_digest);
    bytes_to_hex_upper(iso_digest, SHA1_DIGEST_SIZE, iso_eboot_hex);
    int iso_ver = find_version_by_iso_sha1(iso_eboot_hex);

    if (memcmp(iso_eboot, "\x7F""ELF", 4) == 0) {
        out->elf_buf = iso_eboot;
        out->elf_size = iso_eboot_sz;
        out->eboot_from_iso = 1;
    } else {
        free(iso_eboot);
        char resolved_eboot[512] = "";
        if (eboot_path && eboot_path[0]) {
            snprintf(resolved_eboot, sizeof resolved_eboot, "%s", eboot_path);
        } else {
            try_find_nearby_eboot(iso_path, resolved_eboot, sizeof resolved_eboot);
        }

        if (!resolved_eboot[0]) {
            snprintf(status_msg, status_cap,
                     "ISO OK: %s (%s)\r\n"
                     "EBOOT.BIN inside this ISO is encrypted (~PSP).\r\n"
                     "Please also select your decrypted ULJS00460_EBOOT.BIN (ELF).",
                     out->disc_id, out->title[0] ? out->title : "SRW Z2");
            return 1;
        }

        uint8_t *ext_buf = NULL;
        size_t ext_sz = 0;
        if (read_host_file_all(resolved_eboot, &ext_buf, &ext_sz) != 0 ||
            memcmp(ext_buf, "\x7F""ELF", 4) != 0) {
            free(ext_buf);
            snprintf(status_msg, status_cap,
                     "ISO OK: %s\r\n"
                     "Selected EBOOT file is not a valid decrypted ELF (7F 45 4C 46):\r\n%s",
                     out->disc_id, resolved_eboot);
            return 1;
        }
        out->elf_buf = ext_buf;
        out->elf_size = ext_sz;
        out->eboot_from_iso = 0;
        snprintf(out->eboot_path, sizeof out->eboot_path, "%s", resolved_eboot);
    }

    /* 3. SHA-1 Verification (supports both English v0.8 and Japan Original pairs) */
    uint8_t digest[SHA1_DIGEST_SIZE];
    sha1(out->elf_buf, out->elf_size, digest);
    bytes_to_hex_upper(digest, SHA1_DIGEST_SIZE, out->sha1_hex);
    int elf_ver = find_version_by_elf_sha1(out->sha1_hex);
    out->hash_matched = (iso_ver >= 0 && elf_ver == iso_ver);

    if (out->hash_matched) {
        snprintf(status_msg, status_cap,
                 "[OK] Game: %s (%s)\r\n"
                 "[OK] Version: %s Verified\r\n"
                 "[OK] EBOOT ELF: %s\r\n"
                 "[OK] SHA-1: %s\r\n"
                 "Ready to launch!",
                 out->disc_id, out->title[0] ? out->title : "SRW Z2 Saisei-hen",
                 k_known_versions[iso_ver].label,
                 out->eboot_from_iso ? "Loaded directly from ISO" : "External decrypted ELF",
                 out->sha1_hex);
    } else if (iso_ver >= 0 && elf_ver >= 0 && iso_ver != elf_ver) {
        snprintf(status_msg, status_cap,
                 "[WARNING] ISO & EBOOT Version Mismatch!\r\n"
                 "  ISO:   %s\r\n"
                 "  EBOOT: %s\r\n"
                 "Please pair Japan ISO with Japan EBOOT, or English v0.8 ISO with English v0.8 EBOOT.",
                 k_known_versions[iso_ver].label,
                 k_known_versions[elf_ver].label);
    } else {
        snprintf(status_msg, status_cap,
                 "[OK] Game: %s (%s)\r\n"
                 "[WARNING] Unrecognized ISO/EBOOT SHA-1:\r\n"
                 "  ISO EBOOT: %s\r\n"
                 "  ELF:       %s\r\n"
                 "Proceed at your own risk.",
                 out->disc_id, out->title[0] ? out->title : "SRW Z2 Saisei-hen",
                 iso_eboot_hex, out->sha1_hex);
    }
    return 0;
}

#ifdef _WIN32

#define IDC_EDIT_ISO      1001
#define IDC_BTN_ISO       1002
#define IDC_EDIT_EBOOT    1003
#define IDC_BTN_EBOOT     1004
#define IDC_EDIT_STATUS   1005
#define IDC_BTN_START     1006
#define IDC_BTN_CANCEL    1007

typedef struct {
    int               vi;
    srwz2_iso_result *out;
    int               accepted;
    int               ready;
    HWND              hEditIso;
    HWND              hEditEboot;
    HWND              hEditStatus;
    HWND              hBtnStart;
    HFONT             hFont;
    HFONT             hFontBold;
} setup_ui_state;

static void utf8_to_wide(const char *s, wchar_t *w, int wcap) {
    if (!s || !s[0]) { w[0] = L'\0'; return; }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, wcap);
    if (n <= 0) MultiByteToWideChar(CP_ACP, 0, s, -1, w, wcap);
}

static void wide_to_utf8(const wchar_t *w, char *s, int scap) {
    if (!w || !w[0]) { s[0] = '\0'; return; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, scap, NULL, NULL);
}

static void get_edit_utf8(HWND hEdit, char *out, size_t cap) {
    wchar_t wbuf[1024];
    GetWindowTextW(hEdit, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
    wide_to_utf8(wbuf, out, (int)cap);
}

static void set_edit_utf8(HWND hEdit, const char *text) {
    wchar_t wbuf[2048];
    utf8_to_wide(text, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
    SetWindowTextW(hEdit, wbuf);
}

static void refresh_validation(setup_ui_state *st) {
    char iso[512], eboot[512], msg[1024];
    get_edit_utf8(st->hEditIso, iso, sizeof iso);
    get_edit_utf8(st->hEditEboot, eboot, sizeof eboot);

    int rc = srwz2_validate_iso(iso, eboot, st->out, msg, sizeof msg);
    if (rc == 0 && !eboot[0] && st->out->eboot_path[0]) {
        set_edit_utf8(st->hEditEboot, st->out->eboot_path);
    }
    set_edit_utf8(st->hEditStatus, msg);
    st->ready = (rc == 0);
    EnableWindow(st->hBtnStart, st->ready ? TRUE : FALSE);
}

static int browse_file_utf8(HWND owner, const wchar_t *filter, const wchar_t *title,
                            char *out_path, size_t out_cap) {
    wchar_t file_buf[1024] = L"";
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = (DWORD)(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn)) {
        wide_to_utf8(file_buf, out_path, (int)out_cap);
        return 1;
    }
    return 0;
}

static LRESULT CALLBACK SetupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    setup_ui_state *st = (setup_ui_state *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_DROPFILES: {
        HDROP hDrop = (HDROP)wp;
        wchar_t wpath[1024];
        if (DragQueryFileW(hDrop, 0, wpath, (UINT)(sizeof(wpath) / sizeof(wpath[0])))) {
            char path[512];
            wide_to_utf8(wpath, path, sizeof path);
            size_t len = strlen(path);
            if (len >= 4 && _stricmp(path + len - 4, ".iso") == 0) {
                set_edit_utf8(st->hEditIso, path);
            } else {
                set_edit_utf8(st->hEditEboot, path);
            }
            refresh_validation(st);
        }
        DragFinish(hDrop);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDC_BTN_ISO) {
            char picked[512];
            if (browse_file_utf8(hwnd,
                                 L"PSP ISO Images (*.iso)\0*.iso\0All Files (*.*)\0*.*\0",
                                 st->vi ? L"Chọn file ISO Super Robot Wars Z2"
                                        : L"Select SRW Z2 Saisei-hen ISO",
                                 picked, sizeof picked)) {
                set_edit_utf8(st->hEditIso, picked);
                refresh_validation(st);
            }
            return 0;
        }
        if (id == IDC_BTN_EBOOT) {
            char picked[512];
            if (browse_file_utf8(hwnd,
                                 L"Decrypted PSP ELF (*.bin;*.elf)\0*.bin;*.elf\0All Files (*.*)\0*.*\0",
                                 st->vi ? L"Chọn file ULJS00460_EBOOT.BIN (đã giải mã ELF)"
                                        : L"Select Decrypted EBOOT.BIN (ELF)",
                                 picked, sizeof picked)) {
                set_edit_utf8(st->hEditEboot, picked);
                refresh_validation(st);
            }
            return 0;
        }
        if (id == IDC_BTN_START && st->ready) {
            psp_pc_config *cfg = psp_config_get();
            snprintf(cfg->iso_path, sizeof cfg->iso_path, "%s", st->out->iso_path);
            snprintf(cfg->eboot_path, sizeof cfg->eboot_path, "%s",
                     st->out->eboot_from_iso ? "" : st->out->eboot_path);
            psp_config_save(NULL);
            st->accepted = 1;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_BTN_CANCEL) {
            st->accepted = 0;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->accepted = 0;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int srwz2_run_setup_wizard(const char *initial_iso, const char *initial_eboot,
                           int is_vietnamese, srwz2_iso_result *out) {
    setup_ui_state st;
    memset(&st, 0, sizeof st);
    st.vi = is_vietnamese;
    st.out = out;

    HINSTANCE hInst = GetModuleHandleW(NULL);
    const wchar_t *cls_name = L"SRWZ2SetupWizardClass";

    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = SetupWndProc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = cls_name;
    RegisterClassW(&wc);

    int W = 620, H = 370;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES, cls_name,
        L"SRW Z2 Saisei-hen Native PC - First-Run Setup",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        sx, sy, W, H, NULL, NULL, hInst, NULL);
    if (!hwnd) return -1;

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)&st);

    st.hFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    st.hFontBold = CreateFontW(-17, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    HWND hTitle = CreateWindowW(L"STATIC",
        is_vietnamese
            ? L"Super Robot Wars Z2: Saisei-hen — Cài đặt file ISO"
            : L"Super Robot Wars Z2: Saisei-hen — Game ISO Setup",
        WS_VISIBLE | WS_CHILD, 20, 14, 570, 26, hwnd, NULL, hInst, NULL);
    SendMessageW(hTitle, WM_SETFONT, (WPARAM)st.hFontBold, TRUE);

    HWND hSub = CreateWindowW(L"STATIC",
        is_vietnamese
            ? L"Chọn hoặc kéo-thả file .iso (ULJS00460) của bạn vào cửa sổ này. Game đọc trực tiếp từ ISO."
            : L"Select or drag-and-drop your ULJS00460 .iso file here. The game reads directly from the ISO.",
        WS_VISIBLE | WS_CHILD, 20, 44, 570, 20, hwnd, NULL, hInst, NULL);
    SendMessageW(hSub, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    HWND hLblIso = CreateWindowW(L"STATIC", L"PSP Game ISO (.iso):",
        WS_VISIBLE | WS_CHILD, 20, 76, 200, 18, hwnd, NULL, hInst, NULL);
    SendMessageW(hLblIso, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    st.hEditIso = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_VISIBLE | WS_CHILD | ES_AUTOHSCROLL, 20, 96, 460, 26, hwnd, (HMENU)IDC_EDIT_ISO, hInst, NULL);
    SendMessageW(st.hEditIso, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    HWND hBtnIso = CreateWindowW(L"BUTTON",
        is_vietnamese ? L"Chọn ISO..." : L"Browse ISO...",
        WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON, 490, 95, 100, 28, hwnd, (HMENU)IDC_BTN_ISO, hInst, NULL);
    SendMessageW(hBtnIso, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    HWND hLblEboot = CreateWindowW(L"STATIC",
        is_vietnamese
            ? L"EBOOT.BIN đã giải mã (chỉ cần nếu EBOOT trong ISO bị mã hóa ~PSP):"
            : L"Decrypted EBOOT ELF (only needed if ISO EBOOT.BIN is ~PSP encrypted):",
        WS_VISIBLE | WS_CHILD, 20, 132, 560, 18, hwnd, NULL, hInst, NULL);
    SendMessageW(hLblEboot, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    st.hEditEboot = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_VISIBLE | WS_CHILD | ES_AUTOHSCROLL, 20, 152, 460, 26, hwnd, (HMENU)IDC_EDIT_EBOOT, hInst, NULL);
    SendMessageW(st.hEditEboot, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    HWND hBtnEboot = CreateWindowW(L"BUTTON",
        is_vietnamese ? L"Chọn ELF..." : L"Browse ELF...",
        WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON, 490, 151, 100, 28, hwnd, (HMENU)IDC_BTN_EBOOT, hInst, NULL);
    SendMessageW(hBtnEboot, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    st.hEditStatus = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_VISIBLE | WS_CHILD | ES_MULTILINE | ES_READONLY | WS_VSCROLL,
        20, 190, 570, 92, hwnd, (HMENU)IDC_EDIT_STATUS, hInst, NULL);
    SendMessageW(st.hEditStatus, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    st.hBtnStart = CreateWindowW(L"BUTTON",
        is_vietnamese ? L"Lưu && Bắt đầu chơi" : L"Save && Start Game",
        WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON | WS_DISABLED,
        340, 294, 150, 32, hwnd, (HMENU)IDC_BTN_START, hInst, NULL);
    SendMessageW(st.hBtnStart, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    HWND hBtnCancel = CreateWindowW(L"BUTTON",
        is_vietnamese ? L"Thoát" : L"Exit",
        WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
        500, 294, 90, 32, hwnd, (HMENU)IDC_BTN_CANCEL, hInst, NULL);
    SendMessageW(hBtnCancel, WM_SETFONT, (WPARAM)st.hFont, TRUE);

    if (initial_iso && initial_iso[0]) set_edit_utf8(st.hEditIso, initial_iso);
    if (initial_eboot && initial_eboot[0]) set_edit_utf8(st.hEditEboot, initial_eboot);
    refresh_validation(&st);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    if (st.hFont) DeleteObject(st.hFont);
    if (st.hFontBold) DeleteObject(st.hFontBold);

    if (!st.accepted) {
        srwz2_iso_result_free(out);
        return -1;
    }
    return 0;
}

#else
int srwz2_run_setup_wizard(const char *initial_iso, const char *initial_eboot,
                           int is_vietnamese, srwz2_iso_result *out) {
    (void)initial_iso; (void)initial_eboot; (void)is_vietnamese; (void)out;
    return -1;
}
#endif
