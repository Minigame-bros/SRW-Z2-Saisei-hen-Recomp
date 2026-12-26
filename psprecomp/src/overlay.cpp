#ifdef _WIN32

#include "psprecomp/overlay.h"
extern "C" {
#include "psprecomp/config.h"
#include "psprecomp/hle.h"
#include "psprecomp/iso_fs.h"
#include "psprecomp/render.h"
#include "psprecomp/sandbox.h"
#include "psprecomp/text_hook.h"
#include "psprecomp/window.h"
#include "hle/savedata_crypto.h"
}

#include <d3d11.h>
#include <wincodec.h>
#include <xinput.h>
#include <map>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam,
                                                             LPARAM lParam);

struct SaveSlotEntry {
    std::string dir_name;
    std::string slot_name;
    std::string full_dir;
    std::string title;
    std::string sd_title;
    std::string detail;
    std::string main_file;
    std::string modified_str;
    uint64_t    data_size;
    int         crypt_mode;
    bool        is_encrypted;
    ID3D11ShaderResourceView *icon_srv;
    int         icon_w;
    int         icon_h;
};

static bool g_inited = false;
static bool g_open = false;
static ID3D11Device *g_dev = nullptr;
static ID3D11DeviceContext *g_ctx = nullptr;
static ID3D11ShaderResourceView *g_bg_vortex_srv = nullptr;
static ID3D11ShaderResourceView *g_bg_install_srv = nullptr;
static ImFont *g_font_bold = nullptr;
static int g_console_tab = 0;  /* 0=Graphics, 1=Sandbox, 2=Language & Mods */
static int g_console_row = 0;  /* Focused row index inside current console tab */

/* Sandbox V2 Popup Picker state (0=closed, 1=Mech, 2=Pilot, 3=BGM, 4=Terrain TBG, 5=Exact Damage, 6=SupportAtk/ReAtk, 7=SupportDef, 8=Presets) */
static int  g_sb_picker_mode = 0;
static int  g_sb_picker_side = 0;
static int  g_sb_picker_series = -1; /* -1 = All Series */
static int  g_sb_ter_slot = 0;       /* For mode 4 (Earth): 0=Air, 1=Ground, 2=Water */
static bool g_sb_tbg_show_all = false;
static char g_sb_picker_search[64] = "";
static char g_sb_preset_name[48] = "Keo dau 1";
static int  g_sb_dmg_input = 5000;
static ID3D11ShaderResourceView *g_tbg_preview_srv = nullptr;
static ID3D11ShaderResourceView *g_mech_icon_srvs[778] = { nullptr };
static uint8_t g_mech_icon_tried[778] = { 0 };
static int  g_tbg_preview_id = -1;
static int  g_tbg_hover_id = -1;

/* XInput gamepad edge-detection & auto-repeat for Direct-Drawn Console UI */
enum {
    GP_UP     = 1 << 0,
    GP_DOWN   = 1 << 1,
    GP_LEFT   = 1 << 2,
    GP_RIGHT  = 1 << 3,
    GP_OK     = 1 << 4,  /* A button (PSP Circle) */
    GP_CANCEL = 1 << 5,  /* B button (PSP Cross) */
    GP_PREV   = 1 << 6,  /* LB / LT */
    GP_NEXT   = 1 << 7   /* RB / RT */
};
static uint32_t g_gp_prev_mask = 0;
static uint32_t g_gp_last_dir = 0;
static ULONGLONG g_gp_dir_next_ms = 0;
static bool g_gp_primed = false;

static uint32_t poll_gamepad_ui_actions(void) {
    uint32_t cur = 0;
    XINPUT_STATE st;
    for (DWORD idx = 0; idx < 4; idx++) {
        if (XInputGetState(idx, &st) == ERROR_SUCCESS) {
            WORD wb = st.Gamepad.wButtons;
            if (wb & XINPUT_GAMEPAD_DPAD_UP)             cur |= GP_UP;
            if (wb & XINPUT_GAMEPAD_DPAD_DOWN)           cur |= GP_DOWN;
            if (wb & XINPUT_GAMEPAD_DPAD_LEFT)           cur |= GP_LEFT;
            if (wb & XINPUT_GAMEPAD_DPAD_RIGHT)          cur |= GP_RIGHT;
            if (wb & XINPUT_GAMEPAD_A)                   cur |= GP_OK;
            if (wb & XINPUT_GAMEPAD_B)                   cur |= GP_CANCEL;
            if ((wb & XINPUT_GAMEPAD_LEFT_SHOULDER) ||
                st.Gamepad.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD)  cur |= GP_PREV;
            if ((wb & XINPUT_GAMEPAD_RIGHT_SHOULDER) ||
                st.Gamepad.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) cur |= GP_NEXT;

            const int dz = 14000;
            if (st.Gamepad.sThumbLY >  dz) cur |= GP_UP;
            if (st.Gamepad.sThumbLY < -dz) cur |= GP_DOWN;
            if (st.Gamepad.sThumbLX < -dz) cur |= GP_LEFT;
            if (st.Gamepad.sThumbLX >  dz) cur |= GP_RIGHT;
            break;
        }
    }

    if (!g_gp_primed) {
        /* Absorb buttons held from the moment the overlay opened */
        g_gp_prev_mask = cur;
        g_gp_primed = true;
        return 0;
    }

    uint32_t pressed = cur & ~g_gp_prev_mask;
    g_gp_prev_mask = cur;

    /* Smooth auto-repeat for directional inputs (Up/Down/Left/Right) */
    uint32_t dir = cur & (GP_UP | GP_DOWN | GP_LEFT | GP_RIGHT);
    ULONGLONG now = GetTickCount64();
    if (dir == 0) {
        g_gp_last_dir = 0;
    } else if (dir != g_gp_last_dir) {
        g_gp_last_dir = dir;
        g_gp_dir_next_ms = now + 320;
    } else if (now >= g_gp_dir_next_ms) {
        pressed |= dir;
        g_gp_dir_next_ms = now + 115;
    }
    return pressed;
}

static std::vector<SaveSlotEntry> g_slots;
static bool g_slots_dirty = true;
static int g_selected_idx = -1;
static std::string g_status_msg;

/* Tab control & localization state */
static int g_requested_tab = -1;
static bool g_from_datainstall = false;
static volatile LONG g_di_open_pending = 0;
static volatile LONG g_di_exit_frames = 0;
static volatile LONG g_sb_reopen_tab = 0;

struct LangPackInfo {
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    std::string desc;
};

struct UiLangOption {
    std::string code;
    std::string label;
};

static std::vector<LangPackInfo> g_lang_packs;
static std::vector<UiLangOption> g_ui_langs;
static std::map<std::string, std::string> g_i18n;
static std::string g_loaded_ui_lang;
static bool g_lang_dirty = true;

static void trim_str(std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    s = s.substr(a, b - a);
}

static void load_builtin_ui_lang(const std::string &code) {
    g_i18n.clear();
    if (code == "vi") {
        g_i18n["win_title"]         = "SRW Z2 Cài đặt PC & Quản lý Save (F9)";
        g_i18n["tab_graphics"]      = "Đồ họa";
        g_i18n["tab_sandbox"]       = "Sandbox";
        g_i18n["tab_audio"]         = "Sandbox";
        g_i18n["tab_language"]      = "Ngôn ngữ & Mod";
        g_i18n["tab_saves"]         = "Quản lý Save";
        g_i18n["btn_close"]         = "Đóng (F9)";
        g_i18n["btn_save_cfg"]      = "Lưu cấu hình";
        g_i18n["btn_refresh"]       = "Làm mới";
        g_i18n["lbl_backend"]       = "Bộ dựng hình";
        g_i18n["lbl_scale"]         = "Độ phân giải GPU";
        g_i18n["lbl_filter"]        = "Bộ lọc hình ảnh";
        g_i18n["lbl_fullscreen"]    = "Toàn màn hình không viền";
        g_i18n["lbl_vsync"]         = "Đồng bộ dọc (VSync)";
        g_i18n["lbl_hotkeys"]       = "Phím tắt: F6 Bộ lọc | F7 GPU/CPU | F8 Scale | F9 Menu | F11 Toàn màn hình";
        g_i18n["lbl_mute"]          = "Tắt toàn bộ âm thanh";
        g_i18n["lbl_master_vol"]    = "Âm lượng tổng";
        g_i18n["lbl_bgm_vol"]       = "Nhạc nền (BGM / ATRAC)";
        g_i18n["lbl_se_vol"]        = "Hiệu ứng & Lồng tiếng (SE / SAS)";
        g_i18n["lbl_ui_lang"]       = "Ngôn ngữ giao diện PC";
        g_i18n["lbl_game_pack"]     = "Gói ngôn ngữ trong game (mods/lang)";
        g_i18n["lbl_lang_hint"]     = "Đặt bản dịch vào mods/lang/<mã>/ để nạp đè không cần sửa ISO gốc. Khởi động lại game để đồng bộ 100%.";
        g_i18n["lbl_sys_section"]   = "Hệ thống PC Native (Thay thế DataInstall PSP)";
        g_i18n["lbl_virtual_di"]    = "Ảo hóa Data Install (Đọc thẳng từ SSD, tiết kiệm 1.3 GB)";
        g_i18n["lbl_intercept_di"]  = "Nút DataInstall ở Title mở thẳng menu Cài đặt PC";
        g_i18n["lbl_hd_tex"]        = "Bật thay thế Texture HD (mods/hd_tex/<hash>.png)";
        g_i18n["lbl_dump_tex"]      = "Xuất Texture PSP để mod (mods/hd_tex/dump/)";
        g_i18n["lbl_hd_text"]       = "Bật Hook chữ TrueType UTF-8 HD (text_hook.tsv)";
        g_i18n["lbl_dump_text"]     = "Xuất chuỗi chữ game để dịch (mods/lang/dump_text.tsv)";
        g_i18n["btn_test_hd_text"]  = "Thử hiển thị chữ Việt HD";
        g_i18n["msg_cfg_saved"]     = "Đã lưu cấu hình vào srwz2_pc.ini";
        /* Sandbox UI (Vietnamese) */
        g_i18n["sb_terrain"]        = "Địa hình:";
        g_i18n["sb_ter_earth"]      = "Mặt đất";
        g_i18n["sb_ter_space"]      = "Vũ trụ";
        g_i18n["sb_ter_sim"]        = "Giả lập Z2 (#0)";
        g_i18n["sb_bgm_mute"]       = "Tắt";
        g_i18n["sb_first_atk"]      = "Đánh trước:";
        g_i18n["sb_side_left"]      = "Phe Trái";
        g_i18n["sb_side_right"]     = "Phe Phải";
        g_i18n["sb_def_cmd"]        = "Bên thủ:";
        g_i18n["sb_def_none"]       = "Không phản công";
        g_i18n["sb_def_counter"]    = "Phản công";
        g_i18n["sb_def_guard"]      = "Phòng thủ";
        g_i18n["sb_def_cfirst"]     = "Counter (Đánh trước)";
        g_i18n["sb_sup_atk"]        = "Trợ công";
        g_i18n["sb_sup_atk_on"]     = "[v] Trợ công";
        g_i18n["sb_re_atk_on"]      = "[v] Tái công";
        g_i18n["sb_sup_def"]        = "Trợ thủ";
        g_i18n["sb_sup_def_on"]     = "[v] Trợ thủ";
        g_i18n["sb_hide_hud"]       = "Ẩn HUD";
        g_i18n["sb_swap"]           = "Đảo(X)";
        g_i18n["sb_rand"]           = "Ngẫu(Y)";
        g_i18n["sb_preset"]         = "Preset";
        g_i18n["sb_mech"]           = "Mech:";
        g_i18n["sb_weapon"]         = "Chiêu:";
        g_i18n["sb_pilot"]          = "Phi công:";
        g_i18n["sb_locked"]         = "Khóa";
        g_i18n["sb_upgrade"]        = "Nâng cấp:";
        g_i18n["sb_pos"]            = "Vị trí:";
        g_i18n["sb_result"]         = "Kết quả:";
        g_i18n["sb_debuff"]         = "Hiệu ứng:";
        g_i18n["sb_passive"]        = "Nội tại:";
        g_i18n["sb_damage"]         = "Sát thương:";
        g_i18n["sb_alt_space"]      = "Vũ trụ";
        g_i18n["sb_alt_air"]        = "Trên không";
        g_i18n["sb_alt_ground"]     = "Dưới đất";
        g_i18n["sb_alt_water"]      = "Dưới nước";
        g_i18n["sb_out_hit"]        = "Trúng";
        g_i18n["sb_out_crit"]       = "Chí mạng";
        g_i18n["sb_out_miss"]       = "Trượt";
        g_i18n["sb_none"]           = "Không";
        g_i18n["sb_deb_armor"]      = "Giảm Giáp";
        g_i18n["sb_deb_mob"]        = "Giảm Né";
        g_i18n["sb_deb_acc"]        = "Giảm CX";
        g_i18n["sb_deb_will"]       = "Giảm Will";
        g_i18n["sb_deb_en"]         = "Hút EN";
        g_i18n["sb_deb_sp"]         = "Giảm SP";
        g_i18n["sb_deb_half"]       = "Giảm 1/2 Chỉ số";
        g_i18n["sb_deb_dis"]        = "Tê liệt";
        g_i18n["sb_hint"]           = "Q/W: Tab   T: Địa hình   B: BGM   Click khung xanh: Chọn nhanh   X: Đảo phe   Y: Ngẫu nhiên   Enter: BATTLE   Esc: Title";
        g_i18n["sb_close_esc"]      = "Đóng (Esc)";
        g_i18n["sb_dmg_title"]      = "Nhập Sát thương";
        g_i18n["sb_target_hp"]      = "HP mục tiêu";
        g_i18n["sb_quick_pick"]     = "Chọn nhanh:";
        g_i18n["sb_apply_enter"]    = "Áp dụng số này (Enter)";
        g_i18n["sb_back_pct"]       = "Quay về dùng % HP";
        g_i18n["sb_sa_title"]       = "Cấu hình Trợ công (Support Attack)";
        g_i18n["sb_ra_title"]       = "Cấu hình Tái công (Re-Attack - Đánh lần 2)";
        g_i18n["sb_sd_title"]       = "Cấu hình Trợ thủ (Support Defend)";
        g_i18n["sb_sa_enable"]      = "Bật Trợ công / Tái công (Đòn nối tiếp phe đánh trước)";
        g_i18n["sb_sd_enable"]      = "Bật Trợ thủ (Đỡ đòn thay phe bị đánh)";
        g_i18n["sb_use_reattack"]   = "Dùng chính Unit đánh trước (Tái công)";
        g_i18n["sb_search_sup"]     = "Tìm Mech trợ chiến...";
        g_i18n["sb_pilot_lbl"]      = "Phi công";
        g_i18n["sb_wpn_single"]     = "Chiêu (Đơn lẻ)";
        g_i18n["sb_upg_lbl"]        = "Nâng cấp (Lv.0..15)";
        g_i18n["sb_hp_pct"]         = "HP hiện tại (%)";
        g_i18n["sb_en_pct"]         = "EN hiện tại (%)";
        g_i18n["sb_pos_lbl"]        = "Vị trí";
        g_i18n["sb_res_lbl"]        = "Kết quả";
        g_i18n["sb_deb_lbl"]        = "Hiệu ứng";
        g_i18n["sb_dmg_pct_lbl"]    = "Sát thương (% HP)";
        g_i18n["sb_dmg_exact_btn"]  = "Chuyển sang nhập số sát thương chính xác";
        g_i18n["sb_dmg_num_lbl"]    = "Sát thương (Số)";
        g_i18n["sb_sd_pas_lbl"]     = "Nội tại phòng thủ";
        g_i18n["sb_sd_pas_0"]       = "Không (DEFENSE)";
        g_i18n["sb_sd_pas_1"]       = "Đỡ khiên (Shield Def)";
        g_i18n["sb_sd_pas_2"]       = "Giáp VPS";
        g_i18n["sb_preset_title"]   = "Quản lý Preset kèo đấu (Lưu / Tải)";
        g_i18n["sb_preset_hint"]    = "Tên Preset (VD: 00 vs Shin Getter)...";
        g_i18n["sb_preset_save"]    = "Lưu hiện tại";
        g_i18n["sb_preset_empty"]   = "Chưa có Preset nào được lưu.";
        g_i18n["sb_preset_load"]    = "Nạp";
        g_i18n["sb_preset_del"]     = "Xóa";
        g_i18n["sb_pick_mech_l"]    = "Chọn Mech - Phe Trái";
        g_i18n["sb_pick_mech_r"]    = "Chọn Mech - Phe Phải";
        g_i18n["sb_pick_pil_l"]     = "Chọn Phi công hợp lệ - Phe Trái";
        g_i18n["sb_pick_pil_r"]     = "Chọn Phi công hợp lệ - Phe Phải";
        g_i18n["sb_pick_bgm"]       = "Chọn Nhạc nền (BGM)";
        g_i18n["sb_pick_ter"]       = "Cấu hình Địa hình (TBG)";
        g_i18n["sb_search_tbg"]     = "Gõ số TBG (1..202) hoặc từ khóa để lọc...";
        g_i18n["sb_search_name"]    = "Gõ tên để tìm nhanh (VD: 00, Wing, Gurren, Dancouga)...";
        g_i18n["sb_ter_type"]       = "Loại Địa hình:";
        g_i18n["sb_ter_opt0"]       = "1. Mặt đất (Không / Đất / Nước)";
        g_i18n["sb_ter_opt1"]       = "2. Vũ trụ (1 tầng không gian)";
        g_i18n["sb_ter_opt2"]       = "3. Phòng giả lập SRW Z2 (#0)";
        g_i18n["sb_ter_slot_hdr"]   = "Chọn khe cần gán TBG:";
        g_i18n["sb_ter_space_hdr"]  = "Khe Không gian:";
        g_i18n["sb_ter_selected"]   = "Đang chọn: TBG #%d";
        g_i18n["sb_ter_sim_desc"]   = "Nền khối vuông logo SRW Z II (#0) cố định.";
        g_i18n["sb_tbg_show_all"]   = "Hiện tất cả 202 TBG";
        g_i18n["sb_tbg_preview"]    = "Xem trước: TBG #%03d";
        g_i18n["sb_tbg_no_img"]     = "(Không tìm thấy ảnh TBG #%03d)";
        g_i18n["sb_all_series"]     = "Tất cả Series";
        g_i18n["sb_wpn_unit"]       = "chiêu";
        g_i18n["sb_bgm_mute_item"]  = "[---] Tắt nhạc nền (Mute BGM)";
        g_i18n["sb_sim_special"]    = "[#000] Phòng giả lập SRW Z2 (Đặc biệt)";
    } else if (code == "ja") {
        g_i18n["win_title"]         = "SRW Z2 PC設定 & セーブ管理 (F9)";
        g_i18n["tab_graphics"]      = "グラフィック";
        g_i18n["tab_sandbox"]       = "Sandbox";
        g_i18n["tab_audio"]         = "Sandbox";
        g_i18n["tab_language"]      = "言語 & MOD";
        g_i18n["tab_saves"]         = "セーブ管理";
        g_i18n["btn_close"]         = "閉じる (F9)";
        g_i18n["btn_save_cfg"]      = "設定を保存";
        g_i18n["btn_refresh"]       = "更新";
        g_i18n["lbl_backend"]       = "レンダラー";
        g_i18n["lbl_scale"]         = "内部解像度 (GPU)";
        g_i18n["lbl_filter"]        = "フィルター";
        g_i18n["lbl_fullscreen"]    = "ボーダーレス全画面";
        g_i18n["lbl_vsync"]         = "垂直同期 (VSync)";
        g_i18n["lbl_hotkeys"]       = "ショートカット: F6 フィルター | F7 GPU/CPU | F8 解像度 | F9 メニュー | F11 全画面";
        g_i18n["lbl_mute"]          = "ミュート";
        g_i18n["lbl_master_vol"]    = "マスター音量";
        g_i18n["lbl_bgm_vol"]       = "BGM音量 (ATRAC)";
        g_i18n["lbl_se_vol"]        = "SE・ボイス音量 (SAS)";
        g_i18n["lbl_ui_lang"]       = "PCメニュー言語";
        g_i18n["lbl_game_pack"]     = "ゲーム言語パック (mods/lang)";
        g_i18n["lbl_lang_hint"]     = "mods/lang/<コード>/ に翻訳ファイルを置くとISO未改変で適用されます。完全反映には再起動してください。";
        g_i18n["lbl_sys_section"]   = "PCネイティブ機能 (データインストール代替)";
        g_i18n["lbl_virtual_di"]    = "仮想データインストール (SSD直読み・1.3GB節約)";
        g_i18n["lbl_intercept_di"]  = "タイトルのDataInstallからPC設定を開く";
        g_i18n["lbl_hd_tex"]        = "HDテクスチャ置換を有効化 (mods/hd_tex/<hash>.png)";
        g_i18n["lbl_dump_tex"]      = "PSPテクスチャをダンプ (mods/hd_tex/dump/)";
        g_i18n["lbl_hd_text"]       = "HD TrueType UTF-8テキストフック (text_hook.tsv)";
        g_i18n["lbl_dump_text"]     = "ゲーム内テキストをダンプ (mods/lang/dump_text.tsv)";
        g_i18n["btn_test_hd_text"]  = "HDテキスト描画テスト";
        g_i18n["msg_cfg_saved"]     = "srwz2_pc.ini に設定を保存しました";
        /* Sandbox UI (Japanese) */
        g_i18n["sb_terrain"]        = "地形:";
        g_i18n["sb_ter_earth"]      = "地上";
        g_i18n["sb_ter_space"]      = "宇宙";
        g_i18n["sb_ter_sim"]        = "シミュレーター (#0)";
        g_i18n["sb_bgm_mute"]       = "OFF";
        g_i18n["sb_first_atk"]      = "先攻:";
        g_i18n["sb_side_left"]      = "左側";
        g_i18n["sb_side_right"]     = "右側";
        g_i18n["sb_def_cmd"]        = "防御側:";
        g_i18n["sb_def_none"]       = "反撃なし";
        g_i18n["sb_def_counter"]    = "反撃";
        g_i18n["sb_def_guard"]      = "防御";
        g_i18n["sb_def_cfirst"]     = "カウンター (先制)";
        g_i18n["sb_sup_atk"]        = "援護攻撃";
        g_i18n["sb_sup_atk_on"]     = "[v] 援護攻撃";
        g_i18n["sb_re_atk_on"]      = "[v] 再攻撃";
        g_i18n["sb_sup_def"]        = "援護防御";
        g_i18n["sb_sup_def_on"]     = "[v] 援護防御";
        g_i18n["sb_hide_hud"]       = "HUD非表示";
        g_i18n["sb_swap"]           = "入替(X)";
        g_i18n["sb_rand"]           = "乱数(Y)";
        g_i18n["sb_preset"]         = "プリセット";
        g_i18n["sb_mech"]           = "機体:";
        g_i18n["sb_weapon"]         = "武装:";
        g_i18n["sb_pilot"]          = "パイロット:";
        g_i18n["sb_locked"]         = "固定";
        g_i18n["sb_upgrade"]        = "改造:";
        g_i18n["sb_pos"]            = "位置:";
        g_i18n["sb_result"]         = "結果:";
        g_i18n["sb_debuff"]         = "特殊効果:";
        g_i18n["sb_passive"]        = "特殊能力:";
        g_i18n["sb_damage"]         = "ダメージ:";
        g_i18n["sb_alt_space"]      = "宇宙";
        g_i18n["sb_alt_air"]        = "空";
        g_i18n["sb_alt_ground"]     = "陸";
        g_i18n["sb_alt_water"]      = "海";
        g_i18n["sb_out_hit"]        = "命中";
        g_i18n["sb_out_crit"]       = "クリティカル";
        g_i18n["sb_out_miss"]       = "回避";
        g_i18n["sb_none"]           = "なし";
        g_i18n["sb_deb_armor"]      = "装甲ダウン";
        g_i18n["sb_deb_mob"]        = "運動性ダウン";
        g_i18n["sb_deb_acc"]        = "照準値ダウン";
        g_i18n["sb_deb_will"]       = "気力低下";
        g_i18n["sb_deb_en"]         = "ENドレイン";
        g_i18n["sb_deb_sp"]         = "SPダウン";
        g_i18n["sb_deb_half"]       = "能力半減";
        g_i18n["sb_deb_dis"]        = "行動不能";
        g_i18n["sb_hint"]           = "Q/W: タブ   T: 地形   B: BGM   青枠クリック: クイック選択   X: 左右入替   Y: ランダム   Enter: BATTLE   Esc: タイトル";
        g_i18n["sb_close_esc"]      = "閉じる (Esc)";
        g_i18n["sb_dmg_title"]      = "ダメージ指定";
        g_i18n["sb_target_hp"]      = "対象HP";
        g_i18n["sb_quick_pick"]     = "クイック選択:";
        g_i18n["sb_apply_enter"]    = "適用 (Enter)";
        g_i18n["sb_back_pct"]       = "% HP に戻す";
        g_i18n["sb_sa_title"]       = "援護攻撃 (Support Attack) 設定";
        g_i18n["sb_ra_title"]       = "再攻撃 (Re-Attack) 設定";
        g_i18n["sb_sd_title"]       = "援護防御 (Support Defend) 設定";
        g_i18n["sb_sa_enable"]      = "援護攻撃 / 再攻撃を有効化";
        g_i18n["sb_sd_enable"]      = "援護防御を有効化";
        g_i18n["sb_use_reattack"]   = "攻撃側と同じ機体を使用 (再攻撃)";
        g_i18n["sb_search_sup"]     = "援護機体を検索...";
        g_i18n["sb_pilot_lbl"]      = "パイロット";
        g_i18n["sb_wpn_single"]     = "武装 (単体)";
        g_i18n["sb_upg_lbl"]        = "改造 (Lv.0..15)";
        g_i18n["sb_hp_pct"]         = "現在HP (%)";
        g_i18n["sb_en_pct"]         = "現在EN (%)";
        g_i18n["sb_pos_lbl"]        = "位置";
        g_i18n["sb_res_lbl"]        = "結果";
        g_i18n["sb_deb_lbl"]        = "特殊効果";
        g_i18n["sb_dmg_pct_lbl"]    = "ダメージ (% HP)";
        g_i18n["sb_dmg_exact_btn"]  = "ダメージ数値入力に切替";
        g_i18n["sb_dmg_num_lbl"]    = "ダメージ (数値)";
        g_i18n["sb_sd_pas_lbl"]     = "防御特殊能力";
        g_i18n["sb_sd_pas_0"]       = "なし (DEFENSE)";
        g_i18n["sb_sd_pas_1"]       = "シールド防御";
        g_i18n["sb_sd_pas_2"]       = "VPS装甲";
        g_i18n["sb_preset_title"]   = "プリセット管理 (保存 / 読込)";
        g_i18n["sb_preset_hint"]    = "プリセット名 (例: 00 vs 真ゲッター)...";
        g_i18n["sb_preset_save"]    = "現在を保存";
        g_i18n["sb_preset_empty"]   = "保存されたプリセットはありません。";
        g_i18n["sb_preset_load"]    = "読込";
        g_i18n["sb_preset_del"]     = "削除";
        g_i18n["sb_pick_mech_l"]    = "機体選択 - 左側";
        g_i18n["sb_pick_mech_r"]    = "機体選択 - 右側";
        g_i18n["sb_pick_pil_l"]     = "パイロット選択 - 左側";
        g_i18n["sb_pick_pil_r"]     = "パイロット選択 - 右側";
        g_i18n["sb_pick_bgm"]       = "BGM選択";
        g_i18n["sb_pick_ter"]       = "地形設定 (TBG)";
        g_i18n["sb_search_tbg"]     = "TBG番号 (1..202) またはキーワードで絞込...";
        g_i18n["sb_search_name"]    = "名前で検索 (例: 00, Wing, Gurren, Dancouga)...";
        g_i18n["sb_ter_type"]       = "地形タイプ:";
        g_i18n["sb_ter_opt0"]       = "1. 地上 (空 / 陸 / 海)";
        g_i18n["sb_ter_opt1"]       = "2. 宇宙 (単層)";
        g_i18n["sb_ter_opt2"]       = "3. SRW Z2 シミュレーター (#0)";
        g_i18n["sb_ter_slot_hdr"]   = "TBG割当スロット:";
        g_i18n["sb_ter_space_hdr"]  = "宇宙スロット:";
        g_i18n["sb_ter_selected"]   = "選択中: TBG #%d";
        g_i18n["sb_ter_sim_desc"]   = "SRW Z II ロゴ背景 (#0) 固定。";
        g_i18n["sb_tbg_show_all"]   = "全202種のTBGを表示";
        g_i18n["sb_tbg_preview"]    = "プレビュー: TBG #%03d";
        g_i18n["sb_tbg_no_img"]     = "(TBG #%03d の画像がありません)";
        g_i18n["sb_all_series"]     = "全作品";
        g_i18n["sb_wpn_unit"]       = "武装";
        g_i18n["sb_bgm_mute_item"]  = "[---] BGMオフ (ミュート)";
        g_i18n["sb_sim_special"]    = "[#000] SRW Z2 シミュレーター (特殊)";
    } else {
        g_i18n["win_title"]         = "SRW Z2 PC Settings & Save Manager (F9)";
        g_i18n["tab_graphics"]      = "Graphics";
        g_i18n["tab_sandbox"]       = "Sandbox";
        g_i18n["tab_audio"]         = "Sandbox";
        g_i18n["tab_language"]      = "Language & Mods";
        g_i18n["tab_saves"]         = "Save Manager";
        g_i18n["btn_close"]         = "Close (F9)";
        g_i18n["btn_save_cfg"]      = "Save Config";
        g_i18n["btn_refresh"]       = "Refresh";
        g_i18n["lbl_backend"]       = "Renderer Backend";
        g_i18n["lbl_scale"]         = "GPU Resolution Scale";
        g_i18n["lbl_filter"]        = "Upscale Filter";
        g_i18n["lbl_fullscreen"]    = "Borderless Fullscreen";
        g_i18n["lbl_vsync"]         = "Vertical Sync (VSync)";
        g_i18n["lbl_hotkeys"]       = "Hotkeys: F6 Filter | F7 GPU/CPU | F8 Scale | F9 Menu | F11 Fullscreen";
        g_i18n["lbl_mute"]          = "Mute All Audio";
        g_i18n["lbl_master_vol"]    = "Master Volume";
        g_i18n["lbl_bgm_vol"]       = "BGM Volume (ATRAC)";
        g_i18n["lbl_se_vol"]        = "SE & Voice Volume (SAS)";
        g_i18n["lbl_ui_lang"]       = "PC Menu Language";
        g_i18n["lbl_game_pack"]     = "Game Language Pack (mods/lang)";
        g_i18n["lbl_lang_hint"]     = "Drop translation packs into mods/lang/<code>/ to override assets without patching the ISO. Restart game for full effect.";
        g_i18n["lbl_sys_section"]   = "PC Native System (PSP DataInstall Replacement)";
        g_i18n["lbl_virtual_di"]    = "Virtual Data Install (SSD Direct Read, saves 1.3 GB)";
        g_i18n["lbl_intercept_di"]  = "Title Screen DataInstall opens PC Settings";
        g_i18n["lbl_hd_tex"]        = "Enable HD Texture Replacement (mods/hd_tex/<hash>.png)";
        g_i18n["lbl_dump_tex"]      = "Dump PSP Textures for Modding (mods/hd_tex/dump/)";
        g_i18n["lbl_hd_text"]       = "Enable HD TrueType UTF-8 Text Hook (text_hook.tsv)";
        g_i18n["lbl_dump_text"]     = "Dump Game Text for Translation (mods/lang/dump_text.tsv)";
        g_i18n["btn_test_hd_text"]  = "Test HD Text Render";
        g_i18n["msg_cfg_saved"]     = "Configuration saved to srwz2_pc.ini";
        /* Sandbox UI (English) */
        g_i18n["sb_terrain"]        = "Terrain:";
        g_i18n["sb_ter_earth"]      = "Earth";
        g_i18n["sb_ter_space"]      = "Space";
        g_i18n["sb_ter_sim"]        = "Z2 Simulator (#0)";
        g_i18n["sb_bgm_mute"]       = "Mute";
        g_i18n["sb_first_atk"]      = "First Atk:";
        g_i18n["sb_side_left"]      = "Left Side";
        g_i18n["sb_side_right"]     = "Right Side";
        g_i18n["sb_def_cmd"]        = "Defender:";
        g_i18n["sb_def_none"]       = "No Counter";
        g_i18n["sb_def_counter"]    = "Counter";
        g_i18n["sb_def_guard"]      = "Defend";
        g_i18n["sb_def_cfirst"]     = "Counter-First";
        g_i18n["sb_sup_atk"]        = "Sup. Atk";
        g_i18n["sb_sup_atk_on"]     = "[v] Sup. Atk";
        g_i18n["sb_re_atk_on"]      = "[v] Re-Attack";
        g_i18n["sb_sup_def"]        = "Sup. Def";
        g_i18n["sb_sup_def_on"]     = "[v] Sup. Def";
        g_i18n["sb_hide_hud"]       = "Hide HUD";
        g_i18n["sb_swap"]           = "Swap(X)";
        g_i18n["sb_rand"]           = "Rand(Y)";
        g_i18n["sb_preset"]         = "Preset";
        g_i18n["sb_mech"]           = "Mech:";
        g_i18n["sb_weapon"]         = "Weapon:";
        g_i18n["sb_pilot"]          = "Pilot:";
        g_i18n["sb_locked"]         = "Locked";
        g_i18n["sb_upgrade"]        = "Upgrade:";
        g_i18n["sb_pos"]            = "Position:";
        g_i18n["sb_result"]         = "Outcome:";
        g_i18n["sb_debuff"]         = "Debuff:";
        g_i18n["sb_passive"]        = "Passive:";
        g_i18n["sb_damage"]         = "Damage:";
        g_i18n["sb_alt_space"]      = "Space";
        g_i18n["sb_alt_air"]        = "Air";
        g_i18n["sb_alt_ground"]     = "Ground";
        g_i18n["sb_alt_water"]      = "Water";
        g_i18n["sb_out_hit"]        = "Hit";
        g_i18n["sb_out_crit"]       = "Critical";
        g_i18n["sb_out_miss"]       = "Miss";
        g_i18n["sb_none"]           = "None";
        g_i18n["sb_deb_armor"]      = "Armor Down";
        g_i18n["sb_deb_mob"]        = "Mobility Down";
        g_i18n["sb_deb_acc"]        = "Accuracy Down";
        g_i18n["sb_deb_will"]       = "Will Down";
        g_i18n["sb_deb_en"]         = "EN Drain";
        g_i18n["sb_deb_sp"]         = "SP Down";
        g_i18n["sb_deb_half"]       = "Stat Halved";
        g_i18n["sb_deb_dis"]        = "Disabled";
        g_i18n["sb_hint"]           = "Q/W: Tab   T: Terrain   B: BGM   Click cyan box: Quick Pick   X: Swap   Y: Random   Enter: BATTLE   Esc: Title";
        g_i18n["sb_close_esc"]      = "Close (Esc)";
        g_i18n["sb_dmg_title"]      = "Custom Damage";
        g_i18n["sb_target_hp"]      = "Target HP";
        g_i18n["sb_quick_pick"]     = "Quick Select:";
        g_i18n["sb_apply_enter"]    = "Apply Damage (Enter)";
        g_i18n["sb_back_pct"]       = "Use % HP Instead";
        g_i18n["sb_sa_title"]       = "Support Attack Setup";
        g_i18n["sb_ra_title"]       = "Re-Attack Setup (2nd Strike)";
        g_i18n["sb_sd_title"]       = "Support Defend Setup";
        g_i18n["sb_sa_enable"]      = "Enable Support Attack / Re-Attack";
        g_i18n["sb_sd_enable"]      = "Enable Support Defend (Absorb Hit)";
        g_i18n["sb_use_reattack"]   = "Use Main Attacker (Re-Attack)";
        g_i18n["sb_search_sup"]     = "Search support Mech...";
        g_i18n["sb_pilot_lbl"]      = "Pilot";
        g_i18n["sb_wpn_single"]     = "Weapon (Single)";
        g_i18n["sb_upg_lbl"]        = "Upgrade (Lv.0..15)";
        g_i18n["sb_hp_pct"]         = "Current HP (%)";
        g_i18n["sb_en_pct"]         = "Current EN (%)";
        g_i18n["sb_pos_lbl"]        = "Position";
        g_i18n["sb_res_lbl"]        = "Outcome";
        g_i18n["sb_deb_lbl"]        = "Debuff";
        g_i18n["sb_dmg_pct_lbl"]    = "Damage (% HP)";
        g_i18n["sb_dmg_exact_btn"]  = "Switch to Exact Damage Input";
        g_i18n["sb_dmg_num_lbl"]    = "Damage (Exact)";
        g_i18n["sb_sd_pas_lbl"]     = "Defensive Passive";
        g_i18n["sb_sd_pas_0"]       = "None (DEFENSE)";
        g_i18n["sb_sd_pas_1"]       = "Shield Def";
        g_i18n["sb_sd_pas_2"]       = "VPS Armor";
        g_i18n["sb_preset_title"]   = "Battle Presets (Save / Load)";
        g_i18n["sb_preset_hint"]    = "Preset Name (e.g. 00 vs Shin Getter)...";
        g_i18n["sb_preset_save"]    = "Save Current";
        g_i18n["sb_preset_empty"]   = "No presets saved yet.";
        g_i18n["sb_preset_load"]    = "Load";
        g_i18n["sb_preset_del"]     = "Del";
        g_i18n["sb_pick_mech_l"]    = "Select Mech - Left Side";
        g_i18n["sb_pick_mech_r"]    = "Select Mech - Right Side";
        g_i18n["sb_pick_pil_l"]     = "Select Valid Pilot - Left Side";
        g_i18n["sb_pick_pil_r"]     = "Select Valid Pilot - Right Side";
        g_i18n["sb_pick_bgm"]       = "Select BGM Track";
        g_i18n["sb_pick_ter"]       = "Terrain Configuration (TBG)";
        g_i18n["sb_search_tbg"]     = "Filter by TBG # (1..202) or keyword...";
        g_i18n["sb_search_name"]    = "Search by name (e.g. 00, Wing, Gurren, Dancouga)...";
        g_i18n["sb_ter_type"]       = "Terrain Type:";
        g_i18n["sb_ter_opt0"]       = "1. Earth (Air / Ground / Water)";
        g_i18n["sb_ter_opt1"]       = "2. Space (Single Layer)";
        g_i18n["sb_ter_opt2"]       = "3. SRW Z2 Simulator (#0)";
        g_i18n["sb_ter_slot_hdr"]   = "Select TBG Slot:";
        g_i18n["sb_ter_space_hdr"]  = "Space Slot:";
        g_i18n["sb_ter_selected"]   = "Selected: TBG #%d";
        g_i18n["sb_ter_sim_desc"]   = "Fixed SRW Z II logo grid background (#0).";
        g_i18n["sb_tbg_show_all"]   = "Show All 202 TBGs";
        g_i18n["sb_tbg_preview"]    = "Preview: TBG #%03d";
        g_i18n["sb_tbg_no_img"]     = "(No preview image for TBG #%03d)";
        g_i18n["sb_all_series"]     = "All Series";
        g_i18n["sb_wpn_unit"]       = "wpns";
        g_i18n["sb_bgm_mute_item"]  = "[---] Mute BGM";
        g_i18n["sb_sim_special"]    = "[#000] SRW Z2 Simulator (Special)";
    }
}

static void load_ui_lang(const std::string &code) {
    load_builtin_ui_lang(code);
    g_loaded_ui_lang = code;

    /* Allow external override / community UI translation via lang/ui_<code>.ini */
    char path[256];
    snprintf(path, sizeof(path), "lang/ui_%s.ini", code.c_str());
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        trim_str(s);
        if (s.empty() || s[0] == ';' || s[0] == '#' || s[0] == '[') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = s.substr(0, eq);
        std::string v = s.substr(eq + 1);
        trim_str(k);
        trim_str(v);
        if (!k.empty()) g_i18n[k] = v;
    }
    fclose(f);
}

static const char *tr(const char *key) {
    auto it = g_i18n.find(key);
    if (it != g_i18n.end()) return it->second.c_str();
    return key;
}

static void refresh_languages_and_packs(void) {
    g_ui_langs.clear();
    g_ui_langs.push_back({"en", "English (en)"});
    g_ui_langs.push_back({"vi", "Tiếng Việt (vi)"});
    g_ui_langs.push_back({"ja", "日本語 (ja)"});

    /* Scan lang/ui_*.ini for extra community UI languages */
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("lang\\ui_*.ini", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string fn(fd.cFileName);
            if (fn.size() > 7 && fn.rfind("ui_", 0) == 0 && fn.substr(fn.size() - 4) == ".ini") {
                std::string code = fn.substr(3, fn.size() - 7);
                bool exists = false;
                for (const auto &opt : g_ui_langs) {
                    if (opt.code == code) { exists = true; break; }
                }
                if (!exists && !code.empty()) {
                    std::string label = code + " (custom)";
                    char fpath[260];
                    snprintf(fpath, sizeof(fpath), "lang/%s", fd.cFileName);
                    FILE *f = fopen(fpath, "r");
                    if (f) {
                        char line[256];
                        while (fgets(line, sizeof(line), f)) {
                            std::string s(line);
                            trim_str(s);
                            if (s.rfind("lang_name=", 0) == 0) {
                                label = s.substr(10);
                                trim_str(label);
                                break;
                            }
                        }
                        fclose(f);
                    }
                    g_ui_langs.push_back({code, label});
                }
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    /* Scan mods/lang/* for Game Language Packs */
    g_lang_packs.clear();
    g_lang_packs.push_back({"default", "Default (Mounted ISO / Disc)", "Built-in", "1.0",
                            "Uses the base files from your mounted ISO/disc without overrides."});

    HANDLE lh = FindFirstFileA("mods\\lang\\*", &fd);
    if (lh != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            LangPackInfo info;
            info.id = fd.cFileName;
            info.name = fd.cFileName;
            info.author = "-";
            info.version = "-";
            info.desc = "";

            char mpath[512];
            snprintf(mpath, sizeof(mpath), "mods/lang/%s/manifest.ini", fd.cFileName);
            FILE *mf = fopen(mpath, "r");
            if (mf) {
                char line[512];
                while (fgets(line, sizeof(line), mf)) {
                    std::string s(line);
                    trim_str(s);
                    if (s.empty() || s[0] == ';' || s[0] == '#' || s[0] == '[') continue;
                    size_t eq = s.find('=');
                    if (eq == std::string::npos) continue;
                    std::string k = s.substr(0, eq);
                    std::string v = s.substr(eq + 1);
                    trim_str(k);
                    trim_str(v);
                    if (k == "name") info.name = v;
                    else if (k == "author") info.author = v;
                    else if (k == "version") info.version = v;
                    else if (k == "description") info.desc = v;
                }
                fclose(mf);
            }
            g_lang_packs.push_back(info);
        } while (FindNextFileA(lh, &fd));
        FindClose(lh);
    }
    g_lang_dirty = false;
}

/* Thread-safe bridge for sceUtilitySavedata interactive dialog (user_main <-> UI) */
static std::mutex g_sd_mtx;
static psp_sd_dialog_state g_sd_state = PSP_SD_DIALOG_NONE;
static int g_sd_mode = 0;
static std::string g_sd_game_name;
static std::string g_sd_file_name;
static char g_sd_slot_input[24] = "S001";
static std::string g_sd_result_slot;

static void ensure_dir_recursive_win(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            CreateDirectoryA(tmp, NULL);
            *p = saved;
        }
    }
    CreateDirectoryA(tmp, NULL);
}

static void format_filetime(const FILETIME *ft, char *out, size_t cap) {
    SYSTEMTIME st;
    FILETIME lft;
    if (ft && FileTimeToLocalFileTime(ft, &lft) &&
        FileTimeToSystemTime(&lft, &st)) {
        snprintf(out, cap, "%04u-%02u-%02u %02u:%02u:%02u",
                 st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
    } else {
        snprintf(out, cap, "-");
    }
}

static bool probe_main_file(const char *dir, std::string &out_name,
                            uint64_t &out_size, std::string &out_mtime) {
    static const char *candidates[] = {"STAGE.BIN", "SYSTEM.BIN", "DATA000.BIN"};
    for (const char *c : candidates) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, c);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            out_name = c;
            out_size = ((uint64_t)fad.nFileSizeHigh << 32) |
                       (uint64_t)fad.nFileSizeLow;
            char tbuf[32];
            format_filetime(&fad.ftLastWriteTime, tbuf, sizeof(tbuf));
            out_mtime = tbuf;
            return true;
        }
    }
    return false;
}

static void release_slot_icons(void) {
    for (auto &s : g_slots) {
        if (s.icon_srv) {
            s.icon_srv->Release();
            s.icon_srv = nullptr;
        }
        s.icon_w = 0;
        s.icon_h = 0;
    }
}

static ID3D11ShaderResourceView *load_png_srv(const char *path,
                                              int *out_w, int *out_h) {
    if (!g_dev || !path || !path[0]) return nullptr;

    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (wlen <= 1) return nullptr;
    std::vector<wchar_t> wpath((size_t)wlen);
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath.data(), wlen);

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co_init = SUCCEEDED(co_hr);

    IWICImagingFactory *factory = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *conv = nullptr;
    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->CreateDecoderFromFilename(
            wpath.data(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnLoad, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                              WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    }

    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);
    if (SUCCEEDED(hr) && w > 0 && h > 0 && w <= 1024 && h <= 1024) {
        std::vector<uint8_t> rgba((size_t)w * h * 4u);
        hr = conv->CopyPixels(nullptr, w * 4u, (UINT)rgba.size(), rgba.data());
        if (SUCCEEDED(hr)) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            D3D11_SUBRESOURCE_DATA sd{};
            sd.pSysMem = rgba.data();
            sd.SysMemPitch = w * 4u;

            if (SUCCEEDED(g_dev->CreateTexture2D(&td, &sd, &tex))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
                srvd.Format = td.Format;
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvd.Texture2D.MipLevels = 1;
                if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, &srvd, &srv))) {
                    if (out_w) *out_w = (int)w;
                    if (out_h) *out_h = (int)h;
                }
            }
        }
    }

    if (tex) tex->Release();
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (did_co_init) CoUninitialize();
    return srv;
}

static ID3D11ShaderResourceView *load_png_srv_from_iso(const char *iso_file_path,
                                                       int *out_w, int *out_h) {
    if (!g_dev || !iso_file_path || !iso_file_path[0] || !psp_iso_is_mounted())
        return nullptr;

    uint8_t *buf = nullptr;
    size_t len = 0;
    if (psp_iso_read_file(iso_file_path, &buf, &len) != 0 || !buf || len < 16) {
        free(buf);
        return nullptr;
    }

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co_init = SUCCEEDED(co_hr);

    IWICImagingFactory *factory = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *conv = nullptr;
    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(buf, (DWORD)len);
    if (SUCCEEDED(hr)) {
        hr = factory->CreateDecoderFromStream(
            stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                              WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    }

    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);
    if (SUCCEEDED(hr) && w > 0 && h > 0 && w <= 1024 && h <= 1024) {
        std::vector<uint8_t> rgba((size_t)w * h * 4u);
        hr = conv->CopyPixels(nullptr, w * 4u, (UINT)rgba.size(), rgba.data());
        if (SUCCEEDED(hr)) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            D3D11_SUBRESOURCE_DATA sd{};
            sd.pSysMem = rgba.data();
            sd.SysMemPitch = w * 4u;

            if (SUCCEEDED(g_dev->CreateTexture2D(&td, &sd, &tex))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
                srvd.Format = td.Format;
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvd.Texture2D.MipLevels = 1;
                if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, &srvd, &srv))) {
                    if (out_w) *out_w = (int)w;
                    if (out_h) *out_h = (int)h;
                }
            }
        }
    }

    if (tex) tex->Release();
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (did_co_init) CoUninitialize();
    free(buf);
    return srv;
}

static uint32_t bpz_read_varint(const uint8_t *src, size_t &pos, size_t end) {
    uint32_t v = 0;
    while (pos < end) {
        uint8_t b = src[pos++];
        v = (v << 7) | b;
        if (v & 1u) break;
    }
    return v >> 1;
}

/* Decompress Banpresto SRW Z2 LZSS (0x088292CC) and unswizzle 480x272 RGBA8888
 * directly from /PSP_GAME/USRDIR/HIYAMA/INSTALL_BG.BN inside the mounted ISO. */
static ID3D11ShaderResourceView *load_install_bg_from_iso(int *out_w, int *out_h) {
    if (!g_dev || !psp_iso_is_mounted()) return nullptr;

    uint8_t *src = nullptr;
    size_t src_len = 0;
    if (psp_iso_read_file("/PSP_GAME/USRDIR/HIYAMA/INSTALL_BG.BN", &src, &src_len) != 0 ||
        !src || src_len < 16) {
        free(src);
        return nullptr;
    }

    size_t pos = 0;
    uint32_t out_size = bpz_read_varint(src, pos, src_len);
    uint32_t flags = bpz_read_varint(src, pos, src_len);
    uint32_t win = 1u << (((flags >> 1) & 0xFu) + 8u);
    if ((win < out_size || (flags & 0x21u) != 1u) && (flags & 0x40u)) {
        (void)bpz_read_varint(src, pos, src_len);
    }
    (void)bpz_read_varint(src, pos, src_len);

    const uint32_t W = 480, H = 272;
    const uint32_t expected_sz = W * H * 4u;
    if (out_size < expected_sz || out_size > 2u * 1024u * 1024u) {
        free(src);
        return nullptr;
    }

    std::vector<uint8_t> dst(out_size, 0);
    uint32_t dpos = 0;
    while (dpos < out_size && pos < src_len) {
        uint8_t t0 = src[pos++];
        uint32_t lit_len = t0 & 0xFu;
        if (lit_len == 0) lit_len = bpz_read_varint(src, pos, src_len);
        uint32_t match_cnt = t0 >> 4;
        if (match_cnt == 0) match_cnt = bpz_read_varint(src, pos, src_len);

        while (lit_len > 0 && dpos < out_size && pos < src_len) {
            dst[dpos++] = src[pos++];
            lit_len--;
        }
        if (dpos >= out_size) break;

        for (uint32_t m = 0; m < match_cnt && dpos < out_size && pos < src_len; m++) {
            uint8_t t1 = src[pos++];
            uint32_t dist_raw = t1 & 0xFu;
            while ((dist_raw & 1u) == 0 && pos < src_len) {
                dist_raw = (dist_raw << 7) | src[pos++];
            }
            uint32_t dist = (dist_raw >> 1) + 1u;
            uint32_t mlen = t1 >> 4;
            if (mlen == 0) mlen = bpz_read_varint(src, pos, src_len);
            mlen += 1u;
            if (dist > dpos) { dpos = out_size; break; }
            if (dpos + mlen > out_size) mlen = out_size - dpos;
            for (uint32_t k = 0; k < mlen; k++) {
                dst[dpos] = dst[dpos - dist];
                dpos++;
            }
        }
    }
    free(src);

    /* Unswizzle PSP GE 16B x 8-row swizzled 480x272 RGBA8888 */
    std::vector<uint8_t> rgba(expected_sz, 0);
    const uint32_t row_blocks = (W * 4u) / 16u; /* 120 */
    for (uint32_t y = 0; y < H; y++) {
        uint32_t ty = y >> 3;
        uint32_t ry = y & 7u;
        for (uint32_t x = 0; x < W; x++) {
            uint32_t xb = x * 4u;
            uint32_t tx = xb >> 4;
            uint32_t rx = xb & 15u;
            uint32_t soff = (ty * row_blocks + tx) * 128u + ry * 16u + rx;
            uint32_t doff = (y * W + x) * 4u;
            rgba[doff + 0] = dst[soff + 0];
            rgba[doff + 1] = dst[soff + 1];
            rgba[doff + 2] = dst[soff + 2];
            rgba[doff + 3] = 0xFF;
        }
    }

    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = rgba.data();
    sd.SysMemPitch = W * 4u;

    if (SUCCEEDED(g_dev->CreateTexture2D(&td, &sd, &tex))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = td.Format;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, &srvd, &srv))) {
            if (out_w) *out_w = (int)W;
            if (out_h) *out_h = (int)H;
        }
        tex->Release();
    }
    return srv;
}

static ID3D11ShaderResourceView *get_tbg_preview_srv(int tbg_id) {
    if (tbg_id < 0 || tbg_id > 202) return nullptr;
    if (g_tbg_preview_id == tbg_id) return g_tbg_preview_srv;
    if (g_tbg_preview_srv) {
        g_tbg_preview_srv->Release();
        g_tbg_preview_srv = nullptr;
    }
    g_tbg_preview_id = tbg_id;
    static const char *kRoots[] = {
        "extracted_assets/tbg_previews/tbg_%03d.png",
        "../../../extracted_assets/tbg_previews/tbg_%03d.png",
        "../../extracted_assets/tbg_previews/tbg_%03d.png"
    };
    char path[260];
    int pw = 0, ph = 0;
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), kRoots[i], tbg_id);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
            g_tbg_preview_srv = load_png_srv(path, &pw, &ph);
            if (g_tbg_preview_srv) break;
        }
    }
    return g_tbg_preview_srv;
}

static ID3D11ShaderResourceView *get_mech_icon_srv(int mech_id) {
    if (!g_dev || mech_id < 1 || mech_id >= 778) return nullptr;
    if (g_mech_icon_tried[mech_id]) return g_mech_icon_srvs[mech_id];
    g_mech_icon_tried[mech_id] = 1;

    uint32_t raw32[32 * 32];
    if (!psp_sandbox_decode_mech_icon_rgba(mech_id, raw32)) return nullptr;

    /* 2x nearest-neighbor upscale to 64x64 for razor-sharp pixel-art rendering in D3D11 */
    uint32_t up64[64 * 64];
    for (int y = 0; y < 32; y++) {
        for (int x = 0; x < 32; x++) {
            uint32_t c = raw32[y * 32 + x];
            int dy = y * 2, dx = x * 2;
            up64[dy * 64 + dx]           = c;
            up64[dy * 64 + dx + 1]       = c;
            up64[(dy + 1) * 64 + dx]     = c;
            up64[(dy + 1) * 64 + dx + 1] = c;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 64;
    td.Height = 64;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = up64;
    sd.SysMemPitch = 64 * 4;

    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, &sd, &tex)) && tex) {
        g_dev->CreateShaderResourceView(tex, nullptr, &srv);
        tex->Release();
    }
    g_mech_icon_srvs[mech_id] = srv;
    return srv;
}

static bool save_backbuffer_png(const char *path, int dst_w, int dst_h) {
    if (!g_dev || !g_ctx || !path || !path[0]) return false;
    ID3D11RenderTargetView *rtv = nullptr;
    g_ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return false;
    ID3D11Resource *res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    if (!res) return false;
    ID3D11Texture2D *bb = nullptr;
    HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&bb);
    res->Release();
    if (FAILED(hr) || !bb) return false;

    D3D11_TEXTURE2D_DESC desc{};
    bb->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC sdesc = desc;
    sdesc.Usage = D3D11_USAGE_STAGING;
    sdesc.BindFlags = 0;
    sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sdesc.MiscFlags = 0;
    sdesc.SampleDesc.Count = 1;
    sdesc.SampleDesc.Quality = 0;

    ID3D11Texture2D *staging = nullptr;
    hr = g_dev->CreateTexture2D(&sdesc, nullptr, &staging);
    if (FAILED(hr) || !staging) { bb->Release(); return false; }
    g_ctx->CopyResource(staging, bb);
    bb->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) { staging->Release(); return false; }

    /* Crop to the 16:9 game viewport (same letterbox math as overlay) and convert to 32bpp BGRA */
    int sw = (int)desc.Width, sh = (int)desc.Height;
    float aspect = 480.0f / 272.0f;
    int gw = sw, gh = (int)(sw / aspect);
    if (gh > sh) { gh = sh; gw = (int)(sh * aspect); }
    int gx0 = (sw - gw) / 2, gy0 = (sh - gh) / 2;
    if (gw <= 0 || gh <= 0) { gx0 = 0; gy0 = 0; gw = sw; gh = sh; }
    /* Crop out bottom 28% dialogue box + portrait frame so preview is 100% pure scenery */
    gh = (gh * 72) / 100;
    if (gh < 16) gh = 16;

    bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    std::vector<uint8_t> bgra((size_t)gw * (size_t)gh * 4u);
    const uint8_t *src = (const uint8_t *)mapped.pData;
    for (int y = 0; y < gh; y++) {
        const uint8_t *srow = src + (size_t)(gy0 + y) * mapped.RowPitch + (size_t)gx0 * 4u;
        uint8_t *drow = bgra.data() + (size_t)y * (size_t)gw * 4u;
        if (is_bgra) {
            for (int x = 0; x < gw; x++) {
                drow[x*4+0] = srow[x*4+0];
                drow[x*4+1] = srow[x*4+1];
                drow[x*4+2] = srow[x*4+2];
                drow[x*4+3] = 255;
            }
        } else {
            for (int x = 0; x < gw; x++) {
                drow[x*4+0] = srow[x*4+2];
                drow[x*4+1] = srow[x*4+1];
                drow[x*4+2] = srow[x*4+0];
                drow[x*4+3] = 255;
            }
        }
    }
    g_ctx->Unmap(staging, 0);
    staging->Release();

    /* Encode scaled PNG with WIC */
    bool ok = false;
    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    std::vector<wchar_t> wpath((size_t)wlen);
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath.data(), wlen);

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co = SUCCEEDED(co_hr);
    IWICImagingFactory *fac = nullptr;
    IWICBitmap *bmp = nullptr;
    IWICBitmapScaler *scaler = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapEncoder *enc = nullptr;
    IWICBitmapFrameEncode *frame = nullptr;

    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    if (SUCCEEDED(hr)) hr = fac->CreateBitmapFromMemory((UINT)gw, (UINT)gh, GUID_WICPixelFormat32bppBGRA, (UINT)(gw * 4), (UINT)bgra.size(), bgra.data(), &bmp);
    if (SUCCEEDED(hr)) hr = fac->CreateBitmapScaler(&scaler);
    if (SUCCEEDED(hr)) hr = scaler->Initialize(bmp, (UINT)dst_w, (UINT)dst_h, WICBitmapInterpolationModeFant);
    if (SUCCEEDED(hr)) hr = fac->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(wpath.data(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)dst_w, (UINT)dst_h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&pf);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(scaler, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (SUCCEEDED(hr)) ok = true;

    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (scaler) scaler->Release();
    if (bmp) bmp->Release();
    if (fac) fac->Release();
    if (did_co) CoUninitialize();
    return ok;
}

static void refresh_save_slots(void) {
    release_slot_icons();
    psp_text_hook_shutdown();
    g_slots.clear();
    g_slots_dirty = false;

    const char *sd_root = psp_io_get_savedata_root();
    const char *game_prefix = "ULJS00460";
    const size_t prefix_len = strlen(game_prefix);

    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/PSP/SAVEDATA/%s*",
             sd_root, game_prefix);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
                continue;
            if (strncmp(fd.cFileName, game_prefix, prefix_len) != 0) continue;

            SaveSlotEntry e;
            e.dir_name = fd.cFileName;
            e.slot_name = fd.cFileName + prefix_len;
            if (e.slot_name.empty()) e.slot_name = "(root)";

            char dir_buf[512];
            snprintf(dir_buf, sizeof(dir_buf), "%s/PSP/SAVEDATA/%s",
                     sd_root, fd.cFileName);
            e.full_dir = dir_buf;

            char sfo_path[512];
            snprintf(sfo_path, sizeof(sfo_path), "%s/PARAM.SFO", dir_buf);

            char title[128] = {0}, sd_title[128] = {0}, detail[1024] = {0};
            int cmode = 0;
            psp_sfo_read_metadata(sfo_path, title, sizeof(title),
                                  sd_title, sizeof(sd_title),
                                  detail, sizeof(detail), &cmode);
            e.title = title;
            e.sd_title = sd_title;
            e.detail = detail;
            e.crypt_mode = cmode;

            e.data_size = 0;
            e.modified_str = "-";
            if (!probe_main_file(dir_buf, e.main_file, e.data_size, e.modified_str)) {
                char tbuf[32];
                format_filetime(&fd.ftLastWriteTime, tbuf, sizeof(tbuf));
                e.modified_str = tbuf;
            }

            /* Check if encrypted: SYSTEM.BIN plaintext is 324896 vs 324912 encrypted;
             * more generally, check if PARAM.SFO has SAVEDATA_FILE_LIST hash matching */
            e.is_encrypted = false;
            if (!e.main_file.empty() && cmode > 0) {
                if (e.main_file == "SYSTEM.BIN") {
                    e.is_encrypted = (e.data_size == 324912);
                } else {
                    int dummy_mode = cmode;
                    uint8_t hash[16];
                    if (psp_sfo_read_crypto_info(sfo_path, e.main_file.c_str(),
                                                 &dummy_mode, hash) == 0) {
                        /* Presence of SAVEDATA_FILE_LIST entry + 16-byte aligned size */
                        e.is_encrypted = ((e.data_size & 0xF) == 0 && e.data_size > 16);
                    }
                }
            }

            e.icon_srv = nullptr;
            e.icon_w = 0;
            e.icon_h = 0;
            char icon_path[512];
            snprintf(icon_path, sizeof(icon_path), "%s/ICON0.PNG", dir_buf);
            e.icon_srv = load_png_srv(icon_path, &e.icon_w, &e.icon_h);

            g_slots.push_back(std::move(e));
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    if (g_selected_idx >= (int)g_slots.size()) {
        g_selected_idx = g_slots.empty() ? -1 : 0;
    } else if (g_selected_idx < 0 && !g_slots.empty()) {
        g_selected_idx = 0;
    }
}

static bool backup_save_slot(const SaveSlotEntry &entry, std::string &out_msg) {
    SYSTEMTIME st;
    GetLocalTime(&st);

    const char *sd_root = psp_io_get_savedata_root();
    char dst_dir[512];
    snprintf(dst_dir, sizeof(dst_dir),
             "%s/PSP/SAVEDATA_BACKUP/%04u%02u%02u_%02u%02u%02u_%s",
             sd_root, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond, entry.dir_name.c_str());
    ensure_dir_recursive_win(dst_dir);

    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", entry.full_dir.c_str());
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        out_msg = "Backup failed: cannot open source directory.";
        return false;
    }

    int copied = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char src_file[512], dst_file[512];
        snprintf(src_file, sizeof(src_file), "%s/%s",
                 entry.full_dir.c_str(), fd.cFileName);
        snprintf(dst_file, sizeof(dst_file), "%s/%s",
                 dst_dir, fd.cFileName);
        if (CopyFileA(src_file, dst_file, FALSE)) {
            copied++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    char msg[600];
    snprintf(msg, sizeof(msg), "Backed up %d file(s) to %s", copied, dst_dir);
    out_msg = msg;
    return copied > 0;
}

static void apply_srw_hud_style(void) {
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowRounding    = 0.0f;
    st.ChildRounding     = 2.0f;
    st.FrameRounding     = 2.0f;
    st.GrabRounding      = 2.0f;
    st.PopupRounding     = 2.0f;
    st.ScrollbarRounding = 2.0f;
    st.TabRounding       = 2.0f;
    st.WindowBorderSize  = 0.0f;
    st.FrameBorderSize   = 1.0f;
    st.PopupBorderSize   = 1.0f;
    st.WindowPadding     = ImVec2(18.0f, 14.0f);
    st.FramePadding      = ImVec2(10.0f, 6.0f);
    st.ItemSpacing       = ImVec2(10.0f, 8.0f);

    ImVec4 *c = st.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.92f, 0.98f, 1.00f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.55f, 0.78f, 0.86f, 0.85f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.02f, 0.07f, 0.11f, 0.00f); /* Drawn via custom chamfer panel */
    c[ImGuiCol_ChildBg]              = ImVec4(0.02f, 0.08f, 0.13f, 0.55f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.03f, 0.10f, 0.16f, 0.96f);
    c[ImGuiCol_Border]               = ImVec4(0.24f, 0.88f, 0.94f, 0.65f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.05f, 0.16f, 0.24f, 0.88f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.09f, 0.30f, 0.42f, 0.95f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.14f, 0.46f, 0.60f, 1.00f);
    c[ImGuiCol_TitleBg]              = ImVec4(0.03f, 0.12f, 0.19f, 0.96f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.05f, 0.20f, 0.30f, 0.98f);
    c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.02f, 0.08f, 0.13f, 0.85f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.02f, 0.07f, 0.11f, 0.60f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.14f, 0.48f, 0.60f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.22f, 0.72f, 0.84f, 0.95f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.30f, 0.92f, 0.98f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.30f, 0.95f, 1.00f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.24f, 0.88f, 0.94f, 0.95f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.45f, 0.98f, 1.00f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.06f, 0.22f, 0.32f, 0.92f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.14f, 0.48f, 0.62f, 0.98f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.22f, 0.75f, 0.88f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.08f, 0.28f, 0.38f, 0.88f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.14f, 0.48f, 0.62f, 0.95f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.22f, 0.72f, 0.85f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.24f, 0.82f, 0.90f, 0.45f);
    c[ImGuiCol_Tab]                  = ImVec4(0.04f, 0.16f, 0.24f, 0.88f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.14f, 0.48f, 0.62f, 0.96f);
    c[ImGuiCol_TabActive]            = ImVec4(0.16f, 0.58f, 0.72f, 1.00f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.04f, 0.18f, 0.26f, 0.95f);
    c[ImGuiCol_TableBorderStrong]    = ImVec4(0.24f, 0.82f, 0.90f, 0.55f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(0.16f, 0.52f, 0.62f, 0.30f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0.02f, 0.08f, 0.13f, 0.55f);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(0.04f, 0.12f, 0.18f, 0.65f);
    c[ImGuiCol_NavHighlight]         = ImVec4(0.30f, 0.95f, 1.00f, 1.00f);
}

static void draw_srw_chamfer_panel(ImDrawList *dl, ImVec2 p0, ImVec2 p1, float cut,
                                   ImU32 fill_col, ImU32 border_col, ImU32 accent_col) {
    ImVec2 pts[8] = {
        ImVec2(p0.x + cut, p0.y),
        ImVec2(p1.x - cut, p0.y),
        ImVec2(p1.x,       p0.y + cut),
        ImVec2(p1.x,       p1.y - cut),
        ImVec2(p1.x - cut, p1.y),
        ImVec2(p0.x + cut, p1.y),
        ImVec2(p0.x,       p1.y - cut),
        ImVec2(p0.x,       p0.y + cut)
    };
    dl->AddConvexPolyFilled(pts, 8, fill_col);

    /* Subtle horizontal scanline grid inside panel */
    for (float y = p0.y + 6.0f; y < p1.y - 4.0f; y += 5.0f) {
        dl->AddLine(ImVec2(p0.x + 4.0f, y), ImVec2(p1.x - 4.0f, y),
                    IM_COL32(60, 232, 240, 9), 1.0f);
    }

    /* Outer soft cyan glow + crisp border */
    ImU32 glow = (border_col & 0x00FFFFFFu) | 0x44000000u;
    dl->AddPolyline(pts, 8, glow, ImDrawFlags_Closed, 4.5f);
    dl->AddPolyline(pts, 8, border_col, ImDrawFlags_Closed, 1.8f);

    /* Metallic top/bottom accent strips (SRW Z2 HUD detail) */
    float bar_w = (p1.x - p0.x) * 0.22f;
    dl->AddLine(ImVec2(p0.x + cut + 4.0f, p0.y + 2.0f),
                ImVec2(p0.x + cut + bar_w, p0.y + 2.0f), accent_col, 2.5f);
    dl->AddLine(ImVec2(p1.x - cut - bar_w, p1.y - 2.0f),
                ImVec2(p1.x - cut - 4.0f, p1.y - 2.0f), accent_col, 2.5f);
}

static void draw_outlined_text(ImDrawList *dl, ImFont *font, float fsz,
                               ImVec2 pos, ImU32 col, const char *text) {
    if (!text || !text[0]) return;
    float o = (fsz >= 22.0f) ? 1.8f : 1.2f;
    ImU32 blk = IM_COL32(0, 0, 0, 235);
    dl->AddText(font, fsz, ImVec2(pos.x - o, pos.y),     blk, text);
    dl->AddText(font, fsz, ImVec2(pos.x + o, pos.y),     blk, text);
    dl->AddText(font, fsz, ImVec2(pos.x,     pos.y - o), blk, text);
    dl->AddText(font, fsz, ImVec2(pos.x,     pos.y + o), blk, text);
    dl->AddText(font, fsz, ImVec2(pos.x + o, pos.y + o), IM_COL32(0, 0, 0, 175), text);
    dl->AddText(font, fsz, pos, col, text);
}

static bool hit_rect_click(const char *id, ImVec2 p0, ImVec2 p1, bool *out_hover) {
    ImGui::SetCursorScreenPos(p0);
    float w = p1.x - p0.x;
    float h = p1.y - p0.y;
    if (w < 4.0f) w = 4.0f;
    if (h < 4.0f) h = 4.0f;
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (out_hover) *out_hover = ImGui::IsItemHovered();
    return clicked;
}

static void draw_console_focus_bar(ImDrawList *dl, float x, float y, float w, float h, bool focused) {
    if (!focused) return;
    dl->AddRectFilled(ImVec2(x - 10.0f, y - 3.0f), ImVec2(x + w, y + h + 3.0f),
                      IM_COL32(45, 220, 240, 42), 4.0f);
    dl->AddRectFilled(ImVec2(x - 10.0f, y - 3.0f), ImVec2(x - 5.0f, y + h + 3.0f),
                      IM_COL32(95, 248, 255, 235), 2.0f);
}

static bool draw_console_radio(ImDrawList *dl, ImFont *font, float fsz,
                               const char *id, ImVec2 pos, const char *label,
                               bool selected, bool focused) {
    float r = fsz * 0.42f;
    ImVec2 center(pos.x + r + 2.0f, pos.y + fsz * 0.52f);
    ImVec2 tsz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, label);
    bool hov = false;
    bool clk = hit_rect_click(id, pos, ImVec2(pos.x + r * 2.0f + 14.0f + tsz.x, pos.y + fsz + 4.0f), &hov);

    ImU32 ring_col = (selected || hov || focused) ? IM_COL32(110, 250, 255, 255)
                                                  : IM_COL32(235, 245, 250, 235);
    /* Outer black outline + crisp ring */
    dl->AddCircle(center, r + 1.5f, IM_COL32(0, 0, 0, 220), 24, 3.0f);
    dl->AddCircle(center, r, ring_col, 24, 2.4f);
    if (selected) {
        dl->AddCircleFilled(center, r * 0.52f, IM_COL32(110, 250, 255, 255), 20);
    }
    draw_outlined_text(dl, font, fsz, ImVec2(pos.x + r * 2.0f + 12.0f, pos.y),
                       (selected || hov) ? IM_COL32(255, 255, 255, 255) : IM_COL32(225, 238, 244, 235),
                       label);
    return clk;
}

static bool draw_console_checkbox(ImDrawList *dl, ImFont *font, float fsz,
                                  const char *id, ImVec2 pos, float row_w,
                                  const char *label, bool checked, bool focused, bool *out_hov) {
    float box = fsz * 0.82f;
    ImVec2 b0(pos.x + 2.0f, pos.y + (fsz - box) * 0.52f);
    ImVec2 b1(b0.x + box, b0.y + box);
    bool hov = false;
    bool clk = hit_rect_click(id, pos, ImVec2(pos.x + row_w, pos.y + fsz + 4.0f), &hov);
    if (out_hov) *out_hov = hov;

    ImU32 bdr = (checked || hov || focused) ? IM_COL32(110, 250, 255, 255)
                                            : IM_COL32(238, 246, 250, 235);
    dl->AddRect(ImVec2(b0.x - 1.5f, b0.y - 1.5f), ImVec2(b1.x + 1.5f, b1.y + 1.5f),
                IM_COL32(0, 0, 0, 220), 0.0f, 0, 3.0f);
    dl->AddRect(b0, b1, bdr, 0.0f, 0, 2.4f);
    if (checked) {
        float pad = box * 0.22f;
        dl->AddRectFilled(ImVec2(b0.x + pad, b0.y + pad), ImVec2(b1.x - pad, b1.y - pad),
                          IM_COL32(95, 248, 255, 255), 1.0f);
    }
    draw_outlined_text(dl, font, fsz, ImVec2(b1.x + 14.0f, pos.y),
                       (focused || hov) ? IM_COL32(255, 255, 255, 255) : IM_COL32(235, 245, 250, 240),
                       label);
    return clk;
}

static int draw_console_stepper(ImDrawList *dl, ImFont *font, float fsz,
                                const char *id_base, ImVec2 pos, float val_x, float val_w,
                                const char *label, const char *val_str, bool focused, bool *out_hov) {
    int delta = 0;
    bool hov_row = false;
    char id_l[48], id_r[48], id_row[48];
    snprintf(id_l, sizeof(id_l), "%s_L", id_base);
    snprintf(id_r, sizeof(id_r), "%s_R", id_base);
    snprintf(id_row, sizeof(id_row), "%s_H", id_base);

    draw_outlined_text(dl, font, fsz, pos,
                       focused ? IM_COL32(255, 255, 255, 255) : IM_COL32(235, 245, 250, 240),
                       label);

    float arrow_w = fsz * 1.1f;
    bool hov_l = false, hov_r = false;
    if (hit_rect_click(id_l, ImVec2(val_x, pos.y), ImVec2(val_x + arrow_w, pos.y + fsz + 4.0f), &hov_l)) {
        delta = -1;
    }
    if (hit_rect_click(id_r, ImVec2(val_x + val_w - arrow_w, pos.y), ImVec2(val_x + val_w, pos.y + fsz + 4.0f), &hov_r)) {
        delta = +1;
    }
    /* Clicking or hovering the label area also focuses the row */
    hit_rect_click(id_row, pos, ImVec2(val_x - 6.0f, pos.y + fsz + 4.0f), &hov_row);
    if (out_hov) *out_hov = (hov_row || hov_l || hov_r);

    ImU32 col_l = (hov_l || focused) ? IM_COL32(105, 250, 255, 255) : IM_COL32(200, 225, 235, 220);
    ImU32 col_r = (hov_r || focused) ? IM_COL32(105, 250, 255, 255) : IM_COL32(200, 225, 235, 220);
    draw_outlined_text(dl, font, fsz, ImVec2(val_x, pos.y), col_l, "<");
    draw_outlined_text(dl, font, fsz, ImVec2(val_x + val_w - arrow_w * 0.65f, pos.y), col_r, ">");

    /* UTF-8 safe ellipsis truncation & clip rect so long BGM/Mech names never overflow < > */
    float clip_x0 = val_x + arrow_w + 3.0f;
    float clip_x1 = val_x + val_w - arrow_w - 3.0f;
    float max_tw  = clip_x1 - clip_x0;
    char trunc_buf[128];
    const char *draw_str = val_str;
    ImVec2 vsz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, val_str);
    if (max_tw > 16.0f && vsz.x > max_tw) {
        size_t len = strlen(val_str);
        if (len >= sizeof(trunc_buf) - 4) len = sizeof(trunc_buf) - 5;
        memcpy(trunc_buf, val_str, len);
        trunc_buf[len] = '\0';
        while (len > 0) {
            /* Step back by 1 full UTF-8 codepoint */
            do { len--; } while (len > 0 && ((unsigned char)trunc_buf[len] & 0xC0u) == 0x80u);
            trunc_buf[len] = '.';
            trunc_buf[len + 1] = '.';
            trunc_buf[len + 2] = '.';
            trunc_buf[len + 3] = '\0';
            vsz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, trunc_buf);
            if (vsz.x <= max_tw) break;
        }
        draw_str = trunc_buf;
    }
    float vx = val_x + (val_w - vsz.x) * 0.5f;
    if (max_tw > 8.0f) {
        if (vx < clip_x0) vx = clip_x0;
        dl->PushClipRect(ImVec2(clip_x0, pos.y - 3.0f), ImVec2(clip_x1, pos.y + fsz + 5.0f), true);
    }
    draw_outlined_text(dl, font, fsz, ImVec2(vx, pos.y),
                       focused ? IM_COL32(125, 252, 255, 255) : IM_COL32(255, 255, 255, 255),
                       draw_str);
    if (max_tw > 8.0f) dl->PopClipRect();
    return delta;
}

/* Draws a clickable cyan button pill in the center of a stepper row and returns true if clicked */
static bool draw_sb_clickable_pill(ImDrawList *dl, const char *id, float vx, float vw, float ry, float fsz) {
    float arrow_w = fsz * 1.1f;
    float x0 = vx + arrow_w + 2.0f;
    float x1 = vx + vw - arrow_w - 2.0f;
    if (x1 <= x0 + 8.0f) return false;
    bool mid_hov = false;
    bool clicked = hit_rect_click(id, ImVec2(x0, ry - 2.0f), ImVec2(x1, ry + fsz + 3.0f), &mid_hov);
    dl->AddRectFilled(ImVec2(x0, ry - 2.0f), ImVec2(x1, ry + fsz + 3.0f),
                      mid_hov ? IM_COL32(28, 128, 152, 165) : IM_COL32(12, 54, 72, 115), 4.0f);
    dl->AddRect(ImVec2(x0, ry - 2.0f), ImVec2(x1, ry + fsz + 3.0f),
                mid_hov ? IM_COL32(120, 245, 255, 240) : IM_COL32(70, 200, 220, 145), 4.0f, 0, mid_hov ? 1.4f : 1.0f);
    return clicked;
}

static void draw_srw_header(const char *title) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float r = 4.0f;
    float cy = p.y + ImGui::GetTextLineHeight() * 0.5f;
    /* Left glowing cyan dot */
    dl->AddCircleFilled(ImVec2(p.x + r + 2.0f, cy), r + 2.5f, IM_COL32(60, 232, 240, 75));
    dl->AddCircleFilled(ImVec2(p.x + r + 2.0f, cy), r, IM_COL32(110, 250, 255, 255));
    ImGui::SetCursorScreenPos(ImVec2(p.x + r * 2.0f + 10.0f, p.y));
    ImGui::TextColored(ImVec4(0.45f, 0.96f, 1.00f, 1.0f), "%s", title);
    ImVec2 t_end = ImGui::GetItemRectMax();
    /* Right glowing cyan dot */
    dl->AddCircleFilled(ImVec2(t_end.x + 10.0f, cy), r + 2.5f, IM_COL32(60, 232, 240, 75));
    dl->AddCircleFilled(ImVec2(t_end.x + 10.0f, cy), r, IM_COL32(110, 250, 255, 255));
}

static std::string find_next_new_slot_name(void) {
    for (int n = 1; n <= 99; n++) {
        char buf[16];
        snprintf(buf, sizeof(buf), "S%03d", n);
        bool exists = false;
        for (const auto &s : g_slots) {
            if (s.slot_name == buf) { exists = true; break; }
        }
        if (!exists) return std::string(buf);
    }
    return "S099";
}

int psp_overlay_init(HWND hwnd, void *d3d_dev, void *d3d_ctx) {
    if (g_inited || !hwnd || !d3d_dev || !d3d_ctx) return 0;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr; /* Keep workspace clean of imgui.ini */
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    apply_srw_hud_style();

    /* Load Vietnamese/Latin base font + merge Japanese font so both UI i18n and PARAM.SFO render cleanly */
    bool base_loaded = false;
    static const char *latin_vi_fonts[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf"
    };
    for (const char *fpath : latin_vi_fonts) {
        if (GetFileAttributesA(fpath) != INVALID_FILE_ATTRIBUTES) {
            if (io.Fonts->AddFontFromFileTTF(fpath, 17.5f, nullptr,
                                             io.Fonts->GetGlyphRangesVietnamese())) {
                base_loaded = true;
                break;
            }
        }
    }

    static const char *jp_fonts[] = {
        "C:\\Windows\\Fonts\\YuGothM.ttc",
        "C:\\Windows\\Fonts\\YuGothR.ttc",
        "C:\\Windows\\Fonts\\meiryo.ttc",
        "C:\\Windows\\Fonts\\msgothic.ttc"
    };
    for (const char *fpath : jp_fonts) {
        if (GetFileAttributesA(fpath) != INVALID_FILE_ATTRIBUTES) {
            ImFontConfig cfg;
            cfg.MergeMode = base_loaded;
            if (io.Fonts->AddFontFromFileTTF(fpath, 17.0f, &cfg,
                                             io.Fonts->GetGlyphRangesJapanese())) {
                break;
            }
        }
    }

    /* Load a crisp Bold font (28px) for the Direct-Drawn Console UI on DataInstall */
    bool bold_loaded = false;
    static const char *bold_vi_fonts[] = {
        "C:\\Windows\\Fonts\\segoeuib.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
        "C:\\Windows\\Fonts\\segoeui.ttf"
    };
    for (const char *fpath : bold_vi_fonts) {
        if (GetFileAttributesA(fpath) != INVALID_FILE_ATTRIBUTES) {
            g_font_bold = io.Fonts->AddFontFromFileTTF(fpath, 28.0f, nullptr,
                                                       io.Fonts->GetGlyphRangesVietnamese());
            if (g_font_bold) {
                bold_loaded = true;
                break;
            }
        }
    }
    if (bold_loaded) {
        static const char *bold_jp_fonts[] = {
            "C:\\Windows\\Fonts\\YuGothB.ttc",
            "C:\\Windows\\Fonts\\meiryob.ttc",
            "C:\\Windows\\Fonts\\YuGothM.ttc",
            "C:\\Windows\\Fonts\\msgothic.ttc"
        };
        for (const char *fpath : bold_jp_fonts) {
            if (GetFileAttributesA(fpath) != INVALID_FILE_ATTRIBUTES) {
                ImFontConfig bcfg;
                bcfg.MergeMode = true;
                if (io.Fonts->AddFontFromFileTTF(fpath, 27.0f, &bcfg,
                                                 io.Fonts->GetGlyphRangesJapanese())) {
                    break;
                }
            }
        }
    }

    load_ui_lang(psp_config_get()->ui_lang);
    psp_io_set_lang_pack(psp_config_get()->game_pack);
    psp_text_hook_init();

    if (!ImGui_ImplWin32_Init(hwnd)) {
        ImGui::DestroyContext();
        return -1;
    }
    if (!ImGui_ImplDX11_Init(static_cast<ID3D11Device *>(d3d_dev),
                             static_cast<ID3D11DeviceContext *>(d3d_ctx))) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return -1;
    }

    g_dev = static_cast<ID3D11Device *>(d3d_dev);
    g_ctx = static_cast<ID3D11DeviceContext *>(d3d_ctx);
    {
        int bw = 0, bh = 0;
        g_bg_vortex_srv = load_png_srv("extracted_assets/sprites/UI/TITLE_SPACE_VORTEX_BG.png", &bw, &bh);
        if (!g_bg_vortex_srv) {
            g_bg_vortex_srv = load_png_srv_from_iso("/PSP_GAME/INSDIR/PIC1.PNG", &bw, &bh);
            if (!g_bg_vortex_srv) {
                g_bg_vortex_srv = load_png_srv_from_iso("/PSP_GAME/PIC1.PNG", &bw, &bh);
            }
        }
        g_bg_install_srv = load_png_srv("extracted_assets/sprites/UI/INSTALL_BG_deswiz.png", &bw, &bh);
        if (!g_bg_install_srv) {
            g_bg_install_srv = load_install_bg_from_iso(&bw, &bh);
        }
    }
    g_inited = true;
    g_open = false;
    g_slots_dirty = true;
    return 0;
}

void psp_overlay_shutdown(void) {
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        if (g_sd_state == PSP_SD_DIALOG_PENDING) {
            g_sd_state = PSP_SD_DIALOG_CANCELLED;
        }
    }
    if (!g_inited) return;
    release_slot_icons();
    psp_text_hook_shutdown();
    if (g_bg_vortex_srv) {
        g_bg_vortex_srv->Release();
        g_bg_vortex_srv = nullptr;
    }
    if (g_bg_install_srv) {
        g_bg_install_srv->Release();
        g_bg_install_srv = nullptr;
    }
    if (g_tbg_preview_srv) {
        g_tbg_preview_srv->Release();
        g_tbg_preview_srv = nullptr;
    }
    for (int i = 0; i < 778; i++) {
        if (g_mech_icon_srvs[i]) {
            g_mech_icon_srvs[i]->Release();
            g_mech_icon_srvs[i] = nullptr;
        }
        g_mech_icon_tried[i] = 0;
    }
    g_tbg_preview_id = -1;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_dev = nullptr;
    g_ctx = nullptr;
    g_inited = false;
    g_open = false;
    g_slots.clear();
}

int psp_overlay_sd_begin(int mode, const char *game_name,
                         const char *default_slot, const char *file_name) {
    const char *auto_env = getenv("SRWZ2_AUTO_STAGE");
    if (auto_env && atoi(auto_env) > 0) return 0;

    std::lock_guard<std::mutex> lk(g_sd_mtx);
    if (!g_inited) return 0;

    g_sd_mode = mode;
    g_sd_game_name = (game_name && game_name[0]) ? game_name : "ULJS00460";
    g_sd_file_name = (file_name && file_name[0]) ? file_name : "STAGE.BIN";
    snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s",
             (default_slot && default_slot[0]) ? default_slot : "S001");
    g_sd_result_slot.clear();
    g_sd_state = PSP_SD_DIALOG_PENDING;
    g_requested_tab = PSP_OVERLAY_TAB_SAVES;
    g_open = true;
    g_slots_dirty = true;
    return 1;
}

int psp_overlay_sd_poll(char *out_slot, size_t cap) {
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    if (g_sd_state == PSP_SD_DIALOG_CONFIRMED && out_slot && cap > 0) {
        snprintf(out_slot, cap, "%s", g_sd_result_slot.c_str());
    }
    return (int)g_sd_state;
}

void psp_overlay_sd_end(void) {
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    g_sd_state = PSP_SD_DIALOG_NONE;
    g_sd_result_slot.clear();
}

LRESULT psp_overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int *handled) {
    if (handled) *handled = 0;
    if (!g_inited || !g_open) return 0;

    /* Always let F9 pass through to toggle overlay off */
    if (msg == WM_KEYDOWN && wp == VK_F9) return 0;

    LRESULT res = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
    if (res) {
        if (handled) *handled = 1;
        return res;
    }

    /* When overlay is open, capture mouse/key input so game doesn't receive it */
    if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
        (msg >= WM_KEYFIRST && msg <= WM_KEYLAST)) {
        if (handled) *handled = 1;
        return 0;
    }
    return 0;
}

static void render_tab_graphics(void) {
    ImGui::Spacing();
    int use_gpu = psp_window_get_use_gpu();
    ImGui::TextColored(ImVec4(0.40f, 0.92f, 0.98f, 1.0f), "%s", tr("lbl_backend"));
    if (ImGui::RadioButton("GPU (Direct3D 11)", use_gpu == 1)) {
        psp_window_set_use_gpu(1);
        psp_config_save(NULL);
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("CPU (Software 1x)", use_gpu == 0)) {
        psp_window_set_use_gpu(0);
        psp_config_save(NULL);
    }

    ImGui::Spacing();
    if (use_gpu) {
        int scale = psp_window_get_gpu_scale();
        ImGui::SetNextItemWidth(240.0f);
        if (ImGui::SliderInt(tr("lbl_scale"), &scale, 1, 4, "%dx")) {
            psp_window_set_gpu_scale(scale);
            psp_config_save(NULL);
        }
    }

    int fmode = psp_window_get_filter();
    int fcnt = psp_window_filter_count();
    ImGui::SetNextItemWidth(240.0f);
    if (ImGui::BeginCombo(tr("lbl_filter"), psp_window_filter_name(fmode))) {
        for (int i = 0; i < fcnt; i++) {
            bool sel = (i == fmode);
            if (ImGui::Selectable(psp_window_filter_name(i), sel)) {
                psp_window_set_filter(i);
                psp_config_save(NULL);
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::Spacing();
    bool fs = psp_window_is_fullscreen() != 0;
    if (ImGui::Checkbox(tr("lbl_fullscreen"), &fs)) {
        psp_window_set_fullscreen(fs ? 1 : 0);
        psp_config_save(NULL);
    }

    bool vs = psp_window_get_vsync() != 0;
    if (ImGui::Checkbox(tr("lbl_vsync"), &vs)) {
        psp_window_set_vsync(vs ? 1 : 0);
        psp_config_save(NULL);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("%s", tr("lbl_hotkeys"));
}

static void render_tab_audio(psp_pc_config *cfg) {
    ImGui::Spacing();
    bool muted = cfg->muted != 0;
    if (ImGui::Checkbox(tr("lbl_mute"), &muted)) {
        cfg->muted = muted ? 1 : 0;
        psp_config_save(NULL);
    }
    ImGui::Spacing();
    int master_pct = (int)(cfg->master_vol * 100.0f + 0.5f);
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::SliderInt(tr("lbl_master_vol"), &master_pct, 0, 100, "%d%%")) {
        cfg->master_vol = (float)master_pct / 100.0f;
        psp_config_save(NULL);
    }
    int bgm_pct = (int)(cfg->bgm_vol * 100.0f + 0.5f);
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::SliderInt(tr("lbl_bgm_vol"), &bgm_pct, 0, 100, "%d%%")) {
        cfg->bgm_vol = (float)bgm_pct / 100.0f;
        psp_config_save(NULL);
    }
    int se_pct = (int)(cfg->se_vol * 100.0f + 0.5f);
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::SliderInt(tr("lbl_se_vol"), &se_pct, 0, 100, "%d%%")) {
        cfg->se_vol = (float)se_pct / 100.0f;
        psp_config_save(NULL);
    }
}

static void render_tab_language(psp_pc_config *cfg) {
    ImGui::Spacing();
    std::string cur_ui_lbl = cfg->ui_lang;
    for (const auto &opt : g_ui_langs) {
        if (opt.code == cfg->ui_lang) { cur_ui_lbl = opt.label; break; }
    }
    ImGui::SetNextItemWidth(250.0f);
    if (ImGui::BeginCombo(tr("lbl_ui_lang"), cur_ui_lbl.c_str())) {
        for (const auto &opt : g_ui_langs) {
            bool sel = (opt.code == cfg->ui_lang);
            if (ImGui::Selectable(opt.label.c_str(), sel)) {
                snprintf(cfg->ui_lang, sizeof(cfg->ui_lang), "%s", opt.code.c_str());
                load_ui_lang(opt.code);
                psp_config_save(NULL);
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::Spacing();
    std::string cur_pack_lbl = cfg->game_pack;
    const LangPackInfo *active_pack = nullptr;
    for (const auto &pk : g_lang_packs) {
        if (pk.id == cfg->game_pack) {
            cur_pack_lbl = pk.name;
            active_pack = &pk;
            break;
        }
    }
    ImGui::SetNextItemWidth(250.0f);
    if (ImGui::BeginCombo(tr("lbl_game_pack"), cur_pack_lbl.c_str())) {
        for (const auto &pk : g_lang_packs) {
            bool sel = (pk.id == cfg->game_pack);
            if (ImGui::Selectable(pk.name.c_str(), sel)) {
                snprintf(cfg->game_pack, sizeof(cfg->game_pack), "%s", pk.id.c_str());
                psp_io_set_lang_pack(cfg->game_pack);
                psp_text_hook_load_pack(cfg->game_pack);
                psp_config_save(NULL);
                g_status_msg = "Active Game Language Pack: " + pk.name;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("btn_refresh"))) {
        refresh_languages_and_packs();
    }

    if (active_pack) {
        ImGui::TextDisabled("ID: %s | Author: %s | Ver: %s",
                            active_pack->id.c_str(),
                            active_pack->author.c_str(),
                            active_pack->version.c_str());
        if (!active_pack->desc.empty()) {
            ImGui::TextWrapped("%s", active_pack->desc.c_str());
        }
    }
    ImGui::TextWrapped("%s", tr("lbl_lang_hint"));

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.40f, 0.92f, 0.98f, 1.0f), "%s", tr("lbl_sys_section"));
    bool vdi = cfg->virtual_data_install != 0;
    if (ImGui::Checkbox(tr("lbl_virtual_di"), &vdi)) {
        cfg->virtual_data_install = vdi ? 1 : 0;
        psp_config_save(NULL);
    }
    bool idi = cfg->intercept_datainstall != 0;
    if (ImGui::Checkbox(tr("lbl_intercept_di"), &idi)) {
        cfg->intercept_datainstall = idi ? 1 : 0;
        psp_config_save(NULL);
    }
    bool hdt = cfg->hd_textures != 0;
    if (ImGui::Checkbox(tr("lbl_hd_tex"), &hdt)) {
        cfg->hd_textures = hdt ? 1 : 0;
        psp_config_save(NULL);
    }
    bool dmp = cfg->dump_textures != 0;
    if (ImGui::Checkbox(tr("lbl_dump_tex"), &dmp)) {
        cfg->dump_textures = dmp ? 1 : 0;
        psp_config_save(NULL);
    }
    bool htx = cfg->hd_text_hook != 0;
    if (ImGui::Checkbox(tr("lbl_hd_text"), &htx)) {
        cfg->hd_text_hook = htx ? 1 : 0;
        psp_config_save(NULL);
    }
    bool dtx = cfg->dump_text != 0;
    if (ImGui::Checkbox(tr("lbl_dump_text"), &dtx)) {
        cfg->dump_text = dtx ? 1 : 0;
        psp_config_save(NULL);
    }
    if (ImGui::Button(tr("btn_test_hd_text"))) {
        psp_text_hook_trigger_preview(240);
        g_status_msg = "HD Text Hook preview active (~4s) | Loaded entries: " +
                       std::to_string(psp_text_hook_entry_count());
    }
}

void psp_overlay_render(int client_w, int client_h) {
    if (!g_inited || !g_ctx || client_w <= 0 || client_h <= 0) return;

    int cap_tbg = psp_sandbox_poll_tbg_capture_frame();
    if (cap_tbg >= 0) {
        CreateDirectoryA("extracted_assets", nullptr);
        CreateDirectoryA("extracted_assets/tbg_previews", nullptr);
        char cap_path[260];
        snprintf(cap_path, sizeof(cap_path), "extracted_assets/tbg_previews/tbg_%03d.png", cap_tbg);
        bool ok = save_backbuffer_png(cap_path, 320, 180);
        printf("[TBG-CAP] Saved %s (%s)\n", cap_path, ok ? "OK" : "FAIL");
        fflush(stdout);
    }

    static psp_hd_text_item hd_items[PSP_TEXT_HOOK_MAX_ITEMS];
    int hd_count = psp_text_hook_snapshot(hd_items, PSP_TEXT_HOOK_MAX_ITEMS);
    bool sb_blackout = (!g_open && psp_sandbox_is_blackout() != 0);
    if (!g_open && hd_count <= 0 && !sb_blackout) return;

    if (g_slots_dirty) {
        refresh_save_slots();
    }
    if (g_lang_dirty) {
        refresh_languages_and_packs();
    }

    psp_pc_config *cfg = psp_config_get();
    if (g_loaded_ui_lang != cfg->ui_lang) {
        load_ui_lang(cfg->ui_lang);
    }

    bool sd_pending = false;
    int sd_mode = 0;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        sd_pending = (g_sd_state == PSP_SD_DIALOG_PENDING);
        sd_mode = g_sd_mode;
    }

    /* Match the exact 16:9 PSP viewport inside client_w x client_h */
    float gw = (float)client_w;
    float gh = gw * 272.0f / 480.0f;
    if (gh > (float)client_h) {
        gh = (float)client_h;
        gw = gh * 480.0f / 272.0f;
    }
    float gx0 = ((float)client_w - gw) * 0.5f;
    float gy0 = ((float)client_h - gh) * 0.5f;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    uint32_t gp = g_open ? poll_gamepad_ui_actions() : 0;
    if (!g_open) {
        g_gp_primed = false;
    }

    bool win_open = g_open;
    if (g_sb_picker_mode != 0) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (gp & GP_CANCEL)) {
            g_sb_picker_mode = 0;
        }
    } else if (!ImGui::GetIO().WantTextInput &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
         ((sd_pending || (g_from_datainstall && g_console_tab != 1)) &&
          ImGui::IsKeyPressed(ImGuiKey_X, false)) ||
         ((sd_pending || g_from_datainstall) && (gp & GP_CANCEL)))) {
        win_open = false;
    }

    ImDrawList *bg_dl = ImGui::GetBackgroundDrawList();

    /* ---- PHASE 3: HD TrueType UTF-8 Text Hook Render Pass ----
     * Drawn directly over the 4x D3D11 game frame (even when menu is closed). */
    if (hd_count > 0) {
        ImDrawList *fg_dl = ImGui::GetForegroundDrawList();
        ImFont *font = ImGui::GetFont();
        float sx = gw / 480.0f;
        float sy = gh / 272.0f;
        for (int i = 0; i < hd_count; i++) {
            const psp_hd_text_item &it = hd_items[i];
            float x = gx0 + it.psp_x * sx;
            float y = gy0 + it.psp_y * sy;
            float fsz = it.font_px * sy;
            if (fsz < 12.0f) fsz = 12.0f;
            float wrap_w = (it.max_w > 0) ? ((float)it.max_w * sx) : 0.0f;
            /* Crisp black drop shadow + bright foreground text */
            fg_dl->AddText(font, fsz, ImVec2(x + 1.5f, y + 1.5f),
                           IM_COL32(0, 0, 0, 220), it.utf8, nullptr, wrap_w);
            fg_dl->AddText(font, fsz, ImVec2(x, y),
                           (ImU32)it.rgba, it.utf8, nullptr, wrap_w);
        }
    }

    if (sb_blackout) {
        ImDrawList *fg_dl = ImGui::GetForegroundDrawList();
        fg_dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2((float)client_w, (float)client_h),
                             IM_COL32(0, 0, 0, 255));
    }

    const ImGuiWindowFlags hud_flags = ImGuiWindowFlags_NoTitleBar |
                                       ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoSavedSettings;

    if (!g_open) {
        /* Only HD Text Hook items were drawn this frame; skip menu windows */
    } else if (sd_pending) {
        /* ================================================================
         * MODE A: DIRECT-DRAWN / FRAMELESS CONSOLE SAVE / LOAD UI
         * Open transparent console layout below the game's Scenario banner,
         * bold outlined text, zero ImGui boxes or Windows buttons!
         * ================================================================ */
        if (sd_mode == 4 && g_bg_vortex_srv) {
            bg_dl->AddImage((ImTextureID)g_bg_vortex_srv,
                            ImVec2(gx0, gy0), ImVec2(gx0 + gw, gy0 + gh),
                            ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32(255, 255, 255, 115));
        }

        float sy = gh / 272.0f;
        float fsz_hdr  = 13.0f * sy;
        float fsz_slot = 10.5f * sy;
        float fsz_sub  = 9.0f  * sy;
        float fsz_hint = 9.0f  * sy;
        if (fsz_hdr  < 18.0f) fsz_hdr  = 18.0f;
        if (fsz_slot < 15.0f) fsz_slot = 15.0f;
        if (fsz_sub  < 13.0f) fsz_sub  = 13.0f;
        if (fsz_hint < 13.0f) fsz_hint = 13.0f;
        if (fsz_hdr  > 34.0f) fsz_hdr  = 34.0f;
        if (fsz_slot > 26.0f) fsz_slot = 26.0f;
        if (fsz_sub  > 21.0f) fsz_sub  = 21.0f;
        if (fsz_hint > 21.0f) fsz_hint = 21.0f;

        ImFont *cfont = g_font_bold ? g_font_bold : ImGui::GetFont();

        float px = gx0 + gw * 0.06f;
        float py = gy0 + gh * 0.355f;
        float pw = gw * 0.88f;
        float ph = gh * 0.605f;

        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        if (ImGui::Begin("##SRWZ2ConsoleSaveUI", nullptr,
                         hud_flags | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar)) {
            ImDrawList *dl = ImGui::GetWindowDrawList();
            const char *action_txt = (sd_mode == 4) ? "LOAD" :
                                     (sd_mode == 5) ? "SAVE" : "DELETE";

            /* Top bold outlined header + glowing Cyan underline */
            char hdr_title[64];
            snprintf(hdr_title, sizeof(hdr_title), "SAVE DATA %s", action_txt);
            draw_outlined_text(dl, cfont, fsz_hdr, ImVec2(px + 12.0f, py + 2.0f),
                               IM_COL32(115, 250, 255, 255), hdr_title);
            dl->AddLine(ImVec2(px + 10.0f, py + fsz_hdr + 7.0f),
                        ImVec2(px + pw - 10.0f, py + fsz_hdr + 7.0f),
                        IM_COL32(75, 235, 245, 200), 2.0f);

            /* Sleek outlined clickable action links on top-right for mouse users */
            bool do_confirm = false;
            char conf_txt[32];
            snprintf(conf_txt, sizeof(conf_txt), "[ %s ]", action_txt);
            const char *canc_txt = "[ CANCEL ]";
            ImVec2 csz1 = cfont->CalcTextSizeA(fsz_slot, FLT_MAX, 0.0f, conf_txt);
            ImVec2 csz2 = cfont->CalcTextSizeA(fsz_slot, FLT_MAX, 0.0f, canc_txt);
            float rx2 = px + pw - csz2.x - 14.0f;
            float rx1 = rx2 - csz1.x - 22.0f;
            float ry  = py + (fsz_hdr - fsz_slot) * 0.5f + 2.0f;
            bool hov_c1 = false, hov_c2 = false;
            if (hit_rect_click("##sd_ok", ImVec2(rx1 - 4.0f, ry - 2.0f),
                               ImVec2(rx1 + csz1.x + 4.0f, ry + fsz_slot + 4.0f), &hov_c1)) {
                do_confirm = true;
            }
            if (hit_rect_click("##sd_no", ImVec2(rx2 - 4.0f, ry - 2.0f),
                               ImVec2(rx2 + csz2.x + 4.0f, ry + fsz_slot + 4.0f), &hov_c2)) {
                std::lock_guard<std::mutex> lk(g_sd_mtx);
                g_sd_state = PSP_SD_DIALOG_CANCELLED;
                win_open = false;
            }
            draw_outlined_text(dl, cfont, fsz_slot, ImVec2(rx1, ry),
                               hov_c1 ? IM_COL32(120, 255, 255, 255) : IM_COL32(255, 255, 255, 245), conf_txt);
            draw_outlined_text(dl, cfont, fsz_slot, ImVec2(rx2, ry),
                               hov_c2 ? IM_COL32(255, 190, 140, 255) : IM_COL32(210, 228, 236, 225), canc_txt);

            /* Build navigable playable slot list (hide SYS & DAT) */
            std::vector<std::string> nav_slots;
            for (const auto &s : g_slots) {
                if (s.slot_name == "SYS" || s.slot_name == "DAT") continue;
                nav_slots.push_back(s.slot_name);
            }
            std::string next_new_slot;
            if (sd_mode == 5) {
                next_new_slot = find_next_new_slot_name();
                nav_slots.push_back(next_new_slot);
            }
            if (!nav_slots.empty()) {
                int cur_nav = -1;
                for (int k = 0; k < (int)nav_slots.size(); k++) {
                    if (nav_slots[k] == g_sd_slot_input) { cur_nav = k; break; }
                }
                if (cur_nav < 0) {
                    cur_nav = 0;
                    snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", nav_slots[0].c_str());
                }
                if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false) || (gp & GP_DOWN)) {
                    cur_nav = (cur_nav + 1) % (int)nav_slots.size();
                    snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", nav_slots[cur_nav].c_str());
                } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, false) || (gp & GP_UP)) {
                    cur_nav = (cur_nav - 1 + (int)nav_slots.size()) % (int)nav_slots.size();
                    snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", nav_slots[cur_nav].c_str());
                } else if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                           ImGui::IsKeyPressed(ImGuiKey_Z, false) ||
                           ImGui::IsKeyPressed(ImGuiKey_Space, false) ||
                           (gp & GP_OK)) {
                    do_confirm = true;
                }
            }
            if (do_confirm && g_sd_slot_input[0]) {
                std::lock_guard<std::mutex> lk(g_sd_mtx);
                g_sd_result_slot = g_sd_slot_input;
                g_sd_state = PSP_SD_DIALOG_CONFIRMED;
                win_open = false;
            }

            /* Scrollable transparent Direct-Drawn Save Slot rows */
            float list_y = py + fsz_hdr + 14.0f;
            float list_h = ph - (fsz_hdr + fsz_hint + 28.0f);
            if (list_h < 90.0f) list_h = 90.0f;
            ImGui::SetCursorScreenPos(ImVec2(px + 8.0f, list_y));
            if (ImGui::BeginChild("ConsoleSaveScroll", ImVec2(pw - 16.0f, list_h), false,
                                  ImGuiWindowFlags_NoBackground)) {
                ImDrawList *cdl = ImGui::GetWindowDrawList();
                int playable_count = 0;
                float icon_h = 36.0f * sy;
                if (icon_h < 56.0f) icon_h = 56.0f;
                if (icon_h > 84.0f) icon_h = 84.0f;
                float icon_w = icon_h * (144.0f / 80.0f);
                float row_h = icon_h + 22.0f;

                for (int i = 0; i < (int)g_slots.size(); i++) {
                    const SaveSlotEntry &s = g_slots[i];
                    if (s.slot_name == "SYS" || s.slot_name == "DAT") continue;
                    playable_count++;

                    bool is_sel = (s.slot_name == g_sd_slot_input);
                    ImGui::PushID(i);
                    ImVec2 rp0 = ImGui::GetCursorScreenPos();
                    float rw = ImGui::GetContentRegionAvail().x;
                    ImGui::InvisibleButton("##sdrow", ImVec2(rw, row_h));
                    bool hov = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked(0)) {
                        g_selected_idx = i;
                        snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", s.slot_name.c_str());
                    }
                    if (hov && ImGui::IsMouseDoubleClicked(0)) {
                        snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", s.slot_name.c_str());
                        std::lock_guard<std::mutex> lk(g_sd_mtx);
                        g_sd_result_slot = g_sd_slot_input;
                        g_sd_state = PSP_SD_DIALOG_CONFIRMED;
                        win_open = false;
                    }

                    /* Subtle glowing Cyan focus strip (no heavy box!) */
                    if (is_sel || hov) {
                        cdl->AddRectFilled(rp0, ImVec2(rp0.x + rw, rp0.y + row_h - 4.0f),
                                           is_sel ? IM_COL32(35, 195, 225, 62) : IM_COL32(35, 165, 195, 32),
                                           3.0f);
                        if (is_sel) {
                            cdl->AddRectFilled(rp0, ImVec2(rp0.x + 5.0f, rp0.y + row_h - 4.0f),
                                               IM_COL32(105, 250, 255, 255), 2.0f);
                        }
                    }
                    /* Thin horizontal separator under each slot */
                    cdl->AddLine(ImVec2(rp0.x + 6.0f, rp0.y + row_h - 3.0f),
                                 ImVec2(rp0.x + rw - 6.0f, rp0.y + row_h - 3.0f),
                                 IM_COL32(70, 210, 230, 85), 1.0f);

                    float tx = rp0.x + 16.0f;
                    if (s.icon_srv) {
                        ImVec2 ip0(rp0.x + 14.0f, rp0.y + (row_h - 4.0f - icon_h) * 0.5f);
                        ImVec2 ip1(ip0.x + icon_w, ip0.y + icon_h);
                        cdl->AddImage((ImTextureID)s.icon_srv, ip0, ip1);
                        cdl->AddRect(ip0, ip1,
                                     is_sel ? IM_COL32(110, 252, 255, 240) : IM_COL32(180, 220, 230, 140),
                                     0.0f, 0, is_sel ? 2.0f : 1.2f);
                        tx = ip1.x + 18.0f;
                    }

                    cdl->PushClipRect(ImVec2(tx, rp0.y + 2.0f), ImVec2(rp0.x + rw - 12.0f, rp0.y + row_h - 6.0f), true);
                    char hdr_line[128];
                    snprintf(hdr_line, sizeof(hdr_line), "SLOT %s    %s",
                             s.slot_name.c_str(), s.modified_str.c_str());
                    draw_outlined_text(cdl, cfont, fsz_slot, ImVec2(tx, rp0.y + 6.0f),
                                       is_sel ? IM_COL32(120, 252, 255, 255) : IM_COL32(215, 242, 250, 245),
                                       hdr_line);

                    const char *main_title = !s.sd_title.empty() ? s.sd_title.c_str() :
                                             !s.title.empty()    ? s.title.c_str() : "Super Robot Wars Z2";
                    draw_outlined_text(cdl, cfont, fsz_slot, ImVec2(tx, rp0.y + 6.0f + fsz_slot + 2.0f),
                                       IM_COL32(255, 255, 255, 255), main_title);

                    if (!s.detail.empty()) {
                        /* Flatten newlines in detail so it displays cleanly on one crisp line */
                        std::string flat = s.detail;
                        for (char &ch : flat) {
                            if (ch == '\r' || ch == '\n') ch = ' ';
                        }
                        draw_outlined_text(cdl, cfont, fsz_sub,
                                           ImVec2(tx, rp0.y + 8.0f + fsz_slot * 2.0f + 4.0f),
                                           IM_COL32(210, 234, 242, 240), flat.c_str());
                    }
                    cdl->PopClipRect();
                    ImGui::PopID();
                }

                if (sd_mode == 5) {
                    bool is_new_sel = (next_new_slot == g_sd_slot_input);
                    ImVec2 rp0 = ImGui::GetCursorScreenPos();
                    float rw = ImGui::GetContentRegionAvail().x;
                    float nh = fsz_slot + 26.0f;
                    ImGui::InvisibleButton("##newslot", ImVec2(rw, nh));
                    bool hov = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked(0)) {
                        snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", next_new_slot.c_str());
                    }
                    if (hov && ImGui::IsMouseDoubleClicked(0)) {
                        snprintf(g_sd_slot_input, sizeof(g_sd_slot_input), "%s", next_new_slot.c_str());
                        std::lock_guard<std::mutex> lk(g_sd_mtx);
                        g_sd_result_slot = g_sd_slot_input;
                        g_sd_state = PSP_SD_DIALOG_CONFIRMED;
                        win_open = false;
                    }
                    if (is_new_sel || hov) {
                        cdl->AddRectFilled(rp0, ImVec2(rp0.x + rw, rp0.y + nh - 4.0f),
                                           is_new_sel ? IM_COL32(35, 195, 225, 62) : IM_COL32(35, 165, 195, 32),
                                           3.0f);
                        if (is_new_sel) {
                            cdl->AddRectFilled(rp0, ImVec2(rp0.x + 5.0f, rp0.y + nh - 4.0f),
                                               IM_COL32(105, 250, 255, 255), 2.0f);
                        }
                    }
                    char new_lbl[96];
                    snprintf(new_lbl, sizeof(new_lbl), "+ CREATE NEW SAVE DATA  (SLOT %s)", next_new_slot.c_str());
                    draw_outlined_text(cdl, cfont, fsz_slot, ImVec2(rp0.x + 18.0f, rp0.y + 10.0f),
                                       IM_COL32(130, 252, 255, 255), new_lbl);
                } else if (playable_count == 0) {
                    draw_outlined_text(cdl, cfont, fsz_slot, ImVec2(px + 20.0f, list_y + 16.0f),
                                       IM_COL32(215, 232, 240, 230), "No playable save slots found.");
                }
            }
            ImGui::EndChild();

            /* Bottom Console Prompt Bar */
            char shint[128];
            snprintf(shint, sizeof(shint), "D-Pad / Up-Down: Select   A / Enter: %s   B / Esc: Cancel", action_txt);
            ImVec2 hsz = cfont->CalcTextSizeA(fsz_hint, FLT_MAX, 0.0f, shint);
            draw_outlined_text(dl, cfont, fsz_hint,
                               ImVec2(px + (pw - hsz.x) * 0.5f, py + ph - fsz_hint - 4.0f),
                               IM_COL32(220, 240, 248, 240), shint);
        }
        ImGui::End();
        ImGui::PopStyleVar();
    } else if (g_from_datainstall) {
        /* ================================================================
         * MODE B: DIRECT-DRAWN / FRAMELESS CONSOLE PC SETTINGS UI
         * 100% transparent over clean INSTALL_BG_deswiz.png (no ImGui boxes,
         * no dark tint, bold outlined console text + vector ◎/○/□/< >).
         * ================================================================ */
        if (g_bg_install_srv) {
            bg_dl->AddImage((ImTextureID)g_bg_install_srv,
                            ImVec2(gx0, gy0), ImVec2(gx0 + gw, gy0 + gh));
        }

        float px = gx0 + gw * 0.095f;
        float py = gy0 + gh * 0.155f;
        float pw = gw * 0.615f;
        float ph = gh * 0.695f;

        float sy = gh / 272.0f;
        float fsz_tab  = 13.5f * sy;
        float fsz_row  = 11.8f * sy;
        float fsz_hint = 9.2f  * sy;
        if (fsz_tab < 18.0f) fsz_tab = 18.0f;
        if (fsz_row < 16.0f) fsz_row = 16.0f;
        if (fsz_hint < 13.0f) fsz_hint = 13.0f;
        if (fsz_tab > 38.0f) fsz_tab = 38.0f;
        if (fsz_row > 32.0f) fsz_row = 32.0f;
        if (fsz_hint > 22.0f) fsz_hint = 22.0f;

        ImFont *cfont = g_font_bold ? g_font_bold : ImGui::GetFont();

        /* Keyboard + XInput Gamepad tab & row navigation (disabled while a Sandbox popup is open) */
        if (g_sb_picker_mode == 0) {
            if (ImGui::IsKeyPressed(ImGuiKey_Q, false) || (gp & GP_PREV)) {
                g_console_tab = (g_console_tab + 2) % 3;
                g_console_row = 0;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_W, false) || ImGui::IsKeyPressed(ImGuiKey_Tab, false) || (gp & GP_NEXT)) {
                g_console_tab = (g_console_tab + 1) % 3;
                g_console_row = 0;
            }
        }
        int max_rows = (g_console_tab == 0) ? 5 : (g_console_tab == 1) ? 4 : 5;
        if (g_console_row >= max_rows) g_console_row = max_rows - 1;
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false) || (gp & GP_DOWN)) {
            g_console_row = (g_console_row + 1) % max_rows;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, false) || (gp & GP_UP)) {
            g_console_row = (g_console_row - 1 + max_rows) % max_rows;
        }
        int key_lr = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) || (gp & GP_LEFT))  key_lr = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) || (gp & GP_RIGHT)) key_lr = +1;
        bool key_ok = ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_Z, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_Space, false) ||
                      ((gp & GP_OK) != 0);

        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGuiWindowFlags main_ui_flags = hud_flags | ImGuiWindowFlags_NoBackground |
                                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus;
        if (g_console_tab == 1 && g_sb_picker_mode != 0) {
            main_ui_flags |= ImGuiWindowFlags_NoInputs;
        }
        if (ImGui::Begin("##SRWZ2ConsoleDirectUI", nullptr, main_ui_flags)) {
            ImDrawList *dl = ImGui::GetWindowDrawList();

            /* ---- Plain-Text Horizontal Tab Bar (Graphics   Sandbox   Language & Mods) ---- */
            const char *tab_labels[3] = {
                tr("tab_graphics"), tr("tab_sandbox"), tr("tab_language")
            };
            float tx = px + 14.0f;
            float ty = py + 8.0f;
            for (int t = 0; t < 3; t++) {
                ImVec2 tsz = cfont->CalcTextSizeA(fsz_tab, FLT_MAX, 0.0f, tab_labels[t]);
                bool hov = false;
                char tid[24];
                snprintf(tid, sizeof(tid), "##ctab_%d", t);
                if (hit_rect_click(tid, ImVec2(tx - 4.0f, ty - 2.0f),
                                   ImVec2(tx + tsz.x + 6.0f, ty + fsz_tab + 6.0f), &hov)) {
                    g_console_tab = t;
                    g_console_row = 0;
                }
                bool active = (g_console_tab == t);
                ImU32 tcol = active ? IM_COL32(255, 255, 255, 255) :
                             hov    ? IM_COL32(165, 245, 255, 250) :
                                      IM_COL32(190, 210, 220, 200);
                draw_outlined_text(dl, cfont, fsz_tab, ImVec2(tx, ty), tcol, tab_labels[t]);
                if (active) {
                    float uy = ty + fsz_tab + 3.0f;
                    dl->AddLine(ImVec2(tx, uy), ImVec2(tx + tsz.x, uy),
                                IM_COL32(80, 245, 255, 255), 3.0f);
                }
                tx += tsz.x + 28.0f * (sy * 0.5f > 0.7f ? sy * 0.5f : 0.7f);
            }

            float content_x = px + 16.0f;
            float content_w = pw - 32.0f;
            float val_x     = px + pw * 0.52f;
            float val_w     = pw * 0.44f;
            float row_y     = ty + fsz_tab + 22.0f;
            float row_step  = (ph - (fsz_tab + fsz_hint + 56.0f)) / 5.2f;
            if (row_step < fsz_row + 12.0f) row_step = fsz_row + 12.0f;

            if (g_console_tab == 0) {
                /* ---- TAB 0: GRAPHICS ---- */
                int use_gpu = psp_window_get_use_gpu();
                bool f0 = (g_console_row == 0);
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row * 2.15f, f0);
                draw_outlined_text(dl, cfont, fsz_row, ImVec2(content_x, row_y),
                                   IM_COL32(255, 255, 255, 255), tr("lbl_backend"));
                float rad_y = row_y + fsz_row * 1.15f;
                if (draw_console_radio(dl, cfont, fsz_row, "##rgpu", ImVec2(content_x + 4.0f, rad_y),
                                       "GPU", use_gpu == 1, f0)) {
                    g_console_row = 0;
                    psp_window_set_use_gpu(1);
                    psp_config_save(NULL);
                }
                if (draw_console_radio(dl, cfont, fsz_row, "##rcpu", ImVec2(content_x + 125.0f * (sy * 0.48f), rad_y),
                                       "CPU", use_gpu == 0, f0)) {
                    g_console_row = 0;
                    psp_window_set_use_gpu(0);
                    psp_config_save(NULL);
                }
                if (f0 && (key_lr != 0 || key_ok)) {
                    psp_window_set_use_gpu(!use_gpu);
                    psp_config_save(NULL);
                }

                row_y += fsz_row * 2.45f;

                /* Row 1: GPU Resolution Scale */
                bool f1 = (g_console_row == 1), hov1 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f1);
                int scale = psp_window_get_gpu_scale();
                char sbuf[16];
                snprintf(sbuf, sizeof(sbuf), "%dx", scale);
                int d1 = draw_console_stepper(dl, cfont, fsz_row, "##cscale",
                                              ImVec2(content_x, row_y), val_x, val_w,
                                              tr("lbl_scale"), sbuf, f1, &hov1);
                if (hov1 && ImGui::IsMouseClicked(0)) g_console_row = 1;
                if (f1 && key_lr != 0) d1 = key_lr;
                if (d1 != 0) {
                    int ns = scale + d1;
                    if (ns < 1) ns = 4;
                    if (ns > 4) ns = 1;
                    psp_window_set_gpu_scale(ns);
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 2: Upscale Filter */
                bool f2 = (g_console_row == 2), hov2 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f2);
                int fmode = psp_window_get_filter();
                int fcnt = psp_window_filter_count();
                int d2 = draw_console_stepper(dl, cfont, fsz_row, "##cfilt",
                                              ImVec2(content_x, row_y), val_x, val_w,
                                              tr("lbl_filter"), psp_window_filter_name(fmode), f2, &hov2);
                if (hov2 && ImGui::IsMouseClicked(0)) g_console_row = 2;
                if (f2 && key_lr != 0) d2 = key_lr;
                if (d2 != 0 && fcnt > 0) {
                    psp_window_set_filter((fmode + d2 + fcnt) % fcnt);
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 3: Borderless Fullscreen */
                bool f3 = (g_console_row == 3), hov3 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f3);
                bool fs = psp_window_is_fullscreen() != 0;
                bool c3 = draw_console_checkbox(dl, cfont, fsz_row, "##cfs",
                                                ImVec2(content_x, row_y), content_w,
                                                tr("lbl_fullscreen"), fs, f3, &hov3);
                if (c3 || (f3 && (key_ok || key_lr != 0))) {
                    g_console_row = 3;
                    psp_window_set_fullscreen(!fs);
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 4: VSync */
                bool f4 = (g_console_row == 4), hov4 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f4);
                bool vs = psp_window_get_vsync() != 0;
                bool c4 = draw_console_checkbox(dl, cfont, fsz_row, "##cvs",
                                                ImVec2(content_x, row_y), content_w,
                                                tr("lbl_vsync"), vs, f4, &hov4);
                if (c4 || (f4 && (key_ok || key_lr != 0))) {
                    g_console_row = 4;
                    psp_window_set_vsync(!vs);
                    psp_config_save(NULL);
                }
            } else if (g_console_tab == 1) {
                /* ---- TAB 1: BATTLE SANDBOX V1 ---- */
                psp_sandbox_db_ensure_loaded();
                SandboxConfig *sb = psp_sandbox_config();

                float fsz_sb  = fsz_row * 0.78f;
                float fsz_sm  = fsz_row * 0.68f;
                if (fsz_sb < 13.0f) fsz_sb = 13.0f;
                if (fsz_sm < 11.5f) fsz_sm = 11.5f;

                /* Keyboard shortcuts when picker is closed */
                if (g_sb_picker_mode == 0) {
                    if (ImGui::IsKeyPressed(ImGuiKey_T, false)) {
                        g_sb_picker_mode = 4;
                        g_sb_picker_search[0] = '\0';
                        g_tbg_hover_id = -1;
                    }
                    if (ImGui::IsKeyPressed(ImGuiKey_B, false)) {
                        g_sb_picker_mode = 3;
                        g_sb_picker_series = -1;
                        g_sb_picker_search[0] = '\0';
                    }
                    if (ImGui::IsKeyPressed(ImGuiKey_X, false)) psp_sandbox_swap_sides();
                    if (ImGui::IsKeyPressed(ImGuiKey_Y, false)) psp_sandbox_randomize();
                    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
                        psp_sandbox_request_launch();
                    }
                }

                /* ---- Top Compact Global Scene Bar ---- */
                float bar_y = ty + fsz_tab + 12.0f;
                float bar_h = fsz_sb * 2.55f + 12.0f;
                dl->AddRectFilled(ImVec2(content_x, bar_y),
                                  ImVec2(content_x + content_w, bar_y + bar_h),
                                  IM_COL32(8, 32, 42, 165), 6.0f);
                dl->AddRect(ImVec2(content_x, bar_y),
                            ImVec2(content_x + content_w, bar_y + bar_h),
                            IM_COL32(70, 210, 230, 140), 6.0f, 0, 1.2f);

                float r1y = bar_y + 5.0f;
                float r2y = r1y + fsz_sb + 7.0f;
                const SandboxTerrainInfo *ter = psp_sandbox_terrain_at(sb->terrain_idx);

                /* Row 1: Terrain | BGM (widened for long Japanese titles) | First Attacker */
                float c1w = content_w * 0.37f;
                float c2w = content_w * 0.34f;
                float c3w = content_w * 0.27f;

                bool hov_t = false, hov_b = false, hov_f = false;
                char tlbl[64];
                if (sb->terrain_idx == 0) {
                    snprintf(tlbl, sizeof(tlbl), "%s (#%d/%d/%d)", tr("sb_ter_earth"), sb->tbg_air, sb->tbg_ground, sb->tbg_water);
                } else if (sb->terrain_idx == 1) {
                    snprintf(tlbl, sizeof(tlbl), "%s (#%d)", tr("sb_ter_space"), sb->tbg_space);
                } else {
                    snprintf(tlbl, sizeof(tlbl), "%s", tr("sb_ter_sim"));
                }
                bool click_ter_mid = draw_sb_clickable_pill(dl, "##sb_ter_mid",
                                                            content_x + c1w * 0.30f, c1w * 0.68f, r1y, fsz_sm);
                int dt = draw_console_stepper(dl, cfont, fsz_sm, "##sb_ter",
                                              ImVec2(content_x + 8.0f, r1y),
                                              content_x + c1w * 0.30f, c1w * 0.68f,
                                              tr("sb_terrain"), tlbl, false, &hov_t);
                if (dt != 0) {
                    int nt = psp_sandbox_terrain_count();
                    sb->terrain_idx = (sb->terrain_idx + dt + nt) % nt;
                    const SandboxTerrainInfo *nter = psp_sandbox_terrain_at(sb->terrain_idx);
                    if (nter->is_space) {
                        sb->side[0].altitude = 0;
                        sb->side[1].altitude = 0;
                    } else {
                        if (sb->side[0].altitude == 0) sb->side[0].altitude = 2;
                        if (sb->side[1].altitude == 0) sb->side[1].altitude = 1;
                    }
                } else if (click_ter_mid) {
                    g_sb_picker_mode = 4; /* Terrain TBG Config Picker! */
                    g_sb_picker_search[0] = '\0';
                    g_tbg_hover_id = -1;
                }

                char blbl[80];
                const SandboxBgmInfo *bi = (sb->bgm_id >= 0) ? psp_sandbox_find_bgm(sb->bgm_id) : nullptr;
                if (sb->bgm_id < 0) snprintf(blbl, sizeof(blbl), "%s", tr("sb_bgm_mute"));
                else if (bi) snprintf(blbl, sizeof(blbl), "%s", bi->name);
                else snprintf(blbl, sizeof(blbl), "BGM #%03d", sb->bgm_id);
                bool click_bgm_mid = draw_sb_clickable_pill(dl, "##sb_bgm_mid",
                                                            content_x + c1w + c2w * 0.22f, c2w * 0.76f, r1y, fsz_sm);
                if (ImGui::IsItemHovered() && bi && g_sb_picker_mode == 0) {
                    ImGui::SetTooltip("[#%03u] %s", bi->bgm_id, bi->name);
                }
                int db = draw_console_stepper(dl, cfont, fsz_sm, "##sb_bgm",
                                              ImVec2(content_x + c1w + 6.0f, r1y),
                                              content_x + c1w + c2w * 0.22f, c2w * 0.76f,
                                              "BGM:", blbl, false, &hov_b);
                if (db != 0) {
                    int bc = psp_sandbox_bgm_count();
                    if (bc > 0) {
                        int cur_i = -1;
                        for (int i = 0; i < bc; i++) {
                            if ((int)psp_sandbox_bgm_at(i)->bgm_id == sb->bgm_id) { cur_i = i; break; }
                        }
                        int next_i = (cur_i + db + bc) % bc;
                        sb->bgm_id = (int)psp_sandbox_bgm_at(next_i)->bgm_id;
                    }
                } else if (click_bgm_mid) {
                    g_sb_picker_mode = 3; /* BGM Picker! */
                    g_sb_picker_series = -1;
                    g_sb_picker_search[0] = '\0';
                }

                const char *flbl = sb->first_attacker ? tr("sb_side_right") : tr("sb_side_left");
                int df = draw_console_stepper(dl, cfont, fsz_sm, "##sb_first",
                                              ImVec2(content_x + c1w + c2w + 6.0f, r1y),
                                              content_x + c1w + c2w + c3w * 0.45f, c3w * 0.54f,
                                              tr("sb_first_atk"), flbl, false, &hov_f);
                if (df != 0) sb->first_attacker = 1 - sb->first_attacker;

                /* Row 2: Defender Command | Support Atk / Re-Attack | Support Def | Hide HUD | Swap | Random | Preset */
                const char *kDefCmds[4] = { tr("sb_def_none"), tr("sb_def_counter"), tr("sb_def_guard"), tr("sb_def_cfirst") };
                bool hov_c = false, hov_h = false;
                int def_i = (sb->counter_enabled >= 0 && sb->counter_enabled < 4) ? sb->counter_enabled : 1;
                int dc = draw_console_stepper(dl, cfont, fsz_sm, "##sb_defcmd",
                                              ImVec2(content_x + 8.0f, r2y),
                                              content_x + content_w * 0.11f, content_w * 0.24f,
                                              tr("sb_def_cmd"), kDefCmds[def_i], false, &hov_c);
                if (dc != 0) sb->counter_enabled = (def_i + dc + 4) % 4;

                float bh1 = fsz_sm + 6.0f;
                /* Support Attack / Re-Attack pill */
                float sa_x = content_x + content_w * 0.36f;
                float sa_w = content_w * 0.145f;
                bool hov_sa = false;
                if (hit_rect_click("##sb_supatk", ImVec2(sa_x, r2y - 2.0f), ImVec2(sa_x + sa_w, r2y + bh1), &hov_sa)) {
                    g_sb_picker_mode = 6;
                    g_sb_picker_search[0] = '\0';
                }
                bool sa_on = sb->sup_atk.enabled != 0;
                bool is_re = psp_sandbox_is_reattack() != 0;
                dl->AddRectFilled(ImVec2(sa_x, r2y - 2.0f), ImVec2(sa_x + sa_w, r2y + bh1),
                                  sa_on ? IM_COL32(25, 115, 145, 225) : (hov_sa ? IM_COL32(35, 115, 140, 200) : IM_COL32(16, 52, 68, 175)), 4.0f);
                dl->AddRect(ImVec2(sa_x, r2y - 2.0f), ImVec2(sa_x + sa_w, r2y + bh1),
                            sa_on ? IM_COL32(120, 250, 255, 245) : IM_COL32(70, 195, 215, 145), 4.0f, 0, sa_on ? 1.4f : 1.0f);
                draw_outlined_text(dl, cfont, fsz_sm * 0.88f, ImVec2(sa_x + 6.0f, r2y),
                                   sa_on ? IM_COL32(170, 255, 255, 255) : IM_COL32(220, 240, 248, 235),
                                   sa_on ? (is_re ? tr("sb_re_atk_on") : tr("sb_sup_atk_on")) : tr("sb_sup_atk"));

                /* Support Defend pill */
                float sd_x = sa_x + sa_w + 5.0f;
                float sd_w = content_w * 0.125f;
                bool hov_sd = false;
                if (hit_rect_click("##sb_supdef", ImVec2(sd_x, r2y - 2.0f), ImVec2(sd_x + sd_w, r2y + bh1), &hov_sd)) {
                    g_sb_picker_mode = 7;
                    g_sb_picker_search[0] = '\0';
                }
                bool sd_on = sb->sup_def.enabled != 0;
                dl->AddRectFilled(ImVec2(sd_x, r2y - 2.0f), ImVec2(sd_x + sd_w, r2y + bh1),
                                  sd_on ? IM_COL32(25, 115, 145, 225) : (hov_sd ? IM_COL32(35, 115, 140, 200) : IM_COL32(16, 52, 68, 175)), 4.0f);
                dl->AddRect(ImVec2(sd_x, r2y - 2.0f), ImVec2(sd_x + sd_w, r2y + bh1),
                            sd_on ? IM_COL32(120, 250, 255, 245) : IM_COL32(70, 195, 215, 145), 4.0f, 0, sd_on ? 1.4f : 1.0f);
                draw_outlined_text(dl, cfont, fsz_sm * 0.88f, ImVec2(sd_x + 6.0f, r2y),
                                   sd_on ? IM_COL32(170, 255, 255, 255) : IM_COL32(220, 240, 248, 235),
                                   sd_on ? tr("sb_sup_def_on") : tr("sb_sup_def"));

                if (draw_console_checkbox(dl, cfont, fsz_sm * 0.92f, "##sb_hud",
                                          ImVec2(sd_x + sd_w + 6.0f, r2y), content_w * 0.115f,
                                          tr("sb_hide_hud"), sb->hide_hud != 0, false, &hov_h)) {
                    sb->hide_hud = !sb->hide_hud;
                }

                /* Small Swap, Random & Preset pill buttons */
                float bx1 = content_x + content_w * 0.76f;
                float bw1 = content_w * 0.072f;
                bool hov_sw = false, hov_rn = false, hov_pr = false;
                if (hit_rect_click("##sb_swap", ImVec2(bx1, r2y - 2.0f), ImVec2(bx1 + bw1, r2y + bh1), &hov_sw)) {
                    psp_sandbox_swap_sides();
                }
                dl->AddRectFilled(ImVec2(bx1, r2y - 2.0f), ImVec2(bx1 + bw1, r2y + bh1),
                                  hov_sw ? IM_COL32(40, 145, 175, 220) : IM_COL32(20, 65, 85, 180), 4.0f);
                draw_outlined_text(dl, cfont, fsz_sm * 0.85f, ImVec2(bx1 + 5.0f, r2y + 1.0f),
                                   IM_COL32(235, 250, 255, 255), tr("sb_swap"));

                float bx2 = bx1 + bw1 + 4.0f;
                float bw2 = content_w * 0.076f;
                if (hit_rect_click("##sb_rand", ImVec2(bx2, r2y - 2.0f), ImVec2(bx2 + bw2, r2y + bh1), &hov_rn)) {
                    psp_sandbox_randomize();
                }
                dl->AddRectFilled(ImVec2(bx2, r2y - 2.0f), ImVec2(bx2 + bw2, r2y + bh1),
                                  hov_rn ? IM_COL32(40, 145, 175, 220) : IM_COL32(20, 65, 85, 180), 4.0f);
                draw_outlined_text(dl, cfont, fsz_sm * 0.85f, ImVec2(bx2 + 5.0f, r2y + 1.0f),
                                   IM_COL32(235, 250, 255, 255), tr("sb_rand"));

                float bx3 = bx2 + bw2 + 4.0f;
                float bw3 = content_x + content_w - bx3 - 4.0f;
                if (hit_rect_click("##sb_preset", ImVec2(bx3, r2y - 2.0f), ImVec2(bx3 + bw3, r2y + bh1), &hov_pr)) {
                    g_sb_picker_mode = 8;
                }
                dl->AddRectFilled(ImVec2(bx3, r2y - 2.0f), ImVec2(bx3 + bw3, r2y + bh1),
                                  hov_pr ? IM_COL32(40, 145, 175, 220) : IM_COL32(20, 65, 85, 180), 4.0f);
                draw_outlined_text(dl, cfont, fsz_sm * 0.85f, ImVec2(bx3 + 6.0f, r2y + 1.0f),
                                   IM_COL32(255, 235, 140, 255), tr("sb_preset"));

                /* ---- Two-Column VS Area (Left | Right) ---- */
                float col_top = bar_y + bar_h + 10.0f;
                float col_bot = py + ph - fsz_hint - 14.0f;
                float mid_x   = content_x + content_w * 0.50f;
                dl->AddLine(ImVec2(mid_x, col_top), ImVec2(mid_x, col_bot),
                            IM_COL32(140, 220, 235, 180), 2.0f);

                const char *kOutcomes[3] = { tr("sb_out_hit"), tr("sb_out_crit"), tr("sb_out_miss") };
                const char *kDebuffs[9]  = { tr("sb_none"), tr("sb_deb_armor"), tr("sb_deb_mob"), tr("sb_deb_acc"), tr("sb_deb_will"), tr("sb_deb_en"), tr("sb_deb_sp"), tr("sb_deb_half"), tr("sb_deb_dis") };
                const char *kPassives[7] = { tr("sb_none"), "Parry", "Afterimage", "Shield Def", "VPS Armor", "Beam Coat", "Barrier" };
                const char *kAlts[4]     = { tr("sb_alt_space"), tr("sb_alt_air"), tr("sb_alt_ground"), tr("sb_alt_water") };
                static const char *kSizes[6]    = { "?", "SS", "S", "M", "L", "2L" };
                static const char *kRanks[5]    = { "-", "C", "B", "A", "S" };

                for (int s = 0; s < 2; s++) {
                    SandboxSideConfig *sc = &sb->side[s];
                    const SandboxMechInfo *mi = psp_sandbox_find_mech(sc->mech_id);
                    const SandboxPilotInfo *pi = psp_sandbox_find_pilot(sc->pilot_id);

                    float cx = (s == 0) ? (content_x + 4.0f) : (mid_x + 12.0f);
                    float cw = (content_w * 0.50f) - 18.0f;
                    /* Respect bottom-right chamfer slightly for right column */
                    float cw_bot = (s == 1) ? (cw - 24.0f) : cw;

                    /* Header: Faction title + red/cyan underline */
                    const char *hdr = (s == 0) ? tr("sb_side_left") : tr("sb_side_right");
                    ImU32 acc_col = (s == 0) ? IM_COL32(240, 75, 75, 255) : IM_COL32(60, 210, 255, 255);
                    draw_outlined_text(dl, cfont, fsz_sb * 1.12f, ImVec2(cx, col_top),
                                       IM_COL32(255, 255, 255, 255), hdr);
                    dl->AddLine(ImVec2(cx, col_top + fsz_sb * 1.18f),
                                ImVec2(cx + cw * 0.58f, col_top + fsz_sb * 1.18f), acc_col, 2.5f);

                    /* Authentic SRW Z2 Interactive HP Bar (Green->Yellow->Red) & EN Bar (click/drag to adjust!) */
                    int max_hp = psp_sandbox_calc_max_hp(sc);
                    int hp_pct = (sc->hp_pct < 5) ? 5 : (sc->hp_pct > 100 ? 100 : sc->hp_pct);
                    int cur_hp = (max_hp * hp_pct) / 100;
                    int max_en = psp_sandbox_calc_max_en(sc);
                    int en_pct = (sc->en_pct < 0) ? 0 : (sc->en_pct > 100 ? 100 : sc->en_pct);
                    int cur_en = (max_en * en_pct) / 100;

                    float sq_sz = fsz_sb * 3.10f;
                    float sq_x  = cx + cw - sq_sz - 2.0f;
                    float sq_y  = col_top;
                    float bar_w = (sq_x - cx) - 10.0f;
                    if (bar_w < 80.0f) bar_w = 80.0f;
                    float hpy = col_top + fsz_sb * 1.28f;
                    float gauge_h = fsz_sm * 0.56f;
                    if (gauge_h < 7.0f) gauge_h = 7.0f;

                    /* HP label + interactive SRW Z2 gauge */
                    char hpbuf[48], enbuf[48];
                    snprintf(hpbuf, sizeof(hpbuf), "HP %d/%d (%d%%)", cur_hp, max_hp, hp_pct);
                    snprintf(enbuf, sizeof(enbuf), "EN %d/%d", cur_en, max_en);
                    ImU32 hp_col = (hp_pct > 50) ? IM_COL32(95, 235, 110, 255)
                                 : (hp_pct >= 25) ? IM_COL32(250, 210, 55, 255)
                                                  : IM_COL32(245, 65, 65, 255);
                    draw_outlined_text(dl, cfont, fsz_sm * 0.80f, ImVec2(cx, hpy), hp_col, hpbuf);
                    float hp_gy = hpy + fsz_sm * 0.86f;
                    dl->AddRectFilled(ImVec2(cx, hp_gy), ImVec2(cx + bar_w, hp_gy + gauge_h), IM_COL32(55, 15, 18, 225), 2.0f);
                    dl->AddRectFilled(ImVec2(cx + 1.0f, hp_gy + 1.0f),
                                      ImVec2(cx + 1.0f + (bar_w - 2.0f) * (hp_pct / 100.0f), hp_gy + gauge_h - 1.0f),
                                      hp_col, 1.5f);
                    dl->AddRect(ImVec2(cx, hp_gy), ImVec2(cx + bar_w, hp_gy + gauge_h), IM_COL32(105, 225, 235, 210), 2.0f, 0, 1.1f);
                    if (g_sb_picker_mode == 0 && ImGui::IsMouseDown(0)) {
                        ImVec2 mp = ImGui::GetMousePos();
                        if (mp.x >= cx && mp.x <= cx + bar_w && mp.y >= hp_gy - 3.0f && mp.y <= hp_gy + gauge_h + 3.0f) {
                            int np = (int)(((mp.x - cx) / bar_w) * 100.0f + 2.5f);
                            np = ((np + 2) / 5) * 5;
                            if (np < 5) np = 5;
                            if (np > 100) np = 100;
                            sc->hp_pct = np;
                        }
                    }

                    /* EN label + interactive SRW Z2 orange-gold gauge */
                    float eny = hp_gy + gauge_h + 3.0f;
                    draw_outlined_text(dl, cfont, fsz_sm * 0.80f, ImVec2(cx, eny), IM_COL32(255, 195, 85, 255), enbuf);
                    float en_gy = eny + fsz_sm * 0.86f;
                    dl->AddRectFilled(ImVec2(cx, en_gy), ImVec2(cx + bar_w, en_gy + gauge_h), IM_COL32(20, 30, 42, 225), 2.0f);
                    if (en_pct > 0) {
                        dl->AddRectFilled(ImVec2(cx + 1.0f, en_gy + 1.0f),
                                          ImVec2(cx + 1.0f + (bar_w - 2.0f) * (en_pct / 100.0f), en_gy + gauge_h - 1.0f),
                                          IM_COL32(245, 155, 45, 255), 1.5f);
                    }
                    dl->AddRect(ImVec2(cx, en_gy), ImVec2(cx + bar_w, en_gy + gauge_h), IM_COL32(105, 225, 235, 210), 2.0f, 0, 1.1f);
                    if (g_sb_picker_mode == 0 && ImGui::IsMouseDown(0)) {
                        ImVec2 mp = ImGui::GetMousePos();
                        if (mp.x >= cx && mp.x <= cx + bar_w && mp.y >= en_gy - 3.0f && mp.y <= en_gy + gauge_h + 3.0f) {
                            int np = (int)(((mp.x - cx) / bar_w) * 100.0f + 2.5f);
                            np = ((np + 2) / 5) * 5;
                            if (np < 0) np = 0;
                            if (np > 100) np = 100;
                            sc->en_pct = np;
                        }
                    }

                    /* Square Mech Sprite & Info Badge Box on top-right of column */
                    dl->AddRectFilled(ImVec2(sq_x, sq_y), ImVec2(sq_x + sq_sz, sq_y + sq_sz),
                                      IM_COL32(10, 24, 34, 225), 5.0f);
                    ID3D11ShaderResourceView *msrv = get_mech_icon_srv(sc->mech_id);
                    if (msrv) {
                        /* Face-to-face VS orientation: Left side faces Right (flipped X), Right side faces Left */
                        float pad = 4.0f;
                        float ico_sz = sq_sz - pad * 2.0f;
                        float ix0 = sq_x + (sq_sz - ico_sz) * 0.5f;
                        float iy0 = sq_y + 2.0f;
                        ImVec2 uv0 = (s == 0) ? ImVec2(1.0f, 0.0f) : ImVec2(0.0f, 0.0f);
                        ImVec2 uv1 = (s == 0) ? ImVec2(0.0f, 1.0f) : ImVec2(1.0f, 1.0f);
                        dl->AddImage((ImTextureID)msrv,
                                     ImVec2(ix0, iy0), ImVec2(ix0 + ico_sz, iy0 + ico_sz),
                                     uv0, uv1);
                        /* Subtle bottom scrim so Size + Terrain Ranks remain crisp over the icon */
                        dl->AddRectFilled(ImVec2(sq_x + 1.0f, sq_y + sq_sz * 0.72f),
                                          ImVec2(sq_x + sq_sz - 1.0f, sq_y + sq_sz - 1.0f),
                                          IM_COL32(6, 16, 24, 185), 3.0f);
                    }
                    dl->AddRect(ImVec2(sq_x, sq_y), ImVec2(sq_x + sq_sz, sq_y + sq_sz),
                                acc_col, 5.0f, 0, 1.8f);
                    char idtxt[24], sztxt[24], rktxt[32];
                    snprintf(idtxt, sizeof(idtxt), "#%03d", sc->mech_id);
                    int sz_i = (mi && mi->size < 6) ? (int)mi->size : 0;
                    snprintf(sztxt, sizeof(sztxt), "%s", kSizes[sz_i]);
                    if (mi) {
                        snprintf(rktxt, sizeof(rktxt), "%s %s/%s/%s/%s",
                                 sztxt,
                                 kRanks[mi->terrain_ranks[0] < 5 ? mi->terrain_ranks[0] : 0],
                                 kRanks[mi->terrain_ranks[1] < 5 ? mi->terrain_ranks[1] : 0],
                                 kRanks[mi->terrain_ranks[2] < 5 ? mi->terrain_ranks[2] : 0],
                                 kRanks[mi->terrain_ranks[3] < 5 ? mi->terrain_ranks[3] : 0]);
                    } else {
                        snprintf(rktxt, sizeof(rktxt), "%s -/-/-/-", sztxt);
                    }
                    draw_outlined_text(dl, cfont, fsz_sm * 0.72f, ImVec2(sq_x + 4.0f, sq_y + 2.0f),
                                       acc_col, idtxt);
                    draw_outlined_text(dl, cfont, fsz_sm * 0.66f, ImVec2(sq_x + 4.0f, sq_y + sq_sz * 0.75f),
                                       IM_COL32(255, 225, 130, 250), rktxt);

                    /* Interactive Setting Rows (9 compact rows for V2) */
                    float ry = (en_gy + gauge_h > sq_y + sq_sz ? en_gy + gauge_h : sq_y + sq_sz) + 6.0f;
                    float rstep = (col_bot - ry) / 9.0f;
                    if (rstep < fsz_sm + 3.0f) rstep = fsz_sm + 3.0f;
                    float vx = cx + cw * 0.30f;
                    float vw = cw * 0.68f;
                    float vw_bot = cw_bot * 0.68f;

                    /* Row 0: Mech (click center pill to open 2-col Picker!) */
                    char idbuf[32], midbuf[40];
                    bool h_m = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_mech_%d", s);
                    snprintf(midbuf, sizeof(midbuf), "##sb_mech_mid_%d", s);
                    const char *mname = mi ? mi->name : "Unknown";
                    bool click_m_mid = draw_sb_clickable_pill(dl, midbuf, vx, vw, ry, fsz_sm);
                    int dm = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                  ImVec2(cx, ry), vx, vw, tr("sb_mech"), mname, false, &h_m);
                    if (dm != 0) {
                        int mc = psp_sandbox_mech_count();
                        if (mc > 0) {
                            int cur_i = 0;
                            for (int i = 0; i < mc; i++) {
                                if (psp_sandbox_mech_at(i)->mech_id == sc->mech_id) { cur_i = i; break; }
                            }
                            cur_i = (cur_i + dm + mc) % mc;
                            psp_sandbox_select_mech(s, psp_sandbox_mech_at(cur_i)->mech_id);
                        }
                    } else if (click_m_mid) {
                        g_sb_picker_mode = 1;
                        g_sb_picker_side = s;
                        g_sb_picker_series = -1;
                        g_sb_picker_search[0] = '\0';
                    }
                    ry += rstep;

                    /* Row 1: Weapon */
                    bool h_w = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_wpn_%d", s);
                    const char *wname = (mi && sc->weapon_idx < mi->weapon_count)
                                            ? mi->weapons[sc->weapon_idx].name : "---";
                    int dw = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                  ImVec2(cx, ry), vx, vw, tr("sb_weapon"), wname, false, &h_w);
                    if (dw != 0 && mi && mi->weapon_count > 0) {
                        sc->weapon_idx = (sc->weapon_idx + dw + mi->weapon_count) % mi->weapon_count;
                    }
                    ry += rstep;

                    /* Row 2: Pilot (SRW compatibility verified! Locked mechs show [Khóa]) */
                    bool h_p = false;
                    bool locked_p = psp_sandbox_mech_pilot_locked(sc->mech_id) != 0;
                    snprintf(idbuf, sizeof(idbuf), "##sb_pil_%d", s);
                    char pdisp[72];
                    if (locked_p) snprintf(pdisp, sizeof(pdisp), "%s (%s)", pi ? pi->name : "Unknown", tr("sb_locked"));
                    else snprintf(pdisp, sizeof(pdisp), "%s", pi ? pi->name : "Unknown");
                    snprintf(midbuf, sizeof(midbuf), "##sb_pil_mid_%d", s);
                    bool click_p_mid = !locked_p && draw_sb_clickable_pill(dl, midbuf, vx, vw, ry, fsz_sm);
                    int dp = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                  ImVec2(cx, ry), vx, vw, tr("sb_pilot"), pdisp, false, &h_p);
                    if (dp != 0 && !locked_p) {
                        int pc = psp_sandbox_pilot_count();
                        if (pc > 0) {
                            int cur_i = 0;
                            for (int i = 0; i < pc; i++) {
                                if (psp_sandbox_pilot_at(i)->pilot_id == sc->pilot_id) { cur_i = i; break; }
                            }
                            for (int step = 1; step <= pc; step++) {
                                int cand = (cur_i + dp * step + pc * 2) % pc;
                                int cand_id = psp_sandbox_pilot_at(cand)->pilot_id;
                                if (psp_sandbox_is_pilot_compatible(sc->mech_id, cand_id)) {
                                    sc->pilot_id = cand_id;
                                    break;
                                }
                            }
                        }
                    } else if (click_p_mid) {
                        g_sb_picker_mode = 2;
                        g_sb_picker_side = s;
                        g_sb_picker_series = -1;
                        g_sb_picker_search[0] = '\0';
                    }
                    ry += rstep;

                    /* Row 3: Upgrade HP/EN (SRW Z2 15 levels: Lv.0..Lv.15 — direct drag slider!) */
                    draw_outlined_text(dl, cfont, fsz_sm, ImVec2(cx, ry), IM_COL32(215, 232, 240, 245), tr("sb_upgrade"));
                    snprintf(idbuf, sizeof(idbuf), "##sb_upg_sl_%d", s);
                    ImGui::SetCursorScreenPos(ImVec2(vx, ry - 2.0f));
                    ImGui::SetNextItemWidth(vw);
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.05f, 0.22f, 0.30f, 0.78f));
                    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.08f, 0.30f, 0.40f, 0.88f));
                    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.10f, 0.36f, 0.48f, 0.92f));
                    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.28f, 0.86f, 0.96f, 0.95f));
                    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.45f, 0.96f, 1.00f, 1.00f));
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 2.0f));
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);
                    if (g_sb_picker_mode == 0) {
                        ImGui::SliderInt(idbuf, &sc->upgrade_lv, 0, 15, "Lv.%d / 15");
                    } else {
                        int tmp_u = sc->upgrade_lv;
                        ImGui::BeginDisabled();
                        ImGui::SliderInt(idbuf, &tmp_u, 0, 15, "Lv.%d / 15");
                        ImGui::EndDisabled();
                    }
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(5);
                    ry += rstep;

                    /* Row 4: Position / Environment (Space locked for Space mode; Air/Ground/Water for Earth) */
                    bool h_wl = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_alt_%d", s);
                    int alt_i = ter->is_space ? 0 : (sc->altitude < 1 || sc->altitude > 3 ? 2 : sc->altitude);
                    int dwl = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                   ImVec2(cx, ry), vx, vw_bot, tr("sb_pos"), kAlts[alt_i], false, &h_wl);
                    if (dwl != 0 && !ter->is_space) {
                        int a = alt_i + dwl;
                        if (a < 1) a = 3;
                        if (a > 3) a = 1;
                        sc->altitude = a;
                    }
                    ry += rstep;

                    /* Row 5: Attack Result (Hit / Crit / Miss) */
                    bool h_o = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_out_%d", s);
                    int out_i = (sc->outcome >= 0 && sc->outcome < 3) ? sc->outcome : 0;
                    int do_ = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                   ImVec2(cx, ry), vx, vw_bot, tr("sb_result"),
                                                   kOutcomes[out_i], false, &h_o);
                    if (do_ != 0) sc->outcome = (out_i + do_ + 3) % 3;
                    ry += rstep;

                    /* Row 6: Weapon Status Debuff (Action+111/+112) */
                    bool h_db = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_deb_%d", s);
                    int deb_i = (sc->debuff >= 0 && sc->debuff < 9) ? sc->debuff : 0;
                    int ddb = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                   ImVec2(cx, ry), vx, vw_bot, tr("sb_debuff"),
                                                   kDebuffs[deb_i], false, &h_db);
                    if (ddb != 0) sc->debuff = (deb_i + ddb + 9) % 9;
                    ry += rstep;

                    /* Row 7: Defensive Passive (Parry / Shoot Down / Shield / VPS / Double Image / Barrier) */
                    bool h_pa = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_pas_%d", s);
                    int pas_i = (sc->passive >= 0 && sc->passive < 7) ? sc->passive : 0;
                    int dpa = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                   ImVec2(cx, ry), vx, vw_bot, tr("sb_passive"),
                                                   kPassives[pas_i], false, &h_pa);
                    if (dpa != 0) sc->passive = (pas_i + dpa + 7) % 7;
                    ry += rstep;

                    /* Row 6: Damage (% HP via < > OR click center pill for exact number!) */
                    bool h_d = false;
                    snprintf(idbuf, sizeof(idbuf), "##sb_dmg_%d", s);
                    snprintf(midbuf, sizeof(midbuf), "##sb_dmg_mid_%d", s);
                    SandboxSideConfig *other_sc = &sb->side[1 - s];
                    int other_cur_hp = (psp_sandbox_calc_max_hp(other_sc) * other_sc->hp_pct) / 100;
                    char dbuf[40];
                    if (sc->dmg_exact >= 0) {
                        if (sc->dmg_exact >= other_cur_hp && other_cur_hp > 0)
                            snprintf(dbuf, sizeof(dbuf), "%d (KILL)", sc->dmg_exact);
                        else
                            snprintf(dbuf, sizeof(dbuf), "%d", sc->dmg_exact);
                    } else {
                        if (sc->dmg_pct >= 100) snprintf(dbuf, sizeof(dbuf), "100%% (KILL)");
                        else snprintf(dbuf, sizeof(dbuf), "%d%%", sc->dmg_pct);
                    }
                    bool click_d_mid = draw_sb_clickable_pill(dl, midbuf, vx, vw_bot, ry, fsz_sm);
                    int dd = draw_console_stepper(dl, cfont, fsz_sm, idbuf,
                                                  ImVec2(cx, ry), vx, vw_bot, tr("sb_damage"), dbuf, false, &h_d);
                    if (dd != 0) {
                        sc->dmg_exact = -1;
                        sc->dmg_pct += dd * 10;
                        if (sc->dmg_pct < 0) sc->dmg_pct = 100;
                        if (sc->dmg_pct > 100) sc->dmg_pct = 0;
                    } else if (click_d_mid) {
                        g_sb_picker_mode = 5;
                        g_sb_picker_side = s;
                        g_sb_dmg_input = (sc->dmg_exact >= 0) ? sc->dmg_exact : ((other_cur_hp * sc->dmg_pct) / 100);
                    }
                }
            } else {
                /* ---- TAB 2: LANGUAGE & MODS ---- */
                /* Row 0: PC Menu Language */
                int ui_idx = 0;
                for (int i = 0; i < (int)g_ui_langs.size(); i++) {
                    if (g_ui_langs[i].code == cfg->ui_lang) { ui_idx = i; break; }
                }
                bool f0 = (g_console_row == 0), hov0 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f0);
                const char *ui_lbl = g_ui_langs.empty() ? cfg->ui_lang : g_ui_langs[ui_idx].label.c_str();
                int d0 = draw_console_stepper(dl, cfont, fsz_row, "##cuilang",
                                              ImVec2(content_x, row_y), val_x, val_w,
                                              tr("lbl_ui_lang"), ui_lbl, f0, &hov0);
                if (hov0 && ImGui::IsMouseClicked(0)) g_console_row = 0;
                if (f0 && key_lr != 0) d0 = key_lr;
                if (d0 != 0 && !g_ui_langs.empty()) {
                    ui_idx = (ui_idx + d0 + (int)g_ui_langs.size()) % (int)g_ui_langs.size();
                    snprintf(cfg->ui_lang, sizeof(cfg->ui_lang), "%s", g_ui_langs[ui_idx].code.c_str());
                    load_ui_lang(g_ui_langs[ui_idx].code);
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 1: Game Language Pack */
                int pk_idx = 0;
                for (int i = 0; i < (int)g_lang_packs.size(); i++) {
                    if (g_lang_packs[i].id == cfg->game_pack) { pk_idx = i; break; }
                }
                bool f1 = (g_console_row == 1), hov1 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f1);
                const char *pk_lbl = g_lang_packs.empty() ? cfg->game_pack : g_lang_packs[pk_idx].name.c_str();
                int d1 = draw_console_stepper(dl, cfont, fsz_row, "##cgpack",
                                              ImVec2(content_x, row_y), val_x, val_w,
                                              tr("lbl_game_pack"), pk_lbl, f1, &hov1);
                if (hov1 && ImGui::IsMouseClicked(0)) g_console_row = 1;
                if (f1 && key_lr != 0) d1 = key_lr;
                if (d1 != 0 && !g_lang_packs.empty()) {
                    pk_idx = (pk_idx + d1 + (int)g_lang_packs.size()) % (int)g_lang_packs.size();
                    snprintf(cfg->game_pack, sizeof(cfg->game_pack), "%s", g_lang_packs[pk_idx].id.c_str());
                    psp_io_set_lang_pack(cfg->game_pack);
                    psp_text_hook_load_pack(cfg->game_pack);
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 2: Virtual Data Install */
                bool f2 = (g_console_row == 2), hov2 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f2);
                bool vdi = cfg->virtual_data_install != 0;
                if (draw_console_checkbox(dl, cfont, fsz_row, "##cvdi",
                                          ImVec2(content_x, row_y), content_w,
                                          tr("lbl_virtual_di"), vdi, f2, &hov2) ||
                    (f2 && (key_ok || key_lr != 0))) {
                    g_console_row = 2;
                    cfg->virtual_data_install = vdi ? 0 : 1;
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 3: HD Texture Replacement */
                bool f3 = (g_console_row == 3), hov3 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f3);
                bool hdt = cfg->hd_textures != 0;
                if (draw_console_checkbox(dl, cfont, fsz_row, "##chdt",
                                          ImVec2(content_x, row_y), content_w,
                                          tr("lbl_hd_tex"), hdt, f3, &hov3) ||
                    (f3 && (key_ok || key_lr != 0))) {
                    g_console_row = 3;
                    cfg->hd_textures = hdt ? 0 : 1;
                    psp_config_save(NULL);
                }

                row_y += row_step;

                /* Row 4: HD TrueType UTF-8 Text Hook */
                bool f4 = (g_console_row == 4), hov4 = false;
                draw_console_focus_bar(dl, content_x, row_y, content_w, fsz_row, f4);
                bool htx = cfg->hd_text_hook != 0;
                if (draw_console_checkbox(dl, cfont, fsz_row, "##chtx",
                                          ImVec2(content_x, row_y), content_w,
                                          tr("lbl_hd_text"), htx, f4, &hov4) ||
                    (f4 && (key_ok || key_lr != 0))) {
                    g_console_row = 4;
                    cfg->hd_text_hook = htx ? 0 : 1;
                    psp_config_save(NULL);
                }
            }

            /* ---- Bottom Console Prompt Bar (matches PSP ○/× position) ---- */
            const char *hint = (g_console_tab == 1)
                ? tr("sb_hint")
                : "LB/RB (Q/W): Tab   D-Pad: Select/Change   A/Enter: Toggle   B/Esc: Title";
            ImVec2 hsz = cfont->CalcTextSizeA(fsz_hint, FLT_MAX, 0.0f, hint);
            draw_outlined_text(dl, cfont, fsz_hint,
                               ImVec2(px + (pw - hsz.x) * 0.5f, py + ph - fsz_hint - 8.0f),
                               IM_COL32(220, 240, 248, 240), hint);
        }
        ImGui::End();
        ImGui::PopStyleVar();

        /* ---- Bottom-Right Hexagonal BATTLE Launch Button (when on Sandbox tab) ---- */
        if (g_console_tab == 1 && g_sb_picker_mode == 0) {
            float hx = gx0 + gw * 0.728f;
            float hy = gy0 + gh * 0.655f;
            float hw = gw * 0.195f;
            float hh = gh * 0.215f;
            ImGui::SetNextWindowPos(ImVec2(hx, hy), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(hw, hh), ImGuiCond_Always);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            if (ImGui::Begin("##SRWZ2SandboxBattleHex", nullptr,
                             hud_flags | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar)) {
                ImDrawList *hdl = ImGui::GetWindowDrawList();
                bool hov_b = false;
                if (hit_rect_click("##btn_battle_hex", ImVec2(hx, hy), ImVec2(hx + hw, hy + hh), &hov_b)) {
                    psp_sandbox_request_launch();
                }
                float bfsz = fsz_tab * 1.18f;
                const char *bt = "BATTLE";
                ImVec2 bsz = cfont->CalcTextSizeA(bfsz, FLT_MAX, 0.0f, bt);
                ImVec2 bpos(hx + (hw - bsz.x) * 0.5f, hy + (hh - bsz.y) * 0.5f);
                if (hov_b) {
                    hdl->AddText(cfont, bfsz, ImVec2(bpos.x, bpos.y), IM_COL32(90, 250, 255, 160), bt);
                }
                draw_outlined_text(hdl, cfont, bfsz, bpos,
                                   hov_b ? IM_COL32(130, 255, 255, 255) : IM_COL32(235, 252, 255, 255), bt);
            }
            ImGui::End();
            ImGui::PopStyleVar();
        }

        /* ---- Modal Dimmer Backdrop (blocks background clicks & closes popup on outside click) ---- */
        if (g_console_tab == 1 && g_sb_picker_mode != 0) {
            ImGui::SetNextWindowPos(ImVec2(gx0, gy0), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(gw, gh), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.48f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            if (ImGui::Begin("##SRWZ2ModalBackdrop", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoBringToFrontOnFocus)) {
                if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(0)) {
                    g_sb_picker_mode = 0;
                }
            }
            ImGui::End();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        }

        /* ---- Compact Exact Damage Input Popup (mode == 5) ---- */
        if (g_console_tab == 1 && g_sb_picker_mode == 5) {
            float mw = gw * 0.44f;
            if (mw < 560.0f) mw = 560.0f;
            float mh = 278.0f;
            ImGui::SetNextWindowPos(ImVec2(gx0 + gw * 0.5f, gy0 + gh * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.09f, 0.13f, 0.98f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.85f, 0.95f, 0.95f));
            if (ImGui::Begin("##SRWZ2SandboxDmgModal", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar)) {
                SandboxConfig *sb = psp_sandbox_config();
                SandboxSideConfig *sc = &sb->side[g_sb_picker_side];
                SandboxSideConfig *osc = &sb->side[1 - g_sb_picker_side];
                int target_hp = (psp_sandbox_calc_max_hp(osc) * osc->hp_pct) / 100;
                const ImGuiStyle &st = ImGui::GetStyle();
                float inner_w = ImGui::GetContentRegionAvail().x;
                float sp = st.ItemSpacing.x;

                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 1.0f, 1.0f),
                                   "%s - %s", tr("sb_dmg_title"), g_sb_picker_side == 0 ? tr("sb_side_left") : tr("sb_side_right"));
                ImGui::SameLine(st.WindowPadding.x + inner_w - 98.0f);
                if (ImGui::Button(tr("sb_close_esc"), ImVec2(98.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    g_sb_picker_mode = 0;
                }
                ImGui::Separator();
                ImGui::Spacing();
                ImGui::Text("%s: %d   (>= %d = Dynamic Kill)", tr("sb_target_hp"), target_hp, target_hp);
                ImGui::Spacing();
                ImGui::SetNextItemWidth(inner_w);
                ImGui::InputInt("##sb_dmg_val", &g_sb_dmg_input, 500, 5000);
                if (g_sb_dmg_input < 0) g_sb_dmg_input = 0;
                if (g_sb_dmg_input > 999999) g_sb_dmg_input = 999999;

                ImGui::Spacing();
                ImGui::TextDisabled("%s", tr("sb_quick_pick"));
                static const int kPresets[5] = { 1000, 5000, 10000, 50000, 99999 };
                float pbtn_w = (inner_w - sp * 4.0f) / 5.0f;
                for (int k = 0; k < 5; k++) {
                    if (k > 0) ImGui::SameLine();
                    char pbtn[24];
                    snprintf(pbtn, sizeof(pbtn), "%d", kPresets[k]);
                    if (ImGui::Button(pbtn, ImVec2(pbtn_w, 30.0f))) g_sb_dmg_input = kPresets[k];
                }

                ImGui::Spacing();
                ImGui::Spacing();
                float half_w = (inner_w - sp) * 0.5f;
                if (ImGui::Button(tr("sb_apply_enter"), ImVec2(half_w, 34.0f)) ||
                    ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
                    sc->dmg_exact = g_sb_dmg_input;
                    g_sb_picker_mode = 0;
                }
                ImGui::SameLine();
                if (ImGui::Button(tr("sb_back_pct"), ImVec2(half_w, 34.0f))) {
                    sc->dmg_exact = -1;
                    g_sb_picker_mode = 0;
                }
            }
            ImGui::End();
            ImGui::PopStyleColor(2);
        }

        /* ---- V2 Support Attack / Re-Attack (mode 6) & Support Defend (mode 7) Config Modal ---- */
        if (g_console_tab == 1 && (g_sb_picker_mode == 6 || g_sb_picker_mode == 7)) {
            bool is_def = (g_sb_picker_mode == 7);
            float mw = gw * 0.62f;
            float mh = gh * 0.68f;
            if (mw < 620.0f) mw = 620.0f;
            if (mh < 400.0f) mh = 400.0f;
            ImGui::SetNextWindowPos(ImVec2(gx0 + gw * 0.5f, gy0 + gh * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.09f, 0.13f, 0.98f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.85f, 0.95f, 0.95f));
            if (ImGui::Begin("##SRWZ2SandboxSupportModal", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize)) {
                SandboxConfig *sb = psp_sandbox_config();
                SandboxSupportConfig *sp = is_def ? &sb->sup_def : &sb->sup_atk;
                const SandboxMechInfo *sm = psp_sandbox_find_mech(sp->mech_id);
                const SandboxPilotInfo *spi = psp_sandbox_find_pilot(sp->pilot_id);
                const ImGuiStyle &st = ImGui::GetStyle();
                float inner_w = ImGui::GetContentRegionAvail().x;

                ImGui::AlignTextToFramePadding();
                if (!is_def) {
                    bool re_now = psp_sandbox_is_reattack() != 0;
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 1.0f, 1.0f),
                                       "%s", re_now ? tr("sb_ra_title") : tr("sb_sa_title"));
                } else {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 1.0f, 1.0f),
                                       "%s", tr("sb_sd_title"));
                }
                ImGui::SameLine(st.WindowPadding.x + inner_w - 98.0f);
                if (ImGui::Button(tr("sb_close_esc"), ImVec2(98.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    g_sb_picker_mode = 0;
                }
                ImGui::Separator();

                bool en = sp->enabled != 0;
                if (ImGui::Checkbox(is_def ? tr("sb_sd_enable") : tr("sb_sa_enable"), &en)) {
                    sp->enabled = en ? 1 : 0;
                }
                if (!is_def) {
                    ImGui::SameLine();
                    if (ImGui::Button(tr("sb_use_reattack"))) {
                        const SandboxSideConfig *atk = &sb->side[sb->first_attacker ? 1 : 0];
                        psp_sandbox_select_support_mech(0, atk->mech_id);
                        sp->pilot_id   = atk->pilot_id;
                        sp->upgrade_lv = atk->upgrade_lv;
                        sp->altitude   = atk->altitude;
                        sp->enabled    = 1;
                    }
                }
                ImGui::Separator();

                /* Left pane: Quick Mech search & select */
                ImGui::BeginChild("##sup_mech_pane", ImVec2(inner_w * 0.48f, 0.0f), true);
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::InputTextWithHint("##sup_search", tr("sb_search_sup"), g_sb_picker_search, sizeof(g_sb_picker_search));
                int mc = psp_sandbox_mech_count();
                for (int i = 0; i < mc; i++) {
                    const SandboxMechInfo *m = psp_sandbox_mech_at(i);
                    bool match = (g_sb_picker_search[0] == '\0');
                    if (!match) {
                        for (const char *h = m->name; *h && !match; h++) {
                            const char *a = h, *b = g_sb_picker_search;
                            while (*a && *b) {
                                char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
                                char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
                                if (ca != cb) break;
                                a++; b++;
                            }
                            if (*b == '\0') match = true;
                        }
                    }
                    if (!match) continue;
                    char mlbl[96];
                    snprintf(mlbl, sizeof(mlbl), "[#%03d] %s##sm_%d", m->mech_id, m->name, m->mech_id);
                    ID3D11ShaderResourceView *isrv = get_mech_icon_srv(m->mech_id);
                    if (isrv) {
                        ImGui::Image((ImTextureID)isrv, ImVec2(20.0f, 20.0f));
                        ImGui::SameLine(0.0f, 6.0f);
                    }
                    if (ImGui::Selectable(mlbl, sp->mech_id == m->mech_id, 0, ImVec2(0.0f, 20.0f))) {
                        psp_sandbox_select_support_mech(is_def ? 1 : 0, m->mech_id);
                        sp->enabled = 1;
                    }
                }
                ImGui::EndChild();

                ImGui::SameLine();

                /* Right pane: Support unit parameters */
                ImGui::BeginChild("##sup_cfg_pane", ImVec2(0.0f, 0.0f), true);
                ID3D11ShaderResourceView *ssrv = get_mech_icon_srv(sp->mech_id);
                if (ssrv) {
                    ImGui::Image((ImTextureID)ssrv, ImVec2(44.0f, 44.0f),
                                 ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                 ImVec4(1, 1, 1, 1), ImVec4(0.30f, 0.85f, 0.95f, 0.85f));
                    ImGui::SameLine(0.0f, 10.0f);
                }
                ImGui::BeginGroup();
                ImGui::TextColored(ImVec4(0.95f, 0.88f, 0.45f, 1.0f), "Mech: %s (#%03d)", sm ? sm->name : "?", sp->mech_id);
                ImGui::EndGroup();

                /* Pilot selector with full SRW compatibility verification (matches Main Screen!) */
                bool sp_locked = psp_sandbox_mech_pilot_locked(sp->mech_id) != 0;
                if (sp_locked) {
                    ImGui::Text("%s %s (%s)", tr("sb_pilot"), spi ? spi->name : "?", tr("sb_locked"));
                } else {
                    const char *cpn = spi ? spi->name : "?";
                    if (ImGui::BeginCombo(tr("sb_pilot_lbl"), cpn)) {
                        int pc = psp_sandbox_pilot_count();
                        for (int i = 0; i < pc; i++) {
                            const SandboxPilotInfo *p = psp_sandbox_pilot_at(i);
                            if (!psp_sandbox_is_pilot_compatible(sp->mech_id, p->pilot_id)) continue;
                            char plbl[96];
                            snprintf(plbl, sizeof(plbl), "%s (#%d)##sp_%d", p->name, p->pilot_id, p->pilot_id);
                            if (ImGui::Selectable(plbl, sp->pilot_id == p->pilot_id)) {
                                sp->pilot_id = p->pilot_id;
                            }
                        }
                        ImGui::EndCombo();
                    }
                }

                if (!is_def && sm && sm->weapon_count > 0) {
                    /* Single-target non-combo weapons ONLY per SRW Support/Re-Attack rules */
                    const char *cw = (sp->weapon_idx < sm->weapon_count) ? sm->weapons[sp->weapon_idx].name : "---";
                    if (ImGui::BeginCombo(tr("sb_wpn_single"), cw)) {
                        for (int w = 0; w < sm->weapon_count; w++) {
                            if (sm->weapons[w].is_combo) continue;
                            if (ImGui::Selectable(sm->weapons[w].name, sp->weapon_idx == w)) sp->weapon_idx = w;
                        }
                        ImGui::EndCombo();
                    }
                }
                ImGui::SliderInt(tr("sb_upg_lbl"), &sp->upgrade_lv, 0, 15);
                if (is_def) {
                    /* Support Defend displays BOTH HP and EN gauges during defense */
                    ImGui::SliderInt(tr("sb_hp_pct"), &sp->hp_pct, 5, 100);
                    ImGui::SliderInt(tr("sb_en_pct"), &sp->en_pct, 0, 100);
                } else {
                    /* Support Attack only displays EN gauge (never takes damage) */
                    ImGui::SliderInt(tr("sb_en_pct"), &sp->en_pct, 0, 100);
                }
                const char *kSAlts[4] = { tr("sb_alt_space"), tr("sb_alt_air"), tr("sb_alt_ground"), tr("sb_alt_water") };
                ImGui::Combo(tr("sb_pos_lbl"), &sp->altitude, kSAlts, 4);
                if (!is_def) {
                    const char *kSOut[3] = { tr("sb_out_hit"), tr("sb_out_crit"), tr("sb_out_miss") };
                    const char *kSDeb[9] = { tr("sb_none"), tr("sb_deb_armor"), tr("sb_deb_mob"), tr("sb_deb_acc"), tr("sb_deb_will"), tr("sb_deb_en"), tr("sb_deb_sp"), tr("sb_deb_half"), tr("sb_deb_dis") };
                    ImGui::Combo(tr("sb_res_lbl"), &sp->outcome, kSOut, 3);
                    ImGui::Combo(tr("sb_deb_lbl"), &sp->debuff, kSDeb, 9);
                    ImGui::Separator();
                    if (sp->dmg_exact < 0) {
                        ImGui::SliderInt(tr("sb_dmg_pct_lbl"), &sp->dmg_pct, 0, 100);
                        if (ImGui::Button(tr("sb_dmg_exact_btn"), ImVec2(-1.0f, 0.0f))) {
                            const SandboxSideConfig *tgt = &sb->side[sb->first_attacker ? 0 : 1];
                            int tgt_hp = (psp_sandbox_calc_max_hp(tgt) * tgt->hp_pct) / 100;
                            sp->dmg_exact = (tgt_hp * sp->dmg_pct) / 100;
                        }
                    } else {
                        if (ImGui::InputInt(tr("sb_dmg_num_lbl"), &sp->dmg_exact, 100, 1000)) {
                            if (sp->dmg_exact < 0) sp->dmg_exact = 0;
                            if (sp->dmg_exact > 999999) sp->dmg_exact = 999999;
                        }
                        static const int kSQDmg[5] = { 1000, 5000, 10000, 50000, 99999 };
                        float qbw = (ImGui::GetContentRegionAvail().x - 16.0f) / 5.0f;
                        for (int q = 0; q < 5; q++) {
                            if (q > 0) ImGui::SameLine(0.0f, 4.0f);
                            char qb[24];
                            snprintf(qb, sizeof(qb), "%d##sqd_%d", kSQDmg[q], q);
                            if (ImGui::Button(qb, ImVec2(qbw, 0.0f))) sp->dmg_exact = kSQDmg[q];
                        }
                        if (ImGui::Button(tr("sb_back_pct"), ImVec2(-1.0f, 0.0f))) {
                            sp->dmg_exact = -1;
                        }
                    }
                } else {
                    const char *kSDefPas[5] = { tr("sb_sd_pas_0"), tr("sb_sd_pas_1"), tr("sb_sd_pas_2"), "Beam Coat", "Barrier" };
                    ImGui::Combo(tr("sb_sd_pas_lbl"), &sp->passive, kSDefPas, 5);
                }
                ImGui::EndChild();
            }
            ImGui::End();
            ImGui::PopStyleColor(2);
        }

        /* ---- V2 Preset Save / Load Modal (mode == 8) ---- */
        if (g_console_tab == 1 && g_sb_picker_mode == 8) {
            float mw = 540.0f;
            float mh = 360.0f;
            ImGui::SetNextWindowPos(ImVec2(gx0 + gw * 0.5f, gy0 + gh * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.09f, 0.13f, 0.98f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.85f, 0.95f, 0.95f));
            if (ImGui::Begin("##SRWZ2SandboxPresetModal", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize)) {
                const ImGuiStyle &st = ImGui::GetStyle();
                float inner_w = ImGui::GetContentRegionAvail().x;
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 1.0f, 1.0f), "%s", tr("sb_preset_title"));
                ImGui::SameLine(st.WindowPadding.x + inner_w - 98.0f);
                if (ImGui::Button(tr("sb_close_esc"), ImVec2(98.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    g_sb_picker_mode = 0;
                }
                ImGui::Separator();
                ImGui::SetNextItemWidth(inner_w - 130.0f);
                ImGui::InputTextWithHint("##pr_name", tr("sb_preset_hint"), g_sb_preset_name, sizeof(g_sb_preset_name));
                ImGui::SameLine();
                if (ImGui::Button(tr("sb_preset_save"), ImVec2(122.0f, 0.0f))) {
                    psp_sandbox_preset_save(g_sb_preset_name);
                }
                ImGui::Separator();
                ImGui::BeginChild("##pr_list", ImVec2(0.0f, 0.0f), true);
                int pc = psp_sandbox_preset_count();
                if (pc == 0) {
                    ImGui::TextDisabled("%s", tr("sb_preset_empty"));
                }
                for (int i = 0; i < pc; i++) {
                    ImGui::AlignTextToFramePadding();
                    ImGui::Text("%d. %s", i + 1, psp_sandbox_preset_name(i));
                    ImGui::SameLine(inner_w - 175.0f);
                    char lb[48], db[48];
                    snprintf(lb, sizeof(lb), "%s##prl_%d", tr("sb_preset_load"), i);
                    snprintf(db, sizeof(db), "%s##prd_%d", tr("sb_preset_del"), i);
                    if (ImGui::Button(lb, ImVec2(72.0f, 0.0f))) {
                        psp_sandbox_preset_load(i);
                        g_sb_picker_mode = 0;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button(db, ImVec2(64.0f, 0.0f))) {
                        psp_sandbox_preset_delete(i);
                        break;
                    }
                }
                ImGui::EndChild();
            }
            ImGui::End();
            ImGui::PopStyleColor(2);
        }

        /* ---- 2-Column Series + Search Popup Picker (Mech / Pilot / BGM / Terrain) ---- */
        if (g_console_tab == 1 && g_sb_picker_mode >= 1 && g_sb_picker_mode <= 4) {
            float mw = gw * 0.68f;
            float mh = gh * 0.72f;
            float mx = gx0 + (gw - mw) * 0.5f;
            float my = gy0 + (gh - mh) * 0.5f;
            ImGui::SetNextWindowPos(ImVec2(mx, my), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Always);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.09f, 0.13f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.85f, 0.95f, 0.90f));
            if (ImGui::Begin("##SRWZ2SandboxPicker", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
                const char *ptitle = (g_sb_picker_mode == 1)
                    ? (g_sb_picker_side == 0 ? tr("sb_pick_mech_l") : tr("sb_pick_mech_r"))
                    : (g_sb_picker_mode == 2)
                        ? (g_sb_picker_side == 0 ? tr("sb_pick_pil_l") : tr("sb_pick_pil_r"))
                        : (g_sb_picker_mode == 3)
                            ? tr("sb_pick_bgm")
                            : tr("sb_pick_ter");
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 1.0f, 1.0f), "%s", ptitle);
                ImGui::SameLine(mw - 100.0f);
                if (ImGui::Button(tr("sb_close_esc"), ImVec2(86.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    g_sb_picker_mode = 0;
                }
                ImGui::SetNextItemWidth(mw - 20.0f);
                ImGui::InputTextWithHint("##sb_search",
                    (g_sb_picker_mode == 4) ? tr("sb_search_tbg") : tr("sb_search_name"),
                    g_sb_picker_search, sizeof(g_sb_picker_search));
                ImGui::Separator();

                SandboxConfig *sb = psp_sandbox_config();

                /* Left pane: Series filter OR Terrain mode/slot selector + Live TBG Preview */
                ImGui::BeginChild("##sb_ser_list", ImVec2(mw * 0.36f, 0.0f), true);
                if (g_sb_picker_mode == 4) {
                    ImGui::TextColored(ImVec4(0.75f, 0.95f, 1.0f, 1.0f), "%s", tr("sb_ter_type"));
                    if (ImGui::Selectable(tr("sb_ter_opt0"), sb->terrain_idx == 0)) {
                        sb->terrain_idx = 0;
                        g_tbg_hover_id = -1;
                        if (sb->side[0].altitude == 0) sb->side[0].altitude = 2;
                        if (sb->side[1].altitude == 0) sb->side[1].altitude = 1;
                    }
                    if (ImGui::Selectable(tr("sb_ter_opt1"), sb->terrain_idx == 1)) {
                        sb->terrain_idx = 1;
                        g_tbg_hover_id = -1;
                        sb->side[0].altitude = 0;
                        sb->side[1].altitude = 0;
                    }
                    if (ImGui::Selectable(tr("sb_ter_opt2"), sb->terrain_idx == 2)) {
                        sb->terrain_idx = 2;
                        g_tbg_hover_id = -1;
                        if (sb->side[0].altitude == 0) sb->side[0].altitude = 2;
                        if (sb->side[1].altitude == 0) sb->side[1].altitude = 1;
                    }
                    ImGui::Separator();
                    int active_slot_tbg = 0;
                    if (sb->terrain_idx == 0) {
                        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.45f, 1.0f), "%s", tr("sb_ter_slot_hdr"));
                        char sl0[64], sl1[64], sl2[64];
                        snprintf(sl0, sizeof(sl0), "%s:  TBG #%d##slot_air", tr("sb_alt_air"), sb->tbg_air);
                        snprintf(sl1, sizeof(sl1), "%s:  TBG #%d##slot_gnd", tr("sb_alt_ground"), sb->tbg_ground);
                        snprintf(sl2, sizeof(sl2), "%s:  TBG #%d##slot_wat", tr("sb_alt_water"), sb->tbg_water);
                        if (ImGui::Selectable(sl0, g_sb_ter_slot == 0)) { g_sb_ter_slot = 0; g_tbg_hover_id = -1; }
                        if (ImGui::Selectable(sl1, g_sb_ter_slot == 1)) { g_sb_ter_slot = 1; g_tbg_hover_id = -1; }
                        if (ImGui::Selectable(sl2, g_sb_ter_slot == 2)) { g_sb_ter_slot = 2; g_tbg_hover_id = -1; }
                        active_slot_tbg = (g_sb_ter_slot == 0) ? sb->tbg_air : (g_sb_ter_slot == 1 ? sb->tbg_ground : sb->tbg_water);
                    } else if (sb->terrain_idx == 1) {
                        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.45f, 1.0f), "%s", tr("sb_ter_space_hdr"));
                        ImGui::Text(tr("sb_ter_selected"), sb->tbg_space);
                        active_slot_tbg = sb->tbg_space;
                    } else {
                        ImGui::TextWrapped("%s", tr("sb_ter_sim_desc"));
                        active_slot_tbg = 0;
                    }

                    if (sb->terrain_idx != 2) {
                        ImGui::Spacing();
                        ImGui::Checkbox(tr("sb_tbg_show_all"), &g_sb_tbg_show_all);
                    }

                    /* Live TBG Thumbnail Preview */
                    ImGui::Separator();
                    int prev_id = (g_tbg_hover_id >= 0) ? g_tbg_hover_id : active_slot_tbg;
                    ImGui::TextColored(ImVec4(0.55f, 0.92f, 1.0f, 1.0f), tr("sb_tbg_preview"), prev_id);
                    ImGui::TextWrapped("%s", psp_sandbox_tbg_label(prev_id));
                    ID3D11ShaderResourceView *psrv = get_tbg_preview_srv(prev_id);
                    if (psrv) {
                        float avail_w = ImGui::GetContentRegionAvail().x;
                        if (avail_w > 40.0f) {
                            float draw_w = avail_w;
                            float draw_h = draw_w * (9.0f / 16.0f);
                            float avail_h = ImGui::GetContentRegionAvail().y - 4.0f;
                            if (avail_h > 40.0f && draw_h > avail_h) {
                                draw_h = avail_h;
                                draw_w = draw_h * (16.0f / 9.0f);
                            }
                            ImGui::Image((ImTextureID)psrv, ImVec2(draw_w, draw_h),
                                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                         ImVec4(1, 1, 1, 1), ImVec4(0.30f, 0.85f, 0.95f, 0.85f));
                        }
                    } else {
                        ImGui::TextDisabled(tr("sb_tbg_no_img"), prev_id);
                    }
                } else {
                    if (ImGui::Selectable(tr("sb_all_series"), g_sb_picker_series == -1)) g_sb_picker_series = -1;
                    for (int sid = 0; sid < 42; sid++) {
                        if (ImGui::Selectable(psp_sandbox_series_name((uint16_t)sid), g_sb_picker_series == sid)) {
                            g_sb_picker_series = sid;
                        }
                    }
                }
                ImGui::EndChild();

                ImGui::SameLine();

                /* Right pane: Filtered Mech, Pilot, BGM, or Terrain TBG list */
                ImGui::BeginChild("##sb_item_list", ImVec2(0.0f, 0.0f), true);
                auto ci_contains = [](const char *hay, const char *ndl) -> bool {
                    if (!ndl || ndl[0] == '\0') return true;
                    for (const char *h = hay; *h; h++) {
                        const char *a = h, *b = ndl;
                        while (*a && *b) {
                            char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
                            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
                            if (ca != cb) break;
                            a++; b++;
                        }
                        if (*b == '\0') return true;
                    }
                    return false;
                };

                if (g_sb_picker_mode == 1) {
                    int mc = psp_sandbox_mech_count();
                    for (int i = 0; i < mc; i++) {
                        const SandboxMechInfo *m = psp_sandbox_mech_at(i);
                        if (g_sb_picker_series >= 0 && (int)m->series_id != g_sb_picker_series) continue;
                        if (!ci_contains(m->name, g_sb_picker_search)) continue;
                        char lbl[128];
                        snprintf(lbl, sizeof(lbl), "[#%03d] %s  (HP %u | %d %s)##m_%d",
                                 m->mech_id, m->name, m->base_hp, m->weapon_count, tr("sb_wpn_unit"), m->mech_id);
                        bool sel = (sb->side[g_sb_picker_side].mech_id == m->mech_id);
                        ID3D11ShaderResourceView *isrv = get_mech_icon_srv(m->mech_id);
                        if (isrv) {
                            ImGui::Image((ImTextureID)isrv, ImVec2(22.0f, 22.0f));
                            ImGui::SameLine(0.0f, 6.0f);
                        }
                        if (ImGui::Selectable(lbl, sel, 0, ImVec2(0.0f, 22.0f))) {
                            psp_sandbox_select_mech(g_sb_picker_side, m->mech_id);
                            g_sb_picker_mode = 0;
                        }
                    }
                } else if (g_sb_picker_mode == 2) {
                    int pc = psp_sandbox_pilot_count();
                    int cur_mech = sb->side[g_sb_picker_side].mech_id;
                    for (int i = 0; i < pc; i++) {
                        const SandboxPilotInfo *p = psp_sandbox_pilot_at(i);
                        if (!psp_sandbox_is_pilot_compatible(cur_mech, p->pilot_id)) continue;
                        if (g_sb_picker_series >= 0 && (int)p->series_id != g_sb_picker_series) continue;
                        if (!ci_contains(p->name, g_sb_picker_search)) continue;
                        char lbl[96];
                        snprintf(lbl, sizeof(lbl), "[#%03d] %s##p_%d", p->pilot_id, p->name, p->pilot_id);
                        bool sel = (sb->side[g_sb_picker_side].pilot_id == p->pilot_id);
                        if (ImGui::Selectable(lbl, sel)) {
                            sb->side[g_sb_picker_side].pilot_id = p->pilot_id;
                            g_sb_picker_mode = 0;
                        }
                    }
                } else if (g_sb_picker_mode == 3) {
                    char m_lbl[96];
                    snprintf(m_lbl, sizeof(m_lbl), "%s##bgm_mute", tr("sb_bgm_mute_item"));
                    if (ImGui::Selectable(m_lbl, sb->bgm_id < 0)) {
                        sb->bgm_id = -1;
                        g_sb_picker_mode = 0;
                    }
                    int bc = psp_sandbox_bgm_count();
                    for (int i = 0; i < bc; i++) {
                        const SandboxBgmInfo *bi = psp_sandbox_bgm_at(i);
                        if (g_sb_picker_series >= 0 && (int)bi->series_id != g_sb_picker_series) continue;
                        if (!ci_contains(bi->name, g_sb_picker_search)) continue;
                        char lbl[128];
                        snprintf(lbl, sizeof(lbl), "[#%03u] %s##bgm_%u", bi->bgm_id, bi->name, bi->bgm_id);
                        bool sel = (sb->bgm_id == (int)bi->bgm_id);
                        if (ImGui::Selectable(lbl, sel)) {
                            sb->bgm_id = (int)bi->bgm_id;
                            g_sb_picker_mode = 0;
                        }
                    }
                } else if (g_sb_picker_mode == 4) {
                    int new_hover = -1;
                    if (sb->terrain_idx == 2) {
                        char s_lbl[96];
                        snprintf(s_lbl, sizeof(s_lbl), "%s##tbg_0", tr("sb_sim_special"));
                        if (ImGui::Selectable(s_lbl, true)) {
                            g_sb_picker_mode = 0;
                        }
                        if (ImGui::IsItemHovered()) new_hover = 0;
                    } else {
                        int *target_tbg = (sb->terrain_idx == 1)
                            ? &sb->tbg_space
                            : (g_sb_ter_slot == 0 ? &sb->tbg_air : (g_sb_ter_slot == 1 ? &sb->tbg_ground : &sb->tbg_water));
                        uint8_t req_mask = (sb->terrain_idx == 1)
                            ? 8u
                            : (g_sb_ter_slot == 0 ? 1u : (g_sb_ter_slot == 1 ? 2u : 4u));
                        for (int t = 1; t < 203; t++) {
                            if (!g_sb_tbg_show_all && (psp_sandbox_tbg_cat_mask(t) & req_mask) == 0) continue;
                            const char *note = psp_sandbox_tbg_label(t);
                            char lbl[160];
                            snprintf(lbl, sizeof(lbl), "[#%03d] TBG #%d - %s##tbg_%d", t, t, note, t);
                            if (!ci_contains(lbl, g_sb_picker_search)) continue;
                            if (ImGui::Selectable(lbl, *target_tbg == t)) {
                                *target_tbg = t;
                                if (sb->terrain_idx == 1) g_sb_picker_mode = 0;
                            }
                            if (ImGui::IsItemHovered()) new_hover = t;
                        }
                    }
                    g_tbg_hover_id = new_hover;
                }
                ImGui::EndChild();
            }
            ImGui::End();
            ImGui::PopStyleColor(2);
        }
    } else {
        /* ================================================================
         * MODE C: FULL ADVANCED / QUICK MENU (F9)
         * Centered SRW Z2 Sci-Fi HUD with full Save Manager & Debug Info.
         * ================================================================ */
        float pw = gw * 0.84f;
        float ph = gh * 0.84f;
        if (pw < 640.0f) pw = (gw < 640.0f) ? gw * 0.95f : 640.0f;
        if (ph < 420.0f) ph = (gh < 420.0f) ? gh * 0.95f : 420.0f;
        float px = gx0 + (gw - pw) * 0.5f;
        float py = gy0 + (gh - ph) * 0.5f;

        draw_srw_chamfer_panel(bg_dl, ImVec2(px, py), ImVec2(px + pw, py + ph), 16.0f,
                               IM_COL32(6, 20, 32, 238),
                               IM_COL32(60, 228, 240, 225),
                               IM_COL32(215, 200, 130, 210));

        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
        if (ImGui::Begin("##SRWZ2QuickMenu", nullptr, hud_flags)) {
            ImGuiIO &io = ImGui::GetIO();
            const psp_render_backend *rb = psp_render_current();

            draw_srw_header(tr("win_title"));
            ImGui::SameLine();
            ImGui::TextDisabled("      (%s | %.1f FPS)", rb ? rb->name : "unknown", io.Framerate);
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 235.0f);
            if (ImGui::Button(tr("btn_save_cfg"), ImVec2(115.0f, 0.0f))) {
                psp_config_save(NULL);
                g_status_msg = tr("msg_cfg_saved");
            }
            ImGui::SameLine();
            if (ImGui::Button(tr("btn_close"), ImVec2(110.0f, 0.0f))) {
                win_open = false;
            }
            ImGui::Separator();

            if (ImGui::BeginTabBar("SRWZ2MainTabs")) {
                ImGuiTabItemFlags f_gfx = (g_requested_tab == PSP_OVERLAY_TAB_GRAPHICS)
                                          ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(tr("tab_graphics"), nullptr, f_gfx)) {
                    render_tab_graphics();
                    ImGui::EndTabItem();
                }

                ImGuiTabItemFlags f_lang = (g_requested_tab == PSP_OVERLAY_TAB_LANGUAGE)
                                           ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(tr("tab_language"), nullptr, f_lang)) {
                    render_tab_language(cfg);
                    ImGui::EndTabItem();
                }

                ImGuiTabItemFlags f_sav = (g_requested_tab == PSP_OVERLAY_TAB_SAVES)
                                          ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(tr("tab_saves"), nullptr, f_sav)) {
                    const char *def_slot = psp_savedata_get_default_slot();
                    const char *sd_root = psp_io_get_savedata_root();
                    ImGui::Text("Default Slot: %s", def_slot ? def_slot : "S001");
                    ImGui::SameLine();
                    if (ImGui::Button(tr("btn_refresh"))) {
                        refresh_save_slots();
                    }
                    ImGui::TextDisabled("Save Dir: %s/PSP/SAVEDATA", sd_root ? sd_root : ".");
                    ImGui::Separator();

                    ImGuiTableFlags tflags = ImGuiTableFlags_Borders |
                                             ImGuiTableFlags_RowBg |
                                             ImGuiTableFlags_Resizable |
                                             ImGuiTableFlags_ScrollY;
                    float table_h = ImGui::GetContentRegionAvail().y - 115.0f;
                    if (table_h < 110.0f) table_h = 110.0f;

                    if (ImGui::BeginTable("SaveSlotsTable", 6, tflags, ImVec2(0.0f, table_h))) {
                        ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthFixed, 95.0f);
                        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                        ImGui::TableSetupColumn("Modified", ImGuiTableColumnFlags_WidthFixed, 145.0f);
                        ImGui::TableSetupColumn("Format", ImGuiTableColumnFlags_WidthFixed, 115.0f);
                        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableHeadersRow();

                        for (int i = 0; i < (int)g_slots.size(); i++) {
                            const SaveSlotEntry &s = g_slots[i];
                            ImGui::PushID(i);
                            ImGui::TableNextRow();

                            ImGui::TableNextColumn();
                            bool is_sel = (g_selected_idx == i);
                            bool is_def = (def_slot && s.slot_name == def_slot);
                            char label[48];
                            snprintf(label, sizeof(label), "%s%s",
                                     s.slot_name.c_str(), is_def ? " *" : "");
                            if (ImGui::Selectable(label, is_sel, ImGuiSelectableFlags_SpanAllColumns |
                                                                 ImGuiSelectableFlags_AllowOverlap)) {
                                g_selected_idx = i;
                            }

                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(s.main_file.empty() ? "-" : s.main_file.c_str());

                            ImGui::TableNextColumn();
                            if (s.data_size >= 1024 * 1024) {
                                ImGui::Text("%.1f MB", (double)s.data_size / (1024.0 * 1024.0));
                            } else if (s.data_size > 0) {
                                ImGui::Text("%.1f KB", (double)s.data_size / 1024.0);
                            } else {
                                ImGui::TextUnformatted("-");
                            }

                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(s.modified_str.c_str());

                            ImGui::TableNextColumn();
                            if (s.main_file.empty()) {
                                ImGui::TextUnformatted("-");
                            } else if (s.is_encrypted) {
                                ImGui::Text("Encrypted (m%d)", s.crypt_mode);
                            } else {
                                ImGui::TextUnformatted("Plaintext");
                            }

                            ImGui::TableNextColumn();
                            if (s.slot_name != "SYS" && s.slot_name != "DAT") {
                                if (ImGui::SmallButton("Set Default")) {
                                    psp_savedata_set_default_slot(s.slot_name.c_str());
                                    snprintf(cfg->default_save_slot, sizeof(cfg->default_save_slot),
                                             "%s", s.slot_name.c_str());
                                    psp_config_save(NULL);
                                    g_status_msg = "Default slot set to " + s.slot_name;
                                }
                                ImGui::SameLine();
                            }
                            if (ImGui::SmallButton("Backup")) {
                                backup_save_slot(s, g_status_msg);
                            }

                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }

                    ImGui::Separator();
                    if (g_selected_idx >= 0 && g_selected_idx < (int)g_slots.size()) {
                        const SaveSlotEntry &sel = g_slots[g_selected_idx];
                        if (sel.icon_srv) {
                            ImGui::Image((ImTextureID)sel.icon_srv, ImVec2(144.0f, 80.0f));
                            ImGui::SameLine();
                        }
                        ImGui::BeginGroup();
                        ImGui::Text("Folder: %s", sel.dir_name.c_str());
                        if (!sel.title.empty()) {
                            ImGui::Text("Title : %s", sel.title.c_str());
                        }
                        if (!sel.sd_title.empty()) {
                            ImGui::Text("Slot  : %s", sel.sd_title.c_str());
                        }
                        if (!sel.detail.empty()) {
                            ImGui::TextWrapped("Detail: %s", sel.detail.c_str());
                        }
                        ImGui::EndGroup();
                    } else {
                        ImGui::TextUnformatted("No ULJS00460* save folders found.");
                    }
                    ImGui::EndTabItem();
                }

                g_requested_tab = -1;
                ImGui::EndTabBar();
            }

            if (!g_status_msg.empty()) {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.55f, 0.95f, 0.70f, 1.0f), "%s", g_status_msg.c_str());
            }
        }
        ImGui::End();
    }

    if (g_open && !win_open) {
        g_open = false;
        g_gp_primed = false;
        if (g_from_datainstall) {
            g_from_datainstall = false;
            InterlockedExchange(&g_di_exit_frames, 12);
        }
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        if (g_sd_state == PSP_SD_DIALOG_PENDING) {
            g_sd_state = PSP_SD_DIALOG_CANCELLED;
        }
    }

    ImGui::Render();

    /* Reset viewport to full client area before drawing ImGui */
    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<FLOAT>(client_w);
    vp.Height = static_cast<FLOAT>(client_h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g_ctx->RSSetViewports(1, &vp);

    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

int psp_overlay_is_open(void) {
    if (g_inited && InterlockedExchange(&g_di_open_pending, 0) != 0) {
        g_from_datainstall = true;
        if (InterlockedExchange(&g_sb_reopen_tab, 0) != 0) {
            g_console_tab = 1;
            g_requested_tab = 1;
        } else {
            g_requested_tab = PSP_OVERLAY_TAB_GRAPHICS;
        }
        g_open = true;
        g_slots_dirty = true;
        g_lang_dirty = true;
    }
    return g_open ? 1 : 0;
}

void psp_overlay_toggle(void) {
    if (g_inited) {
        g_open = !g_open;
        if (g_open) {
            g_slots_dirty = true;
            g_lang_dirty = true;
        } else {
            if (g_from_datainstall) {
                g_from_datainstall = false;
                InterlockedExchange(&g_di_exit_frames, 12);
            }
            std::lock_guard<std::mutex> lk(g_sd_mtx);
            if (g_sd_state == PSP_SD_DIALOG_PENDING) {
                g_sd_state = PSP_SD_DIALOG_CANCELLED;
            }
        }
    }
}

void psp_overlay_open_tab(int tab) {
    if (g_inited) {
        g_requested_tab = tab;
        g_open = true;
        g_slots_dirty = true;
        g_lang_dirty = true;
    }
}

void psp_overlay_open_from_datainstall(void) {
    if (g_inited) {
        InterlockedExchange(&g_di_open_pending, 1);
    }
}

int psp_overlay_take_exit_pulse(void) {
    LONG cur = InterlockedCompareExchange(&g_di_exit_frames, 0, 0);
    if (cur > 0) {
        InterlockedDecrement(&g_di_exit_frames);
        return (cur > 4) ? 1 : 0; /* Hold CROSS for ~8 frames, then release */
    }
    return 0;
}

int psp_wic_load_rgba_png(const char *path, unsigned int **out_rgba, int *out_w, int *out_h) {
    if (!path || !path[0] || !out_rgba || !out_w || !out_h) return -1;
    *out_rgba = nullptr;
    *out_w = 0;
    *out_h = 0;

    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (wlen <= 1) return -1;
    std::vector<wchar_t> wpath((size_t)wlen);
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath.data(), wlen);

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co_init = SUCCEEDED(co_hr);

    IWICImagingFactory *factory = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *conv = nullptr;
    unsigned int *buf = nullptr;
    UINT w = 0, h = 0;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->CreateDecoderFromFilename(wpath.data(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                              WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    }
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);
    if (SUCCEEDED(hr) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
        buf = (unsigned int *)malloc((size_t)w * (size_t)h * 4u);
        if (buf) {
            hr = conv->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE *>(buf));
        } else {
            hr = E_OUTOFMEMORY;
        }
    } else if (SUCCEEDED(hr)) {
        hr = E_FAIL;
    }

    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (did_co_init) CoUninitialize();

    if (FAILED(hr) || !buf) {
        free(buf);
        return -1;
    }
    *out_rgba = buf;
    *out_w = (int)w;
    *out_h = (int)h;
    return 0;
}

int psp_wic_save_rgba_png(const char *path, const unsigned int *rgba, int w, int h) {
    if (!path || !path[0] || !rgba || w <= 0 || h <= 0) return -1;

    /* Ensure parent directory exists */
    std::string spath(path);
    size_t slash = spath.find_last_of("/\\");
    if (slash != std::string::npos) {
        ensure_dir_recursive_win(spath.substr(0, slash).c_str());
    }

    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (wlen <= 1) return -1;
    std::vector<wchar_t> wpath((size_t)wlen);
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath.data(), wlen);

    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co_init = SUCCEEDED(co_hr);

    IWICImagingFactory *factory = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame = nullptr;

    /* WIC PNG encoder expects BGRA or RGBA; convert RGBA->BGRA for universal PNG support */
    std::vector<uint8_t> bgra((size_t)w * (size_t)h * 4u);
    const uint8_t *src = reinterpret_cast<const uint8_t *>(rgba);
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        bgra[i * 4 + 0] = src[i * 4 + 2];
        bgra[i * 4 + 1] = src[i * 4 + 1];
        bgra[i * 4 + 2] = src[i * 4 + 0];
        bgra[i * 4 + 3] = src[i * 4 + 3];
    }

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(wpath.data(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)w, (UINT)h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) hr = frame->WritePixels((UINT)h, (UINT)(w * 4), (UINT)bgra.size(), bgra.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();

    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (did_co_init) CoUninitialize();

    return SUCCEEDED(hr) ? 0 : -1;
}

extern "C" void psp_overlay_open_sandbox(void) {
    InterlockedExchange(&g_di_open_pending, 0);
    InterlockedExchange(&g_sb_reopen_tab, 1);
    g_open = true;
    g_from_datainstall = true;
    g_console_tab = 1;
    g_console_row = 0;
    g_sb_picker_mode = 0;
    g_gp_primed = false;
}

extern "C" void psp_overlay_close_sandbox(void) {
    bool was_di = g_from_datainstall;
    g_open = false;
    g_from_datainstall = false;
    g_sb_picker_mode = 0;
    g_gp_primed = false;
    if (was_di) {
        InterlockedExchange(&g_di_exit_frames, 12);
    }
}

#endif /* _WIN32 */
