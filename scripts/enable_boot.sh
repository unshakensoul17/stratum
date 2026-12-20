#!/usr/bin/env bash
set -euo pipefail

# Installs or removes a safe systemd oneshot service to enable /dev/hybmem0
# (2 GiB, prio 110, discard) at boot. Never blocks boot if kernel updates.
#
# Usage:
#   sudo ./scripts/enable_boot.sh enable
#   sudo ./scripts/enable_boot.sh disable
#   ./scripts/enable_boot.sh status

SVC_NAME="hybmem-swap.service"
SVC_PATH="/etc/systemd/system/${SVC_NAME}"
KO="/home/unshakensoul/memlab/kmodule/hybmem_blk.ko"
DISKSIZE_MB="${DISKSIZE_MB:-2048}"

require_root() {
    if [[ $EUID -ne 0 ]]; then
        echo "ERROR: run with sudo: sudo $0 $1" >&2
        exit 1
    fi
}

cmd="${1:-status}"
case "$cmd" in
    enable)
        require_root "$cmd"
        if [[ ! -f "$KO" ]]; then
            echo "ERROR: $KO not found. Build it first: make -C /home/unshakensoul/memlab/kmodule" >&2
            exit 1
        fi
        cat > "$SVC_PATH" <<EOF
[Unit]
Description=hybmem_blk compressed kernel swap device (/dev/hybmem0, ${DISKSIZE_MB} MiB)
After=local-fs.target
DefaultDependencies=yes

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'lsmod | grep -q "^hybmem_blk " || insmod ${KO} disksize_mb=${DISKSIZE_MB}; grep -qs "^/dev/hybmem0 " /proc/swaps || (mkswap /dev/hybmem0 >/dev/null && swapon -d -p 110 /dev/hybmem0)'
ExecStop=/bin/sh -c 'grep -qs "^/dev/hybmem0 " /proc/swaps && swapoff /dev/hybmem0 || true; lsmod | grep -q "^hybmem_blk " && rmmod hybmem_blk || true'
SuccessExitStatus=0 1

[Install]
WantedBy=multi-user.target
EOF
        systemctl daemon-reload
        systemctl enable "$SVC_NAME"
        echo "Enabled ${SVC_NAME} on boot (non-blocking if kernel updates)."
        echo "Note: after a kernel upgrade, rebuild with: make -C /home/unshakensoul/memlab/kmodule"
        ;;
    disable)
        require_root "$cmd"
        systemctl disable "$SVC_NAME" 2>/dev/null || true
        rm -f "$SVC_PATH"
        systemctl daemon-reload
        echo "Disabled and removed ${SVC_NAME}."
        ;;
    status)
        if [[ -f "$SVC_PATH" ]]; then
            echo "Installed: $SVC_PATH"
            systemctl is-enabled "$SVC_NAME" 2>/dev/null || true
        else
            echo "Not installed."
        fi
        ;;
    *)
        echo "Usage: $0 {enable|disable|status}" >&2
        exit 1
        ;;
esac
