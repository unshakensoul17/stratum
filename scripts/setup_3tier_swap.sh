#!/usr/bin/env bash
set -euo pipefail

# 3-Tier Swap Setup for Intel Celeron N4020 (3.6 GiB RAM, Linux 7.0)
#   Tier 1: /dev/hybmem0  2 GiB  prio 110  (EntropyGate + BaseZero + LZAV 7.2, discard)
#   Tier 2: /dev/zram0    4 GiB  prio 100  (lz4)
#   Tier 3: /swapfile     2 GiB  prio  -1  (SSD emergency overflow)
#
# Usage:
#   sudo ./scripts/setup_3tier_swap.sh apply
#   sudo ./scripts/setup_3tier_swap.sh revert
#   ./scripts/setup_3tier_swap.sh status

KO="/home/unshakensoul/memlab/kmodule/hybmem_blk.ko"
HYBMEM_MB=2048
ZRAM_SIZE=4G
SWAPFILE="/swapfile"
SWAPFILE_SIZE="2G"
REVERT_SWAPFILE_SIZE="4G"

require_root() {
    if [[ $EUID -ne 0 ]]; then
        echo "ERROR: run with sudo: sudo $0 $1" >&2
        exit 1
    fi
}

check_mem_for_swapoff() {
    local dev="$1"
    local avail_kb used_kb
    avail_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    used_kb=$(awk -v d="$dev" '$1==d {print $4}' /proc/swaps)
    used_kb="${used_kb:-0}"
    if (( used_kb > 0 && avail_kb < used_kb + 131072 )); then
        echo "ERROR: MemAvailable (${avail_kb} KiB) too low to swapoff ${dev} (${used_kb} KiB used)." >&2
        exit 1
    fi
}

show_status() {
    echo "=== Active Swap Tiers ==="
    swapon --show || true
    echo "=== hybmem0 ==="
    if [[ -r /sys/kernel/hybmem/stats ]]; then
        cat /sys/kernel/hybmem/stats
    else
        echo "not loaded"
    fi
    echo "=== zram0 ==="
    if [[ -r /sys/block/zram0/comp_algorithm ]]; then
        echo "alg: $(cat /sys/block/zram0/comp_algorithm)"
        echo "disksize: $(cat /sys/block/zram0/disksize)"
        echo "mm_stat: $(cat /sys/block/zram0/mm_stat)"
    else
        echo "not present"
    fi
    echo "=== Memory ==="
    free -h | sed -n '1,3p'
}

set_zram() {
    local size="$1" alg="$2"
    local target_bytes cur_bytes cur_alg
    target_bytes=$(numfmt --from=iec "$size")
    cur_bytes=$(cat /sys/block/zram0/disksize)
    cur_alg=$(sed -n 's/.*\[\([^]]*\)\].*/\1/p' /sys/block/zram0/comp_algorithm)
    if [[ "$cur_alg" == "$alg" && "$cur_bytes" == "$target_bytes" ]]; then
        echo "zram0: already $alg ($size)."
        return
    fi
    check_mem_for_swapoff /dev/zram0
    echo "zram0: setting $alg ($size, prio 100)..."
    grep -qs '^/dev/zram0[[:space:]]' /proc/swaps && swapoff /dev/zram0
    echo 1 > /sys/block/zram0/reset
    echo "$alg" > /sys/block/zram0/comp_algorithm
    echo "$size" > /sys/block/zram0/disksize
    mkswap /dev/zram0 > /dev/null
    swapon -p 100 /dev/zram0
}

set_swapfile() {
    local size="$1"
    local target_bytes cur_bytes=0
    target_bytes=$(numfmt --from=iec "$size")
    if [[ -f "$SWAPFILE" ]]; then
        cur_bytes=$(stat -c%s "$SWAPFILE")
    fi
    # Allow small rounding tolerance when already active at exact size
    if [[ "$cur_bytes" == "$target_bytes" ]] && grep -qs "^${SWAPFILE}[[:space:]]" /proc/swaps; then
        echo "swapfile: already $size and active."
        return
    fi
    check_mem_for_swapoff "$SWAPFILE"
    echo "swapfile: resizing $SWAPFILE to $size (prio -1)..."
    grep -qs "^${SWAPFILE}[[:space:]]" /proc/swaps && swapoff "$SWAPFILE"
    rm -f "$SWAPFILE"
    fallocate -l "$size" "$SWAPFILE"
    chmod 600 "$SWAPFILE"
    mkswap "$SWAPFILE" > /dev/null
    swapon -p -1 "$SWAPFILE"
}

cmd="${1:-status}"
case "$cmd" in
    apply)
        require_root "$cmd"
        if [[ ! -f "$KO" ]]; then
            echo "ERROR: $KO not found. Run: make -C /home/unshakensoul/memlab/kmodule" >&2
            exit 1
        fi
        # Tier 1: /dev/hybmem0 (2G, prio 110, discard)
        if [[ ! -d /sys/module/hybmem_blk ]]; then
            echo "hybmem0: loading $KO (disksize_mb=${HYBMEM_MB})..."
            insmod "$KO" "disksize_mb=${HYBMEM_MB}"
        fi
        if ! grep -qs '^/dev/hybmem0[[:space:]]' /proc/swaps; then
            mkswap /dev/hybmem0 > /dev/null
            swapon -d -p 110 /dev/hybmem0
        fi
        # Tier 2: /dev/zram0 (4G, lz4, prio 100)
        set_zram "$ZRAM_SIZE" lz4
        # Tier 3: /swapfile (2G, prio -1)
        set_swapfile "$SWAPFILE_SIZE"
        echo
        show_status
        ;;
    revert)
        require_root "$cmd"
        if grep -qs '^/dev/hybmem0[[:space:]]' /proc/swaps; then
            check_mem_for_swapoff /dev/hybmem0
            echo "hybmem0: disabling..."
            swapoff /dev/hybmem0
        fi
        if [[ -d /sys/module/hybmem_blk ]]; then
            echo "hybmem0: unloading module..."
            rmmod hybmem_blk
        fi
        set_zram 4G lz4
        set_swapfile "$REVERT_SWAPFILE_SIZE"
        echo
        show_status
        ;;
    status)
        show_status
        ;;
    *)
        echo "Usage: $0 {apply|revert|status}" >&2
        exit 1
        ;;
esac
