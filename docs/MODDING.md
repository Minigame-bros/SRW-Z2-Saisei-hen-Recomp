# Hướng dẫn Modding & Việt hóa — SRW Z2 Saisei-hen Native PC

> **Lưu ý:** Các tính năng mod và tùy chọn dòng lệnh nâng cao dành cho cộng đồng sáng tạo nội dung / modder. Hãy sao lưu file save trước khi thử nghiệm mod mới — người dùng tự chịu trách nhiệm với các bản mod từ bên thứ ba.

---

## 1. Chỉnh sửa giao diện PC (`lang/`)
Các chuỗi văn bản của menu cài đặt PC và overlay nằm trong:
- `lang/ui_vi.ini` (Tiếng Việt)
- `lang/ui_en.ini` (Tiếng Anh)

Bạn có thể tạo thêm ngôn ngữ mới (ví dụ `lang/ui_ja.ini`) rồi đặt `ui_lang=ja` trong `srwz2_pc.ini`.

---

## 2. Tạo gói Việt hóa / Dịch thuật trong game (`mods/lang/`)
Runtime hỗ trợ 2 cơ chế dịch thuật song song mà không cần sửa trực tiếp file `.iso`:

### Cách A: Text Hook HD (Khuyên dùng cho dịch hội thoại / UI)
1. Sao chép thư mục mẫu `mods/lang/vi_template/` thành tên gói của bạn, ví dụ `mods/lang/my_vi/`.
2. Chỉnh thông tin gói trong `manifest.ini` và thêm các dòng ánh xạ chuỗi gốc → chuỗi dịch vào `text_hook.tsv` (UTF-8, phân cách bằng ký tự Tab).
3. Trong `srwz2_pc.ini`, bật:
   ```ini
   [Language]
   game_pack=my_vi

   [System]
   hd_text_hook=1
   ```
4. *(Dành cho người dịch)* Để xuất danh sách chuỗi game đang hiển thị ra `mods/lang/dump_text.tsv`, đặt tạm `dump_text=1` trong `srwz2_pc.ini` khi chạy test, sau đó đặt lại `dump_text=0` trước khi phát hành gói dịch.

### Cách B: Ghi đè file tài nguyên trong đĩa (`disc0:`)
Mọi file đặt trong `mods/lang/<game_pack>/<đường_dẫn_trong_ISO>` sẽ tự động được ưu tiên đọc thay cho file gốc trong `.iso`.

---

## 3. Ghi đè Texture HD (`mods/hd_tex/` & `mods/pc_ui/`)
- Bật `hd_textures=1` trong `srwz2_pc.ini` để nạp các file PNG độ phân giải cao theo mã hash từ `mods/hd_tex/<hash>.png`.
- Để trích xuất texture gốc làm mẫu vẽ lại, đặt tạm `dump_textures=1` (ảnh sẽ xuất vào `mods/hd_tex/dump/`), sau đó tắt lại `dump_textures=0` khi chơi bình thường để tránh nặng ổ cứng.

---

## 4. Chế độ thư mục giải nén cho Dev / Modder *(Tự chịu trách nhiệm)*
Nếu bạn đang thử nghiệm chỉnh sửa nhiều file nhị phân liên tục và muốn đọc từ thư mục đã giải nén thay vì mount `.iso`, chạy game với tham số:

```powershell
.\srwz2_pc.exe --disc-root="C:\path\to\extracted_iso" --eboot="C:\path\to\ULJS00460_EBOOT.BIN"
```
