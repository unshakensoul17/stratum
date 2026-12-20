#!/usr/bin/env bash
set -euo pipefail

# Safe, reversible runtime tuning for Intel Celeron N4020 (2C, 3.6 GiB RAM, SATA SSD).
# Does NOT modify boot config, /etc/fstab, or disk partitions. Reverts on reboot.
#
# Usage:
#   sudo ./scripts/tune_celeron.sh apply    # lz4 zram + performance governor + SSD none scheduler
#   sudo ./scripts/tune_celeron.sh revert   # zstd zram + schedutil governor + mq-deadline scheduler
#   ./scripts/tune_celeron.sh status        # show current state (no sudo required)

ZRAM_DEV="${ZRAM_DEV:-/dev/zram0}"
ZRAM_SYS="/sys/block/$(basename "$ZRAM_DEV")"
ZRAM_SIZE="${ZRAM_SIZE:-4G}"
ZRAM_PRIO="${ZRAM_PRIO:-100}"
SSD_SCHED="/sys/block/${SSD_NAME:-sda}/queue/scheduler"

show_status() {
    echo "=== Swap ==="
    swapon --show || true
    echo "=== zram ==="
    if [[ -r "$ZRAM_SYS/comp_algorithm" ]]; then
        echo "alg: $(cat "$ZRAM_SYS/comp_algorithm")"
        echo "disksize: $(cat "$ZRAM_SYS/disksize")"
        echo "mm_stat: $(cat "$ZRAM_SYS/mm_stat")"
    else
        echo "not present: $ZRAM_SYS"
    fi
    echo "=== CPU governor ==="
    for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
        [[ -r "$g" ]] && echo "$(basename "$(dirname "$(dirname "$g")")"): $(cat "$g")"
    done
    echo "=== SSD scheduler ($SSD_SCHED) ==="
    [[ -r "$SSD_SCHED" ]] && cat "$SSD_SCHED" || echo "not present"
    echo "=== Memory ==="
    free -h | sed -n '1,3p'
}

require_root() {
    if [[ $EUID -ne 0 ]]; then
        echo "ERROR: run with sudo: sudo $0 $1" >&2
        exit 1
    fi
}

switch_zram() {
    local alg="$1"
    if [[ ! -d "$ZRAM_SYS" ]]; then
        echo "WARN: $ZRAM_SYS not found, skipping zram."
        return
    fi

    # Safety check: ensure we have enough free+reclaimable RAM to absorb swapoff.
    local avail_kb swap_used_kb
    avail_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    swap_used_kb=$(awk -v d="$ZRAM_DEV" '$1==d {print $4}' /proc/swaps)
    swap_used_kb="${swap_used_kb:-0}"
    if (( swap_used_kb > 0 && avail_kb < swap_used_kb + 131072 )); then
        echo "ERROR: MemAvailable (${avail_kb} KiB) too low to safely swapoff ${ZRAM_DEV} (${swap_used_kb} KiB used)." >&2
        echo "Close some apps first and retry." >&2
        exit 1
    fi

    local cur_alg cur_size target_size
    cur_alg=$(sed -n 's/.*\[\([^]]*\)\].*/\1/p' "$ZRAM_SYS/comp_algorithm")
    cur_size=$(cat "$ZRAM_SYS/disksize")
    target_size=$(numfmt --from=iec "$ZRAM_SIZE")
    if [[ "$cur_alg" == "$alg" && "$cur_size" == "$target_size" ]]; then
        echo "zram: already using '$alg' ($ZRAM_SIZE), skipping reset."
        return
    fi

    echo "zram: switching $ZRAM_DEV ($cur_alg -> $alg, size=$ZRAM_SIZE, prio=$ZRAM_PRIO)..."
    if grep -qs "^${ZRAM_DEV}[[:space:]]" /proc/swaps; then
        swapoff "$ZRAM_DEV"
    fi
    echo 1 > "$ZRAM_SYS/reset"
    echo "$alg" > "$ZRAM_SYS/comp_algorithm"
    echo "$ZRAM_SIZE" > "$ZRAM_SYS/disksize"
    mkswap "$ZRAM_DEV" > /dev/null
    swapon -p "$ZRAM_PRIO" "$ZRAM_DEV"
}

set_governor() {
    local gov="$1"
    for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
        if [[ -w "$g" ]]; then
            echo "$gov" > "$g"
        fi
    done
    echo "cpu: governor set to '$gov'."
}

set_scheduler() {
    local sched="$1"
    if [[ -w "$SSD_SCHED" ]]; then
        echo "$sched" > "$SSD_SCHED"
        echo "ssd: scheduler set to '$sched' ($SSD_SCHED)."
    else
        echo "WARN: $SSD_SCHED not writable, skipping."
    fi
}

cmd="${1:-status}"
case "$cmd" in
    apply)
        require_root "$cmd"
        switch_zram lz4
        set_governor performance
        set_scheduler none
        echo
        show_status
        ;;
    revert)
        require_root "$cmd"
        switch_zram zstd
        set_governor schedutil
        set_scheduler mq-deadline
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
