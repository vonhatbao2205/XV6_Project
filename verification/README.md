# Kiểm tra Lab 3 — 14/11/2026

Kiểm tra mã nguồn tại commit `9fa83f6`, không sửa mã kernel, chương trình
user hoặc bộ chấm. Các thay đổi trong lần kiểm tra này là thêm `shell.nix`
và cập nhật khai báo AI trong báo cáo.

Môi trường: NixOS, GCC RISC-V 15.3.0, QEMU 10.2.4, Python 3.13.17,
pexpect 4.9.0. `shell.nix` dùng kênh `<nixpkgs>` của máy, chưa khóa phiên bản.

| Kiểm tra | Kết quả | Log |
| --- | --- | --- |
| `make grade` | 46/46 | `make-grade.log` |
| `usertests -q` (được chạy bởi grader) | ALL TESTS PASSED | `usertests.log` |
| `pgaudit` có sẵn trong repo | 23/23 | `extra-tests.log` |
| `kpgstat` | 95 superpage, 579 PTE mức 0; tiết kiệm 95 trang (380 KB) | `extra-tests.log` |

Chạy lại từ thư mục gốc repo:

```sh
nix-shell --run 'make grade'
nix-shell --run 'make qemu'
```

Trong shell xv6 của lệnh thứ hai, chạy `pgaudit`, rồi `kpgstat`.
Thoát QEMU bằng Ctrl-A rồi X.

Build thành công có cảnh báo linker về `-z relro`, `-z now` bị bỏ qua
và segment RWX; không có lỗi làm thất bại kiểm thử.

`report/Report.pdf` đã được build lại bằng `make -C report`, vẫn có 10 trang.
Trong môi trường hạn chế quyền ghi cache font, lệnh đã dùng là:

```sh
XDG_CACHE_HOME=/tmp/xv6-lab3-review/font-cache make -C report
```

Build báo cáo cần XeLaTeX và latexmk riêng (đã có trên máy này).
Kết quả trên xác nhận các kiểm thử đã chạy; không thay thế việc chấm tay
câu trả lời và báo cáo theo rubric của môn.
