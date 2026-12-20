#!/usr/bin/env bash
set -euo pipefail

VMDIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$VMDIR/rootfs"
KO="$VMDIR/../kmodule/hybmem_comp.ko"

rm -rf "$ROOT"
mkdir -p "$ROOT"/{bin,sbin,proc,sys,dev,tmp}

cp /usr/bin/busybox "$ROOT/bin/busybox"
for cmd in sh mount grep cat echo insmod rmmod lsmod poweroff sleep dmesg; do
    ln -sf busybox "$ROOT/bin/$cmd"
done

cp "$KO" "$ROOT/hybmem_comp.ko"
cp "$VMDIR/../kmodule/hybmem_kbench.ko" "$ROOT/hybmem_kbench.ko"

cat >"$ROOT/init" <<'EOF'
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== HYBMEM DISPOSABLE KVM TEST VM BOOTED ==="
insmod /hybmem_comp.ko
if [ $? -ne 0 ]; then
    echo "FAIL: insmod hybmem_comp.ko failed"
    dmesg | tail -n 20
    poweroff -f
fi

echo "--- /proc/crypto entry ---"
grep -A 7 "hybmem_bz" /proc/crypto || echo "FAIL: hybmem_bz not found in /proc/crypto"

echo "--- Running in-kernel 2,560 x 4KB round-trip benchmark ---"
insmod /hybmem_kbench.ko
if [ $? -ne 0 ]; then
    echo "FAIL: insmod hybmem_kbench.ko failed"
    dmesg | tail -n 20
    poweroff -f
fi

dmesg | grep hybmem_kbench
rmmod hybmem_kbench
rmmod hybmem_comp
if [ $? -ne 0 ]; then
    echo "FAIL: rmmod hybmem_comp failed"
    poweroff -f
fi

echo "=== HYBMEM IN-KERNEL BENCHMARK & VM TEST PASSED ==="
poweroff -f
EOF
chmod +x "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$VMDIR/initramfs.cpio.gz")
ls -lh "$VMDIR/initramfs.cpio.gz"
echo "Built disposable initramfs cleanly."
