#define _GNU_SOURCE
#include "hybmem.h"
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
#include <zlib.h>
#include <zstd.h>

#define PAGE_SIZE 4096

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
    char name[64];
    uint8_t *buf;
    size_t pages;
    size_t bytes;
} sfile_t;

static int cmp_sfile(const void *a, const void *b) {
    return strcmp(((const sfile_t *)a)->name, ((const sfile_t *)b)->name);
}

static size_t load_file(const char *path, uint8_t **out) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    size_t sz = (size_t)st.st_size & ~(size_t)(PAGE_SIZE - 1);
    if (sz == 0) return 0;
    uint8_t *b = aligned_alloc(PAGE_SIZE, sz);
    if (!b) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { free(b); return 0; }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, b + got, sz - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    *out = b;
    return got;
}

typedef struct {
    double ratio;
    double c_mbs;
    double d_mbs;
    size_t in_bytes;
    size_t out_bytes;
    double c_ms;
    double d_ms;
} res_t;

static res_t run_zstd_file(const sfile_t *sf, int level, ZSTD_CCtx *cc, ZSTD_DCtx *dc,
                           uint8_t *arena, size_t *offs, size_t *szs, uint8_t *raw, uint8_t *chk) {
    res_t r = {0};
    size_t pos = 0;
    uint64_t t0 = now_ns();
    /* Match HYBMEM stripped frame header flags for strict apples-to-apples! */
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, 12);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);
    for (size_t i = 0; i < sf->pages; i++) {
        size_t sz = ZSTD_compress2(cc, arena + pos, PAGE_SIZE + 64,
                                   sf->buf + i * PAGE_SIZE, PAGE_SIZE);
        if (ZSTD_isError(sz) || sz >= PAGE_SIZE) {
            memcpy(arena + pos, sf->buf + i * PAGE_SIZE, PAGE_SIZE);
            sz = PAGE_SIZE; raw[i] = 1;
        } else {
            raw[i] = 0;
        }
        offs[i] = pos; szs[i] = sz; pos += sz;
    }
    r.c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < sf->pages; i++) {
        if (raw[i]) memcpy(chk, arena + offs[i], PAGE_SIZE);
        else {
            size_t dr = ZSTD_decompressDCtx(dc, chk, PAGE_SIZE, arena + offs[i], szs[i]);
            assert(!ZSTD_isError(dr) && dr == PAGE_SIZE);
        }
    }
    r.d_ms = (now_ns() - t0) / 1e6;
    r.in_bytes = sf->bytes;
    r.out_bytes = pos;
    r.ratio = (double)sf->bytes / pos;
    r.c_mbs = (sf->bytes / 1048576.0) / (r.c_ms / 1000.0);
    r.d_mbs = (sf->bytes / 1048576.0) / (r.d_ms / 1000.0);
    return r;
}

static res_t run_zlib_file(const sfile_t *sf, uint8_t *arena, size_t *offs, size_t *szs,
                           uint8_t *raw, uint8_t *chk) {
    res_t r = {0};
    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < sf->pages; i++) {
        uLongf dlen = PAGE_SIZE + 64;
        int rc = compress2(arena + pos, &dlen, sf->buf + i * PAGE_SIZE, PAGE_SIZE, 1);
        if (rc != Z_OK || dlen >= PAGE_SIZE) {
            memcpy(arena + pos, sf->buf + i * PAGE_SIZE, PAGE_SIZE);
            dlen = PAGE_SIZE; raw[i] = 1;
        } else {
            raw[i] = 0;
        }
        offs[i] = pos; szs[i] = dlen; pos += dlen;
    }
    r.c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < sf->pages; i++) {
        if (raw[i]) memcpy(chk, arena + offs[i], PAGE_SIZE);
        else {
            uLongf rlen = PAGE_SIZE;
            int rc = uncompress(chk, &rlen, arena + offs[i], szs[i]);
            assert(rc == Z_OK && rlen == PAGE_SIZE);
        }
    }
    r.d_ms = (now_ns() - t0) / 1e6;
    r.in_bytes = sf->bytes;
    r.out_bytes = pos;
    r.ratio = (double)sf->bytes / pos;
    r.c_mbs = (sf->bytes / 1048576.0) / (r.c_ms / 1000.0);
    r.d_mbs = (sf->bytes / 1048576.0) / (r.d_ms / 1000.0);
    return r;
}

static res_t run_hybmem_file(const sfile_t *sf, uint8_t *chk) {
    res_t r = {0};
    hybmem_pool_t *pool = hybmem_create(sf->pages);
    assert(pool != NULL);
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < sf->pages; i++) {
        assert(hybmem_put_page(pool, i, sf->buf + i * PAGE_SIZE) == 0);
    }
    r.c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < sf->pages; i++) {
        assert(hybmem_get_page(pool, i, chk) == 0);
    }
    r.d_ms = (now_ns() - t0) / 1e6;

    /* Verify EVERY page byte-for-byte outside timed loop (matches baselines!) */
    for (size_t i = 0; i < sf->pages; i++) {
        assert(hybmem_get_page(pool, i, chk) == 0);
        assert(memcmp(chk, sf->buf + i * PAGE_SIZE, PAGE_SIZE) == 0);
    }

    hybmem_stats_t st;
    hybmem_get_stats(pool, &st);
    r.in_bytes = sf->bytes;
    r.out_bytes = st.stored_bytes;
    r.ratio = st.effective_ratio;
    r.c_mbs = (sf->bytes / 1048576.0) / (r.c_ms / 1000.0);
    r.d_mbs = (sf->bytes / 1048576.0) / (r.d_ms / 1000.0);
    hybmem_destroy(pool);
    return r;
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/home/unshakensoul/memlab/corpus/silesia";
    DIR *dp = opendir(dir);
    if (!dp) { perror(dir); return 1; }

    sfile_t files[32];
    int nf = 0;
    size_t max_bytes = 0, max_pages = 0;
    struct dirent *de;
    while ((de = readdir(dp)) && nf < 32) {
        if (de->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        uint8_t *buf = NULL;
        size_t n = load_file(path, &buf);
        if (n == 0) continue;
        snprintf(files[nf].name, sizeof(files[nf].name), "%.63s", de->d_name);
        files[nf].buf = buf;
        files[nf].bytes = n;
        files[nf].pages = n / PAGE_SIZE;
        if (n > max_bytes) max_bytes = n;
        if (files[nf].pages > max_pages) max_pages = files[nf].pages;
        nf++;
    }
    closedir(dp);
    qsort(files, nf, sizeof(sfile_t), cmp_sfile);

    uint8_t *arena = malloc(max_bytes + max_pages * 128);
    size_t *offs = calloc(max_pages, sizeof(size_t));
    size_t *szs = calloc(max_pages, sizeof(size_t));
    uint8_t *raw = calloc(max_pages, 1);
    uint8_t *chk = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    ZSTD_CCtx *cc = ZSTD_createCCtx();
    ZSTD_DCtx *dc = ZSTD_createDCtx();

    size_t tot_in = 0;
    size_t z1_out = 0, zf2_out = 0, zl_out = 0, hyb_out = 0;
    double z1_c = 0, z1_d = 0, zf2_c = 0, zf2_d = 0, zl_c = 0, zl_d = 0, hyb_c = 0, hyb_d = 0;

    printf("=== SILESIA COMPRESSION CORPUS BENCHMARK (4 KB Page-by-Page, zram-style) ===\n");
    printf("Files: %d | Engine comparison: HYBMEM vs zstd(fast=2) vs zstd-1 vs zlib-1\n\n", nf);
    printf("%-10s %6s | %-15s | %-15s | %-15s | %-15s\n",
           "File", "MiB", "HYBMEM (MB/s)", "zstd-f2 (MB/s)", "zstd-1 (MB/s)", "zlib-1 (MB/s)");
    printf("-----------+--------+-----------------+-----------------+-----------------+----------------\n");

    for (int i = 0; i < nf; i++) {
        res_t rh  = run_hybmem_file(&files[i], chk);
        res_t rf2 = run_zstd_file(&files[i], -2, cc, dc, arena, offs, szs, raw, chk);
        res_t rz1 = run_zstd_file(&files[i], 1, cc, dc, arena, offs, szs, raw, chk);
        res_t rzl = run_zlib_file(&files[i], arena, offs, szs, raw, chk);

        printf("%-10s %6.1f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f\n",
               files[i].name, files[i].bytes / 1048576.0,
               rh.ratio,  rh.c_mbs,  rh.d_mbs,
               rf2.ratio, rf2.c_mbs, rf2.d_mbs,
               rz1.ratio, rz1.c_mbs, rz1.d_mbs,
               rzl.ratio, rzl.c_mbs, rzl.d_mbs);

        tot_in  += files[i].bytes;
        hyb_out += rh.out_bytes;  hyb_c += rh.c_ms;  hyb_d += rh.d_ms;
        zf2_out += rf2.out_bytes; zf2_c += rf2.c_ms; zf2_d += rf2.d_ms;
        z1_out  += rz1.out_bytes; z1_c  += rz1.c_ms; z1_d  += rz1.d_ms;
        zl_out  += rzl.out_bytes; zl_c  += rzl.c_ms; zl_d  += rzl.d_ms;
    }

    printf("-----------+--------+-----------------+-----------------+-----------------+----------------\n");
    printf("%-10s %6.1f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f | %4.2fx %4.0f/%-4.0f\n",
           "TOTAL", tot_in / 1048576.0,
           (double)tot_in / hyb_out, (tot_in / 1048576.0) / (hyb_c / 1000.0), (tot_in / 1048576.0) / (hyb_d / 1000.0),
           (double)tot_in / zf2_out, (tot_in / 1048576.0) / (zf2_c / 1000.0), (tot_in / 1048576.0) / (zf2_d / 1000.0),
           (double)tot_in / z1_out,  (tot_in / 1048576.0) / (z1_c / 1000.0),  (tot_in / 1048576.0) / (z1_d / 1000.0),
           (double)tot_in / zl_out,  (tot_in / 1048576.0) / (zl_c / 1000.0),  (tot_in / 1048576.0) / (zl_d / 1000.0));
    printf("\n(Format per cell: <ratio>x <compress MB/s>/<decompress MB/s>)\n");

    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
    free(chk); free(raw); free(szs); free(offs); free(arena);
    for (int i = 0; i < nf; i++) free(files[i].buf);
    return 0;
}
