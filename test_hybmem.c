#include "hybmem.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#define NPAGES 8192 /* 32 MiB */

static uint64_t rng = 0xdeadbeefcafebabeULL;
static uint64_t xorshift(void) {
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

int main(void) {
    hybmem_pool_t *pool = hybmem_create(NPAGES);
    assert(pool != NULL);

    uint8_t *orig = aligned_alloc(HYBMEM_PAGE_SIZE, (size_t)NPAGES * HYBMEM_PAGE_SIZE);
    uint8_t *out = aligned_alloc(HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE);
    uint8_t *libc_buf = malloc(4 * 1024 * 1024);
    size_t libc_n = read_file("/usr/lib/x86_64-linux-gnu/libc.so.6", libc_buf, 4 * 1024 * 1024);
    size_t libc_pg = libc_n / HYBMEM_PAGE_SIZE;

    uint8_t same_tmpl[HYBMEM_PAGE_SIZE];
    memset(same_tmpl, 0xA5, HYBMEM_PAGE_SIZE);

    for (size_t i = 0; i < NPAGES; i++) {
        uint8_t *p = orig + i * HYBMEM_PAGE_SIZE;
        uint32_t r = (uint32_t)(xorshift() % 100);
        if (r < 12) {
            memset(p, 0, HYBMEM_PAGE_SIZE);
        } else if (r < 22) {
            memcpy(p, same_tmpl, HYBMEM_PAGE_SIZE);
        } else if (r < 42 && libc_pg > 0) {
            memcpy(p, libc_buf + (i % libc_pg) * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE);
        } else if (r < 62) {
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x000055aa00400000ULL + ((i & 0x7f) << 12);
            for (int j = 0; j < 512; j += 4) {
                w[j] = base + (uint64_t)j * 8;
                w[j+1] = (j & 8) ? base : 0ULL;
                w[j+2] = base + (uint64_t)(j * 16 & 0x3ff0);
                w[j+3] = 0ULL;
            }
        } else if (r < 80) {
            for (int j = 0; j < HYBMEM_PAGE_SIZE; j++)
                p[j] = (uint8_t)('a' + ((i + j) % 26));
        } else {
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < 512; j++) w[j] = xorshift();
        }
        assert(hybmem_put_page(pool, i, p) == 0);
    }

    /* Verify every single page byte-for-byte */
    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_get_page(pool, i, out) == 0);
        if (memcmp(out, orig + i * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "MISMATCH at page %zu\n", i);
            return 1;
        }
    }

    hybmem_stats_t st;
    hybmem_get_stats(pool, &st);
    printf("=== HYBMEM LIBRARY TEST PASSED (8,192 / 8,192 byte-for-byte) ===\n");
    printf("Logical: %.2f MiB -> Stored: %.2f MiB payload (ratio=%.2fx) | +Meta: %.2f MiB (total_ram_ratio=%.2fx)\n",
           st.logical_bytes / 1048576.0, st.stored_bytes / 1048576.0, st.effective_ratio,
           st.metadata_bytes / 1048576.0, st.total_ram_ratio);
    printf("Tiers: zero=%llu dedup=%llu raw_bypass=%llu basezero=%llu lzav=%llu zstd=%llu\n",
           (unsigned long long)st.count_zero,
           (unsigned long long)st.count_dedup,
           (unsigned long long)st.count_raw_bypass,
           (unsigned long long)st.count_basezero,
           (unsigned long long)st.count_lzav,
           (unsigned long long)st.count_zstd);
    printf("Avg PUT: %.0f ns/page (%.0f MB/s) | Avg GET: %.0f ns/page (%.0f MB/s)\n",
           (double)st.total_put_ns / st.puts,
           ((double)st.puts * HYBMEM_PAGE_SIZE / 1048576.0) / (st.total_put_ns / 1e9),
           (double)st.total_get_ns / st.gets,
           ((double)st.gets * HYBMEM_PAGE_SIZE / 1048576.0) / (st.total_get_ns / 1e9));

    /* Stress test overwrite & refcount-safe free + sibling dedup isolation */
    for (size_t i = 0; i < 1024; i++) {
        uint8_t *p = orig + ((i * 13) % NPAGES) * HYBMEM_PAGE_SIZE;
        assert(hybmem_put_page(pool, i, p) == 0);
        assert(hybmem_get_page(pool, i, out) == 0);
        assert(memcmp(out, p, HYBMEM_PAGE_SIZE) == 0);
    }

    /* Dedup sibling isolation: write identical page to slots 0..3, overwrite slot 1,
     * free slot 0, and verify slots 2 & 3 still return the exact original page. */
    uint8_t *dup_pg = orig + 7 * HYBMEM_PAGE_SIZE;
    memset(dup_pg, 0x7E, HYBMEM_PAGE_SIZE);
    for (size_t s = 0; s < 4; s++) assert(hybmem_put_page(pool, s, dup_pg) == 0);
    uint8_t zero_pg[HYBMEM_PAGE_SIZE];
    memset(zero_pg, 0, HYBMEM_PAGE_SIZE);
    assert(hybmem_put_page(pool, 1, zero_pg) == 0);
    assert(hybmem_free_page(pool, 0) == 0);
    assert(hybmem_free_page(pool, 0) == 0); /* double free must be safe */
    assert(hybmem_get_page(pool, 0, out) == -1);
    assert(hybmem_get_page(pool, NPAGES, out) == -1);
    assert(hybmem_get_page(pool, 2, out) == 0 && memcmp(out, dup_pg, HYBMEM_PAGE_SIZE) == 0);
    assert(hybmem_get_page(pool, 3, out) == 0 && memcmp(out, dup_pg, HYBMEM_PAGE_SIZE) == 0);

    /* Heavy churn to force multiple automatic dedup_rehash() cycles */
    for (size_t iter = 0; iter < 25000; iter++) {
        size_t slot = iter % 512;
        if ((iter & 3) == 0) {
            hybmem_free_page(pool, slot);
        } else {
            uint8_t *p = orig + ((iter * 17) % NPAGES) * HYBMEM_PAGE_SIZE;
            uint64_t stamp = (uint64_t)iter;
            memcpy(out, p, HYBMEM_PAGE_SIZE);
            memcpy(out, &stamp, 8);
            assert(hybmem_put_page(pool, slot, out) == 0);
        }
    }
    printf("Tombstone churn (25,000 ops) & dedup sibling isolation: PASSED\n");

    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_free_page(pool, i) == 0);
    }
    hybmem_get_stats(pool, &st);
    assert(st.live_pages == 0);
    assert(st.stored_bytes == 0);
    printf("Refcount overwrite & free-all leak check: PASSED (live=0, stored=0 bytes)\n");

    hybmem_destroy(pool);

    /* ---------- Cold-SSD Spill Tier Verification (2 MiB RAM budget for 32 MiB!) ---------- */
    char spill_path[] = "/tmp/stratum-spill-XXXXXX";
    int spill_fd = mkstemp(spill_path);
    assert(spill_fd >= 0);
    close(spill_fd);
    pool = hybmem_create(NPAGES);
    assert(pool != NULL);
    assert(hybmem_enable_spill(pool, spill_path, 2 * 1024 * 1024) == 0);
    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_put_page(pool, i, orig + i * HYBMEM_PAGE_SIZE) == 0);
    }
    hybmem_get_stats(pool, &st);
    assert(st.stored_bytes <= 2 * 1024 * 1024);
    assert(st.count_spilled > 0);
    assert(st.spill_flushes > 0);
    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_get_page(pool, i, out) == 0);
        if (memcmp(out, orig + i * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "SPILL MISMATCH at page %zu\n", i);
            return 2;
        }
    }
    printf("Cold-SSD Spill Tier PASSED (8,192/8,192 byte-for-byte): "
           "RAM=%.2f MiB (cap 2.00 MiB) | spilled=%llu objs | flushes=%llu (%.2f MiB wr, %.2f MiB rd)\n",
           st.stored_bytes / 1048576.0,
           (unsigned long long)st.count_spilled,
           (unsigned long long)st.spill_flushes,
           st.spill_bytes_written / 1048576.0,
           st.spill_bytes_read / 1048576.0);

    /* Regression test: reuse an unflushed spill slot inside coalesce_buf! */
    {
        char rpath[] = "/tmp/stratum-coalesce-XXXXXX";
        int reg_fd = mkstemp(rpath);
        assert(reg_fd >= 0);
        close(reg_fd);
        hybmem_pool_t *rp = hybmem_create(64);
        assert(rp != NULL);
        assert(hybmem_enable_spill(rp, rpath, 4096) == 0); /* tiny 4KB cap -> immediate spill */
        uint8_t pA[HYBMEM_PAGE_SIZE], pB[HYBMEM_PAGE_SIZE], pC[HYBMEM_PAGE_SIZE], got[HYBMEM_PAGE_SIZE];
        memset(pA, 0x11, sizeof(pA));
        memset(pB, 0x22, sizeof(pB));
        memset(pC, 0x33, sizeof(pC));
        for (int i = 0; i < HYBMEM_PAGE_SIZE; i++) { pA[i] ^= (uint8_t)(i * 7); pB[i] ^= (uint8_t)(i * 13); pC[i] ^= (uint8_t)(i * 19); }
        assert(hybmem_put_page(rp, 0, pA) == 0);
        assert(hybmem_put_page(rp, 1, pB) == 0); /* spills pA into coalesce_buf slot 0 */
        assert(hybmem_free_page(rp, 0) == 0);    /* frees unflushed slot 0! */
        assert(hybmem_put_page(rp, 2, pC) == 0); /* spills pB into reused slot 0 */
        assert(hybmem_get_page(rp, 1, got) == 0);
        if (memcmp(got, pB, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "COALESCE_BUF CORRUPTION REGRESSION FAILED!\n");
            return 4;
        }
        assert(hybmem_get_page(rp, 2, got) == 0);
        if (memcmp(got, pC, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "COALESCE_BUF PAGE 2 REGRESSION FAILED!\n");
            return 5;
        }
        hybmem_destroy(rp);
        unlink(rpath);
        printf("Regression (unflushed coalesce_buf slot reuse): PASSED\n");
    }

    /* Prove bounded disk growth: churn 12,000 overwrites/frees and verify slot reuse! */
    for (size_t iter = 0; iter < 12000; iter++) {
        size_t slot = iter % 1024;
        if ((iter & 1) == 0) {
            hybmem_free_page(pool, slot);
        } else {
            uint8_t *p = orig + ((iter * 19) % NPAGES) * HYBMEM_PAGE_SIZE;
            memcpy(out, p, HYBMEM_PAGE_SIZE);
            uint64_t stamp = (uint64_t)(iter + 0xABCDEF00ULL);
            memcpy(out, &stamp, 8);
            assert(hybmem_put_page(pool, slot, out) == 0);
        }
    }
    /* Verify all live churned slots byte-for-byte */
    for (size_t slot = 1; slot < 1024; slot += 2) {
        size_t last_iter = (size_t)(((11999 - slot) / 1024) * 1024 + slot);
        uint8_t expected[HYBMEM_PAGE_SIZE];
        memcpy(expected, orig + ((last_iter * 19) % NPAGES) * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE);
        uint64_t stamp = (uint64_t)(last_iter + 0xABCDEF00ULL);
        memcpy(expected, &stamp, 8);
        assert(hybmem_get_page(pool, slot, out) == 0);
        assert(memcmp(out, expected, HYBMEM_PAGE_SIZE) == 0);
    }
    hybmem_get_stats(pool, &st);
    assert(st.spill_slots_reused > 0);
    printf("Spill Slot Reclamation PASSED: reused=%llu slots | peak=%llu | currently_used=%llu\n",
           (unsigned long long)st.spill_slots_reused,
           (unsigned long long)st.spill_slots_peak,
           (unsigned long long)st.spill_slots_used);

    for (size_t i = 0; i < NPAGES; i++) assert(hybmem_free_page(pool, i) == 0);
    hybmem_get_stats(pool, &st);
    assert(st.live_pages == 0 && st.stored_bytes == 0 && st.count_spilled == 0 && st.spill_slots_used == 0);
    hybmem_destroy(pool);
    unlink(spill_path);

    /* ---------- Zero-malloc Pre-allocated Slab Arena Verification ---------- */
    pool = hybmem_create(NPAGES);
    assert(pool != NULL);
    assert(hybmem_enable_arena(pool, 16 * 1024 * 1024) == 0);
    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_put_page(pool, i, orig + i * HYBMEM_PAGE_SIZE) == 0);
    }
    for (size_t i = 0; i < NPAGES; i++) {
        assert(hybmem_get_page(pool, i, out) == 0);
        if (memcmp(out, orig + i * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "ARENA MISMATCH at page %zu\n", i);
            return 3;
        }
    }
    hybmem_get_stats(pool, &st);
    assert(st.arena_allocs > 0 && st.arena_used_bytes > 0);
    printf("Zero-malloc Slab Arena PASSED (8,192/8,192 byte-for-byte): "
           "used=%.2f/%.2f MiB | allocs=%llu\n",
           st.arena_used_bytes / 1048576.0,
           st.arena_cap_bytes / 1048576.0,
           (unsigned long long)st.arena_allocs);
    for (size_t i = 0; i < NPAGES; i++) assert(hybmem_free_page(pool, i) == 0);
    hybmem_get_stats(pool, &st);
    assert(st.live_pages == 0 && st.stored_bytes == 0 && st.arena_used_bytes == 0);
    printf("Zero-malloc Slab Arena free-all leak check: PASSED (arena_used=0 bytes)\n");
    hybmem_destroy(pool);

    /* ---------- Hot-4KB Raw LRU Promotion & Invalidation Regression Test ---------- */
    pool = hybmem_create(1024);
    assert(pool != NULL);
    assert(hybmem_enable_hot_cache(pool, 64) == 0);
    for (size_t i = 0; i < 256; i++) {
        assert(hybmem_put_page(pool, i, orig + i * HYBMEM_PAGE_SIZE) == 0);
    }
    /* Read page 5 twice -> promotes into Hot-4KB LRU; 3rd read MUST hit cache */
    assert(hybmem_get_page(pool, 5, out) == 0 && memcmp(out, orig + 5 * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) == 0);
    assert(hybmem_get_page(pool, 5, out) == 0 && memcmp(out, orig + 5 * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) == 0);
    assert(hybmem_get_page(pool, 5, out) == 0 && memcmp(out, orig + 5 * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) == 0);
    hybmem_get_stats(pool, &st);
    assert(st.hot_promotions == 1 && st.hot_hits == 1);
    /* Overwrite page 5 -> MUST invalidate hot cache (zero stale read!) */
    uint8_t fresh[HYBMEM_PAGE_SIZE];
    memset(fresh, 0xCC, sizeof(fresh));
    assert(hybmem_put_page(pool, 5, fresh) == 0);
    assert(hybmem_get_page(pool, 5, out) == 0 && memcmp(out, fresh, HYBMEM_PAGE_SIZE) == 0);
    /* Free page 5 -> MUST invalidate hot cache */
    assert(hybmem_free_page(pool, 5) == 0);
    assert(hybmem_get_page(pool, 5, out) == -1);
    /* Hammer 128 hot pages through 64-slot LRU (forces clock eviction) + verify */
    for (size_t r = 0; r < 6; r++) {
        for (size_t i = 10; i < 138; i++) {
            assert(hybmem_get_page(pool, i, out) == 0);
            assert(memcmp(out, orig + i * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) == 0);
        }
    }
    hybmem_get_stats(pool, &st);
    assert(st.hot_promotions > 64);
    printf("Hot-4KB LRU Promotion & Invalidation PASSED: hits=%llu misses=%llu promotions=%llu (total_ram_ratio=%.2fx)\n",
           (unsigned long long)st.hot_hits, (unsigned long long)st.hot_misses,
           (unsigned long long)st.hot_promotions, st.total_ram_ratio);
    hybmem_destroy(pool);

    free(orig);
    free(out);
    free(libc_buf);
    return 0;
}
