#!/bin/bash
# TC16: Kiểm chứng bộ test phát hiện được lỗi thật trên phiên bản driver riêng cố ý bỏ lock (buggy/sbpipe.c).
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$SCRIPT_DIR"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: Vui long chay bang root (vi du: sudo ./tests/test_buggy.sh)"
    exit 1
fi

echo "========================================================"
echo "  TC16: Bug Detection Test (buggy/sbpipe.c - bo mutex lock)"
echo "  Kernel: $(uname -r) | CPUs: $(nproc)"
echo "========================================================"

# 1. Build bản driver cố ý bỏ lock trong thư mục buggy/ và các binary test
MAKE_CC=""
if command -v x86_64-linux-gnu-gcc >/dev/null 2>&1; then
    MAKE_CC="CC=x86_64-linux-gnu-gcc"
fi

rmmod sbpipe 2>/dev/null || true
if ! make -C buggy $MAKE_CC; then
    echo "[FAIL] TC16: Khong bien dich duoc buggy/sbpipe.ko"
    exit 1
fi

gcc -Wall -Wextra -O2 -pthread tests/test_func.c -o tests/test_func
gcc -Wall -Wextra -O2 -pthread tests/test_stress.c -o tests/test_stress
chmod +x tests/test_func tests/test_stress

# 2. Nạp buggy/sbpipe.ko và chạy test_func + test_stress (10 giây)
if ! insmod buggy/sbpipe.ko; then
    echo "[FAIL] TC16: Khong nap duoc buggy/sbpipe.ko"
    exit 1
fi

CAUGHT=0

echo ""
echo "--- Chay test_func tren buggy/sbpipe.ko (ky vong TC08 that bai) ---"
if ! timeout 20s ./tests/test_func; then
    CAUGHT=1
fi

echo ""
echo "--- Chay test_stress (10s) tren buggy/sbpipe.ko (ky vong TC14 that bai) ---"
if ! timeout 25s ./tests/test_stress 10; then
    CAUGHT=1
fi

# 3. Gỡ module lỗi
rmmod sbpipe 2>/dev/null || true

echo ""
if [ "$CAUGHT" -eq 1 ]; then
    echo "[PASS] TC16: Bo test da phat hien duoc loi dong thoi tren buggy/sbpipe.ko!"
    exit 0
else
    echo "[FAIL] TC16: Bo test KHONG phat hien duoc loi (hay kiem tra so CPU >= 2)!"
    exit 1
fi
