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
cp "$VMDIR/../kmodule/hybmem_hybrid.ko" "$ROOT/hybmem_hybrid.ko"
cp "$VMDIR/../kmodule/hybmem_lzav.ko" "$ROOT/hybmem_lzav.ko"
cp "$VMDIR/../kmodule/hybmem_kbench.ko" "$ROOT/hybmem_kbench.ko"
KVER="$(uname -r)"
unzstd -q -f "/lib/modules/$KVER/kernel/lib/lz4/lz4_compress.ko.zst" -o "$ROOT/lz4_compress.ko"
unzstd -q -f "/lib/modules/$KVER/kernel/crypto/lz4.ko.zst" -o "$ROOT/lz4.ko"
unzstd -q -f "/lib/modules/$KVER/kernel/crypto/zstd.ko.zst" -o "$ROOT/zstd.ko"

# Bundle real-world corpus files (capped to 2 MiB each in kbench)
cp /usr/lib/x86_64-linux-gnu/libc.so.6 "$ROOT/corpus_libc.bin"
cp /usr/bin/python3 "$ROOT/corpus_py.bin"
cp /home/unshakensoul/Convico_AdMob_Implementation_Guide.pdf "$ROOT/corpus_pdf.bin"
cp /home/unshakensoul/Kavana-100-story-openings.json "$ROOT/corpus_json.bin"

cat >"$ROOT/init" <<'EOF'
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== HYBMEM DISPOSABLE KVM 4-ALGO SHOOTOUT VM BOOTED ==="
insmod /lz4_compress.ko
insmod /lz4.ko
insmod /zstd.ko
insmod /hybmem_comp.ko
insmod /hybmem_hybrid.ko
insmod /hybmem_lzav.ko
if [ $? -ne 0 ]; then
    echo "FAIL: insmod hybmem_lzav.ko failed"
    dmesg | tail -n 20
    poweroff -f
fi

insmod /hybmem_kbench.ko
dmesg | grep hybmem_kbench

rmmod hybmem_kbench
rmmod hybmem_lzav
rmmod hybmem_hybrid
rmmod hybmem_comp
rmmod zstd
rmmod lz4
rmmod lz4_compress
echo "=== KVM 4-ALGO SHOOTOUT PASSED ==="
poweroff -f
EOF
chmod +x "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$VMDIR/initramfs.cpio.gz")
ls -lh "$VMDIR/initramfs.cpio.gz"
echo "Built disposable initramfs cleanly."
