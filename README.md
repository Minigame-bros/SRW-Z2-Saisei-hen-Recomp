# Super Robot Wars Z2: Saisei-hen — Native PC (Static Recompilation)

Bản chuyển hệ (Static Recompilation) chạy native trên Windows 64-bit cho **Super Robot Wars Z2: Saisei-hen** (`ULJS00460`), xây dựng trên nền tảng `psprecomp` với Direct3D 11, FSR/xBRZ upscaling, hỗ trợ chuột PC, tay cầm XInput, overlay cài đặt và hệ thống Save/Load bản địa.

> **Lưu ý bản quyền:** Kho mã nguồn và bản phát hành này **KHÔNG** chứa file `.iso`, dữ liệu game, hình ảnh/âm thanh bản quyền hay khóa giải mã của Sony. Người chơi cần tự cung cấp bản sao `.iso` hợp lệ của mình.

---

## Tính năng nổi bật
- **Chạy trực tiếp từ 1 file `.iso` duy nhất** (Virtual ISO9660 Mount — không cần giải nén thêm 1.7 GB ra ổ cứng).
- **First-Run Setup Wizard**: Mở game lần đầu, chọn file `.iso` (hoặc kéo-thả vào cửa sổ), game tự xác thực `DISC_ID` & `EBOOT.BIN` rồi vào chơi ngay.
- **Đồ họa D3D11 Native**: Scale 1x–4x, bộ lọc FSR / xBRZ / Bilinear / Nearest, Fullscreen không viền, VSync.
- **Điều khiển PC hoàn chỉnh**: Bàn phím, chuột native (click/kéo bản đồ), tay cầm Xbox / XInput.
- **Save Data thông minh**: Mặc định lưu tại `%USERPROFILE%\Documents\My Games\SRW_Z2_Recomp\PSP\SAVEDATA`. Muốn chạy chế độ Portable, chỉ cần tạo file trống `portable.txt` (hoặc thư mục `save/`) cạnh `srwz2_pc.exe`.
- **Song ngữ giao diện**: Tiếng Việt & Tiếng Anh (`lang/ui_vi.ini`, `lang/ui_en.ini`).

---

## Hướng dẫn cài đặt cho người chơi
1. Tải bản phát hành mới nhất (`.zip`) từ mục **Releases** và giải nén vào một thư mục bất kỳ.
2. Chạy **`srwz2_pc.exe`**.
3. Ở lần chạy đầu tiên, hộp thoại **SRW Z2 Setup** sẽ hiện ra:
   - Bấm **Browse ISO...** (hoặc kéo-thả file `.iso` của bạn vào cửa sổ).
   - Nếu file `EBOOT.BIN` bên trong `.iso` ở dạng mã hóa (`~PSP`), bạn có thể đặt file khóa `keys/psp_keys.txt` cạnh `.exe` **hoặc** chọn thêm file `ULJS00460_EBOOT.BIN` đã giải mã (ELF).
4. Bấm **Start Game** — đường dẫn được lưu tự động vào `srwz2_pc.ini`, các lần sau mở lên sẽ vào thẳng game.

---

## Phím điều khiển mặc định
| Chức năng PSP | Bàn phím | Tay cầm (XInput) |
| :--- | :--- | :--- |
| D-Pad | Phím mũi tên | D-Pad / Cần trái |
| Nút O (Confirm) | `Z` hoặc `Space` | `A` |
| Nút X (Cancel) | `X` hoặc `Esc` | `B` |
| Nút Vuông | `A` hoặc `C` | `X` |
| Nút Tam giác | `S` hoặc `V` | `Y` |
| L / R | `Q` / `W` hoặc `E` | `LB` / `RB` |
| START / SELECT | `Enter` / `Backspace` | `START` / `BACK` |
| Mở Menu cài đặt PC | `F1` / `F2` (hoặc mục Data Install trong game) | — |

---

## Tùy chọn nâng cao cho Dev / Modder *(Tự chịu trách nhiệm)*
Các tham số dòng lệnh sau dành riêng cho nhà phát triển hoặc người làm mod. Việc sử dụng các tùy chọn này không được hỗ trợ chính thức và người dùng tự chịu trách nhiệm nếu xảy ra lỗi dữ liệu hoặc crash:
- `--iso=<path>`: Chỉ định trực tiếp file `.iso` ghi đè `srwz2_pc.ini`.
- `--eboot=<path>`: Chỉ định file `EBOOT.BIN` (ELF đã giải mã) bên ngoài.
- `--disc-root=<dir>`: Đọc tài nguyên từ thư mục đã giải nén (ví dụ `extracted_iso/`) thay vì mount `.iso` trực tiếp (hữu ích khi test mod file trực tiếp).
- `--save-dir=<dir>`: Ghi đè thư mục lưu Save Data.
- `--setup`: Mở lại màn hình Setup Wizard để chọn lại file `.iso`.
- `--debug`: Bật log chi tiết I/O, scheduler và watchdog.

---

## Hướng dẫn tự biên dịch từ mã nguồn (Dành cho Developer)
Yêu cầu: Windows 10/11 (x64), CMake >= 3.16, Visual Studio 2022 (MSVC C11/C++17), và thư mục `recompiled_c/` được sinh ra từ `allegrexrecomp` trên bản `EBOOT.BIN` hợp lệ của bạn.

```powershell
# 1. Cấu hình CMake (trỏ tới thư mục chứa các file srwz2_funcs_*.c đã recompile)
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DSRWZ2_RECOMP_DIR="C:\path\to\recompiled_c"

# 2. Biên dịch bản Release (liên kết tĩnh MSVC Runtime /MT)
cmake --build build --config Release --parallel

# 3. Đóng gói bản phát hành sạch vào thư mục dist/
.\scripts\package_release.ps1
```

---

## Bản quyền & Ghi nhận
Xem chi tiết tại [LICENSE](LICENSE) và [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
