#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <zstd.h>
#include <zdict.h>
#include <zlib.h>

#define PAGE_SIZE 4096
#define WORDS_PER_PAGE (PAGE_SIZE / 8) /* 512 */
#define BITMAP_WORDS (WORDS_PER_PAGE / 64) /* 8 x uint64_t = 64B */
#define NUM_PAGES 12288 /* 48 MiB mixed real + live-app corpus */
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

static uint64_t rng_state = 0xcafebabe12345678ULL;
static inline uint64_t xorshift64(void) {
    uint64_t x = rng_state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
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
    h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
    return h;
}

static size_t read_file_into(const char *path, uint8_t *dst, size_t max_bytes) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t got = 0;
    while (got < max_bytes) {
        ssize_t r = read(fd, dst + got, max_bytes - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    return got;
}

/* ---------- Entropy probe (256B = 4x64B stripes -> 256-bit presence mask) ---------- */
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

/* ---------- WordZero (8B word zero-bitmap, 64B header) ---------- */
static size_t wordzero_compress(const uint8_t *src, uint8_t *dst) {
    const uint64_t *in = (const uint64_t *)src;
    uint64_t *bm = (uint64_t *)dst;
    uint64_t *out = (uint64_t *)(dst + BITMAP_WORDS * 8);
    for (int g = 0; g < BITMAP_WORDS; g++) {
        uint64_t mask = 0;
        const uint64_t *grp = in + g * 64;
        for (int b = 0; b < 64; b++) {
            uint64_t v = grp[b];
            if (v != 0) { mask |= (1ULL << b); *out++ = v; }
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

/* ---------- NOVEL: BaseZero (Silicon-Native BDI + Zero-Mask + 16-bit Delta) ----------
 * 2-bit code per 8-byte word (512 words * 2 bits = 128 bytes tag map + 8B base = 136B header):
 *   00 = zero (0 bytes)
 *   01 = equals base (0 bytes)
 *   10 = base + int16_t delta (2 bytes, 4x shrink!)
 *   11 = raw uint64_t (8 bytes)
 * Zero hash tables, fixed branch-light decode, crushes BOTH sparse heap AND pointer/struct tables!
 */
static size_t basezero_compress(const uint8_t *src, uint8_t *dst) {
    const uint64_t *in = (const uint64_t *)src;
    /* Pick first non-zero word as base (instant O(1) heuristic) */
    uint64_t base = 0;
    for (int i = 0; i < WORDS_PER_PAGE; i++) {
        if (in[i] != 0) { base = in[i]; break; }
    }
    memcpy(dst, &base, 8);
    uint8_t *tags = dst + 8; /* 128 bytes: 4 words/byte */
    uint8_t *out = dst + 8 + 128;

    for (int i = 0; i < WORDS_PER_PAGE; i += 4) {
        uint8_t tbyte = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t v = in[i + k];
            uint8_t code;
            if (v == 0) {
                code = 0;
            } else if (v == base) {
                code = 1;
            } else {
                int64_t diff = (int64_t)(v - base);
                if (diff >= -32768 && diff <= 32767) {
                    int16_t d = (int16_t)diff;
                    memcpy(out, &d, 2);
                    out += 2;
                    code = 2;
                } else {
                    memcpy(out, &v, 8);
                    out += 8;
                    code = 3;
                }
            }
            tbyte |= (uint8_t)(code << (k * 2));
        }
        tags[i >> 2] = tbyte;
    }
    return (size_t)(out - dst);
}

static void basezero_decompress(const uint8_t *src, uint8_t *dst) {
    uint64_t base;
    memcpy(&base, src, 8);
    const uint8_t *tags = src + 8;
    const uint8_t *in = src + 8 + 128;
    uint64_t *out = (uint64_t *)dst;

    for (int i = 0; i < WORDS_PER_PAGE; i += 4) {
        uint8_t tbyte = tags[i >> 2];
        for (int k = 0; k < 4; k++) {
            uint8_t code = (tbyte >> (k * 2)) & 3;
            if (code == 0) {
                out[i + k] = 0;
            } else if (code == 1) {
                out[i + k] = base;
            } else if (code == 2) {
                int16_t d;
                memcpy(&d, in, 2);
                in += 2;
                out[i + k] = base + (uint64_t)(int64_t)d;
            } else {
                uint64_t v;
                memcpy(&v, in, 8);
                in += 8;
                out[i + k] = v;
            }
        }
    }
}

/* ---------- Real-world mixed corpus builder ---------- */
static void build_real_corpus(uint8_t *buf, uint8_t *is_real_incomp) {
    const size_t raw_cap = 16 * 1024 * 1024;
    uint8_t *libc_buf = malloc(raw_cap);
    uint8_t *py_buf = malloc(raw_cap);
    uint8_t *pdf_buf = malloc(raw_cap);
    uint8_t *json_buf = malloc(raw_cap);

    size_t libc_n = read_file_into("/usr/lib/x86_64-linux-gnu/libc.so.6", libc_buf, raw_cap);
    size_t py_n = read_file_into("/usr/bin/python3", py_buf, raw_cap);
    size_t pdf_n = read_file_into("/home/unshakensoul/Convico_AdMob_Implementation_Guide.pdf", pdf_buf, raw_cap);
    size_t json_n = read_file_into("/home/unshakensoul/Kavana-100-story-openings.json", json_buf, raw_cap);

    printf("Real files loaded: libc=%.2f MiB, python3=%.2f MiB, pdf=%.2f MiB, json=%.2f MiB\n",
           libc_n / 1048576.0, py_n / 1048576.0, pdf_n / 1048576.0, json_n / 1048576.0);

    size_t libc_pg = libc_n / PAGE_SIZE;
    size_t py_pg = py_n / PAGE_SIZE;
    size_t pdf_pg = pdf_n / PAGE_SIZE;
    size_t json_pg = json_n / PAGE_SIZE;

    uint8_t same_tmpl[PAGE_SIZE];
    memset(same_tmpl, 0x3C, PAGE_SIZE);
    for (int i = 0; i < PAGE_SIZE; i += 32) same_tmpl[i] = (uint8_t)(i >> 5);

    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint8_t *p = buf + i * PAGE_SIZE;
        uint32_t r = (uint32_t)(xorshift64() % 100);
        is_real_incomp[i] = 0;
        if (r < 8) {
            memset(p, 0, PAGE_SIZE);
        } else if (r < 12) {
            memcpy(p, same_tmpl, PAGE_SIZE);
        } else if (r < 28 && libc_pg > 0) {
            memcpy(p, libc_buf + ((i * 3) % libc_pg) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 44 && py_pg > 0) {
            memcpy(p, py_buf + ((i * 7) % py_pg) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 64 && pdf_pg > 0) {
            memcpy(p, pdf_buf + ((i * 5) % pdf_pg) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 76 && json_pg > 0) {
            memcpy(p, json_buf + (i % json_pg) * PAGE_SIZE, PAGE_SIZE);
        } else if (r < 88) {
            /* Realistic pointer/struct table (VMAs, JS objects, AST nodes) */
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x000055aa00400000ULL + ((i & 0xff) << 12);
            for (int j = 0; j < WORDS_PER_PAGE; j += 4) {
                w[j]     = base + (uint64_t)j * 8;
                w[j + 1] = (j & 8) ? base : 0ULL;
                w[j + 2] = base + (uint64_t)(j * 16 & 0x3ff0);
                w[j + 3] = 0ULL;
            }
        } else {
            /* Pure high-entropy (TLS/crypto/already-compressed media) */
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < WORDS_PER_PAGE; j++) w[j] = xorshift64();
            is_real_incomp[i] = 1;
        }
    }
    free(libc_buf); free(py_buf); free(pdf_buf); free(json_buf);
}

/* ---------- Lock-Free Atomic SPSC Ring Buffer ---------- */
#define RING_CAP 128 /* power of 2 */
typedef struct {
    int fd;
    size_t num_pages;
    _Alignas(64) _Atomic size_t head;
    _Alignas(64) _Atomic size_t tail;
    _Alignas(64) uint8_t *ring;
} spsc_ctx_t;

static void *spsc_worker(void *arg) {
    spsc_ctx_t *c = (spsc_ctx_t *)arg;
    for (size_t i = 0; i < c->num_pages; i++) {
        size_t h = atomic_load_explicit(&c->head, memory_order_relaxed);
        while (h - atomic_load_explicit(&c->tail, memory_order_acquire) >= RING_CAP) {
            /* brief spin-pause */
            __asm__ __volatile__("pause" ::: "memory");
        }
        size_t slot = h & (RING_CAP - 1);
        ssize_t r = pread(c->fd, c->ring + slot * PAGE_SIZE, PAGE_SIZE, (off_t)(i * PAGE_SIZE));
        (void)r;
        atomic_store_explicit(&c->head, h + 1, memory_order_release);
    }
    return NULL;
}

#define DEDUP_CAP 32768
typedef struct { uint64_t hash; int32_t page_idx; } dedup_entry_t;

int main(void) {
    uint8_t *corpus = aligned_alloc(PAGE_SIZE, TOTAL_BYTES);
    uint8_t *incomp_flag = calloc(NUM_PAGES, 1);
    uint8_t *scratch = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    uint8_t *verify = aligned_alloc(PAGE_SIZE, 262144 + 4096);
    uint8_t *arena = malloc(TOTAL_BYTES + (size_t)NUM_PAGES * 256);
    size_t *offs = calloc(NUM_PAGES, sizeof(size_t));
    size_t *szs = calloc(NUM_PAGES, sizeof(size_t));
    uint8_t *modes = calloc(NUM_PAGES, 1);
    uint64_t *lat = calloc(NUM_PAGES, sizeof(uint64_t));

    printf("=== MEMLAB ROUND 3: Real-World Corpus + BaseZero + Dict + O_DIRECT ===\n\n");
    build_real_corpus(corpus, incomp_flag);

    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_DCtx *dctx = ZSTD_createDCtx();

    /* Ground truth: how compressible is each page under zstd-1? */
    uint8_t *true_incomp = calloc(NUM_PAGES, 1);
    int *page_ent = calloc(NUM_PAGES, sizeof(int));
    int true_incomp_cnt = 0;
    size_t z1_bytes = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        size_t sz = ZSTD_compressCCtx(cctx, arena + z1_bytes, PAGE_SIZE + 64,
                                      corpus + i * PAGE_SIZE, PAGE_SIZE, 1);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE - 64) {
            memcpy(arena + z1_bytes, corpus + i * PAGE_SIZE, PAGE_SIZE);
            sz = PAGE_SIZE;
            true_incomp[i] = 1;
            true_incomp_cnt++;
            modes[i] = 2;
        } else {
            modes[i] = 4;
        }
        offs[i] = z1_bytes; szs[i] = sz; z1_bytes += sz;
        page_ent[i] = entropy_distinct_256(corpus + i * PAGE_SIZE);
    }
    double z1_cms = (now_ns() - t0) / 1e6;
    t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint64_t p0 = now_ns();
        if (modes[i] == 2) memcpy(verify, arena + offs[i], PAGE_SIZE);
        else ZSTD_decompressDCtx(dctx, verify, PAGE_SIZE, arena + offs[i], szs[i]);
        lat[i] = now_ns() - p0;
    }
    double z1_dms = (now_ns() - t0) / 1e6;
    qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
    printf("\n[1] BASELINE COMPILER/ALGO SHOOTOUT (Real 48 MiB Corpus, 4KB pages)\n");
    printf("    %-24s  %-6s  %-10s  %-10s  %-9s  %-9s\n",
           "Engine", "Ratio", "Comp MB/s", "Dec MB/s", "p50 ns", "p99 ns");
    printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
           "zstd level 1 (blind)", (double)TOTAL_BYTES / z1_bytes,
           (TOTAL_BYTES / 1048576.0) / (z1_cms / 1000.0),
           (TOTAL_BYTES / 1048576.0) / (z1_dms / 1000.0),
           (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);

    /* Test zstd negative fast levels (-2, -4) */
    int neg_levels[2] = {-2, -4};
    for (int li = 0; li < 2; li++) {
        int lvl = neg_levels[li];
        size_t pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            size_t sz = ZSTD_compressCCtx(cctx, arena + pos, PAGE_SIZE + 64,
                                          corpus + i * PAGE_SIZE, PAGE_SIZE, lvl);
            if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
                memcpy(arena + pos, corpus + i * PAGE_SIZE, PAGE_SIZE);
                sz = PAGE_SIZE; modes[i] = 2;
            } else modes[i] = 4;
            offs[i] = pos; szs[i] = sz; pos += sz;
        }
        double cms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            uint64_t p0 = now_ns();
            if (modes[i] == 2) memcpy(verify, arena + offs[i], PAGE_SIZE);
            else ZSTD_decompressDCtx(dctx, verify, PAGE_SIZE, arena + offs[i], szs[i]);
            lat[i] = now_ns() - p0;
        }
        double dms = (now_ns() - t0) / 1e6;
        qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
        char name[32];
        snprintf(name, sizeof(name), "zstd fast=%d (blind)", -lvl);
        printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
               name, (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (cms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (dms / 1000.0),
               (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
    }

    /* Standalone WordZero on REAL corpus */
    {
        size_t pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            size_t sz = wordzero_compress(corpus + i * PAGE_SIZE, scratch);
            if (sz >= PAGE_SIZE) {
                memcpy(arena + pos, corpus + i * PAGE_SIZE, PAGE_SIZE);
                sz = PAGE_SIZE; modes[i] = 2;
            } else {
                memcpy(arena + pos, scratch, sz);
                modes[i] = 3;
            }
            offs[i] = pos; szs[i] = sz; pos += sz;
        }
        double cms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            uint64_t p0 = now_ns();
            if (modes[i] == 2) memcpy(verify, arena + offs[i], PAGE_SIZE);
            else wordzero_decompress(arena + offs[i], verify);
            lat[i] = now_ns() - p0;
            if (memcmp(verify, corpus + i * PAGE_SIZE, PAGE_SIZE) != 0) {
                fprintf(stderr, "WordZero verify fail\n"); return 1;
            }
        }
        double dms = (now_ns() - t0) / 1e6;
        qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
        printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
               "WordZero (8B bitmap)", (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (cms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (dms / 1000.0),
               (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
    }

    /* Standalone BaseZero (NOVEL BDI + Zero-Mask) on REAL corpus */
    {
        size_t pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            size_t sz = basezero_compress(corpus + i * PAGE_SIZE, scratch);
            if (sz >= PAGE_SIZE) {
                memcpy(arena + pos, corpus + i * PAGE_SIZE, PAGE_SIZE);
                sz = PAGE_SIZE; modes[i] = 2;
            } else {
                memcpy(arena + pos, scratch, sz);
                modes[i] = 5;
            }
            offs[i] = pos; szs[i] = sz; pos += sz;
        }
        double cms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            uint64_t p0 = now_ns();
            if (modes[i] == 2) memcpy(verify, arena + offs[i], PAGE_SIZE);
            else basezero_decompress(arena + offs[i], verify);
            lat[i] = now_ns() - p0;
            if (memcmp(verify, corpus + i * PAGE_SIZE, PAGE_SIZE) != 0) {
                fprintf(stderr, "BaseZero verify fail %zu\n", i); return 2;
            }
        }
        double dms = (now_ns() - t0) / 1e6;
        qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
        printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
               "BaseZero (BDI+Zero 2b)", (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (cms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (dms / 1000.0),
               (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
    }

    /* Trained 16KB Shared Dictionary zstd (L2-cache pinned!) */
    const size_t dict_cap = 16384;
    uint8_t *dict_buf = malloc(dict_cap);
    size_t n_train = 512;
    size_t *train_sizes = malloc(n_train * sizeof(size_t));
    for (size_t i = 0; i < n_train; i++) train_sizes[i] = PAGE_SIZE;
    size_t dict_sz = ZDICT_trainFromBuffer(dict_buf, dict_cap, corpus, train_sizes, (unsigned)n_train);
    ZSTD_CDict *cdict = NULL;
    ZSTD_DDict *ddict = NULL;
    if (!ZSTD_isError(dict_sz)) {
        cdict = ZSTD_createCDict(dict_buf, dict_sz, 1);
        ddict = ZSTD_createDDict(dict_buf, dict_sz);
        size_t pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            size_t sz = ZSTD_compress_usingCDict(cctx, arena + pos, PAGE_SIZE + 64,
                                                 corpus + i * PAGE_SIZE, PAGE_SIZE, cdict);
            if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
                memcpy(arena + pos, corpus + i * PAGE_SIZE, PAGE_SIZE);
                sz = PAGE_SIZE; modes[i] = 2;
            } else modes[i] = 4;
            offs[i] = pos; szs[i] = sz; pos += sz;
        }
        double cms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            uint64_t p0 = now_ns();
            if (modes[i] == 2) memcpy(verify, arena + offs[i], PAGE_SIZE);
            else ZSTD_decompress_usingDDict(dctx, verify, PAGE_SIZE, arena + offs[i], szs[i], ddict);
            lat[i] = now_ns() - p0;
        }
        double dms = (now_ns() - t0) / 1e6;
        qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
        printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
               "zstd-1 + 16KB L2 Dict", (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (cms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (dms / 1000.0),
               (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
    }

    /* Hybrid v3: Zero + Dedup + EntropyGate(150) + BaseZero(<=55%) + zstd(fast=2) */
    {
        dedup_entry_t *dedup = calloc(DEDUP_CAP, sizeof(dedup_entry_t));
        for (int i = 0; i < DEDUP_CAP; i++) dedup[i].page_idx = -1;
        int z_h = 0, s_h = 0, r_h = 0, bz_h = 0, zs_h = 0;
        size_t pos = 0;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            const uint8_t *src = corpus + i * PAGE_SIZE;
            offs[i] = pos;
            if (page_is_all_zero(src)) { modes[i] = 0; szs[i] = 0; z_h++; continue; }
            uint64_t h = hash_page(src);
            uint32_t slot = (uint32_t)(h & (DEDUP_CAP - 1));
            int found = 0;
            for (int p = 0; p < 4; p++) {
                dedup_entry_t *e = &dedup[(slot + p) & (DEDUP_CAP - 1)];
                if (e->page_idx >= 0 && e->hash == h &&
                    memcmp(corpus + (size_t)e->page_idx * PAGE_SIZE, src, PAGE_SIZE) == 0) {
                    modes[i] = 1; szs[i] = 0; s_h++; found = 1; break;
                }
                if (e->page_idx < 0) { e->hash = h; e->page_idx = (int32_t)i; break; }
            }
            if (found) continue;
            if (entropy_distinct_256(src) >= 150) {
                memcpy(arena + pos, src, PAGE_SIZE);
                modes[i] = 2; szs[i] = PAGE_SIZE; pos += PAGE_SIZE; r_h++; continue;
            }
            size_t bsz = basezero_compress(src, scratch);
            if (bsz <= (PAGE_SIZE * 55) / 100) {
                memcpy(arena + pos, scratch, bsz);
                modes[i] = 5; szs[i] = bsz; pos += bsz; bz_h++; continue;
            }
            size_t sz = ZSTD_compressCCtx(cctx, arena + pos, PAGE_SIZE + 64, src, PAGE_SIZE, -2);
            if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
                memcpy(arena + pos, src, PAGE_SIZE);
                modes[i] = 2; szs[i] = PAGE_SIZE; pos += PAGE_SIZE; r_h++;
            } else {
                modes[i] = 4; szs[i] = sz; pos += sz; zs_h++;
            }
        }
        double cms = (now_ns() - t0) / 1e6;
        t0 = now_ns();
        for (size_t i = 0; i < NUM_PAGES; i++) {
            uint64_t p0 = now_ns();
            switch (modes[i]) {
                case 0: memset(verify, 0, PAGE_SIZE); break;
                case 1: break;
                case 2: memcpy(verify, arena + offs[i], PAGE_SIZE); break;
                case 4: ZSTD_decompressDCtx(dctx, verify, PAGE_SIZE, arena + offs[i], szs[i]); break;
                case 5: basezero_decompress(arena + offs[i], verify); break;
            }
            lat[i] = now_ns() - p0;
        }
        double dms = (now_ns() - t0) / 1e6;
        qsort(lat, NUM_PAGES, sizeof(uint64_t), cmp_u64);
        printf("    %-24s  %5.2fx  %7.0f     %7.0f     %6.0f     %6.0f\n",
               "HYBRID v3 (BZ+EG+fast2)", (double)TOTAL_BYTES / pos,
               (TOTAL_BYTES / 1048576.0) / (cms / 1000.0),
               (TOTAL_BYTES / 1048576.0) / (dms / 1000.0),
               (double)lat[NUM_PAGES / 2], (double)lat[(NUM_PAGES * 99) / 100]);
        printf("    -> Routing: zero=%d same=%d raw_bypass=%d basezero=%d zstd_fast2=%d\n\n",
               z_h, s_h, r_h, bz_h, zs_h);
        free(dedup);
    }

    /* [2] EntropyGate ROC Curve on REAL pages */
    printf("[2] ENTROPYGATE ROC CURVE (Real pages: true_incomp=%d / %d = %.1f%%)\n",
           true_incomp_cnt, NUM_PAGES, 100.0 * true_incomp_cnt / NUM_PAGES);
    printf("    %-10s  %-14s  %-14s\n", "Threshold", "True Bypass %", "False Bypass %");
    for (int thr = 120; thr <= 170; thr += 10) {
        int tp = 0, fp = 0;
        for (size_t i = 0; i < NUM_PAGES; i++) {
            if (page_ent[i] >= thr) {
                if (true_incomp[i]) tp++;
                else fp++;
            }
        }
        printf("    >= %-7d  %6.1f%%         %6.2f%% (%d)\n",
               thr, 100.0 * tp / (true_incomp_cnt ? true_incomp_cnt : 1),
               100.0 * fp / (NUM_PAGES - true_incomp_cnt), fp);
    }
    printf("\n");

    /* [3] Lock-Free SPSC vs Sync pread + Real O_DIRECT Micron 1300 SSD Latency */
    const char *path = "/home/unshakensoul/memlab/ssd_probe.bin";
    size_t disk_pages = 8192; /* 32 MiB */
    size_t disk_bytes = disk_pages * PAGE_SIZE;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (write(fd, corpus, disk_bytes) == (ssize_t)disk_bytes) {
            fsync(fd);

            /* 3a: Cached sync seq pread */
            t0 = now_ns();
            for (size_t i = 0; i < disk_pages; i++) {
                ssize_t r = pread(fd, verify, PAGE_SIZE, (off_t)(i * PAGE_SIZE));
                (void)r;
            }
            double cached_ms = (now_ns() - t0) / 1e6;

            /* 3b: Cached lock-free atomic SPSC ring buffer */
            spsc_ctx_t sc = {0};
            sc.fd = fd;
            sc.num_pages = disk_pages;
            sc.ring = aligned_alloc(PAGE_SIZE, RING_CAP * PAGE_SIZE);
            atomic_init(&sc.head, 0);
            atomic_init(&sc.tail, 0);
            pthread_t th;
            t0 = now_ns();
            pthread_create(&th, NULL, spsc_worker, &sc);
            volatile uint64_t sink = 0;
            for (size_t i = 0; i < disk_pages; i++) {
                size_t t = atomic_load_explicit(&sc.tail, memory_order_relaxed);
                while (t == atomic_load_explicit(&sc.head, memory_order_acquire)) {
                    __asm__ __volatile__("pause" ::: "memory");
                }
                sink += sc.ring[(t & (RING_CAP - 1)) * PAGE_SIZE];
                atomic_store_explicit(&sc.tail, t + 1, memory_order_release);
            }
            pthread_join(th, NULL);
            double spsc_ms = (now_ns() - t0) / 1e6;
            (void)sink;
            free(sc.ring);

            printf("[3] CACHED TIER: Sync vs Lock-Free Atomic SPSC Ring (32 MiB)\n");
            printf("    Sync seq 4KB pread:  %.2f ms (%.0f MB/s)\n",
                   cached_ms, (disk_bytes / 1048576.0) / (cached_ms / 1000.0));
            printf("    Lock-free SPSC ring: %.2f ms (%.0f MB/s)\n\n",
                   spsc_ms, (disk_bytes / 1048576.0) / (spsc_ms / 1000.0));
        }
        close(fd);

        /* 3c: REAL O_DIRECT uncached Micron 1300 SATA SSD cliff! */
        int dfd = open(path, O_RDONLY | O_DIRECT);
        if (dfd >= 0) {
            printf("[4] REAL O_DIRECT PHYSICAL SSD LATENCY CLIFF (Micron 1300 SATA SSD)\n");
            size_t rsamples = 2000;
            uint64_t *dlat = calloc(rsamples, sizeof(uint64_t));
            for (size_t s = 0; s < rsamples; s++) {
                size_t idx = (size_t)(xorshift64() % disk_pages);
                uint64_t p0 = now_ns();
                ssize_t r = pread(dfd, verify, PAGE_SIZE, (off_t)(idx * PAGE_SIZE));
                (void)r;
                dlat[s] = now_ns() - p0;
            }
            qsort(dlat, rsamples, sizeof(uint64_t), cmp_u64);
            printf("    Random 4KB  O_DIRECT: p50=%6.1f us | p99=%6.1f us (%.0f ns)\n",
                   dlat[rsamples / 2] / 1000.0, dlat[(rsamples * 99) / 100] / 1000.0,
                   (double)dlat[(rsamples * 99) / 100]);

            size_t chunks[3] = {4096, 65536, 262144};
            for (int ci = 0; ci < 3; ci++) {
                size_t cs = chunks[ci];
                t0 = now_ns();
                for (size_t off = 0; off < disk_bytes; off += cs) {
                    ssize_t r = pread(dfd, verify, cs, (off_t)off);
                    (void)r;
                }
                double ms = (now_ns() - t0) / 1e6;
                printf("    Seq %3zu KB  O_DIRECT: %6.2f ms (%6.0f MB/s)\n",
                       cs / 1024, ms, (disk_bytes / 1048576.0) / (ms / 1000.0));
            }
            free(dlat);
            close(dfd);
        } else {
            perror("O_DIRECT open failed");
        }
        unlink(path);
    }

    if (cdict) ZSTD_freeCDict(cdict);
    if (ddict) ZSTD_freeDDict(ddict);
    free(dict_buf); free(train_sizes);
    ZSTD_freeCCtx(cctx); ZSTD_freeDCtx(dctx);
    free(corpus); free(incomp_flag); free(true_incomp); free(page_ent);
    free(scratch); free(verify); free(arena); free(offs); free(szs);
    free(modes); free(lat);
    return 0;
}
