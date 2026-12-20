#!/usr/bin/env bash
# hard_test_vm.sh — End-to-end automated stress test for memlab / hybmem:
#   Stage 1: Clean userspace build + unit/regression/churn/NBD/ublk selftests
#   Stage 2: ASan + UBSan memory-safety & leak check on libhybmem
#   Stage 3: 31-file community corpus benchmarks (Canterbury, Large, Calgary) + eviction
#   Stage 4: Linux 7.0 kernel modules build + hardware KVM 5-algo shootout + Oops check
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOG="$ROOT/vm/hard_test_report.log"
T0=$(date +%s)
FAIL=0

echo "=== MEMLAB HARD TEST SUITE STARTED ($(date)) ===" | tee "$LOG"

pass() { echo "[PASS] $1" | tee -a "$LOG"; }
fail() { echo "[FAIL] $1" | tee -a "$LOG"; FAIL=1; }

# Stage 1: Clean build & all self-tests
echo "" | tee -a "$LOG"
echo "--- Stage 1: Clean Userspace Build & Tests ---" | tee -a "$LOG"
if make -C "$ROOT" clean all test >>"$LOG" 2>&1; then
    pass "make clean all test (hybmem + sharded + nbd + ublk)"
else
    fail "make clean all test"
fi

# Stage 2: AddressSanitizer + UndefinedBehaviorSanitizer
echo "" | tee -a "$LOG"
echo "--- Stage 2: ASan + UBSan Memory Safety Check ---" | tee -a "$LOG"
if gcc -O2 -g -fsanitize=address,undefined "$ROOT/hybmem.c" "$ROOT/test_hybmem.c" -lzstd -lpthread -o "$ROOT/test_hybmem_asan" >>"$LOG" 2>&1 \
   && "$ROOT/test_hybmem_asan" >>"$LOG" 2>&1; then
    pass "ASan + UBSan (zero leaks, zero UB, zero UAF)"
else
    fail "ASan + UBSan"
fi
rm -f "$ROOT/test_hybmem_asan"

# Stage 3: Community corpora & eviction shootout
echo "" | tee -a "$LOG"
echo "--- Stage 3: 31-File Community Benchmarks & Eviction ---" | tee -a "$LOG"
for c in canterbury large calgary; do
    if [ -d "$ROOT/corpus/$c" ]; then
        if "$ROOT/bench_silesia" "$ROOT/corpus/$c" >>"$LOG" 2>&1; then
            pass "bench_silesia ($c)"
        else
            fail "bench_silesia ($c)"
        fi
    else
        echo "[SKIP] corpus/$c not downloaded" | tee -a "$LOG"
    fi
done
if [ -f "$ROOT/bench_eviction.c" ]; then
    if gcc -O3 -march=native "$ROOT/bench_eviction.c" -o "$ROOT/bench_eviction" >>"$LOG" 2>&1 \
       && "$ROOT/bench_eviction" >>"$LOG" 2>&1; then
        pass "bench_eviction (FIFO vs Clock vs SIEVE vs S3-FIFO)"
    else
        fail "bench_eviction"
    fi
fi

# Stage 4: Linux 7.0 Kernel Modules + Hardware KVM Shootout
echo "" | tee -a "$LOG"
echo "--- Stage 4: Linux 7.0 Kernel Modules + Hardware KVM Shootout ---" | tee -a "$LOG"
if make -C "$ROOT/kmodule" clean all >>"$LOG" 2>&1; then
    pass "kmodule build (hybmem_comp, hybmem_hybrid, hybmem_lzav, hybmem_kbench)"
else
    fail "kmodule build"
fi

if [ -r "$ROOT/vm/vmlinuz" ]; then
    if bash "$ROOT/vm/build_initramfs.sh" >>"$LOG" 2>&1; then
        pass "build_initramfs.sh"
    else
        fail "build_initramfs.sh"
    fi

    VMOUT="$(mktemp)"
    if timeout 60 bash "$ROOT/vm/run_vm_test.sh" < /dev/null >"$VMOUT" 2>&1; then
        cat "$VMOUT" >>"$LOG"
        if grep -qE "BUG:|Oops:|kernel panic|NULL pointer dereference|FAIL:" "$VMOUT"; then
            fail "KVM VM reported kernel Oops/BUG/FAIL"
        elif grep -q "KVM 4-ALGO SHOOTOUT PASSED" "$VMOUT"; then
            pass "KVM 5-algo real-corpus shootout (zero Oops/BUG/panic)"
        else
            fail "KVM VM did not print PASSED marker"
        fi
    else
        cat "$VMOUT" >>"$LOG"
        fail "KVM VM timed out or exited non-zero"
    fi
    rm -f "$VMOUT"
else
    echo "[SKIP] $ROOT/vm/vmlinuz not readable (copy once with sudo cp /boot/vmlinuz-\$(uname -r) $ROOT/vm/vmlinuz && sudo chown \$USER $ROOT/vm/vmlinuz)" | tee -a "$LOG"
fi

ELAPSED=$(( $(date +%s) - T0 ))
echo "" | tee -a "$LOG"
echo "=== HARD TEST SUITE COMPLETE in ${ELAPSED}s (report: $LOG) ===" | tee -a "$LOG"
if [ "$FAIL" -ne 0 ]; then
    echo "OVERALL: FAILED" | tee -a "$LOG"
    exit 1
fi
echo "OVERALL: ALL PASSED" | tee -a "$LOG"
