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

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static inline uint64_t xrand64(void) {
    uint64_t x = rng_state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_state = x;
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

static void bench_config(const char *label, const uint8_t *buf, size_t bytes,
                         size_t block_sz, int level, int use_eg) {
    size_t nblk = bytes / block_sz;
    size_t npages = bytes / PAGE_SIZE;
    int wlog = (block_sz <= 4096) ? 12 : 14;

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
    uint8_t *mode = calloc(nblk, 1); /* 0=zero, 1=raw, 2=zstd */
    uint8_t *cache = aligned_alloc(PAGE_SIZE, block_sz);
    uint8_t *out4k = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    size_t cache_blk = (size_t)-1;

    /* Warmup pass (first 64 blocks) */
    for (size_t i = 0; i < nblk && i < 64; i++) {
        ZSTD_compress2(cc, cache, block_sz, buf + i * block_sz, block_sz);
    }

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        const uint8_t *src = buf + i * block_sz;
        offs[i] = pos;
        if (use_eg && is_all_zero(src, block_sz)) {
            mode[i] = 0; szs[i] = 0;
            continue;
        }
        if (use_eg && entropy_distinct_256(src, block_sz) >= 155) {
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

    /* Sequential 4KB get_page scan using 1-slot decoded block cache */
    cache_blk = (size_t)-1;
    t0 = now_ns();
    for (size_t p = 0; p < npages; p++) {
        size_t b = (p * PAGE_SIZE) / block_sz;
        size_t sub = (p * PAGE_SIZE) % block_sz;
        if (b != cache_blk) {
            if (mode[b] == 0) memset(cache, 0, block_sz);
            else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
            else {
                size_t r = ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
                assert(!ZSTD_isError(r) && r == block_sz);
            }
            cache_blk = b;
        }
        memcpy(out4k, cache + sub, PAGE_SIZE);
    }
    double d_ms = (now_ns() - t0) / 1e6;

    /* Verify every single 4KB page byte-for-byte */
    for (size_t b = 0; b < nblk; b++) {
        if (mode[b] == 0) memset(cache, 0, block_sz);
        else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
        else {
            size_t r = ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
            assert(!ZSTD_isError(r) && r == block_sz);
        }
        assert(memcmp(cache, buf + b * block_sz, block_sz) == 0);
    }

    /* Random single-page 4KB GET latency (worst case: cache miss every time!) */
    size_t rsamples = (npages < 2000) ? npages : 2000;
    uint64_t *rlat = calloc(rsamples, sizeof(uint64_t));
    for (size_t s = 0; s < rsamples; s++) {
        size_t p = (size_t)(xrand64() % npages);
        size_t b = (p * PAGE_SIZE) / block_sz;
        size_t sub = (p * PAGE_SIZE) % block_sz;
        uint64_t pt0 = now_ns();
        if (mode[b] == 0) memset(cache, 0, block_sz);
        else if (mode[b] == 1) memcpy(cache, arena + offs[b], block_sz);
        else ZSTD_decompressDCtx(dc, cache, block_sz, arena + offs[b], szs[b]);
        memcpy(out4k, cache + sub, PAGE_SIZE);
        rlat[s] = now_ns() - pt0;
    }
    qsort(rlat, rsamples, sizeof(uint64_t), cmp_u64);

    /* Honest metadata: 17 bytes per block (offs 8B + szs 8B + mode 1B) */
    size_t meta = nblk * 17;
    double payload_ratio = (double)bytes / pos;
    double honest_ratio  = (double)bytes / (pos + meta);
    double c_mbs = (bytes / 1048576.0) / (c_ms / 1000.0);
    double d_mbs = (bytes / 1048576.0) / (d_ms / 1000.0);

    printf("%-28s | %5.2fx (%5.2fx) | %4.0f MB/s | %4.0f MB/s | p50=%5.1fus p99=%5.1fus\n",
           label, payload_ratio, honest_ratio, c_mbs, d_mbs,
           rlat[rsamples / 2] / 1000.0, rlat[(rsamples * 99) / 100] / 1000.0);

    free(rlat); free(out4k); free(cache); free(mode); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/home/unshakensoul/memlab/corpus/large";
    uint8_t *buf = NULL;
    size_t bytes = load_corpus_concat(dir, &buf);
    if (bytes == 0) { fprintf(stderr, "No corpus files in %s\n", dir); return 1; }

    printf("=== v1.0 SUPERPAGE BENCHMARK: %s (%.2f MiB, stripped ZSTD headers, full verify) ===\n",
           dir, bytes / 1048576.0);
    printf("%-28s | %-15s | %-9s | %-9s | %s\n",
           "Configuration", "Payload (Total)", "Comp MB/s", "SeqDec", "Rand 4KB GET");
    printf("-----------------------------+-----------------+-----------+-----------+-------------------------\n");
    bench_config("4KB  zstd -2 (baseline)",    buf, bytes, 4096,  -2, 0);
    bench_config("4KB  zstd -1 (baseline)",    buf, bytes, 4096,  -1, 0);
    bench_config("4KB  zstd  1 (baseline)",    buf, bytes, 4096,   1, 0);
    bench_config("16KB Superpage zstd -2",     buf, bytes, 16384, -2, 0);
    bench_config("16KB Superpage zstd -1",     buf, bytes, 16384, -1, 0);
    bench_config("16KB Superpage HYBMEM (EG)", buf, bytes, 16384, -2, 1);
    bench_config("16KB Superpage zstd  1",     buf, bytes, 16384,  1, 0);
    printf("\n");
    free(buf);
    return 0;
}
