#!/bin/bash
# Script chạy toàn bộ bộ test sbpipe (TC01-TC16):
#   - Biên dịch sbpipe.ko (bản chuẩn), buggy/sbpipe.ko (bản cố ý bỏ lock), và các binary test
#   - Chạy TC01b (test tham số capacity: 0 -> EINVAL, 32 -> EINVAL, 128 -> 128B)
#   - Nạp bản chuẩn -> chạy TC01-TC12, TC14 (stress >= 60s cả sbpipe0 & sbpipe1), TC13 (rmmod)
#   - Kiểm tra TC15 (dmesg sạch không oops/BUG/WARNING, lưu dmesg_last_run.log)
#   - Nạp bản buggy -> chạy TC16 (xác nhận bộ test bắt được lỗi thật) -> gỡ sạch
# Trả về mã thoát 0 khi và chỉ khi tất cả đều đạt.
#
# Cách dùng:
#   sudo ./run_tests.sh        # Chạy đầy đủ (stress test 60 giây)
#   sudo ./run_tests.sh 10     # Chạy nhanh (stress test 10 giây)

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

STRESS_SECS="${1:-60}"
TEST_LOG="$SCRIPT_DIR/test_last_run.log"
DMESG_LOG="$SCRIPT_DIR/dmesg_last_run.log"
OVERALL_FAIL=0

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: Vui long chay bang root (vi du: sudo ./run_tests.sh)"
    exit 1
fi

# Tự động vừa in ra màn hình vừa lưu toàn bộ log gốc ra test_last_run.log
exec > >(tee "$TEST_LOG") 2>&1

CPUS="$(nproc)"

# Dùng đúng compiler của kernel (nếu có) để tránh cảnh báo Kbuild compiler differs
MAKE_CC=""
if command -v x86_64-linux-gnu-gcc >/dev/null 2>&1; then
    MAKE_CC="CC=x86_64-linux-gnu-gcc"
fi

echo "========================================================"
echo "  sbpipe Full Test Suite (TC01 - TC16)"
echo "  Date       : $(date)"
echo "  Kernel     : $(uname -r)"
echo "  CPUs       : $CPUS"
echo "  Stress time: ${STRESS_SECS}s"
echo "========================================================"

if [ "$CPUS" -lt 2 ]; then
    echo "[WARN] May ao chi co $CPUS CPU! De bai yeu cau kiem thu tren >= 2 CPU."
fi

# 1. Biên dịch driver bản chuẩn, bản buggy và các chương trình test C
echo ""
echo "--- [Step 1] Building driver & tests ---"
if ! make clean >/dev/null || ! make $MAKE_CC; then
    echo "[FAIL] Bien dich module sbpipe.ko that bai!"
    exit 1
fi

if ! make -C buggy clean >/dev/null || ! make -C buggy $MAKE_CC; then
    echo "[FAIL] Bien dich module buggy/sbpipe.ko that bai!"
    exit 1
fi

if ! gcc -Wall -Wextra -O2 -pthread tests/test_func.c -o tests/test_func; then
    echo "[FAIL] Bien dich tests/test_func.c that bai!"
    exit 1
fi

if ! gcc -Wall -Wextra -O2 -pthread tests/test_stress.c -o tests/test_stress; then
    echo "[FAIL] Bien dich tests/test_stress.c that bai!"
    exit 1
fi

chmod +x tests/test_func tests/test_stress tests/test_capacity.sh tests/test_rmmod.sh tests/test_buggy.sh

# 2. Xóa dmesg cũ, chạy TC01b (kiểm tra tham số capacity=0, 32, 128) rồi nạp bản chuẩn
rmmod sbpipe 2>/dev/null || true
dmesg -C

echo ""
echo "--- [Step 2] Running TC01b (capacity module parameter) & Loading clean sbpipe.ko ---"
if ! ./tests/test_capacity.sh; then
    OVERALL_FAIL=1
fi

if ! insmod ./sbpipe.ko; then
    echo "[FAIL] Khong nap duoc ./sbpipe.ko"
    dmesg > "$DMESG_LOG"
    exit 1
fi

# 3. Chạy TC01 - TC12 (test chức năng)
echo ""
echo "--- [Step 3] Running TC01 - TC12 (Functional Tests) ---"
if ! ./tests/test_func; then
    OVERALL_FAIL=1
fi

# 4. Chạy TC14 (Stress test sbpipe0 4W+4R 32B + sbpipe1 1W+1R 200B)
echo ""
echo "--- [Step 4] Running TC14 (Multi-threaded Stress Test) ---"
if ! ./tests/test_stress "$STRESS_SECS"; then
    OVERALL_FAIL=1
fi

# 5. Chạy TC13 (Test rmmod khi còn file mở & gỡ sạch sau khi đóng hết)
echo ""
echo "--- [Step 5] Running TC13 (rmmod Test) ---"
if ! ./tests/test_rmmod.sh; then
    OVERALL_FAIL=1
    rmmod sbpipe 2>/dev/null || true
fi

# 6. Chạy TC15: Thu thập và kiểm tra dmesg của bản chuẩn
echo ""
echo "--- [Step 6] Running TC15 (dmesg Kernel Log Check) ---"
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

# 7. Chạy TC16: Nạp buggy/sbpipe.ko -> xác nhận bộ test phát hiện lỗi -> gỡ sạch
echo ""
echo "--- [Step 7] Running TC16 (Bug Detection on buggy/sbpipe.ko) ---"
if ! ./tests/test_buggy.sh; then
    OVERALL_FAIL=1
fi

# Đảm bảo không còn module nào bị giữ lại
rmmod sbpipe 2>/dev/null || true

echo ""
echo "========================================================"
echo "  Full test log saved to         : $TEST_LOG"
echo "  Full dmesg (clean run) saved to: $DMESG_LOG"
if [ "$OVERALL_FAIL" -eq 0 ]; then
    echo "  OVERALL RESULT: PASS (TC01 - TC16, exit 0)"
    echo "========================================================"
    exit 0
else
    echo "  OVERALL RESULT: FAIL (exit 1)"
    echo "========================================================"
    exit 1
fi
