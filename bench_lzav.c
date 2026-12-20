#define _GNU_SOURCE
#include "lzav.h"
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
#define SUPER_SIZE 16384

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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

static void bench_lzav(const char *label, const uint8_t *buf, size_t bytes, size_t blk) {
    size_t nblk = bytes / blk;
    size_t bound = (size_t)lzav_compress_bound((int)blk);
    uint8_t *arena = malloc(nblk * (bound + 64));
    size_t *offs = calloc(nblk, sizeof(size_t));
    size_t *szs  = calloc(nblk, sizeof(size_t));
    uint8_t *raw = calloc(nblk, 1);
    uint8_t *out = aligned_alloc(PAGE_SIZE, blk);

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        int csz = lzav_compress_default(buf + i * blk, arena + pos, (int)blk, (int)bound);
        if (csz <= 0 || (size_t)csz >= blk) {
            memcpy(arena + pos, buf + i * blk, blk);
            csz = (int)blk; raw[i] = 1;
        }
        offs[i] = pos; szs[i] = (size_t)csz; pos += (size_t)csz;
    }
    double c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        if (raw[i]) memcpy(out, arena + offs[i], blk);
        else {
            int dr = lzav_decompress(arena + offs[i], out, (int)szs[i], (int)blk);
            assert(dr == (int)blk);
        }
    }
    double d_ms = (now_ns() - t0) / 1e6;

    for (size_t i = 0; i < nblk; i++) {
        if (raw[i]) memcpy(out, arena + offs[i], blk);
        else {
            int dr = lzav_decompress(arena + offs[i], out, (int)szs[i], (int)blk);
            assert(dr == (int)blk);
        }
        assert(memcmp(out, buf + i * blk, blk) == 0);
    }

    printf("%-22s | %5.2fx | Comp %4.0f MB/s | Dec %4.0f MB/s\n",
           label, (double)bytes / pos,
           (bytes / 1048576.0) / (c_ms / 1000.0),
           (bytes / 1048576.0) / (d_ms / 1000.0));
    free(out); free(raw); free(szs); free(offs); free(arena);
}

static void bench_zstd(const char *label, const uint8_t *buf, size_t bytes, size_t blk, int level) {
    size_t nblk = bytes / blk;
    ZSTD_CCtx *cc = ZSTD_createCCtx();
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, blk <= 4096 ? 12 : 14);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);

    uint8_t *arena = malloc(bytes + nblk * 128);
    size_t *offs = calloc(nblk, sizeof(size_t));
    size_t *szs  = calloc(nblk, sizeof(size_t));
    uint8_t *raw = calloc(nblk, 1);
    uint8_t *out = aligned_alloc(PAGE_SIZE, blk);

    size_t pos = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        size_t csz = ZSTD_compress2(cc, arena + pos, blk + 64, buf + i * blk, blk);
        if (ZSTD_isError(csz) || csz >= blk) {
            memcpy(arena + pos, buf + i * blk, blk);
            csz = blk; raw[i] = 1;
        }
        offs[i] = pos; szs[i] = csz; pos += csz;
    }
    double c_ms = (now_ns() - t0) / 1e6;

    t0 = now_ns();
    for (size_t i = 0; i < nblk; i++) {
        if (raw[i]) memcpy(out, arena + offs[i], blk);
        else {
            size_t dr = ZSTD_decompressDCtx(dc, out, blk, arena + offs[i], szs[i]);
            assert(!ZSTD_isError(dr) && dr == blk);
        }
    }
    double d_ms = (now_ns() - t0) / 1e6;

    printf("%-22s | %5.2fx | Comp %4.0f MB/s | Dec %4.0f MB/s\n",
           label, (double)bytes / pos,
           (bytes / 1048576.0) / (c_ms / 1000.0),
           (bytes / 1048576.0) / (d_ms / 1000.0));
    free(out); free(raw); free(szs); free(offs); free(arena);
    ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/home/unshakensoul/memlab/corpus/large";
    uint8_t *buf = NULL;
    size_t bytes = load_corpus_concat(dir, &buf);
    if (bytes == 0) return 1;
    printf("=== LZAV 7.2 vs ZSTD SHOOTOUT: %s (%.2f MiB, full verify) ===\n", dir, bytes / 1048576.0);
    bench_lzav("4KB  LZAV 7.2",   buf, bytes, 4096);
    bench_zstd("4KB  zstd -2",    buf, bytes, 4096, -2);
    bench_zstd("4KB  zstd  1",    buf, bytes, 4096,  1);
    bench_lzav("16KB LZAV 7.2",   buf, bytes, 16384);
    bench_zstd("16KB zstd -2",    buf, bytes, 16384, -2);
    bench_zstd("16KB zstd  1",    buf, bytes, 16384,  1);
    printf("\n");
    free(buf);
    return 0;
}
