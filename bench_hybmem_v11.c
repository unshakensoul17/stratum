#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

#define PAGE_SIZE 4096
#define SUPER_PAGES 4
#define SUPER_SIZE (PAGE_SIZE * SUPER_PAGES) /* 16 KiB */
#define ENTROPY_THR 150

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t xrand64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *state = x;
    return x * 0x2545f4914f6cdd1dULL;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static inline int is_all_zero(const uint8_t *p, size_t n) {
    const uint64_t *w = (const uint64_t *)p;
    for (size_t i = 0; i < n / 8; i += 4) {
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3]) return 0;
    }
    return 1;
}

static inline int entropy_distinct_256(const uint8_t *p, size_t len) {
    uint64_t bm[4] = {0, 0, 0, 0};
    size_t step = len / 4;
    for (int s = 0; s < 4; s++) {
        const uint8_t *q = p + (size_t)s * step;
        for (int j = 0; j < 64; j++) {
            uint8_t b = q[j];
            bm[b >> 6] |= (1ULL << (b & 63));
        }
        if (s >= 2 &&
            (__builtin_popcountll(bm[0]) + __builtin_popcountll(bm[1]) +
             __builtin_popcountll(bm[2]) + __builtin_popcountll(bm[3])) >= ENTROPY_THR) {
            return ENTROPY_THR;
        }
    }
    return __builtin_popcountll(bm[0]) + __builtin_popcountll(bm[1]) +
           __builtin_popcountll(bm[2]) + __builtin_popcountll(bm[3]);
}

static size_t load_corpus_concat(const char *dir, uint8_t **out_buf) {
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    size_t cap = 16 * 1024 * 1024, len = 0;
    uint8_t *buf = aligned_alloc(PAGE_SIZE, cap);
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        size_t sz = (size_t)st.st_size & ~(size_t)(SUPER_SIZE - 1);
        if (sz == 0) continue;
        while (len + sz > cap) {
            cap *= 2;
            uint8_t *nb = aligned_alloc(PAGE_SIZE, cap);
            memcpy(nb, buf, len);
            free(buf);
            buf = nb;
        }
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        size_t got = 0;
        while (got < sz) {
            ssize_t r = read(fd, buf + len + got, sz - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        len += (got & ~(size_t)(SUPER_SIZE - 1));
    }
    closedir(dp);
    *out_buf = buf;
    return len;
}

/* Bounded Hot-4KB Raw LRU Promotion Tier (O(1) eviction, immutable Cold-16KB backing!) */
typedef struct {
    size_t   cap;      /* max hot 4KB pages */
    size_t   count;
    size_t  *page_ids; /* logical page ID stored in slot, or (size_t)-1 */
    uint8_t *data;     /* cap * 4096 bytes */
    int32_t *slot_of;  /* logical page -> hot slot index or -1 */
    uint8_t *hits;     /* 1-byte saturating read counter per logical 4KB page */
    size_t   clock_hand;
} hot_tier_t;

static void hot_init(hot_tier_t *ht, size_t npages, size_t hot_cap) {
    ht->cap = hot_cap;
    ht->count = 0;
    ht->clock_hand = 0;
    ht->hits = calloc(npages, 1);
    ht->slot_of = malloc(npages * sizeof(int32_t));
    for (size_t i = 0; i < npages; i++) ht->slot_of[i] = -1;
    if (hot_cap > 0) {
        ht->page_ids = malloc(hot_cap * sizeof(size_t));
        for (size_t i = 0; i < hot_cap; i++) ht->page_ids[i] = (size_t)-1;
        ht->data = aligned_alloc(PAGE_SIZE, hot_cap * PAGE_SIZE);
    } else {
        ht->page_ids = NULL;
        ht->data = NULL;
    }
}

static void hot_free(hot_tier_t *ht) {
    free(ht->hits);
    free(ht->slot_of);
    free(ht->page_ids);
    free(ht->data);
}

static void hot_promote(hot_tier_t *ht, size_t pg, const uint8_t *src4k) {
    if (ht->cap == 0 || ht->slot_of[pg] >= 0) return;
    size_t slot;
    if (ht->count < ht->cap) {
        slot = ht->count++;
    } else {
        /* O(1) FIFO/clock eviction — Cold-16KB backing stays immutable, zero recompress! */
        slot = ht->clock_hand;
        ht->clock_hand = (ht->clock_hand + 1) % ht->cap;
        size_t victim = ht->page_ids[slot];
        if (victim != (size_t)-1) ht->slot_of[victim] = -1;
    }
    ht->page_ids[slot] = pg;
    ht->slot_of[pg] = (int32_t)slot;
    memcpy(ht->data + slot * PAGE_SIZE, src4k, PAGE_SIZE);
}

static void bench_one(const char *label, const uint8_t *buf, size_t bytes,
                      size_t block_sz, int level, int use_eg,
                      size_t hot_pct,
                      const size_t *cold_seq, const size_t *skew_seq, size_t n_reads) {
    size_t nblk = bytes / block_sz;
    size_t npages = bytes / PAGE_SIZE;
    int wlog = (block_sz <= 4096) ? 12 : 14;
    size_t hot_cap = (hot_pct > 0) ? (npages * hot_pct) / 100 : 0;
    if (hot_pct > 0 && hot_cap == 0) hot_cap = 1;

    ZSTD_CCtx *cc = ZSTD_createCCtx();
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, wlog);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);

    uint8_t *arena = malloc(bytes + nblk * 128);
    size_t *offs = calloc(nblk, sizeof(size_t));
    size_t *szs  = calloc(nblk, sizeof(size_t));
    uint8_t *mode = calloc(nblk, 1);
    uint8_t *cache = aligned_alloc(PAGE_SIZE, block_sz);
    uint8_t *out4k = aligned_alloc(PAGE_SIZE, PAGE_SIZE);

    /* Warmup */
    for (size_t i = 0; i < nblk && i < 64; i++) {
        ZSTD_compress2(cc, cache, block_sz, buf + i * block_sz, block_sz);
    }

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        const uint8_t *src = buf + i * block_sz;
        offs[i] = pos;
        if (use_eg && is_all_zero(src, block_sz)) { mode[i] = 0; szs[i] = 0; continue; }
        if (use_eg && entropy_distinct_256(src, block_sz) >= ENTROPY_THR) {
            memcpy(arena + pos, src, block_sz);
            mode[i] = 1; szs[i] = block_sz; pos += block_sz;
            continue;
        }
        size_t csz = ZSTD_compress2(cc, arena + pos, block_sz + 64, src, block_sz);
        if (ZSTD_isError(csz) || csz >= block_sz) {
            memcpy(arena + pos, src, block_sz);
            mode[i] = 1; szs[i] = block_sz; pos += block_sz;
        } else {
            mode[i] = 2; szs[i] = csz; pos += csz;
        }
    }
    double c_ms = (now_ns() - t0) / 1e6;

    /* 1. Verify EVERY block byte-for-byte */
    for (size_t b = 0; b < nblk; b++) {
        if (mode[b] == 0) memset(cache, 0, block_sz);
        else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
        else {
            size_t r = ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
            assert(!ZSTD_isError(r) && r == block_sz);
        }
        assert(memcmp(cache, buf + b * block_sz, block_sz) == 0);
    }

    /* 2. Cold uniform-random 4KB GET (identical pre-generated index sequence!) */
    uint64_t *clat = calloc(n_reads, sizeof(uint64_t));
    for (size_t s = 0; s < n_reads; s++) {
        size_t p = cold_seq[s];
        size_t b = (p * PAGE_SIZE) / block_sz;
        size_t sub = (p * PAGE_SIZE) % block_sz;
        uint64_t pt0 = now_ns();
        if (block_sz == PAGE_SIZE) {
            /* Standalone 4KB decodes DIRECTLY into out4k (zero extra memcpy!) */
            if (mode[b] == 0) memset(out4k, 0, PAGE_SIZE);
            else if (mode[b] == 1) memcpy(out4k, arena + offs[b], PAGE_SIZE);
            else {
                size_t r = ZSTD_decompressDCtx(dc, out4k, PAGE_SIZE, arena + offs[b], szs[b]);
                assert(!ZSTD_isError(r) && r == PAGE_SIZE);
            }
        } else {
            if (mode[b] == 0) memset(cache, 0, block_sz);
            else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
            else {
                size_t r = ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
                assert(!ZSTD_isError(r) && r == block_sz);
            }
            memcpy(out4k, cache + sub, PAGE_SIZE);
        }
        clat[s] = now_ns() - pt0;
    }
    qsort(clat, n_reads, sizeof(uint64_t), cmp_u64);

    /* 3. Skewed 80/20 hot/cold 4KB GET (with bounded Hot-4KB promotion when hot_pct > 0!) */
    hot_tier_t ht;
    hot_init(&ht, npages, hot_cap);
    uint64_t *slat = calloc(n_reads, sizeof(uint64_t));
    size_t hot_hits = 0;
    for (size_t s = 0; s < n_reads; s++) {
        size_t p = skew_seq[s];
        size_t b = (p * PAGE_SIZE) / block_sz;
        size_t sub = (p * PAGE_SIZE) % block_sz;
        uint64_t pt0 = now_ns();
        if (ht.cap > 0 && ht.slot_of[p] >= 0) {
            memcpy(out4k, ht.data + (size_t)ht.slot_of[p] * PAGE_SIZE, PAGE_SIZE);
            hot_hits++;
        } else {
            if (block_sz == PAGE_SIZE) {
                if (mode[b] == 0) memset(out4k, 0, PAGE_SIZE);
                else if (mode[b] == 1) memcpy(out4k, arena + offs[b], PAGE_SIZE);
                else {
                    size_t r = ZSTD_decompressDCtx(dc, out4k, PAGE_SIZE, arena + offs[b], szs[b]);
                    assert(!ZSTD_isError(r) && r == PAGE_SIZE);
                }
            } else {
                if (mode[b] == 0) memset(cache, 0, block_sz);
                else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
                else {
                    size_t r = ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
                    assert(!ZSTD_isError(r) && r == block_sz);
                }
                memcpy(out4k, cache + sub, PAGE_SIZE);
            }
            if (ht.cap > 0) {
                if (ht.hits[p] < 255) ht.hits[p]++;
                if (ht.hits[p] >= 2) hot_promote(&ht, p, out4k);
            }
        }
        slat[s] = now_ns() - pt0;
    }
    qsort(slat, n_reads, sizeof(uint64_t), cmp_u64);

    /* Honest total RAM = cold payload + block meta + decode cache + hot tier + hit counters + slot_of */
    size_t meta = nblk * 17 + block_sz;
    size_t hot_bytes = 0;
    if (ht.cap > 0) {
        hot_bytes = ht.cap * (PAGE_SIZE + sizeof(size_t)) + npages * (1 + sizeof(int32_t));
    }
    size_t total_ram = pos + meta + hot_bytes;
    double honest_ratio = (total_ram > 0) ? (double)bytes / (double)total_ram : 0.0;
    double c_mbs = (bytes / 1048576.0) / (c_ms / 1000.0);

    printf("%-28s | %5.2fx | %4.0f MB/s | C:%5.1f/%5.1fus | H:%5.1f/%5.1fus (%2.0f%%)\n",
           label, honest_ratio, c_mbs,
           clat[n_reads / 2] / 1000.0, clat[(n_reads * 99) / 100] / 1000.0,
           slat[n_reads / 2] / 1000.0, slat[(n_reads * 99) / 100] / 1000.0,
           100.0 * hot_hits / n_reads);

    hot_free(&ht);
    free(slat); free(clat); free(out4k); free(cache);
    free(mode); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/home/unshakensoul/memlab/corpus/large";
    uint8_t *buf = NULL;
    size_t bytes = load_corpus_concat(dir, &buf);
    if (bytes == 0) { fprintf(stderr, "No corpus files in %s\n", dir); return 1; }
    size_t npages = bytes / PAGE_SIZE;
    size_t n_reads = 10000;

    /* Pre-generate identical random sequences for strict apples-to-apples! */
    size_t *cold_seq = malloc(n_reads * sizeof(size_t));
    size_t *skew_seq = malloc(n_reads * sizeof(size_t));
    uint64_t rng = 0x123456789abcdef0ULL;
    size_t hot_set = npages / 10; /* top 10% hot working set gets 80% of reads */
    if (hot_set == 0) hot_set = 1;
    for (size_t i = 0; i < n_reads; i++) {
        cold_seq[i] = (size_t)(xrand64(&rng) % npages);
        if ((xrand64(&rng) % 100) < 80) {
            skew_seq[i] = (size_t)(xrand64(&rng) % hot_set);
        } else {
            skew_seq[i] = (size_t)(xrand64(&rng) % npages);
        }
    }

    printf("=== v1.1 ADAPTIVE COLD-16KB + HOT-4KB: %s (%.2f MiB, honest total RAM) ===\n",
           dir, bytes / 1048576.0);
    printf("%-28s | %-6s | %-9s | %-16s | %s\n",
           "Configuration", "Ratio*", "Comp MB/s", "Cold p50/p99", "80/20 p50/p99 (hit%)");
    printf("-----------------------------+--------+-----------+------------------+---------------------\n");
    bench_one("4KB  zstd -2 (baseline)",    buf, bytes, 4096,  -2, 0,  0, cold_seq, skew_seq, n_reads);
    bench_one("4KB  zstd  1 (baseline)",    buf, bytes, 4096,   1, 0,  0, cold_seq, skew_seq, n_reads);
    bench_one("16KB Cold zstd -2 (no hot)", buf, bytes, 16384, -2, 1,  0, cold_seq, skew_seq, n_reads);
    bench_one("16KB + 5% Hot-4KB LRU",      buf, bytes, 16384, -2, 1,  5, cold_seq, skew_seq, n_reads);
    bench_one("16KB + 10% Hot-4KB LRU",     buf, bytes, 16384, -2, 1, 10, cold_seq, skew_seq, n_reads);
    bench_one("16KB z1 + 10% Hot-4KB LRU",  buf, bytes, 16384,  1, 1, 10, cold_seq, skew_seq, n_reads);
    printf("*Ratio includes ALL cold payload + block meta + decode cache + hot tier + hit counters!\n\n");

    free(skew_seq); free(cold_seq); free(buf);
    return 0;
}
