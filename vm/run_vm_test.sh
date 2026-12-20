#!/usr/bin/env bash
set -euo pipefail

VMDIR="$(cd "$(dirname "$0")" && pwd)"
KERNEL="${KERNEL:-$VMDIR/vmlinuz}"
INITRD="$VMDIR/initramfs.cpio.gz"

if [ ! -f "$INITRD" ]; then
    bash "$VMDIR/build_initramfs.sh"
fi

if [ ! -r "$KERNEL" ]; then
    echo "ERROR: Kernel image not readable at $KERNEL"
    echo "Copy your host kernel once for disposable VM testing:"
    echo "  sudo cp /boot/vmlinuz-\$(uname -r) $KERNEL && sudo chown \$USER $KERNEL"
    exit 1
fi

KVM_FLAG=""
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    KVM_FLAG="-enable-kvm"
fi

exec qemu-system-x86_64 $KVM_FLAG -cpu host -m 256M -nographic -no-reboot \
    -kernel "$KERNEL" \
    -initrd "$INITRD" \
    -append "console=ttyS0 panic=1 quiet"
