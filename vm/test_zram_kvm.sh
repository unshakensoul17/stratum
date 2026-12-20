#!/usr/bin/env bash
# test_zram_kvm.sh — Boot disposable Linux 7.0 KVM VM with zram.ko + hybmem_*.ko
# Checks whether stock zram accepts hybmem_hybrid / hybmem_lzav via sysfs,
# runs real data I/O + integrity check on /dev/zram0, and prints mm_stat.
set -euo pipefail

VMDIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$VMDIR/rootfs_zram"
INITRD="$VMDIR/initramfs_zram.cpio.gz"
KERNEL="${KERNEL:-$VMDIR/vmlinuz}"
KVER="$(uname -r)"

if [ ! -r "$KERNEL" ]; then
    echo "ERROR: Kernel image not readable at $KERNEL"
    exit 1
fi

rm -rf "$ROOT"
mkdir -p "$ROOT"/{bin,sbin,proc,sys,dev,tmp}

cp /usr/bin/busybox "$ROOT/bin/busybox"
for cmd in sh mount grep cat echo insmod rmmod lsmod poweroff sleep dmesg dd cmp sha256sum head tail wc; do
    ln -sf busybox "$ROOT/bin/$cmd"
done

# Unpack zram dependencies + zram.ko + hybmem modules
for mod in \
    "kernel/lib/lz4/lz4_compress.ko.zst" \
    "kernel/lib/lz4/lz4hc_compress.ko.zst" \
    "kernel/lib/842/842_compress.ko.zst" \
    "kernel/lib/842/842_decompress.ko.zst" \
    "kernel/drivers/block/zram/zram.ko.zst"; do
    base="$(basename "$mod" .zst)"
    unzstd -q -f "/lib/modules/$KVER/$mod" -o "$ROOT/$base"
done

cp "$VMDIR/../kmodule/hybmem_hybrid.ko" "$ROOT/hybmem_hybrid.ko"
cp "$VMDIR/../kmodule/hybmem_lzav.ko"   "$ROOT/hybmem_lzav.ko"
cp /usr/lib/x86_64-linux-gnu/libc.so.6  "$ROOT/test_data.bin"

cat >"$ROOT/init" <<'EOF'
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== KVM ZRAM PLUG-IN TEST BOOTED ==="
insmod /lz4_compress.ko
insmod /lz4hc_compress.ko
insmod /842_compress.ko
insmod /842_decompress.ko
insmod /zram.ko
insmod /hybmem_hybrid.ko
insmod /hybmem_lzav.ko

echo "--- /proc/crypto hybmem algorithms ---"
grep -E "^name.*: hybmem|^selftest" /proc/crypto | head -n 10

echo "--- Stock zram0 comp_algorithm list ---"
cat /sys/block/zram0/comp_algorithm

for algo in hybmem_hybrid hybmem_lzav; do
    echo "--- Testing zram0 <- $algo ---"
    echo 1 > /sys/block/zram0/reset 2>/dev/null || true
    if echo "$algo" > /sys/block/zram0/comp_algorithm 2>/tmp/zerr; then
        echo "ACCEPTED: $algo"
        echo 67108864 > /sys/block/zram0/disksize
        dd if=/test_data.bin of=/dev/zram0 bs=4096 count=256 2>/dev/null
        dd if=/dev/zram0 of=/tmp/readback.bin bs=4096 count=256 2>/dev/null
        head -c 1048576 /test_data.bin > /tmp/orig1m.bin
        if cmp /tmp/orig1m.bin /tmp/readback.bin; then
            echo "INTEGRITY OK: $algo (1 MiB byte-for-byte)"
        else
            echo "INTEGRITY FAIL: $algo"
        fi
        echo "mm_stat: $(cat /sys/block/zram0/mm_stat)"
        echo 1 > /sys/block/zram0/reset 2>/dev/null || true
    else
        echo "NOT IN STOCK ZRAM BACKEND LIST: $algo ($(cat /tmp/zerr 2>/dev/null || echo EINVAL))"
    fi
done

echo "--- Control test: zram0 <- lz4 ---"
echo 1 > /sys/block/zram0/reset 2>/dev/null || true
echo lz4 > /sys/block/zram0/comp_algorithm
echo 67108864 > /sys/block/zram0/disksize
dd if=/test_data.bin of=/dev/zram0 bs=4096 count=256 2>/dev/null
dd if=/dev/zram0 of=/tmp/readback.bin bs=4096 count=256 2>/dev/null
head -c 1048576 /test_data.bin > /tmp/orig1m.bin
if cmp /tmp/orig1m.bin /tmp/readback.bin; then
    echo "INTEGRITY OK: lz4 control (1 MiB byte-for-byte)"
fi
echo "lz4 mm_stat: $(cat /sys/block/zram0/mm_stat)"
echo 1 > /sys/block/zram0/reset 2>/dev/null || true

rmmod hybmem_lzav
rmmod hybmem_hybrid
rmmod zram
echo "=== KVM ZRAM PLUG-IN TEST COMPLETE ==="
poweroff -f
EOF
chmod +x "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$INITRD")
rm -rf "$ROOT"

KVM_FLAG=""
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    KVM_FLAG="-enable-kvm"
fi

timeout 60 qemu-system-x86_64 $KVM_FLAG -cpu host -m 256M -nographic -no-reboot \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyS0 panic=1 quiet" < /dev/null
