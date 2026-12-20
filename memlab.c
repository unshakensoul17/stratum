#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <zstd.h>

#define PAGE_SIZE 4096
#define LINE_SIZE 64
#define LINES_PER_PAGE (PAGE_SIZE / LINE_SIZE) /* 64 */
#define NUM_PAGES 16384 /* 64 MiB working set */
#define TOTAL_BYTES ((size_t)NUM_PAGES * PAGE_SIZE)

/* ---------- Timing ---------- */
static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* ---------- Fast PRNG (xorshift64*) ---------- */
static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static inline uint64_t xorshift64(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545f4914f6cdd1dULL;
}

/* ---------- Fast 64-bit hash (FNV-1a / splitmix mix) ---------- */
static inline uint64_t hash_page(const uint8_t *p) {
    const uint64_t *w = (const uint64_t *)p;
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < PAGE_SIZE / 8; i += 4) {
        h ^= w[i] ^ (w[i + 1] << 7) ^ (w[i + 2] >> 3) ^ w[i + 3];
        h *= 1099511628211ULL;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return h;
}

/* ---------- Realistic mixed memory page generator ---------- */
enum page_kind {
    PK_ZERO = 0,
    PK_SAME,
    PK_SPARSE_HEAP,
    PK_TEXT_JSON,
    PK_STRUCT_ARRAY,
    PK_CODE_LIKE,
    PK_HIGH_ENTROPY, /* JPEG / encrypted / compressed */
    PK_COUNT
};

static const char *kind_names[PK_COUNT] = {
    "ZERO", "SAME", "SPARSE_HEAP", "TEXT_JSON",
    "STRUCT_ARRAY", "CODE_LIKE", "HIGH_ENTROPY"
};

static void build_workload(uint8_t *buf, uint8_t *kinds) {
    static const char json_tmpl[] =
        "{\"user_id\":%u,\"status\":\"active\",\"role\":\"member\","
        "\"score\":%u,\"region\":\"ap-south-1\",\"flags\":[1,0,1,1],"
        "\"ts\":1766212000,\"session\":\"sess_%08x\"}\n";

    uint8_t template_same[PAGE_SIZE];
    memset(template_same, 0x5A, PAGE_SIZE);
    for (int i = 0; i < PAGE_SIZE; i += 16) {
        template_same[i] = (uint8_t)(i >> 4);
        template_same[i + 1] = 0xC3;
    }

    /* Realistic desktop/mobile RAM mix:
     * 10% zero pages, 6% duplicate/same pages,
     * 20% sparse heap (60-85% zeros), 18% text/JSON,
     * 14% structured arrays, 10% code-like, 22% high-entropy (media/crypto/zstd). */
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint8_t *p = buf + i * PAGE_SIZE;
        uint32_t r = (uint32_t)(xorshift64() % 100);
        if (r < 10) {
            kinds[i] = PK_ZERO;
            memset(p, 0, PAGE_SIZE);
        } else if (r < 16) {
            kinds[i] = PK_SAME;
            memcpy(p, template_same, PAGE_SIZE);
        } else if (r < 36) {
            kinds[i] = PK_SPARSE_HEAP;
            memset(p, 0, PAGE_SIZE);
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < PAGE_SIZE / 8; j++) {
                uint64_t q = xorshift64();
                if ((q & 7) == 0) w[j] = 0x000055aa00000000ULL | (q & 0xfffffff);
                else if ((q & 31) == 1) w[j] = q;
            }
        } else if (r < 54) {
            kinds[i] = PK_TEXT_JSON;
            size_t off = 0;
            while (off < PAGE_SIZE) {
                char tmp[256];
                int n = snprintf(tmp, sizeof(tmp), json_tmpl,
                                 (unsigned)(i * 17 + off),
                                 (unsigned)(xorshift64() % 10000),
                                 (unsigned)xorshift64());
                if (n <= 0) break;
                size_t cp = (size_t)n;
                if (off + cp > PAGE_SIZE) cp = PAGE_SIZE - off;
                memcpy(p + off, tmp, cp);
                off += cp;
            }
        } else if (r < 68) {
            kinds[i] = PK_STRUCT_ARRAY;
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x00007f0010000000ULL + (i << 12);
            for (int j = 0; j < PAGE_SIZE / 8; j += 4) {
                w[j]     = base + (uint64_t)j * 8;
                w[j + 1] = (uint64_t)(j / 4);
                w[j + 2] = 0x0000000100000003ULL;
                w[j + 3] = (j & 8) ? 0ULL : 0xffffffffffffffffULL;
            }
        } else if (r < 78) {
            kinds[i] = PK_CODE_LIKE;
            static const uint8_t opcodes[] = {
                0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x20, 0x89, 0x7d, 0xfc,
                0x48, 0x8b, 0x45, 0xf8, 0x0f, 0x1f, 0x44, 0x00, 0x00, 0xc3,
                0x55, 0x53, 0x41, 0x54, 0x48, 0x8b, 0x00, 0x00, 0x74, 0x0c
            };
            for (int j = 0; j < PAGE_SIZE; j++) {
                uint64_t q = xorshift64();
                p[j] = ((q & 3) == 0) ? (uint8_t)q : opcodes[q % sizeof(opcodes)];
            }
        } else {
            kinds[i] = PK_HIGH_ENTROPY;
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < PAGE_SIZE / 8; j++) w[j] = xorshift64();
        }
    }
}

/* ---------- Novel #1: LineZero (Hardware-Style 64B Cache-Line Compressor) ----------
 * Format:
 *   uint64_t zero_mask;  // bit i=1 -> line i is all 0x00 (0 bytes stored)
 *   uint64_t same_mask;  // bit i=1 -> line i equals previous line (0 bytes stored)
 *   Followed by raw bytes of lines where both bits are 0.
 * Zero hash tables, zero branches in inner compare, pure silicon-friendly logic!
 */
static inline int line_is_zero(const uint8_t *l) {
    const uint64_t *w = (const uint64_t *)l;
    uint64_t acc = w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7];
    return acc == 0;
}

static inline int line_is_eq(const uint8_t *a, const uint8_t *b) {
    const uint64_t *wa = (const uint64_t *)a;
    const uint64_t *wb = (const uint64_t *)b;
    uint64_t acc = (wa[0] ^ wb[0]) | (wa[1] ^ wb[1]) | (wa[2] ^ wb[2]) | (wa[3] ^ wb[3]) |
                   (wa[4] ^ wb[4]) | (wa[5] ^ wb[5]) | (wa[6] ^ wb[6]) | (wa[7] ^ wb[7]);
    return acc == 0;
}

static size_t linezero_compress(const uint8_t *src, uint8_t *dst) {
    uint64_t zero_mask = 0, same_mask = 0;
    uint8_t *out = dst + 16;
    const uint8_t *prev = NULL;

    for (int i = 0; i < LINES_PER_PAGE; i++) {
        const uint8_t *l = src + i * LINE_SIZE;
        if (line_is_zero(l)) {
            zero_mask |= (1ULL << i);
        } else if (prev && line_is_eq(l, prev)) {
            same_mask |= (1ULL << i);
        } else {
            memcpy(out, l, LINE_SIZE);
            out += LINE_SIZE;
        }
        prev = l;
    }
    memcpy(dst, &zero_mask, 8);
    memcpy(dst + 8, &same_mask, 8);
    return (size_t)(out - dst);
}

static void linezero_decompress(const uint8_t *src, uint8_t *dst) {
    uint64_t zero_mask, same_mask;
    memcpy(&zero_mask, src, 8);
    memcpy(&same_mask, src + 8, 8);
    const uint8_t *in = src + 16;
    uint8_t *prev = NULL;

    for (int i = 0; i < LINES_PER_PAGE; i++) {
        uint8_t *l = dst + i * LINE_SIZE;
        uint64_t bit = 1ULL << i;
        if (zero_mask & bit) {
            memset(l, 0, LINE_SIZE);
        } else if (same_mask & bit) {
            memcpy(l, prev, LINE_SIZE);
        } else {
            memcpy(l, in, LINE_SIZE);
            in += LINE_SIZE;
        }
        prev = l;
    }
}

/* ---------- Novel #2: EntropyGate (Ultra-fast 256-bit presence probe) ----------
 * Samples 4 stripes of 64 bytes (256 bytes total across the page) into a
 * 256-bit bitmap (4 x uint64_t) and counts distinct byte values with popcnt.
 * High distinct count in a 256B sample => incompressible high-entropy data.
 */
static inline int page_is_all_zero(const uint8_t *p) {
    const uint64_t *w = (const uint64_t *)p;
    uint64_t acc = 0;
    for (int i = 0; i < PAGE_SIZE / 8; i += 8) {
        acc |= w[i] | w[i+1] | w[i+2] | w[i+3] | w[i+4] | w[i+5] | w[i+6] | w[i+7];
        if (acc) return 0; /* early exit in nanoseconds! */
    }
    return 1;
}

static inline int entropy_distinct_256(const uint8_t *p) {
    uint64_t bm[4] = {0, 0, 0, 0};
    /* 4 evenly spaced 64-byte cache-line probes across the 4KB page */
    static const int offsets[4] = {0, 1024, 2048, 3072};
    for (int s = 0; s < 4; s++) {
        const uint8_t *q = p + offsets[s];
        for (int j = 0; j < 64; j++) {
            uint8_t b = q[j];
            bm[b >> 6] |= (1ULL << (b & 63));
        }
    }
    return __builtin_popcountll(bm[0]) + __builtin_popcountll(bm[1]) +
           __builtin_popcountll(bm[2]) + __builtin_popcountll(bm[3]);
}

/* ---------- Experiment 4: Async Prefetcher Thread ---------- */
typedef struct {
    int fd;
    size_t num_pages;
    size_t next_req;
    int stop;
    uint8_t *ring;
    size_t ring_cap;
    size_t head, tail;
    pthread_mutex_t mu;
    pthread_cond_t cv_nonempty;
    pthread_cond_t cv_nonfull;
} prefetch_ctx_t;

static void *prefetch_worker(void *arg) {
    prefetch_ctx_t *ctx = (prefetch_ctx_t *)arg;
    for (;;) {
        pthread_mutex_lock(&ctx->mu);
        while (!ctx->stop && (ctx->head - ctx->tail) >= ctx->ring_cap)
            pthread_cond_wait(&ctx->cv_nonfull, &ctx->mu);
        if (ctx->stop) {
            pthread_mutex_unlock(&ctx->mu);
            break;
        }
        size_t idx = ctx->next_req++;
        if (idx >= ctx->num_pages) {
            pthread_mutex_unlock(&ctx->mu);
            break;
        }
        size_t slot = ctx->head % ctx->ring_cap;
        pthread_mutex_unlock(&ctx->mu);

        ssize_t r = pread(ctx->fd, ctx->ring + slot * PAGE_SIZE, PAGE_SIZE, (off_t)(idx * PAGE_SIZE));
        (void)r;

        pthread_mutex_lock(&ctx->mu);
        ctx->head++;
        pthread_cond_signal(&ctx->cv_nonempty);
        pthread_mutex_unlock(&ctx->mu);
    }
    return NULL;
}

/* ---------- Simple open-addressed same-page dedup table ---------- */
#define DEDUP_CAP 32768
typedef struct {
    uint64_t hash;
    int32_t page_idx;
} dedup_entry_t;

static void run_experiments(void) {
    uint8_t *workload = aligned_alloc(PAGE_SIZE, TOTAL_BYTES);
    uint8_t *kinds = malloc(NUM_PAGES);
    uint8_t *scratch = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    uint8_t *verify = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    size_t *comp_sizes = calloc(NUM_PAGES, sizeof(size_t));
    size_t *comp_offsets = calloc(NUM_PAGES, sizeof(size_t));
    uint8_t *comp_arena = malloc(TOTAL_BYTES + (size_t)NUM_PAGES * 64);
    uint8_t *page_mode = calloc(NUM_PAGES, 1); /* 0=zero,1=same,2=raw,3=linezero,4=zstd */
    uint64_t *lat_ns = calloc(NUM_PAGES, sizeof(uint64_t));

    if (!workload || !kinds || !scratch || !verify || !comp_arena || !lat_ns) {
        fprintf(stderr, "Allocation failed\n");
        exit(1);
    }

    build_workload(workload, kinds);

    int kind_counts[PK_COUNT] = {0};
    for (size_t i = 0; i < NUM_PAGES; i++) kind_counts[kinds[i]]++;

    printf("=== MEMLAB: First-Principles Memory Architecture Experiments ===\n");
    printf("Working set: %zu pages = %.1f MiB\n", (size_t)NUM_PAGES, TOTAL_BYTES / (1024.0 * 1024.0));
    printf("Page mix: ");
    for (int k = 0; k < PK_COUNT; k++) {
        printf("%s=%.1f%% ", kind_names[k], 100.0 * kind_counts[k] / NUM_PAGES);
    }
    printf("\n\n");

    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_DCtx *dctx = ZSTD_createDCtx();

    /* ---- Exp 1: Baseline blind zstd-1 per 4KB page (like standard zram) ---- */
    size_t arena_pos = 0;
    size_t wasted_high_entropy_ns = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        const uint8_t *src = workload + i * PAGE_SIZE;
        uint64_t pt0 = now_ns();
        size_t sz = ZSTD_compressCCtx(cctx, comp_arena + arena_pos, PAGE_SIZE + 64,
                                      src, PAGE_SIZE, 1);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
            memcpy(comp_arena + arena_pos, src, PAGE_SIZE);
            sz = PAGE_SIZE;
            page_mode[i] = 2;
        } else {
            page_mode[i] = 4;
        }
        uint64_t pt1 = now_ns();
        if (kinds[i] == PK_HIGH_ENTROPY) wasted_high_entropy_ns += (pt1 - pt0);
        comp_offsets[i] = arena_pos;
        comp_sizes[i] = sz;
        arena_pos += sz;
    }
    uint64_t t1 = now_ns();
    double c_ms = (t1 - t0) / 1e6;

    /* Decompress all pages & verify byte-for-byte */
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t pt0 = now_ns();
        if (page_mode[i] == 2) {
            memcpy(verify, comp_arena + comp_offsets[i], PAGE_SIZE);
        } else {
            size_t r = ZSTD_decompressDCtx(dctx, verify, PAGE_SIZE,
                                           comp_arena + comp_offsets[i], comp_sizes[i]);
            if (ZSTD_isError(r) || r != PAGE_SIZE) { fprintf(stderr, "zstd verify fail\n"); exit(2); }
        }
        lat_ns[i] = now_ns() - pt0;
        if (memcmp(verify, workload + i * PAGE_SIZE, PAGE_SIZE) != 0) {
            fprintf(stderr, "zstd mismatch page %zu\n", i); exit(3);
        }
    }
    t1 = now_ns();
    double d_ms = (t1 - t0) / 1e6;
    qsort(lat_ns, NUM_PAGES, sizeof(uint64_t), cmp_u64);
    printf("[1] BASELINE Blind zstd-1 (4KB zram-style)\n");
    printf("    Ratio: %.2fx (%.1f MiB -> %.1f MiB)\n",
           (double)TOTAL_BYTES / arena_pos, TOTAL_BYTES / 1048576.0, arena_pos / 1048576.0);
    printf("    Compress:   %.1f ms (%.0f MB/s, %.0f ns/page) | Wasted on high-entropy: %.2f ms (%.1f%%)\n",
           c_ms, (TOTAL_BYTES / 1048576.0) / (c_ms / 1000.0), (c_ms * 1e6) / NUM_PAGES,
           wasted_high_entropy_ns / 1e6, 100.0 * wasted_high_entropy_ns / (c_ms * 1e6));
    printf("    Decompress: %.1f ms (%.0f MB/s) | p50=%.0f ns p99=%.0f ns\n\n",
           d_ms, (TOTAL_BYTES / 1048576.0) / (d_ms / 1000.0),
           (double)lat_ns[NUM_PAGES / 2], (double)lat_ns[(NUM_PAGES * 99) / 100]);

    /* ---- Exp 2: Novel #1 LineZero (64B cache-line bitmap, silicon-friendly) ---- */
    arena_pos = 0;
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        const uint8_t *src = workload + i * PAGE_SIZE;
        size_t sz = linezero_compress(src, scratch);
        if (sz >= PAGE_SIZE) {
            memcpy(comp_arena + arena_pos, src, PAGE_SIZE);
            sz = PAGE_SIZE;
            page_mode[i] = 2;
        } else {
            memcpy(comp_arena + arena_pos, scratch, sz);
            page_mode[i] = 3;
        }
        comp_offsets[i] = arena_pos;
        comp_sizes[i] = sz;
        arena_pos += sz;
    }
    t1 = now_ns();
    c_ms = (t1 - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t pt0 = now_ns();
        if (page_mode[i] == 2) {
            memcpy(verify, comp_arena + comp_offsets[i], PAGE_SIZE);
        } else {
            linezero_decompress(comp_arena + comp_offsets[i], verify);
        }
        lat_ns[i] = now_ns() - pt0;
        if (memcmp(verify, workload + i * PAGE_SIZE, PAGE_SIZE) != 0) {
            fprintf(stderr, "linezero mismatch page %zu\n", i); exit(4);
        }
    }
    t1 = now_ns();
    d_ms = (t1 - t0) / 1e6;
    qsort(lat_ns, NUM_PAGES, sizeof(uint64_t), cmp_u64);
    printf("[2] NOVEL #1 LineZero (64B cache-line bitmap, zero hash tables)\n");
    printf("    Ratio: %.2fx (%.1f MiB -> %.1f MiB)\n",
           (double)TOTAL_BYTES / arena_pos, TOTAL_BYTES / 1048576.0, arena_pos / 1048576.0);
    printf("    Compress:   %.1f ms (%.0f MB/s, %.0f ns/page)\n",
           c_ms, (TOTAL_BYTES / 1048576.0) / (c_ms / 1000.0), (c_ms * 1e6) / NUM_PAGES);
    printf("    Decompress: %.1f ms (%.0f MB/s) | p50=%.0f ns p99=%.0f ns\n\n",
           d_ms, (TOTAL_BYTES / 1048576.0) / (d_ms / 1000.0),
           (double)lat_ns[NUM_PAGES / 2], (double)lat_ns[(NUM_PAGES * 99) / 100]);

    /* ---- Exp 3: Novel #2+5 Hybrid Engine (Zero + Dedup + EntropyGate + LineZero + Zstd) ---- */
    dedup_entry_t *dedup = calloc(DEDUP_CAP, sizeof(dedup_entry_t));
    for (int i = 0; i < DEDUP_CAP; i++) dedup[i].page_idx = -1;

    int bypassed_true_pos = 0, bypassed_false_pos = 0;
    int zero_hits = 0, same_hits = 0, lz_hits = 0, zstd_hits = 0, raw_hits = 0;
    arena_pos = 0;
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        const uint8_t *src = workload + i * PAGE_SIZE;
        comp_offsets[i] = arena_pos;

        /* Tier 0a: Zero page */
        if (page_is_all_zero(src)) {
            page_mode[i] = 0;
            comp_sizes[i] = 0;
            zero_hits++;
            continue;
        }
        /* Tier 0b: Same-page dedup */
        uint64_t h = hash_page(src);
        uint32_t slot = (uint32_t)(h & (DEDUP_CAP - 1));
        int found = 0;
        for (int probe = 0; probe < 4; probe++) {
            dedup_entry_t *e = &dedup[(slot + probe) & (DEDUP_CAP - 1)];
            if (e->page_idx >= 0 && e->hash == h &&
                memcmp(workload + (size_t)e->page_idx * PAGE_SIZE, src, PAGE_SIZE) == 0) {
                page_mode[i] = 1;
                comp_sizes[i] = 0;
                same_hits++;
                found = 1;
                break;
            }
            if (e->page_idx < 0) {
                e->hash = h;
                e->page_idx = (int32_t)i;
                break;
            }
        }
        if (found) continue;

        /* Tier 1: Fast EntropyGate (256-bit presence probe on 256B sample) */
        int distinct = entropy_distinct_256(src);
        if (distinct >= 145) {
            memcpy(comp_arena + arena_pos, src, PAGE_SIZE);
            page_mode[i] = 2;
            comp_sizes[i] = PAGE_SIZE;
            arena_pos += PAGE_SIZE;
            raw_hits++;
            if (kinds[i] == PK_HIGH_ENTROPY) bypassed_true_pos++;
            else bypassed_false_pos++;
            continue;
        }

        /* Tier 2: LineZero (ultra-fast; keep if it shrinks page by >= 40%) */
        size_t lz_sz = linezero_compress(src, scratch);
        if (lz_sz <= (PAGE_SIZE * 60) / 100) {
            memcpy(comp_arena + arena_pos, scratch, lz_sz);
            page_mode[i] = 3;
            comp_sizes[i] = lz_sz;
            arena_pos += lz_sz;
            lz_hits++;
            continue;
        }

        /* Tier 3: Zstd-1 fallback for dense compressible pages */
        size_t sz = ZSTD_compressCCtx(cctx, comp_arena + arena_pos, PAGE_SIZE + 64,
                                      src, PAGE_SIZE, 1);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
            memcpy(comp_arena + arena_pos, src, PAGE_SIZE);
            page_mode[i] = 2;
            comp_sizes[i] = PAGE_SIZE;
            arena_pos += PAGE_SIZE;
            raw_hits++;
        } else {
            page_mode[i] = 4;
            comp_sizes[i] = sz;
            arena_pos += sz;
            zstd_hits++;
        }
    }
    t1 = now_ns();
    c_ms = (t1 - t0) / 1e6;

    printf("[3] NOVEL #2+5 Hybrid Engine (Zero + Dedup + EntropyGate + LineZero + zstd-1)\n");
    printf("    Ratio: %.2fx (%.1f MiB -> %.1f MiB)\n",
           (double)TOTAL_BYTES / arena_pos, TOTAL_BYTES / 1048576.0, arena_pos / 1048576.0);
    printf("    Compress: %.1f ms (%.0f MB/s, %.0f ns/page)\n",
           c_ms, (TOTAL_BYTES / 1048576.0) / (c_ms / 1000.0), (c_ms * 1e6) / NUM_PAGES);
    printf("    Routing: zero=%d same=%d raw_bypass=%d linezero=%d zstd=%d\n",
           zero_hits, same_hits, raw_hits, lz_hits, zstd_hits);
    printf("    EntropyGate accuracy: true_pos=%d/%d (%.1f%%), false_pos=%d\n\n",
           bypassed_true_pos, kind_counts[PK_HIGH_ENTROPY],
           100.0 * bypassed_true_pos / kind_counts[PK_HIGH_ENTROPY],
           bypassed_false_pos);
    free(dedup);

    /* ---- Exp 4: SuperBlock Batching (4KB vs 16KB vs 64KB vs 256KB) ---- */
    printf("[4] NOVEL #3 SuperBlock Batching Curve (zstd-1 across mixed working set)\n");
    printf("    %-8s  %-7s  %-10s  %-12s  %-12s\n",
           "Block", "Ratio", "Comp MB/s", "Decomp MB/s", "Rand p99 ns");
    size_t block_sizes[] = {4096, 16384, 65536, 262144};
    for (int b = 0; b < 4; b++) {
        size_t bs = block_sizes[b];
        size_t nblk = TOTAL_BYTES / bs;
        size_t *boff = calloc(nblk, sizeof(size_t));
        size_t *bsz = calloc(nblk, sizeof(size_t));
        size_t pos = 0;

        t0 = now_ns();
        for (size_t i = 0; i < nblk; i++) {
            const uint8_t *src = workload + i * bs;
            size_t sz = ZSTD_compressCCtx(cctx, comp_arena + pos, bs + 256, src, bs, 1);
            if (ZSTD_isError(sz) || sz >= bs) {
                memcpy(comp_arena + pos, src, bs);
                sz = bs;
            }
            boff[i] = pos;
            bsz[i] = sz;
            pos += sz;
        }
        t1 = now_ns();
        double bc_ms = (t1 - t0) / 1e6;

        /* Sequential decompress */
        t0 = now_ns();
        for (size_t i = 0; i < nblk; i++) {
            if (bsz[i] == bs) {
                memcpy(verify, comp_arena + boff[i], bs);
            } else {
                ZSTD_decompressDCtx(dctx, verify, bs, comp_arena + boff[i], bsz[i]);
            }
        }
        t1 = now_ns();
        double bd_ms = (t1 - t0) / 1e6;

        /* Random 4KB fault latency (must decompress entire superblock!) */
        size_t samples = 2000;
        uint64_t *rlat = calloc(samples, sizeof(uint64_t));
        for (size_t s = 0; s < samples; s++) {
            size_t idx = (size_t)(xorshift64() % nblk);
            uint64_t pt0 = now_ns();
            if (bsz[idx] == bs) {
                memcpy(verify, comp_arena + boff[idx], bs);
            } else {
                ZSTD_decompressDCtx(dctx, verify, bs, comp_arena + boff[idx], bsz[idx]);
            }
            rlat[s] = now_ns() - pt0;
        }
        qsort(rlat, samples, sizeof(uint64_t), cmp_u64);
        printf("    %-5zu KB  %5.2fx   %7.0f     %8.0f      %9.0f\n",
               bs / 1024, (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (bc_ms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (bd_ms / 1000.0),
               (double)rlat[(samples * 99) / 100]);
        free(rlat);
        free(boff);
        free(bsz);
    }
    printf("\n");

    /* ---- Exp 5: Cold Storage Tier (Sync pread vs Async Prefetch Worker) ---- */
    const char *path = "/home/unshakensoul/memlab/cold_tier.bin";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        size_t disk_pages = 8192; /* 32 MiB cold backing file */
        size_t disk_bytes = disk_pages * PAGE_SIZE;
        if (write(fd, workload, disk_bytes) == (ssize_t)disk_bytes) {
            fsync(fd);

            /* 5a: Synchronous sequential 4KB pread */
            t0 = now_ns();
            for (size_t i = 0; i < disk_pages; i++) {
                ssize_t r = pread(fd, verify, PAGE_SIZE, (off_t)(i * PAGE_SIZE));
                (void)r;
            }
            t1 = now_ns();
            double sync_seq_ms = (t1 - t0) / 1e6;

            /* 5b: Synchronous random 4KB pread */
            t0 = now_ns();
            for (size_t i = 0; i < 4096; i++) {
                size_t idx = (size_t)(xorshift64() % disk_pages);
                ssize_t r = pread(fd, verify, PAGE_SIZE, (off_t)(idx * PAGE_SIZE));
                (void)r;
            }
            t1 = now_ns();
            double sync_rnd_ms = (t1 - t0) / 1e6;

            /* 5c: Async background prefetcher ring buffer (simulating predictive swap-in) */
            prefetch_ctx_t ctx = {0};
            ctx.fd = fd;
            ctx.num_pages = disk_pages;
            ctx.ring_cap = 64;
            ctx.ring = aligned_alloc(PAGE_SIZE, ctx.ring_cap * PAGE_SIZE);
            pthread_mutex_init(&ctx.mu, NULL);
            pthread_cond_init(&ctx.cv_nonempty, NULL);
            pthread_cond_init(&ctx.cv_nonfull, NULL);
            pthread_t th;
            t0 = now_ns();
            pthread_create(&th, NULL, prefetch_worker, &ctx);
            volatile uint64_t sink = 0;
            for (size_t i = 0; i < disk_pages; i++) {
                pthread_mutex_lock(&ctx.mu);
                while (ctx.tail == ctx.head)
                    pthread_cond_wait(&ctx.cv_nonempty, &ctx.mu);
                size_t slot = ctx.tail % ctx.ring_cap;
                sink += ctx.ring[slot * PAGE_SIZE];
                ctx.tail++;
                pthread_cond_signal(&ctx.cv_nonfull);
                pthread_mutex_unlock(&ctx.mu);
            }
            pthread_join(th, NULL);
            t1 = now_ns();
            double async_seq_ms = (t1 - t0) / 1e6;

            printf("[5] Cold-Tier Storage Latency (32 MiB backing file, OS page-cache warmed)\n");
            printf("    Sync seq 4KB pread:    %.2f ms (%.0f MB/s, %.0f ns/page)\n",
                   sync_seq_ms, (disk_bytes / 1048576.0) / (sync_seq_ms / 1000.0),
                   (sync_seq_ms * 1e6) / disk_pages);
            printf("    Sync random 4KB pread: %.2f ms (%.0f ns/page, 4096 samples)\n",
                   sync_rnd_ms, (sync_rnd_ms * 1e6) / 4096.0);
            printf("    Async ring prefetch:   %.2f ms (%.0f MB/s, checksum=%llu)\n",
                   async_seq_ms, (disk_bytes / 1048576.0) / (async_seq_ms / 1000.0),
                   (unsigned long long)sink);

            free(ctx.ring);
            pthread_mutex_destroy(&ctx.mu);
            pthread_cond_destroy(&ctx.cv_nonempty);
            pthread_cond_destroy(&ctx.cv_nonfull);
        }
        close(fd);
        unlink(path);
    }

    ZSTD_freeCCtx(cctx);
    ZSTD_freeDCtx(dctx);
    free(workload); free(kinds); free(scratch); free(verify);
    free(comp_sizes); free(comp_offsets); free(comp_arena);
    free(page_mode); free(lat_ns);
}

int main(void) {
    run_experiments();
    return 0;
}
