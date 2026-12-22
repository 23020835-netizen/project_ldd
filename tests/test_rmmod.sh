#!/bin/bash
# TC13: Kiểm tra rmmod bị từ chối khi còn file mở; đóng hết thì gỡ sạch không để lại gì.
set -u

DEV="/dev/sbpipe0"

if ! lsmod | grep -q '^sbpipe '; then
    echo "[FAIL] TC13: Module sbpipe chua duoc nap"
    exit 1
fi

# Giữ mở /dev/sbpipe0 bằng file descriptor 3
exec 3<"$DEV"

if rmmod sbpipe 2>/dev/null; then
    echo "[FAIL] TC13: rmmod thanh cong du van con file dang mo!"
    exec 3<&-
    exit 1
fi

# Đóng file descriptor 3 rồi gỡ module
exec 3<&-

if ! rmmod sbpipe; then
    echo "[FAIL] TC13: Khong go duoc module sau khi da dong het file!"
    exit 1
fi

if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ] || lsmod | grep -q '^sbpipe '; then
    echo "[FAIL] TC13: Go module nhung van con thiet bi hoac module ton tai!"
    exit 1
fi

echo "[PASS] TC13: rmmod bi tu choi khi con file mo va go sach sau khi dong het"
exit 0
