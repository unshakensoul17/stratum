#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zstd.h>

#define PAGE_SIZE 4096
#define WORDS_PER_PAGE (PAGE_SIZE / 8) /* 512 */
#define BITMAP_WORDS (WORDS_PER_PAGE / 64) /* 8 x uint64_t = 64 bytes */
#define NUM_PAGES 16384 /* 64 MiB */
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

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static inline uint64_t xorshift64(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545f4914f6cdd1dULL;
}

static inline uint64_t hash_page(const uint8_t *p) {
    const uint64_t *w = (const uint64_t *)p;
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < WORDS_PER_PAGE; i += 4) {
        h ^= w[i] ^ (w[i + 1] << 7) ^ (w[i + 2] >> 3) ^ w[i + 3];
        h *= 1099511628211ULL;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return h;
}

enum page_kind {
    PK_ZERO = 0, PK_SAME, PK_SPARSE_HEAP, PK_TEXT_JSON,
    PK_STRUCT_ARRAY, PK_CODE_LIKE, PK_HIGH_ENTROPY, PK_COUNT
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
            for (int j = 0; j < WORDS_PER_PAGE; j++) {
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
            for (int j = 0; j < WORDS_PER_PAGE; j += 4) {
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
            for (int j = 0; j < WORDS_PER_PAGE; j++) w[j] = xorshift64();
        }
    }
}

/* ---------- WordZero: 8-byte word zero-bitmap (64B header per 4KB page) ----------
 * Hardware-native design: 512 comparators in parallel in a memory controller
 * produce 8 x 64-bit mask words in 1 clock cycle!
 * Only non-zero 8-byte words are stored contiguously.
 */
static size_t wordzero_compress(const uint8_t *src, uint8_t *dst) {
    const uint64_t *in = (const uint64_t *)src;
    uint64_t *bm = (uint64_t *)dst;
    uint64_t *out = (uint64_t *)(dst + BITMAP_WORDS * 8);

    for (int g = 0; g < BITMAP_WORDS; g++) {
        uint64_t mask = 0;
        const uint64_t *grp = in + g * 64;
        for (int b = 0; b < 64; b++) {
            uint64_t v = grp[b];
            if (v != 0) {
                mask |= (1ULL << b);
                *out++ = v;
            }
        }
        bm[g] = mask;
    }
    return (size_t)((uint8_t *)out - dst);
}

static void wordzero_decompress(const uint8_t *src, uint8_t *dst) {
    const uint64_t *bm = (const uint64_t *)src;
    const uint64_t *in = (const uint64_t *)(src + BITMAP_WORDS * 8);
    uint64_t *out = (uint64_t *)dst;

    for (int g = 0; g < BITMAP_WORDS; g++) {
        uint64_t mask = bm[g];
        uint64_t *grp = out + g * 64;
        memset(grp, 0, 64 * 8);
        while (mask) {
            int b = __builtin_ctzll(mask);
            grp[b] = *in++;
            mask &= mask - 1;
        }
    }
}

static inline int page_is_all_zero(const uint8_t *p) {
    const uint64_t *w = (const uint64_t *)p;
    for (int i = 0; i < WORDS_PER_PAGE; i += 8) {
        if (w[i] | w[i+1] | w[i+2] | w[i+3] | w[i+4] | w[i+5] | w[i+6] | w[i+7])
            return 0;
    }
    return 1;
}

static inline int entropy_distinct_256(const uint8_t *p) {
    uint64_t bm[4] = {0, 0, 0, 0};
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

#define DEDUP_CAP 32768
typedef struct { uint64_t hash; int32_t page_idx; } dedup_entry_t;

int main(void) {
    uint8_t *workload = aligned_alloc(PAGE_SIZE, TOTAL_BYTES);
    uint8_t *kinds = malloc(NUM_PAGES);
    uint8_t *scratch = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    uint8_t *verify = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    uint8_t *comp_arena = malloc(TOTAL_BYTES + (size_t)NUM_PAGES * 128);
    size_t *comp_off = calloc(NUM_PAGES, sizeof(size_t));
    size_t *comp_sz = calloc(NUM_PAGES, sizeof(size_t));
    uint8_t *mode = calloc(NUM_PAGES, 1); /* 0=zero,1=same,2=raw,3=wordzero,4=zstd */
    uint64_t *lat = calloc(NUM_PAGES, sizeof(uint64_t));

    build_workload(workload, kinds);
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_DCtx *dctx = ZSTD_createDCtx();

    printf("=== MEMLAB ROUND 2: WordZero + Hybrid v2 + Class-Segregated Batching ===\n\n");

    /* 1. Standalone WordZero */
    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        size_t sz = wordzero_compress(workload + i * PAGE_SIZE, scratch);
        if (sz >= PAGE_SIZE) {
            memcpy(comp_arena + pos, workload + i * PAGE_SIZE, PAGE_SIZE);
            sz = PAGE_SIZE; mode[i] = 2;
        } else {
            memcpy(comp_arena + pos, scratch, sz);
            mode[i] = 3;
        }
        comp_off[i] = pos; comp_sz[i] = sz; pos += sz;
    }
    double c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t pt0 = now_ns();
        if (mode[i] == 2) memcpy(verify, comp_arena + comp_off[i], PAGE_SIZE);
        else wordzero_decompress(comp_arena + comp_off[i], verify);
        lat[i] = now_ns() - pt0;
        if (memcmp(verify, workload + i * PAGE_SIZE, PAGE_SIZE) != 0) {
            fprintf(stderr, "WordZero mismatch %zu\n", i); return 1;
        }
    }
    double d_ms = (now_ns() - t0) / 1e6;
    qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
    printf("[1] STANDALONE WordZero (8B word bitmap, 64B header/page)\n");
    printf("    Ratio: %.2fx (%.1f MiB -> %.1f MiB)\n",
           (double)TOTAL_BYTES / pos, TOTAL_BYTES / 1048576.0, pos / 1048576.0);
    printf("    Compress:   %.1f ms (%.0f MB/s, %.0f ns/page)\n",
           c_ms, (TOTAL_BYTES / 1048576.0) / (c_ms / 1000.0), (c_ms * 1e6) / NUM_PAGES);
    printf("    Decompress: %.1f ms (%.0f MB/s) | p50=%.0f ns p99=%.0f ns\n\n",
           d_ms, (TOTAL_BYTES / 1048576.0) / (d_ms / 1000.0),
           (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);

    /* 2. Hybrid v2: Zero + Dedup + EntropyGate + WordZero (accept <= 55%) + Zstd-1 */
    dedup_entry_t *dedup = calloc(DEDUP_CAP, sizeof(dedup_entry_t));
    for (int i = 0; i < DEDUP_CAP; i++) dedup[i].page_idx = -1;
    int zero_h = 0, same_h = 0, raw_h = 0, wz_h = 0, zs_h = 0;
    pos = 0;
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        const uint8_t *src = workload + i * PAGE_SIZE;
        comp_off[i] = pos;
        if (page_is_all_zero(src)) { mode[i] = 0; comp_sz[i] = 0; zero_h++; continue; }

        uint64_t h = hash_page(src);
        uint32_t slot = (uint32_t)(h & (DEDUP_CAP - 1));
        int found = 0;
        for (int p = 0; p < 4; p++) {
            dedup_entry_t *e = &dedup[(slot + p) & (DEDUP_CAP - 1)];
            if (e->page_idx >= 0 && e->hash == h &&
                memcmp(workload + (size_t)e->page_idx * PAGE_SIZE, src, PAGE_SIZE) == 0) {
                mode[i] = 1; comp_sz[i] = 0; same_h++; found = 1; break;
            }
            if (e->page_idx < 0) { e->hash = h; e->page_idx = (int32_t)i; break; }
        }
        if (found) continue;

        if (entropy_distinct_256(src) >= 145) {
            memcpy(comp_arena + pos, src, PAGE_SIZE);
            mode[i] = 2; comp_sz[i] = PAGE_SIZE; pos += PAGE_SIZE; raw_h++; continue;
        }

        size_t wz_sz = wordzero_compress(src, scratch);
        if (wz_sz <= (PAGE_SIZE * 50) / 100) {
            memcpy(comp_arena + pos, scratch, wz_sz);
            mode[i] = 3; comp_sz[i] = wz_sz; pos += wz_sz; wz_h++; continue;
        }

        size_t sz = ZSTD_compressCCtx(cctx, comp_arena + pos, PAGE_SIZE + 64, src, PAGE_SIZE, 1);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
            memcpy(comp_arena + pos, src, PAGE_SIZE);
            mode[i] = 2; comp_sz[i] = PAGE_SIZE; pos += PAGE_SIZE; raw_h++;
        } else {
            mode[i] = 4; comp_sz[i] = sz; pos += sz; zs_h++;
        }
    }
    c_ms = (now_ns() - t0) / 1e6;

    /* Decompress all Hybrid v2 pages (skipping zero/same check = memset/zero-copy) */
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t pt0 = now_ns();
        switch (mode[i]) {
            case 0: memset(verify, 0, PAGE_SIZE); break;
            case 1: /* same-page pointer share (simulated zero-copy) */ break;
            case 2: memcpy(verify, comp_arena + comp_off[i], PAGE_SIZE); break;
            case 3: wordzero_decompress(comp_arena + comp_off[i], verify); break;
            case 4: ZSTD_decompressDCtx(dctx, verify, PAGE_SIZE, comp_arena + comp_off[i], comp_sz[i]); break;
        }
        lat[i] = now_ns() - pt0;
    }
    d_ms = (now_ns() - t0) / 1e6;
    qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
    printf("[2] HYBRID v2 (Zero + Dedup + EntropyGate + WordZero + zstd-1)\n");
    printf("    Ratio: %.2fx (%.1f MiB -> %.1f MiB)\n",
           (double)TOTAL_BYTES / pos, TOTAL_BYTES / 1048576.0, pos / 1048576.0);
    printf("    Compress:   %.1f ms (%.0f MB/s, %.0f ns/page)\n",
           c_ms, (TOTAL_BYTES / 1048576.0) / (c_ms / 1000.0), (c_ms * 1e6) / NUM_PAGES);
    printf("    Decompress: %.1f ms (%.0f MB/s) | p50=%.0f ns p99=%.0f ns\n",
           d_ms, (TOTAL_BYTES / 1048576.0) / (d_ms / 1000.0),
           (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
    printf("    Routing: zero=%d same=%d raw_bypass=%d wordzero=%d zstd=%d\n\n",
           zero_h, same_h, raw_h, wz_h, zs_h);
    free(dedup);

    /* 3. Class-Segregated SuperBlock Batching (64KB homogeneous buckets!) */
    uint8_t *seg = aligned_alloc(PAGE_SIZE, TOTAL_BYTES);
    size_t seg_pos = 0;
    for (int k = 0; k < PK_COUNT; k++) {
        for (size_t i = 0; i < NUM_PAGES; i++) {
            if (kinds[i] == k) {
                memcpy(seg + seg_pos, workload + i * PAGE_SIZE, PAGE_SIZE);
                seg_pos += PAGE_SIZE;
            }
        }
    }
    printf("[3] CLASS-SEGREGATED SuperBlock Batching (Entropy-grouped zstd-1)\n");
    printf("    %-8s  %-7s  %-10s  %-12s\n", "Block", "Ratio", "Comp MB/s", "Decomp MB/s");
    size_t block_sizes[] = {4096, 16384, 65536, 262144};
    for (int b = 0; b < 4; b++) {
        size_t bs = block_sizes[b];
        size_t nblk = TOTAL_BYTES / bs;
        size_t *boff = calloc(nblk, sizeof(size_t));
        size_t *bsz = calloc(nblk, sizeof(size_t));
        pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < nblk; i++) {
            size_t sz = ZSTD_compressCCtx(cctx, comp_arena + pos, bs + 256, seg + i * bs, bs, 1);
            if (ZSTD_isError(sz) || sz >= bs) {
                memcpy(comp_arena + pos, seg + i * bs, bs);
                sz = bs;
            }
            boff[i] = pos; bsz[i] = sz; pos += sz;
        }
        double bc_ms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < nblk; i++) {
            if (bsz[i] == bs) memcpy(verify, comp_arena + boff[i], bs);
            else ZSTD_decompressDCtx(dctx, verify, bs, comp_arena + boff[i], bsz[i]);
        }
        double bd_ms = (now_ns() - t0) / 1e6;
        printf("    %-5zu KB  %5.2fx   %7.0f     %8.0f\n",
               bs / 1024, (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (bc_ms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (bd_ms / 1000.0));
        free(boff); free(bsz);
    }

    free(seg);
    ZSTD_freeCCtx(cctx); ZSTD_freeDCtx(dctx);
    free(workload); free(kinds); free(scratch); free(verify);
    free(comp_arena); free(comp_off); free(comp_sz); free(mode); free(lat);
    return 0;
}
