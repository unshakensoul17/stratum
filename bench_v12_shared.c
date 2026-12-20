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
#include <zdict.h>
#include <zstd.h>

#define PAGE_SIZE 4096
#define SUPER_PAGES 4
#define SUPER_SIZE (PAGE_SIZE * SUPER_PAGES)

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

static void bench_4k_mode(const char *label, const uint8_t *buf, size_t bytes,
                          int level, const ZSTD_CDict *cd, const ZSTD_DDict *dd,
                          size_t dict_bytes, const size_t *cold_seq, size_t n_reads) {
    size_t npages = bytes / PAGE_SIZE;
    ZSTD_CCtx *cc = ZSTD_createCCtx();
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, 12);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);

    uint8_t *arena = malloc(bytes + npages * 128);
    size_t *offs = calloc(npages, sizeof(size_t));
    size_t *szs  = calloc(npages, sizeof(size_t));
    uint8_t *is_raw = calloc(npages, 1);
    uint8_t *out = aligned_alloc(PAGE_SIZE, PAGE_SIZE);

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < npages; i++) {
        size_t csz;
        if (cd) {
            csz = ZSTD_compress_usingCDict(cc, arena + pos, PAGE_SIZE + 64,
                                           buf + i * PAGE_SIZE, PAGE_SIZE, cd);
        } else {
            csz = ZSTD_compress2(cc, arena + pos, PAGE_SIZE + 64,
                                 buf + i * PAGE_SIZE, PAGE_SIZE);
        }
        if (ZSTD_isError(csz) || csz >= PAGE_SIZE) {
            memcpy(arena + pos, buf + i * PAGE_SIZE, PAGE_SIZE);
            csz = PAGE_SIZE; is_raw[i] = 1;
        }
        offs[i] = pos; szs[i] = csz; pos += csz;
    }
    double c_ms = (now_ns() - t0) / 1e6;

    /* Full byte-for-byte verify */
    for (size_t i = 0; i < npages; i++) {
        if (is_raw[i]) memcpy(out, arena + offs[i], PAGE_SIZE);
        else {
            size_t r = dd ? ZSTD_decompress_usingDDict(dc, out, PAGE_SIZE, arena + offs[i], szs[i], dd)
                          : ZSTD_decompressDCtx(dc, out, PAGE_SIZE, arena + offs[i], szs[i]);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        }
        assert(memcmp(out, buf + i * PAGE_SIZE, PAGE_SIZE) == 0);
    }

    /* Cold uniform-random 4KB GET */
    uint64_t *rlat = calloc(n_reads, sizeof(uint64_t));
    for (size_t s = 0; s < n_reads; s++) {
        size_t p = cold_seq[s];
        uint64_t pt0 = now_ns();
        if (is_raw[p]) memcpy(out, arena + offs[p], PAGE_SIZE);
        else {
            size_t r = dd ? ZSTD_decompress_usingDDict(dc, out, PAGE_SIZE, arena + offs[p], szs[p], dd)
                          : ZSTD_decompressDCtx(dc, out, PAGE_SIZE, arena + offs[p], szs[p]);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        }
        rlat[s] = now_ns() - pt0;
    }
    qsort(rlat, n_reads, sizeof(uint64_t), cmp_u64);

    size_t meta = npages * 17 + dict_bytes; /* honestly charge dict bytes too! */
    printf("%-30s | %5.2fx (%5.2fx) | %4.0f MB/s | p50=%5.1fus p99=%5.1fus\n",
           label, (double)bytes / pos, (double)bytes / (pos + meta),
           (bytes / 1048576.0) / (c_ms / 1000.0),
           rlat[n_reads / 2] / 1000.0, rlat[(n_reads * 99) / 100] / 1000.0);

    free(rlat); free(out); free(is_raw); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
}

/* Zero-training ACEAPEX-lite: inside each 16KB superpage,
 * page 0 = standalone 4KB anchor, pages 1..3 = independent 4KB frames using page 0 via refPrefix!
 * Max cold random-read decode cost is at most 2 pages (vs 4 pages for monolithic 16KB). */
static void bench_refprefix_16k(const char *label, const uint8_t *buf, size_t bytes,
                                int level, const size_t *cold_seq, size_t n_reads) {
    size_t npages = bytes / PAGE_SIZE;
    ZSTD_CCtx *cc = ZSTD_createCCtx();
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, 13);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);

    uint8_t *arena = malloc(bytes + npages * 128);
    size_t *offs = calloc(npages, sizeof(size_t));
    size_t *szs  = calloc(npages, sizeof(size_t));
    uint8_t *is_raw = calloc(npages, 1);
    uint8_t *pref = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    uint8_t *out  = aligned_alloc(PAGE_SIZE, PAGE_SIZE);

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < npages; i++) {
        size_t sub = i % SUPER_PAGES;
        size_t csz;
        if (sub == 0) {
            ZSTD_CCtx_refPrefix(cc, NULL, 0);
        } else {
            size_t anchor = i - sub;
            ZSTD_CCtx_refPrefix(cc, buf + anchor * PAGE_SIZE, PAGE_SIZE);
        }
        csz = ZSTD_compress2(cc, arena + pos, PAGE_SIZE + 64,
                             buf + i * PAGE_SIZE, PAGE_SIZE);
        if (ZSTD_isError(csz) || csz >= PAGE_SIZE) {
            memcpy(arena + pos, buf + i * PAGE_SIZE, PAGE_SIZE);
            csz = PAGE_SIZE; is_raw[i] = 1;
        }
        offs[i] = pos; szs[i] = csz; pos += csz;
    }
    double c_ms = (now_ns() - t0) / 1e6;

    /* Full byte-for-byte verify */
    for (size_t i = 0; i < npages; i++) {
        size_t sub = i % SUPER_PAGES;
        if (is_raw[i]) {
            memcpy(out, arena + offs[i], PAGE_SIZE);
        } else if (sub == 0) {
            size_t r = ZSTD_decompressDCtx(dc, out, PAGE_SIZE, arena + offs[i], szs[i]);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        } else {
            size_t a = i - sub;
            if (is_raw[a]) memcpy(pref, arena + offs[a], PAGE_SIZE);
            else {
                size_t r = ZSTD_decompressDCtx(dc, pref, PAGE_SIZE, arena + offs[a], szs[a]);
                assert(!ZSTD_isError(r) && r == PAGE_SIZE);
            }
            size_t r = ZSTD_decompress_usingDict(dc, out, PAGE_SIZE, arena + offs[i], szs[i],
                                                 pref, PAGE_SIZE);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        }
        assert(memcmp(out, buf + i * PAGE_SIZE, PAGE_SIZE) == 0);
    }

    /* Cold uniform-random 4KB GET (max 2-page decode!) */
    uint64_t *rlat = calloc(n_reads, sizeof(uint64_t));
    for (size_t s = 0; s < n_reads; s++) {
        size_t p = cold_seq[s];
        size_t sub = p % SUPER_PAGES;
        uint64_t pt0 = now_ns();
        if (is_raw[p]) {
            memcpy(out, arena + offs[p], PAGE_SIZE);
        } else if (sub == 0) {
            size_t r = ZSTD_decompressDCtx(dc, out, PAGE_SIZE, arena + offs[p], szs[p]);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        } else {
            size_t a = p - sub;
            if (is_raw[a]) memcpy(pref, arena + offs[a], PAGE_SIZE);
            else {
                size_t r = ZSTD_decompressDCtx(dc, pref, PAGE_SIZE, arena + offs[a], szs[a]);
                assert(!ZSTD_isError(r) && r == PAGE_SIZE);
            }
            size_t r = ZSTD_decompress_usingDict(dc, out, PAGE_SIZE, arena + offs[p], szs[p],
                                                 pref, PAGE_SIZE);
            assert(!ZSTD_isError(r) && r == PAGE_SIZE);
        }
        rlat[s] = now_ns() - pt0;
    }
    qsort(rlat, n_reads, sizeof(uint64_t), cmp_u64);

    size_t meta = npages * 17;
    printf("%-30s | %5.2fx (%5.2fx) | %4.0f MB/s | p50=%5.1fus p99=%5.1fus\n",
           label, (double)bytes / pos, (double)bytes / (pos + meta),
           (bytes / 1048576.0) / (c_ms / 1000.0),
           rlat[n_reads / 2] / 1000.0, rlat[(n_reads * 99) / 100] / 1000.0);

    free(rlat); free(out); free(pref); free(is_raw); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/home/unshakensoul/memlab/corpus/large";
    uint8_t *buf = NULL;
    size_t bytes = load_corpus_concat(dir, &buf);
    if (bytes == 0) { fprintf(stderr, "No corpus files in %s\n", dir); return 1; }
    size_t npages = bytes / PAGE_SIZE;
    size_t n_reads = 8000;

    size_t *cold_seq = malloc(n_reads * sizeof(size_t));
    uint64_t rng = 0xfeedface12345678ULL;
    for (size_t i = 0; i < n_reads; i++) cold_seq[i] = (size_t)(xrand64(&rng) % npages);

    /* Train 16KB shared dictionary from evenly sampled pages (256 pages = 1 MiB sample) */
    size_t dict_cap = 16384;
    uint8_t *dict_buf = malloc(dict_cap);
    size_t n_train = (npages < 256) ? npages : 256;
    uint8_t *train_buf = malloc(n_train * PAGE_SIZE);
    size_t *train_sz = malloc(n_train * sizeof(size_t));
    for (size_t i = 0; i < n_train; i++) {
        size_t src_pg = (i * npages) / n_train;
        memcpy(train_buf + i * PAGE_SIZE, buf + src_pg * PAGE_SIZE, PAGE_SIZE);
        train_sz[i] = PAGE_SIZE;
    }
    size_t dsz = ZDICT_trainFromBuffer(dict_buf, dict_cap, train_buf, train_sz, (unsigned)n_train);
    ZSTD_CDict *cd_m2 = NULL, *cd_1 = NULL;
    ZSTD_DDict *dd = NULL;
    if (!ZSTD_isError(dsz)) {
        cd_m2 = ZSTD_createCDict(dict_buf, dsz, -2);
        cd_1  = ZSTD_createCDict(dict_buf, dsz,  1);
        dd    = ZSTD_createDDict(dict_buf, dsz);
    }

    printf("=== v1.2 SHARED-DICT & REFPREFIX (COLD RANDOM 4KB): %s (%.2f MiB, dict=%zuB) ===\n",
           dir, bytes / 1048576.0, ZSTD_isError(dsz) ? 0 : dsz);
    printf("%-30s | %-15s | %-9s | %s\n",
           "Configuration", "Payload (Total)", "Comp MB/s", "Cold Rand 4KB GET");
    printf("-------------------------------+-----------------+-----------+-------------------------\n");
    bench_4k_mode("4KB zstd -2 (baseline)",      buf, bytes, -2, NULL,  NULL, 0, cold_seq, n_reads);
    bench_4k_mode("4KB zstd  1 (baseline)",      buf, bytes,  1, NULL,  NULL, 0, cold_seq, n_reads);
    if (cd_m2) {
        bench_4k_mode("4KB zstd -2 + 16KB Dict", buf, bytes, -2, cd_m2, dd, dsz, cold_seq, n_reads);
        bench_4k_mode("4KB zstd  1 + 16KB Dict", buf, bytes,  1, cd_1,  dd, dsz, cold_seq, n_reads);
    }
    bench_refprefix_16k("16KB refPrefix zstd -2", buf, bytes, -2, cold_seq, n_reads);
    bench_refprefix_16k("16KB refPrefix zstd  1", buf, bytes,  1, cold_seq, n_reads);
    printf("\n");

    if (cd_m2) ZSTD_freeCDict(cd_m2);
    if (cd_1)  ZSTD_freeCDict(cd_1);
    if (dd)    ZSTD_freeDDict(dd);
    free(train_sz); free(train_buf); free(dict_buf);
    free(cold_seq); free(buf);
    return 0;
}
