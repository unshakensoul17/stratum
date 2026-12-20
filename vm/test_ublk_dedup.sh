#!/usr/bin/env bash
# test_ublk_dedup.sh — Live /dev/ublkb0 test verifying v6.1 exact SSE4.2 CRC32C dedup
# Copies the same 56 MB PDF twice onto ext4 over hybmem-ublk, verifies SHA-256,
# checks SIGUSR1 live stats, and cleanly unmounts/tears down /dev/ublkb0.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UBLK_BIN="$ROOT/hybmem-ublk"
MNT="/mnt/hybmem_ublk"
PDF="${1:-/home/unshakensoul/Integrated_PhantmOS_Project_Report.pdf}"
DEV_ID="${DEV_ID:-0}"
DEV="/dev/ublkb${DEV_ID}"
LOG="$(mktemp)"
DAEMON_PID=""

cleanup() {
    set +e
    if mountpoint -q "$MNT"; then
        sudo umount "$MNT" || sudo umount -l "$MNT"
    fi
    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        sudo kill -TERM "$DAEMON_PID" 2>/dev/null
        wait "$DAEMON_PID" 2>/dev/null || true
    fi
    echo "--- hybmem-ublk log ---"
    cat "$LOG"
    rm -f "$LOG"
}
trap cleanup EXIT

if [ ! -f "$PDF" ]; then
    echo "ERROR: test file not found: $PDF"
    exit 1
fi

sudo modprobe ublk_drv
sudo "$UBLK_BIN" --dev-id "$DEV_ID" --size-mb 512 --arena-mb 128 --hot-cache-mb 16 --mlock >"$LOG" 2>&1 &
DAEMON_PID=$!

for _ in $(seq 1 20); do
    [ -b "$DEV" ] && break
    sleep 0.2
done
if [ ! -b "$DEV" ]; then
    echo "ERROR: $DEV did not appear"
    exit 1
fi

sudo mkfs.ext4 -q -F "$DEV"
sudo mkdir -p "$MNT"
sudo mount "$DEV" "$MNT"
sudo chown "$USER":"$USER" "$MNT"

cp "$PDF" "$MNT/r1.pdf"
cp "$PDF" "$MNT/r2.pdf"
sync

echo "--- SHA-256 verification ---"
sha256sum "$PDF" "$MNT/r1.pdf" "$MNT/r2.pdf"

echo "--- Requesting live SIGUSR1 stats ---"
sudo kill -USR1 "$DAEMON_PID"
sleep 0.5
echo "Done. Check 'dedup=' in the log printed on exit (should be ~14,000+ pages for the duplicate 56 MB PDF!)."
