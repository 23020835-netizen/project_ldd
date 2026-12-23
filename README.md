# `sbpipe` — Character Device Driver dạng Pipe

Bài tập lớn cuối học phần môn **Lập trình điều khiển thiết bị** (Trường Đại học Công nghệ — ĐHQGHN).

- **Sinh viên thực hiện:** Lê Thanh Long — `23020835`
- **Nền tảng kiểm thử:** Máy ảo Ubuntu `x86-64`, Linux `7.0.0-56-generic`, 3 CPU, GCC `15.2.0`

## Cấu trúc thư mục

```text
project_ldd/
├── sbpipe.c              # Mã nguồn driver chính (bản đầy đủ, có mutex & wait queue)
├── Makefile              # Biên dịch module sbpipe.ko
├── buggy/
│   ├── sbpipe.c          # Phiên bản cố ý bỏ mutex lock để kiểm chứng bộ test (TC16)
│   └── Makefile
├── tests/
│   ├── test_capacity.sh  # Kiểm tra tham số capacity=0, 32 (<64), 128 (TC01b)
│   ├── test_func.c       # Bộ test chức năng TC01 - TC12 (C + pthreads)
│   ├── test_stress.c     # Stress test đa luồng TC14 (sbpipe0 4W+4R 32B & sbpipe1 1W+1R 200B)
│   ├── test_rmmod.sh     # Kiểm tra rmmod khi còn file mở & gỡ sạch (TC13)
│   └── test_buggy.sh     # Kiểm chứng bộ test phát hiện lỗi trên buggy/sbpipe.ko (TC16)
├── run_tests.sh          # Script chạy toàn bộ TC01 - TC16, kiểm tra dmesg & xuất log
└── README.md
```

## Yêu cầu môi trường

- Linux kernel `7.0` (`x86-64`), máy ảo có **từ 2 CPU trở lên** (`nproc >= 2`).
- Đã cài `gcc`, `make` và kernel headers tương ứng:

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)
```

## 1. Chạy toàn bộ bộ kiểm thử tự động (TC01 – TC16)

Di chuyển vào thư mục gốc của repository (`project_ldd`), cấp quyền thực thi cho các script (chỉ cần chạy 1 lần) rồi chạy `run_tests.sh`:

```bash
cd project_ldd
chmod +x run_tests.sh tests/*.sh

# Chạy đầy đủ theo yêu cầu đề bài (stress test 60 giây)
sudo ./run_tests.sh 60
echo "Exit code: $?"
```

*(Có thể truyền số giây nhỏ hơn khi test nhanh, ví dụ `sudo ./run_tests.sh 10`.)*

> **Lưu ý:** Khi chạy `sudo ./run_tests.sh 60` trên máy ảo (VirtualBox/VMware), tránh tạm dừng (pause) máy ảo hoặc để máy host sleep trong lúc stress test 60 giây để không kích hoạt cảnh báo `watchdog: soft lockup` trong `dmesg`.

Script `run_tests.sh` sẽ tự động:
1. Biên dịch `sbpipe.ko`, `buggy/sbpipe.ko`, `tests/test_func` và `tests/test_stress`.
2. Chạy **TC01b** (`tests/test_capacity.sh`: kiểm tra `capacity=0`, `32` trả `-EINVAL` và `capacity=128` hoạt động đúng 128 byte).
3. Nạp bản chuẩn `sbpipe.ko` và chạy **TC01–TC12** (`test_func`), **TC14** (`test_stress 60s` trên cả `sbpipe0` và `sbpipe1`), **TC13** (`test_rmmod.sh`).
4. Kiểm tra **TC15**: lưu toàn bộ `dmesg` của lần chạy bản chuẩn ra `dmesg_last_run.log` và xác nhận không có `oops`, `BUG` hay `WARNING`.
5. Chạy **TC16** (`tests/test_buggy.sh`): nạp `buggy/sbpipe.ko` (bỏ mutex lock), chạy test xác nhận phát hiện được lỗi đồng thời thật rồi gỡ sạch module.
6. Tự động lưu toàn bộ log màn hình ra `test_last_run.log` và trả về **mã thoát `0`** khi tất cả 17 bài kiểm thử (TC01b, TC01–TC16) đều đạt.

## 2. Chạy riêng từng phần kiểm thử (tùy chọn)

```bash
# Biên dịch 2 chương trình test C
gcc -Wall -Wextra -O2 -pthread tests/test_func.c -o tests/test_func
gcc -Wall -Wextra -O2 -pthread tests/test_stress.c -o tests/test_stress

# Chạy trên bản driver chuẩn
sudo ./tests/test_capacity.sh   # TC01b (kiểm tra tham số capacity=0, 32, 128)
sudo insmod sbpipe.ko
sudo ./tests/test_func          # TC01 - TC12
sudo ./tests/test_stress 60     # TC14 (sbpipe0 4W+4R 32B & sbpipe1 1W+1R 200B, 60s)
sudo ./tests/test_rmmod.sh      # TC13 (kiểm tra rmmod & gỡ module)

# Chạy kiểm chứng bản cố ý bỏ lock (TC16)
sudo ./tests/test_buggy.sh
```
