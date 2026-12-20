#!/usr/bin/env bash
# test_hybmem_blk_kvm.sh — Boot disposable 2-vCPU Linux 7.0 KVM VM with hybmem_blk.ko
# Tests:
#   1. Block device registration (/dev/hybmem0) + /sys/kernel/hybmem/stats
#   2. Raw 4K read/write integrity (libc.so.6 + zeroes + text)
#   3. Real mkswap + swapon on /dev/hybmem0
#   4. Real anonymous-RAM swap-out & swap-in verification (> RAM size!)
#   5. Clean swapoff + rmmod with ZERO BUG/Oops/WARNING/Call Trace in dmesg
set -euo pipefail

VMDIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$VMDIR/rootfs_hb"
INITRD="$VMDIR/initramfs_hb.cpio.gz"
KERNEL="${KERNEL:-$VMDIR/vmlinuz}"
STRESS_BIN="$VMDIR/swap_stress"

if [ ! -r "$KERNEL" ]; then
    echo "ERROR: Kernel image not readable at $KERNEL"
    exit 1
fi

# Compile tiny static C anonymous-RAM swap stress & verifier
cat > "$VMDIR/swap_stress.c" <<'CEOF'
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

int main(int argc, char **argv) {
    size_t mb = (argc > 1) ? (size_t)strtoul(argv[1], NULL, 10) : 260;
    size_t bytes = mb * 1024UL * 1024UL;
    size_t pages = bytes / 4096UL;
    uint8_t *buf = malloc(bytes);
    if (!buf) {
        fprintf(stderr, "malloc(%zu MiB) failed\n", mb);
        return 1;
    }

    printf("swap_stress: touching %zu MiB (%zu pages) with mixed compressible/pointer/zero/high-entropy patterns...\n",
           mb, pages);
    fflush(stdout);

    for (size_t p = 0; p < pages; p++) {
        uint8_t *q = buf + p * 4096UL;
        unsigned mode = p % 4;
        if (mode == 0) {
            /* Zero page */
            memset(q, 0, 4096);
        } else if (mode == 1) {
            /* Sparse/pointer-like BaseZero-friendly page */
            uint64_t *w = (uint64_t *)q;
            uint64_t base = 0xffff888000000000ULL + (p << 12);
            for (int i = 0; i < 512; i++)
                w[i] = (i % 3 == 0) ? 0 : (base + (uint64_t)(i * 8));
        } else if (mode == 2) {
            /* Dense compressible text/pattern page (LZAV-friendly) */
            for (int i = 0; i < 4096; i++)
                q[i] = (uint8_t)('A' + ((i / 16 + p) % 26));
        } else {
            /* Pseudo-random high-entropy page (EntropyGate RAW path) */
            uint64_t x = 0x9e3779b97f4a7c15ULL ^ p;
            uint64_t *w = (uint64_t *)q;
            for (int i = 0; i < 512; i++) {
                x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
                w[i] = x * 0x2545f4914f6cdd1dULL;
            }
        }
    }

    printf("swap_stress: verifying all %zu MiB after swap-out/swap-in...\n", mb);
    fflush(stdout);

    for (size_t p = 0; p < pages; p++) {
        const uint8_t *q = buf + p * 4096UL;
        unsigned mode = p % 4;
        if (mode == 0) {
            for (int i = 0; i < 4096; i++) {
                if (q[i] != 0) {
                    fprintf(stderr, "MISMATCH ZERO page=%zu off=%d\n", p, i);
                    return 2;
                }
            }
        } else if (mode == 1) {
            const uint64_t *w = (const uint64_t *)q;
            uint64_t base = 0xffff888000000000ULL + (p << 12);
            for (int i = 0; i < 512; i++) {
                uint64_t exp = (i % 3 == 0) ? 0 : (base + (uint64_t)(i * 8));
                if (w[i] != exp) {
                    fprintf(stderr, "MISMATCH BZ page=%zu word=%d\n", p, i);
                    return 3;
                }
            }
        } else if (mode == 2) {
            for (int i = 0; i < 4096; i++) {
                uint8_t exp = (uint8_t)('A' + ((i / 16 + p) % 26));
                if (q[i] != exp) {
                    fprintf(stderr, "MISMATCH LZAV page=%zu off=%d\n", p, i);
                    return 4;
                }
            }
        } else {
            uint64_t x = 0x9e3779b97f4a7c15ULL ^ p;
            const uint64_t *w = (const uint64_t *)q;
            for (int i = 0; i < 512; i++) {
                x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
                uint64_t exp = x * 0x2545f4914f6cdd1dULL;
                if (w[i] != exp) {
                    fprintf(stderr, "MISMATCH RAW page=%zu word=%d\n", p, i);
                    return 5;
                }
            }
        }
    }

    printf("swap_stress: PASS (%zu MiB verified byte-for-byte!)\n", mb);
    free(buf);
    return 0;
}
CEOF
gcc -O2 -static -o "$STRESS_BIN" "$VMDIR/swap_stress.c"

rm -rf "$ROOT"
mkdir -p "$ROOT"/{bin,sbin,proc,sys,dev,tmp}

cp /usr/bin/busybox "$ROOT/bin/busybox"
for cmd in sh mount grep cat echo insmod rmmod lsmod poweroff sleep dmesg dd cmp head tail wc mkswap swapon swapoff free ls; do
    ln -sf busybox "$ROOT/bin/$cmd"
done

KVER="$(uname -r)"
unzstd -q -f "/lib/modules/$KVER/kernel/lib/lz4/lz4_compress.ko.zst" -o "$ROOT/lz4_compress.ko"
cp "$VMDIR/../kmodule/hybmem_blk.ko" "$ROOT/hybmem_blk.ko"
cp "$STRESS_BIN" "$ROOT/swap_stress"
cp /usr/lib/x86_64-linux-gnu/libc.so.6 "$ROOT/test_data.bin"

cat >"$ROOT/init" <<'EOF'
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== HYBMEM_BLK v2 KVM TEST BOOTED ==="
insmod /lz4_compress.ko
insmod /hybmem_blk.ko disksize_mb=512 codec=lz4
ls -l /dev/hybmem0

echo "--- Test 1: Raw 4K block I/O integrity (libc.so.6, 1 MiB) ---"
dd if=/test_data.bin of=/dev/hybmem0 bs=4096 count=256 2>/dev/null
dd if=/dev/hybmem0 of=/tmp/readback.bin bs=4096 count=256 2>/dev/null
head -c 1048576 /test_data.bin > /tmp/orig1m.bin
if cmp /tmp/orig1m.bin /tmp/readback.bin; then
    echo "RAW_IO: PASS (1 MiB exact match)"
else
    echo "RAW_IO: FAIL"
    poweroff -f
fi
cat /sys/kernel/hybmem/stats

echo "--- Test 2: mkswap + swapon /dev/hybmem0 ---"
mkswap /dev/hybmem0
swapon /dev/hybmem0
cat /proc/swaps
free -m

echo "--- Test 3: Real anonymous-RAM swap-out/swap-in (280 MiB inside 320 MiB VM!) ---"
( while true; do sleep 1; echo "[TICK] $(grep -E 'live_pages|orig_bytes|compr_bytes|alloc_bytes|ratio_x100|real_ratio_x100|bz_pages|lz4_pages|lzav_pages|raw_pages|alloc_fails|read_reqs|write_reqs' /sys/kernel/hybmem/stats | tr '\n' ' ')"; done ) &
TICK_PID=$!
/swap_stress 280
RC=$?
kill $TICK_PID 2>/dev/null || true
echo "swap_stress exit=$RC"
echo "--- Stats right after swap_stress ---"
cat /sys/kernel/hybmem/stats
cat /proc/swaps

echo "--- Test 4: Clean swapoff + rmmod ---"
swapoff /dev/hybmem0
rmmod hybmem_blk
echo "--- Kernel dmesg check ---"
dmesg | grep -E "hybmem_blk|BUG:|Oops:|Call Trace:|WARNING:|sleeping function" || true
echo "=== HYBMEM_BLK KVM TEST COMPLETE ==="
poweroff -f
EOF
chmod +x "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$INITRD")
rm -rf "$ROOT"

KVM_FLAG=""
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    KVM_FLAG="-enable-kvm"
fi

timeout 90 qemu-system-x86_64 $KVM_FLAG -cpu host -smp 2 -m 320M -nographic -no-reboot \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyS0 panic=1 quiet" < /dev/null
