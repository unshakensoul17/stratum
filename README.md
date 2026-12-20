# stratum — Multi-Tier Hybrid Compressed Memory Engine & Linux `blk-mq` Swap Driver (v7.4)

First-principles compressed memory pool (`libhybmem.a`), zero-dependency Linux **`ublk` (`io_uring`)** and **`NBD`** block devices (`hybmem-ublk`, `hybmem-nbd`), **Linux 7.0 `scomp_alg` kernel modules** (`hybmem_comp.ko`, `hybmem_hybrid.ko`, `hybmem_lzav.ko`), and a **standalone `blk-mq` kernel swap driver** (`kmodule/hybmem_blk.ko`, default `codec=lz4` + 8-class `kmem_cache` slab pool) — built and benchmarked on low-power hardware (**Intel Celeron N4020 @ 1.10 GHz + 3.6 GiB RAM + Micron 1300 SATA SSD**).

> **GitHub:** https://github.com/unshakensoul17/stratum  
> 📄 **Full technical report:** [docs/hybmem_whitepaper_v7.pdf](docs/hybmem_whitepaper_v7.pdf) (architecture, verified benchmarks, charts, bug postmortems, and honest limitations).

## Reproducible research

See the [research artifact and experimental protocol](research/README.md) for matched standalone codec baselines, checked public corpora, runtime ablations and raw CSV output. The v7.4 tables below describe historical runs. The research runner records its own revision, platform and input hashes.

Live ublk is validated here on Linux 7.0; Debian Linux 6.12 can stall while the synchronous device-start command waits on a partition scan. An unprivileged self-test can still verify dispatcher behavior when Cloud policy disables `io_uring`.

## Architecture (Per 4 KB Page)
1. **Tier 0a — Zero Page**: `0` bytes stored.
2. **Tier 0b — Exact SSE4.2 CRC32C Same-Page Dedup**: `0` extra bytes stored (hardware CRC32C + full 4 KB `memcmp` verification + automatic tombstone compaction via `dedup_rehash`).
3. **Tier 1 — `EntropyGate` (256B probe)**: 4 × 64-byte stripe presence bitmap (`>= 150` distinct bytes → instant raw bypass, early-exit after stripe 2).
   - Measured ROC knee on real 48 MiB corpus (`libc.so.6`, `python3`, PDF, JSON, pointer tables): **99.2%** true bypass, **0.02%** false bypass.
4. **Tier 2 — `BaseZero` (2-bit BDI + Zero + `int16` delta)**: silicon-friendly, zero hash tables, gated by a 64B `looks_sparse_or_ptr` probe (`<= 55%` acceptance cap in userspace, `<= 50%` in kernel `hybmem_hybrid.c`).
   - Measured standalone: **2,080 MB/s** compress, **2,653 MB/s** decompress, **609 ns p50 / 2,131 ns p99**.
5. **Tier 3 — Zero-`malloc` `LZAV 7.2` (default) or `zstd -2` (selectable)**: reusable 64-byte-aligned `lzav_ht[65536]` hash table (`--codec lzav|zstd`).
6. **Optional Zero-`malloc` Slab Arena (`--arena-mb`)**: pre-allocated 4-class free-list (`10%×512B, 15%×1024B, 15%×2048B, 60%×4096B`). Zero heap allocations in the hot path.
7. **Optional Cold-SSD Spill Tier (`--spill-file --ram-budget-mb`)**: entropy-aware eviction (incompressible `RAW` pages spill first) into **256 KB sequential coalesced flushes** with **O(1) 4 KB slot free-list reclamation** (bounded disk usage, coherent in-buffer reuse).
8. **Optional Hot-4KB `SIEVE` Promotion Cache (`--hot-cache-mb`)**: O(1) **NSDI'24 `SIEVE` quick-demotion** cache with 2-read admission, visited ref-bit, and immediate hole reuse (`~0.3–0.5 µs` hot reads, invalidated on write/free).
9. **Multi-Core Sharded Pools (`--shards <N>`)**: cache-line-aligned per-shard mutexes with bijective XOR mapping (`(page_id ^ (page_id / num_shards)) & mask`).

## Benchmark Results (48 MiB Real Mixed Corpus, Celeron N4020)

| Engine | Ratio | PUT Speed | PUT p50 | Rand GET p50 | Rand GET p99 |
|---|---:|---:|---:|---:|---:|
| `zstd-1` (4 KB `zram`-style) | 1.98× | 146 MB/s | 22.8 µs | 11.8 µs | 36.7 µs |
| `zstd fast=2` (4 KB `zram`-style) | 1.72× | 231 MB/s | 15.3 µs | 3.08 µs | 24.8 µs |
| **`HYBMEM` (in-RAM)** | **3.11×** | **413 MB/s (2.8×)** | **4.42 µs** | **1.31 µs (9.0×)** | **17.1 µs** |
| **`HYBMEM` (12 MiB cap + 256 KB SSD spill)** | **4.42×** | **470 MB/s (3.2×)** | **2.67 µs** | **1.62 µs** | **18.4 µs** |

*Note:* Ratios in the early `bench_vs_zram` table above are **payload-only** (`logical / stored_bytes`, omitting ~1.11–1.41 MiB of metadata); the `4.42×` spill row reflects **RAM-only** footprint (spilled cold pages live on SSD). `bench_vs_zram.c` also includes repeated/duplicate slices (`6%` identical `0x42`, `8%` zero, wrapped binaries) which inflate dedup relative to raw `zstd`. See `total_ram_ratio` in `test_hybmem` and the 31-file Canterbury/Large/Calgary tables below for non-duplicated honest totals.

**Verified live on Linux `ext4 → /dev/nbd0 → hybmem-nbd`:**
- `144.4 MiB → 60.14 MiB` (**2.40×** effective ratio, `71.5 MiB` RSS, `0.1%` CPU), `sha256sum` exact match across two copies of a 56 MB PDF + `libc.so.6` + `python3`.

## Build & Verify (No `sudo` needed)
```bash
sudo apt install build-essential libzstd-dev   # if missing
make clean && make all test
./bench_vs_zram
```

## Testing Plan (Safe → Deep)

### Stage 1: Unprivileged Self-Test (Always First)
```bash
./test_hybmem           # 8,192 pages, dedup isolation, 25k churn, coalesce regression, spill reclamation, zero-malloc arena, Clock hot cache
./hybmem-nbd --selftest # NBD wire protocol: WRITE/READ/RMW/FLUSH/TRIM/DEDUP/DISC
```

### Stage 2: Live `/dev/ublkb1` (Recommended, `io_uring`) or `/dev/nbd0` Filesystem
```bash
# Quick automated live ublk dedup + SHA-256 test (uses DEV_ID=1):
DEV_ID=1 ./vm/test_ublk_dedup.sh

# Or run hybmem-ublk manually (zero liburing/libublksrv dependency):
sudo modprobe ublk_drv
sudo ./hybmem-ublk --dev-id 1 --size-mb 512 --shards 1 --arena-mb 128 --hot-cache-mb 16 --mlock
```
**Verified live on Linux 7.0 `ext4 → /dev/ublkb1 → hybmem-ublk` (`r1.pdf` + `r2.pdf`, 56 MB each):**
- **`110.7 MiB → 54.54 MiB`** payload (`2.03×` payload / `1.35×` honest total including 16 MiB `SIEVE` cache + metadata)
- **`dedup = 14,135` pages** (~55.2 MiB saved), **`avg_put = 2,511 ns/pg` (`1.63 GB/s`)**, **`avg_get = 1,087 ns/pg` (`3.77 GB/s`)**, exact SHA-256 match across all 3 files.

**Legacy NBD option (`/dev/nbd0`):**
```bash
sudo modprobe nbd
sudo ./hybmem-nbd --dev /dev/nbd0 --size-mb 512 --arena-mb 128 --hot-cache-mb 16 --spill-file /var/tmp/hybmem.spill --ram-budget-mb 64
```
In Terminal 2:
```bash
sudo mkfs.ext4 /dev/nbd0
sudo mkdir -p /mnt/hybmem
sudo mount /dev/nbd0 /mnt/hybmem
# Copy files, compile code, delete files, then inspect live stats (does NOT disconnect):
sudo kill -USR1 $(pidof hybmem-nbd)
```
Clean up: `sudo umount /mnt/hybmem`, then `Ctrl+C` in Terminal 1.

### Stage 3: Kernel Module Prototype (`kmodule/hybmem_comp.ko`) — VM Only!
Build against your kernel headers:
```bash
make -C kmodule
```
**Always test inside a disposable VM (QEMU/KVM/VirtualBox), never on your daily laptop first:**
```bash
sudo insmod kmodule/hybmem_comp.ko
grep hybmem_bz /proc/crypto
# Test registering zram with hybmem_bz inside the VM:
sudo modprobe zram && echo hybmem_bz | sudo tee /sys/block/zram0/comp_algorithm
```

## Linux 7.0 In-Kernel `crypto_acomp` Shootout (Hardware KVM, 2,560 × 4 KB per algo)

Reproducible via `make -C kmodule && bash vm/build_initramfs.sh && ./vm/run_vm_test.sh`:

| Algorithm | Overall Ratio | Avg Compress | Avg Decompress | `POINTER_TBL` | `HIGH_ENTROPY` |
|---|---:|---:|---:|---:|---:|
| **`hybmem_hybrid` (EG + BZ + LZ4)** | **3.67×** | **2,384 ns/pg (1.72 GB/s)** | **1,052 ns/pg (3.89 GB/s)** | **6.35× / 1,958 ns** | **944 ns** |
| `hybmem_bz` (EG + BZ only) | 2.17× | 2,101 ns/pg (1.95 GB/s) | 1,362 ns/pg (3.01 GB/s) | 6.35× / 1,944 ns | 716 ns |
| Linux built-in `lz4` | 3.47× | 3,761 ns/pg (1.09 GB/s) | 1,093 ns/pg (3.75 GB/s) | 3.28× / 7,067 ns | 2,887 ns |
| Linux built-in `zstd` | 4.14× | 62,304 ns/pg (66 MB/s) | 10,075 ns/pg (407 MB/s) | 8.80× / 79,573 ns | 62,637 ns |

**`hybmem_hybrid` beats Linux's built-in `lz4` on ratio (`3.67×` vs `3.47×`), compress speed (`1.58×` faster), decompress speed (`3.89 GB/s` vs `3.75 GB/s`), `POINTER_TBL` (`3.6×` faster, `1.94×` better ratio), and `HIGH_ENTROPY` (`3.1×` faster) — while being `26.1×` faster to compress and `9.6×` faster to decompress than `zstd`.**

## v1.1 Breakthrough: Immutable Cold-16KB + 10% Hot-4KB Raw LRU (`bench_hybmem_v11.c`)

Apples-to-apples, warmup included, identical pre-generated index sequences, full byte-for-byte verification. **Honest total RAM ratio** charges cold payload + block meta + decode cache + hot tier + 1-byte hit counters + `slot_of[]` map:

| Corpus (31 real classic files) | `4 KB zstd -2` (baseline) | **`16 KB z1 + 10% Hot-4KB LRU`** | Win |
|---|---:|---:|---|
| **Canterbury (2.61 MiB)** | `2.22×` \| `6.3 µs` 80/20 p50 | **`2.74×` \| `0.3 µs` 80/20 p50** (56% hit) | **+23% ratio, 21× faster p50** |
| **Canterbury Large (10.62 MiB)** | `1.79×` \| `15.0 µs` 80/20 p50 | **`2.16×` \| `0.5 µs` 80/20 p50** (62% hit) | **+21% ratio, 30× faster p50** |
| **Calgary (2.98 MiB)** | `1.63×` \| `6.0 µs` 80/20 p50 | **`2.04×` \| `0.3 µs` 80/20 p50** (57% hit) | **+25% ratio, 20× faster p50** |

*Trade-off:* on a 100% cold uniform-random miss (zero locality), 16 KB `zstd 1` takes `44.5–56.0 µs` p50 vs `7.4–11.0 µs` for 4 KB `zstd -2`.

*Note:* `v1.1` (`bench_hybmem_v11.c`) prototyped this tier as a **FIFO ring cache (2-read admission)**. **`v2.1`** upgrades the integrated `libhybmem.a` tier (`hybmem_enable_hot_cache` / `--hot-cache-mb`) to a true **Clock (second-chance ref-bit) cache with O(1) immediate hole reuse** and full honest `metadata_bytes` / `total_ram_ratio` reporting.

## v3.1 / v5.0: Zero-`malloc` `LZAV 7.2` + `SIEVE` Hot Cache (All 31 Classic Files)

| Corpus (4 KB page-by-page) | `v3.1 HYBMEM` (`LZAV 7.2` default) | `zstd fast=2` | Gain |
|---|---:|---:|---|
| **Canterbury (10 files, 2.7 MiB)** | `1.85×` (**`206 / 1,268 MB/s`**) | `2.24×` (`153 / 447 MB/s`) | **`+35%` C, `2.84×` D** |
| **Canterbury Large (3 files, 10.6 MiB)** | `1.47×` (**`141 / 1,014 MB/s`**) | `1.81×` (`108 / 310 MB/s`) | **`+31%` C, `3.27×` D** |
| **Calgary (18 files, 3.1 MiB)** | `1.49×` (**`181 / 1,642 MB/s`**) | `1.64×` (`149 / 513 MB/s`) | **`+21%` C, `3.20×` D** |

**Hot-cache eviction shootout (`bench_eviction.c`, 128 slots, 100k accesses):**
- `80/20 hot/cold`: `FIFO 58.3%` | `Clock 65.0%` | **`SIEVE 81.1%`** | `S3-FIFO 81.0%`
- `70% scan + 30% hot`: `FIFO 10.5%` | `Clock 11.2%` | **`SIEVE 29.7%`** | `S3-FIFO 29.7%`

## v5.0 / v7.0 Real-Corpus Linux 7.0 KVM Shootout (`hard_test_vm.sh`, 1,564 × 4 KB)

| Kernel Module (`crypto_acomp`) | Ratio | Avg Compress | Avg Decompress |
|---|---:|---:|---:|
| **`hybmem_lzav.ko` (16 KB L1D ctx, zero stack warn)** | 1.19× | 26,612 ns/pg | **`2,727 ns/pg`** *(beats `lz4` & `zstd`)* |
| **`hybmem_hybrid.ko` (EG+BZ+LZ4)** | **1.22×** | 13,419 ns/pg | **`2,762 ns/pg`** *(beats `lz4` D & `zstd`)* |
| **`hybmem_comp.ko` (`hybmem_bz` only)** | 1.01× | **4,300 ns/pg** | **`2,272 ns/pg`** |
| Linux built-in `lz4` | **1.22×** | **11,962 ns/pg** | 2,779 ns/pg |
| Linux built-in `zstd` | **1.53×** | 108,885 ns/pg | 24,642 ns/pg |

> **Stock `zram.ko` finding (`vm/test_zram_kvm.sh`):** Both `hybmem_lzav` and `hybmem_hybrid` register cleanly in `/proc/crypto` (`selftest: passed`), *but* stock Linux 7.0 `zram.ko` uses a hardcoded backend list (`[lzo-rle] lzo lz4 lz4hc zstd deflate 842`) and returns `EINVAL` on arbitrary `/proc/crypto` names written to `/sys/block/zram0/comp_algorithm`.

## v7.2–v7.4: Standalone Linux 7.0 `blk-mq` Swap Driver (`kmodule/hybmem_blk.ko`)

Because stock Linux 7.0 `zram.ko` hardcodes its backend list, `stratum` includes a standalone out-of-tree `blk-mq` swap/block device exposing **`/dev/hybmem0`** (no kernel patch required, full `REQ_OP_DISCARD`, 64 striped slot mutexes, deadlock-safe non-blocking allocation under `ctx->lock`, live stats at `/sys/kernel/hybmem/stats`).

**v2 upgrades (`fd1c550`):**
- Default **`codec=lz4`** (`LZ4_compress_default` / `LZ4_decompress_safe`, `~2.2×` faster compress than `LZAV 7.2` on a 2-core Celeron); `codec=lzav` remains selectable via module param.
- **8-class `kmem_cache` slab pool** (`256 / 512 / 768 / 1024 / 1536 / 2048 / 3072 / 4096 B`) instead of power-of-2 `kmalloc()`.
- **Honest slab accounting** (`alloc_bytes` + `real_ratio_x100`) alongside payload `compr_bytes` + `ratio_x100`.
- **1-word zero-page guard** skips the 4 KB `memchr_inv` scan on `>99%` of non-zero pages.

### KVM Swap Stress Shootout (`vm/test_hybmem_blk_kvm.sh`, 2 vCPU, `320 MiB` VM)

| Metric | `hybmem_blk` v1 (`lzav` + `kmalloc`) | **`hybmem_blk` v2 (`lz4` + 8-class slab)** |
| :--- | :---: | :---: |
| **Raw `libc.so.6` (1 MiB)** | `1.30×` payload | **`1.36×` payload / `1.14×` real slab** |
| **Swap stress (`280 MiB` verified)** | `2.93×` payload | **`3.00×` payload / `2.80×` real slab** |
| **Slab overhead vs payload** | unmeasured (power-of-2) | **only `+7.0%`** (`97.0 MB → 103.8 MB`) |
| **Tier split (`71,168` pages)** | `bz=34,457` · `lzav=20,398` · `raw=15,801` | **`bz=34,697` · `lz4=19,126` · `raw=17,345`** |
| **`alloc_fails` / `dmesg`** | `0` / clean (`3.5s` uptime) | **`0` / clean (`3.7s` uptime)** |

### Real Desktop Results (Intel Celeron N4020, 3.6 GiB RAM, Linux 7.0)
- **Live `1,800 MiB` swap benchmark (`scripts/bench_hybmem_live 1800`, v1 `lzav`):**
  - Swap-out fill: `5.95 s` (**`302.4 MiB/s`**) · Swap-in verify: `6.47 s` (**`278.3 MiB/s`**), **`0` errors**
  - Peak `/dev/hybmem0`: `321,461` pages (`1,255.7 MiB → 434.7 MiB`, **`2.88×`**), `lzav=187,286`, `bz=100,562`, `raw=33,018`, `zero=595`, **`alloc_fails=0`**, `zram0=0B`, `/swapfile=0B`
  - Auto-discard on `free()`: `524,287 → 778,239` (**`+253,952` pages / `992 MiB` reclaimed**)
- **Real React Native `0.84.1` `arm64-v8a` release build (`v1` lifetime vs stock `zram0 lz4`):**
  - `/dev/hybmem0` (`v1`, prio `110`): **`3,358,196` reads**, **`2,215,388` writes**, **`2.50×`** payload (`bz=86,879`, `lzav=419,349`, `raw=14,080`, `zero=543`), **`alloc_fails=0`**
  - `/dev/zram0` (`lz4`, prio `100`): **`2.53×`** real RAM on the same dense JVM/Gradle bytecode heap (and lower CPU overhead under heavy 2-core swap churn, motivating the `v2` switch to `codec=lz4`).

### Helper Scripts (`scripts/`)
```bash
sudo ./scripts/setup_3tier_swap.sh apply   # 2G hybmem0 (prio 110, discard) + 4G zram0 (lz4) + 2G /swapfile
./scripts/setup_3tier_swap.sh status       # Live tier breakdown, alloc_bytes, discards, RAM
sudo ./scripts/setup_3tier_swap.sh revert  # Remove hybmem0, restore 4G /swapfile
sudo ./scripts/tune_celeron.sh apply       # lz4 zram + performance governor + SSD scheduler none
gcc -O2 -o scripts/bench_hybmem_live scripts/bench_hybmem_live.c && ./scripts/bench_hybmem_live 1800
sudo ./scripts/enable_boot.sh enable       # Optional non-blocking systemd oneshot at boot
```

## End-to-End Automated Verification
```bash
./vm/hard_test_vm.sh           # Clean build + tests + ASan/UBSan + 31-file corpora + eviction + KVM shootout (38s, ALL PASSED)
./vm/test_hybmem_blk_kvm.sh    # 2-vCPU KVM mkswap + swapon + 280 MiB swap stress + byte-for-byte check
```

## Contributing
See [CONTRIBUTING.md](CONTRIBUTING.md). All claims must include honest metadata accounting (`total_ram_ratio`), full byte-for-byte verification, and reproducible commands.

## License
- Userspace library, NBD daemon, and benchmarks: **MIT** (`LICENSE`)
- Kernel modules (`kmodule/*.c`): **GPL-2.0**
