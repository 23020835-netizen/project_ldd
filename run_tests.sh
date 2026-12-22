#!/bin/bash
# Script chạy toàn bộ bộ test sbpipe (TC01-TC15) và kiểm tra dmesg.
# Cách dùng:
#   sudo ./run_tests.sh            # Chạy đầy đủ (stress test 60 giây)
#   sudo ./run_tests.sh 10         # Chạy nhanh (stress test 10 giây)
#   sudo MODULE_KO=./sbpipe_buggy.ko ./run_tests.sh 10  # Test bản cố ý gây lỗi

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

STRESS_SECS="${1:-60}"
MODULE_KO="${MODULE_KO:-$SCRIPT_DIR/sbpipe.ko}"
DMESG_LOG="$SCRIPT_DIR/dmesg_last_run.log"
OVERALL_FAIL=0

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: Vui long chay bang root (vi du: sudo ./run_tests.sh)"
    exit 1
fi

echo "========================================================"
echo "  sbpipe Full Test Suite"
echo "  Date       : $(date)"
echo "  Kernel     : $(uname -r)"
echo "  CPUs       : $(nproc)"
echo "  Module     : $MODULE_KO"
echo "  Stress time: ${STRESS_SECS}s"
echo "========================================================"

# 1. Biên dịch module (nếu dùng sbpipe.ko mặc định) và các chương trình test C
echo "[INFO] Building tests..."
if [ "$MODULE_KO" = "$SCRIPT_DIR/sbpipe.ko" ]; then
    if ! make; then
        echo "[FAIL] Bien dich module sbpipe.ko that bai!"
        exit 1
    fi
fi

if ! gcc -Wall -Wextra -O2 -pthread tests/test_func.c -o tests/test_func; then
    echo "[FAIL] Bien dich tests/test_func.c that bai!"
    exit 1
fi

if ! gcc -Wall -Wextra -O2 -pthread tests/test_stress.c -o tests/test_stress; then
    echo "[FAIL] Bien dich tests/test_stress.c that bai!"
    exit 1
fi

chmod +x tests/test_func tests/test_stress tests/test_rmmod.sh

# 2. Dọn module cũ (nếu đang nạp) và xóa dmesg cũ để chỉ ghi log lần chạy này
rmmod sbpipe 2>/dev/null || true
dmesg -C

# 3. Nạp module cần kiểm thử
echo "[INFO] Loading module: $MODULE_KO"
if ! insmod "$MODULE_KO"; then
    echo "[FAIL] Khong nap duoc module $MODULE_KO"
    dmesg > "$DMESG_LOG"
    exit 1
fi

# 4. Chạy TC01 - TC12 (test chức năng)
echo ""
echo "--- Running TC01 - TC12 (Functional Tests) ---"
if ! ./tests/test_func; then
    OVERALL_FAIL=1
fi

# 5. Chạy TC14 (Stress test 4 writers + 4 readers)
echo ""
echo "--- Running TC14 (Multi-threaded Stress Test) ---"
if ! ./tests/test_stress "$STRESS_SECS"; then
    OVERALL_FAIL=1
fi

# 6. Chạy TC13 (Test rmmod khi còn file mở & gỡ sạch sau khi đóng hết)
echo ""
echo "--- Running TC13 (rmmod Test) ---"
if ! ./tests/test_rmmod.sh; then
    OVERALL_FAIL=1
    rmmod sbpipe 2>/dev/null || true
fi

# 7. TC15: Thu thập và kiểm tra dmesg (bất kỳ oops, BUG, WARNING nào đều là FAIL)
echo ""
echo "--- Running TC15 (dmesg Kernel Log Check) ---"
dmesg > "$DMESG_LOG"

DMESG_ERR_PATTERN='BUG:|Oops:|WARNING:|Call Trace:|scheduling while atomic|general protection fault|KASAN|UBSAN|INFO: possible|lockdep'
if grep -E "$DMESG_ERR_PATTERN" "$DMESG_LOG" >/dev/null 2>&1; then
    echo "[FAIL] TC15: Phat hien canh bao/loi kernel trong dmesg!"
    echo "--- Trich loi tu dmesg ---"
    grep -E -C 2 "$DMESG_ERR_PATTERN" "$DMESG_LOG" | head -n 40
    OVERALL_FAIL=1
else
    echo "[PASS] TC15: dmesg sach, khong co oops/BUG/WARNING"
fi

echo ""
echo "========================================================"
echo "  Full dmesg saved to: $DMESG_LOG"
if [ "$OVERALL_FAIL" -eq 0 ]; then
    echo "  OVERALL RESULT: PASS (exit 0)"
    echo "========================================================"
    exit 0
else
    echo "  OVERALL RESULT: FAIL (exit 1)"
    echo "========================================================"
    exit 1
fi
