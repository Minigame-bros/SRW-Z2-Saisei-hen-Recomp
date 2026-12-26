# Kiến trúc kỹ thuật — SRW Z2 Saisei-hen Native PC

Tài liệu này tóm tắt cấu trúc runtime và các thành phần cốt lõi của bản chuyển hệ native cho **Super Robot Wars Z2: Saisei-hen** (`ULJS00460`).

---

## 1. Tổng quan các tầng hệ thống

```text
srwz2_pc.exe
├── src/main.c            Khởi tạo bộ nhớ PSP (32MB RAM + VRAM + Scratchpad), khóa CWD theo thư mục .exe
├── src/iso_setup.c       First-Run Setup Wizard (Win32 + Drag & Drop), xác thực PARAM.SFO & SHA-1 EBOOT
├── src/mouse_srwz2.c     Hỗ trợ chuột native trên PC (click/kéo bản đồ, chuyển đổi nút xác nhận)
├── recompiled_c/         (Build cục bộ bởi dev) ~36.000 hàm MIPS Allegrex biên dịch tĩnh sang C11
└── psprecomp/            Runtime & HLE Firmware PSP
    ├── cpu.c / mem.c / vfpu.c / dispatch.c   Trạng thái CPU Allegrex, RAM ảo, bảng điều phối hàm
    ├── module.c                              Nạp ELF đã giải mã trực tiếp từ RAM (psp_module_load_mem)
    ├── render_d3d11.c / window.c             Backend đồ họa Direct3D 11 (scale 1x–4x, FSR/xBRZ/Bilinear)
    ├── overlay.cpp                           Menu cài đặt PC & Save Manager bằng Dear ImGui
    └── hle/
        ├── iso_fs.c      Bộ đọc ISO9660 ảo (mount trực tiếp .iso, đường dẫn UTF-8, offset 64-bit)
        ├── pgd.c         Giải mã on-the-fly cho các file dữ liệu \0PGD (INSDIR/DATA*.BIN)
        ├── iofilemgr.c   HLE sceIo* (ưu tiên mod override -> ISO ảo -> thư mục dev fallback)
        ├── savedata.c & savedata_crypto.c    HLE sceUtilitySavedata + AES-128/Chnnlsv tương thích PPSSPP
        ├── mpeg.c        Phát cắt cảnh PMF đọc trực tiếp từ ISO + Cisco OpenH264 (openh264.dll)
        └── threadman.c / ge.c / sascore.c    Đa luồng hợp tác, GPU GE, âm thanh SAS
```

---

## 2. Cơ chế nạp ISO & Giải mã PGD trực tiếp
- **Không cần giải nén ISO**: Khi khởi động, `iso_fs.c` chỉ đọc bảng mục lục ISO9660 (Primary Volume Descriptor + cây thư mục) vào bộ nhớ một lần. Mọi lời gọi `sceIoOpen` / `sceIoRead` / `sceIoLseek` / `sceIoDread` và truy cập sector thô `umd1:` đều đọc trực tiếp từ file `.iso`.
- **Virtual Data Install**: Khi game truy cập `ms0:/PSP/SAVEDATA/ULJS00460DAT/DATA*.BIN`, `iofilemgr.c` tự động ánh xạ sang `/PSP_GAME/INSDIR/DATA*.BIN` bên trong `.iso`.
- **Giải mã `\0PGD` on-the-fly**: Các file `DATA*.BIN` trong đĩa gốc PSP được mã hóa định dạng `\0PGD`. `pgd.c` tự nhận diện header `\0PGD` và giải mã theo từng block 1024 byte ngay trên đường đọc, giúp chơi thẳng từ ISO gốc mà không cần công cụ giải nén trung gian.

---

## 3. Hệ thống Save Data (Hybrid Save)
Thứ tự ưu tiên xác định thư mục gốc lưu Save (`PSP/SAVEDATA/ULJS00460*`):
1. Tham số dòng lệnh `--save-dir=<path>`
2. Biến môi trường `SRWZ2_SAVE_DIR`
3. **Chế độ Portable**: nếu tồn tại thư mục `save/` hoặc file `portable.txt` cạnh `srwz2_pc.exe` → lưu tại `<exe_dir>/save/PSP/SAVEDATA/`
4. **Mặc định Windows**: `%USERPROFILE%\Documents\My Games\SRW_Z2_Recomp\PSP\SAVEDATA\`

File save được mã hóa chuẩn PSP (`PARAM.SFO` + AES-128/Chnnlsv), tương thích chép qua lại với PSP thật và PPSSPP (`EncryptSave = True`).
