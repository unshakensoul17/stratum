#define _GNU_SOURCE
#include "hybmem.h"
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

#define PAGE_SIZE 4096
#define NUM_PAGES 12288 /* 48 MiB */
#define TOTAL_BYTES ((size_t)NUM_PAGES * PAGE_SIZE)

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t rng = 0xfeedfacecafebeefULL;
static inline uint64_t xorshift64(void) {
    uint64_t x = rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng = x;
    return x * 0x2545f4914f6cdd1dULL;
}

static size_t read_file(const char *path, uint8_t *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t got = 0;
    while (got < cap) {
        ssize_t r = read(fd, buf + got, cap - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    return got;
}

static void build_zram_workload(uint8_t *buf) {
    uint8_t *libc = malloc(4 * 1024 * 1024);
    uint8_t *py = malloc(8 * 1024 * 1024);
    uint8_t *pdf = malloc(8 * 1024 * 1024);
    size_t ln = read_file("/usr/lib/x86_64-linux-gnu/libc.so.6", libc, 4 * 1024 * 1024);
    size_t pn = read_file("/usr/bin/python3", py, 8 * 1024 * 1024);
    size_t fn = read_file("/home/unshakensoul/Convico_AdMob_Implementation_Guide.pdf", pdf, 8 * 1024 * 1024);
    size_t lp = ln / PAGE_SIZE, pp = pn / PAGE_SIZE, fp = fn / PAGE_SIZE;

    uint8_t same_tmpl[PAGE_SIZE];
    memset(same_tmpl, 0x42, PAGE_SIZE);

    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint8_t *p = buf + i * PAGE_SIZE;
        uint32_t r = (uint32_t)(xorshift64() % 100);
        if (r < 8) {
            memset(p, 0, PAGE_SIZE);
        } else if (r < 14) {
            memcpy(p, same_tmpl, PAGE_SIZE);
        } else if (r < 30 && lp > 0) {
            memcpy(p, libc + ((i * 5) % lp) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 48 && pp > 0) {
            memcpy(p, py + ((i * 7) % pp) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 64 && fp > 0) {
            memcpy(p, pdf + ((i * 3) % fp) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 82) {
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x000055aa00400000ULL + ((i & 0xff) << 12);
            for (int j = 0; j < 512; j += 4) {
                w[j] = base + (uint64_t)j * 8;
                w[j + 1] = (j & 8) ? base : 0ULL;
                w[j + 2] = base + (uint64_t)(j * 16 & 0x3ff0);
                w[j + 3] = 0ULL;
            }
        } else {
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < 512; j++) w[j] = xorshift64();
        }
    }
    free(libc); free(py); free(pdf);
}

static void print_pct(const char *label, uint64_t *arr, size_t n) {
    qsort(arr, n, sizeof(uint64_t), cmp_u64);
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += arr[i];
    printf("    %-14s avg=%7.0f ns | p50=%7.0f | p95=%7.0f | p99=%7.0f | p99.9=%7.0f\n",
           label, (double)sum / n,
           (double)arr[n / 2],
           (double)arr[(n * 95) / 100],
           (double)arr[(n * 99) / 100],
           (double)arr[(n * 999) / 1000]);
}

static void bench_zstd_raw(const char *name, const uint8_t *workload, int level) {
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    uint8_t *arena = malloc(TOTAL_BYTES + (size_t)NUM_PAGES * 128);
    size_t *offs = calloc(NUM_PAGES, sizeof(size_t));
    size_t *szs = calloc(NUM_PAGES, sizeof(size_t));
    uint8_t *is_raw = calloc(NUM_PAGES, 1);
    uint8_t *out = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    uint64_t *plat = calloc(NUM_PAGES, sizeof(uint64_t));
    uint64_t *glat = calloc(NUM_PAGES, sizeof(uint64_t));

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t p0 = now_ns();
        size_t sz = ZSTD_compressCCtx(cctx, arena + pos, PAGE_SIZE + 64,
                                      workload + i * PAGE_SIZE, PAGE_SIZE, level);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
            memcpy(arena + pos, workload + i * PAGE_SIZE, PAGE_SIZE);
            sz = PAGE_SIZE; is_raw[i] = 1;
        }
        plat[i] = now_ns() - p0;
        offs[i] = pos; szs[i] = sz; pos += sz;
    }
    double p_ms = (now_ns() - t0) / 1e6;

    /* Random read across all pages */
    for (size_t i = 0; i < NUM_PAGES; i++) {
        size_t idx = (size_t)(xorshift64() % NUM_PAGES);
        uint64_t p0 = now_ns();
        if (is_raw[idx]) memcpy(out, arena + offs[idx], PAGE_SIZE);
        else ZSTD_decompressDCtx(dctx, out, PAGE_SIZE, arena + offs[idx], szs[idx]);
        glat[i] = now_ns() - p0;
        if (memcmp(out, workload + idx * PAGE_SIZE, PAGE_SIZE) != 0) {
            fprintf(stderr, "zstd verify fail\n"); exit(1);
        }
    }

    printf("[%s]\n", name);
    printf("    Ratio: %.2fx (%.2f MiB -> %.2f MiB payload) | PUT throughput: %.0f MB/s\n",
           (double)TOTAL_BYTES / pos, TOTAL_BYTES / 1048576.0, pos / 1048576.0,
           (TOTAL_BYTES / 1048576.0) / (p_ms / 1000.0));
    print_pct("PUT latency", plat, NUM_PAGES);
    print_pct("Rand GET lat", glat, NUM_PAGES);
    printf("\n");

    free(glat); free(plat); free(out); free(is_raw); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cctx); ZSTD_freeDCtx(dctx);
}

static void bench_hybmem(const char *name, const uint8_t *workload, const char *spill_path, size_t ram_mb) {
    hybmem_pool_t *pool = hybmem_create(NUM_PAGES);
    assert(pool != NULL);
    if (spill_path) {
        assert(hybmem_enable_spill(pool, spill_path, ram_mb * 1024 * 1024) == 0);
    }
    uint8_t *out = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    uint64_t *plat = calloc(NUM_PAGES, sizeof(uint64_t));
    uint64_t *glat = calloc(NUM_PAGES, sizeof(uint64_t));

    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t p0 = now_ns();
        assert(hybmem_put_page(pool, i, workload + i * PAGE_SIZE) == 0);
        plat[i] = now_ns() - p0;
    }
    double p_ms = (now_ns() - t0) / 1e6;

    /* Random read across all pages + verify byte-for-byte */
    for (size_t i = 0; i < NUM_PAGES; i++) {
        size_t idx = (size_t)(xorshift64() % NUM_PAGES);
        uint64_t p0 = now_ns();
        assert(hybmem_get_page(pool, idx, out) == 0);
        glat[i] = now_ns() - p0;
        if (memcmp(out, workload + idx * PAGE_SIZE, PAGE_SIZE) != 0) {
            fprintf(stderr, "%s verify fail at %zu\n", name, idx); exit(2);
        }
    }

    /* Mixed swap churn: 4000 ops (50% random overwrite, 50% random read) */
    uint64_t ct0 = now_ns();
    for (size_t i = 0; i < 4000; i++) {
        size_t idx = (size_t)(xorshift64() % NUM_PAGES);
        if ((i & 1) == 0) {
            size_t src_idx = (size_t)(xorshift64() % NUM_PAGES);
            assert(hybmem_put_page(pool, idx, workload + src_idx * PAGE_SIZE) == 0);
        } else {
            assert(hybmem_get_page(pool, idx, out) == 0);
        }
    }
    double churn_ms = (now_ns() - ct0) / 1e6;

    hybmem_stats_t st;
    hybmem_get_stats(pool, &st);
    printf("[%s]\n", name);
    printf("    Ratio: %.2fx (%.2f MiB -> %.2f MiB RAM) | PUT throughput: %.0f MB/s | 4k churn: %.1f ms\n",
           st.effective_ratio, st.logical_bytes / 1048576.0, st.stored_bytes / 1048576.0,
           (TOTAL_BYTES / 1048576.0) / (p_ms / 1000.0), churn_ms);
    printf("    Tiers: zero=%llu dedup=%llu raw=%llu bz=%llu zstd=%llu spilled=%llu (flushes=%llu wr=%.2fMiB rd=%.2fMiB)\n",
           (unsigned long long)st.count_zero, (unsigned long long)st.count_dedup,
           (unsigned long long)st.count_raw_bypass, (unsigned long long)st.count_basezero,
           (unsigned long long)st.count_zstd, (unsigned long long)st.count_spilled,
           (unsigned long long)st.spill_flushes,
           st.spill_bytes_written / 1048576.0, st.spill_bytes_read / 1048576.0);
    print_pct("PUT latency", plat, NUM_PAGES);
    print_pct("Rand GET lat", glat, NUM_PAGES);
    printf("\n");

    free(glat); free(plat); free(out);
    hybmem_destroy(pool);
    if (spill_path) unlink(spill_path);
}

int main(void) {
    uint8_t *workload = aligned_alloc(PAGE_SIZE, TOTAL_BYTES);
    build_zram_workload(workload);

    printf("=== ZRAM REPLACEMENT BENCHMARK (48 MiB Real Mixed Corpus, Random Tail Latencies) ===\n\n");
    bench_zstd_raw("BASELINE zstd-1 (4KB zram-style)", workload, 1);
    bench_zstd_raw("BASELINE zstd fast=2 (4KB zram-style)", workload, -2);
    bench_hybmem("HYBMEM (in-RAM, no spill)", workload, NULL, 0);
    bench_hybmem("HYBMEM (12 MiB RAM cap + 256KB SSD spill)", workload,
                 "/home/unshakensoul/memlab/bench_spill.bin", 12);

    free(workload);
    return 0;
}
