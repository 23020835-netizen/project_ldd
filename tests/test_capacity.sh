#!/bin/bash
# TC01b: Kiểm tra tham số module capacity (từ chối capacity=0, capacity=32 < 64;
#        chấp nhận capacity=128 và hoạt động đúng dung lượng 128 byte).
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
MODULE_KO="$SCRIPT_DIR/sbpipe.ko"

rmmod sbpipe 2>/dev/null || true

# 1. capacity=0 phải bị từ chối (-EINVAL)
if insmod "$MODULE_KO" capacity=0 2>/dev/null; then
    echo "[FAIL] TC01b: insmod capacity=0 khong bi tu choi!"
    rmmod sbpipe 2>/dev/null || true
    exit 1
fi

# 2. capacity=32 (< 64 byte atomic) phải bị từ chối (-EINVAL)
if insmod "$MODULE_KO" capacity=32 2>/dev/null; then
    echo "[FAIL] TC01b: insmod capacity=32 (< 64) khong bi tu choi!"
    rmmod sbpipe 2>/dev/null || true
    exit 1
fi

# 3. capacity=128 phải nạp thành công và giới hạn đúng 128 byte
if ! insmod "$MODULE_KO" capacity=128; then
    echo "[FAIL] TC01b: Khong nap duoc module voi capacity=128!"
    exit 1
fi

CAP_VAL="$(cat /sys/module/sbpipe/parameters/capacity 2>/dev/null)"
if [ "$CAP_VAL" != "128" ]; then
    echo "[FAIL] TC01b: Gia tri sysfs capacity=$CAP_VAL (ky vong 128)!"
    rmmod sbpipe 2>/dev/null || true
    exit 1
fi

if ! python3 -c '
import os, errno, sys
fd = os.open("/dev/sbpipe0", os.O_RDWR | os.O_NONBLOCK)
n = os.write(fd, b"X" * 200)
if n != 128:
    print(f"Expected write=128, got {n}")
    sys.exit(1)
try:
    os.write(fd, b"Y")
    print("Expected EAGAIN on full 128B buffer")
    sys.exit(1)
except OSError as e:
    if e.errno != errno.EAGAIN:
        print(f"Expected EAGAIN, got {e}")
        sys.exit(1)
data = os.read(fd, 200)
os.close(fd)
if len(data) != 128 or data != b"X" * 128:
    print(f"Read mismatch: len={len(data)}")
    sys.exit(1)
'; then
    echo "[FAIL] TC01b: Hanh vi ring buffer khong dung voi capacity=128!"
    rmmod sbpipe 2>/dev/null || true
    exit 1
fi

if ! rmmod sbpipe; then
    echo "[FAIL] TC01b: Khong go duoc module sau khi test capacity=128!"
    exit 1
fi

echo "[PASS] TC01b: Tham so capacity (0 va 32 -> EINVAL; 128 -> dung luong thuc te dung 128B)"
exit 0
