#define _GNU_SOURCE
#include "hybmem.h"
#include "lzav.h"
#include "lz4.h"
#include <zstd.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum { PAGE = 4096, MAX_TRACES = 65536 };
enum codec { HYB, LZ4, LZAV, ZSTD1, ZSTDFAST };
struct block { unsigned char *data; size_t len; };
static ZSTD_CCtx *cc;
static ZSTD_DCtx *dc;
static _Alignas(64) unsigned char ht[65536];

static void check(int ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s (errno=%d)\n", why, errno); exit(1); }
}
static uint64_t ns(clockid_t clock) {
    struct timespec ts;
    check(clock_gettime(clock, &ts) == 0, "clock");
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static uint64_t next(uint64_t *s) {
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}
static unsigned char *input(const char *path, size_t *pages) {
    if (!strcmp(path, "mixed") || !strcmp(path, "random") || !strcmp(path, "structured")) {
        *pages = 8192;
        unsigned char *data = aligned_alloc(PAGE, *pages * PAGE);
        check(data != NULL, "synthetic allocation");
        uint64_t seed = UINT64_C(0x4321af9231288);
        for (size_t i = 0; i < *pages; i++) {
            uint64_t *p = (uint64_t *)(data + i * PAGE);
            if (!strcmp(path, "structured") || (!strcmp(path, "mixed") && i % 5 == 2)) {
                for (size_t j = 0; j < PAGE / 8; j++) p[j] = j % 3 ? UINT64_C(0x7f1200000000) + 23*i + 8*j : 0;
            } else if (!strcmp(path, "mixed") && i % 5 == 0) {
                memset(p, 0, PAGE);
            } else if (!strcmp(path, "mixed") && i % 5 == 1) {
                memset(p, 0x42, PAGE);
            } else {
                for (size_t j = 0; j < PAGE / 8; j++) p[j] = next(&seed);
            }
        }
        return data;
    }
    FILE *f = fopen(path, "rb");
    check(f != NULL, "open corpus");
    check(fseek(f, 0, SEEK_END) == 0, "seek");
    long length = ftell(f);
    check(length > 0, "empty corpus");
    rewind(f);
    *pages = ((size_t)length + PAGE - 1) / PAGE;
    unsigned char *data = aligned_alloc(PAGE, *pages * PAGE);
    check(data != NULL, "corpus allocation");
    memset(data + (*pages - 1) * PAGE, 0, PAGE);
    check(fread(data, 1, (size_t)length, f) == (size_t)length, "short corpus");
    fclose(f);
    return data;
}
static long rss_kib(void) {
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[256];
    long rss = -1;
    while (fgets(line, sizeof line, f)) if (sscanf(line, "Rss: %ld", &rss) == 1) break;
    fclose(f);
    return rss;
}
static size_t pack(enum codec codec, const unsigned char *input, unsigned char *out) {
    if (codec == LZ4) {
        int len = LZ4_compress_default((const char *)input, (char *)out, PAGE, PAGE - 1);
        return len > 0 ? (size_t)len : PAGE;
    }
    if (codec == LZAV) {
        int len = lzav_compress(input, out, PAGE, PAGE + 1024, ht, sizeof ht, 6);
        return len > 0 && len < PAGE ? (size_t)len : PAGE;
    }
    size_t len = ZSTD_compress2(cc, out, PAGE + 1024, input, PAGE);
    return !ZSTD_isError(len) && len < PAGE ? len : PAGE;
}
static void unpack(enum codec codec, struct block b, unsigned char *out) {
    if (b.len == PAGE) { memcpy(out, b.data, PAGE); return; }
    if (codec == LZ4) {
        check(LZ4_decompress_safe((const char *)b.data, (char *)out, (int)b.len, PAGE) == PAGE, "LZ4 decode");
    } else if (codec == LZAV) {
        check(lzav_decompress(b.data, out, (int)b.len, PAGE) == PAGE, "LZAV decode");
    } else {
        check(ZSTD_decompressDCtx(dc, out, PAGE, b.data, b.len) == PAGE, "Zstd decode");
    }
}
static int cmp_time(const void *a, const void *b) {
    uint64_t p = *(const uint64_t *)a, q = *(const uint64_t *)b;
    return (p > q) - (p < q);
}
static void percentiles(uint64_t *times, size_t n) {
    qsort(times, n, sizeof(*times), cmp_time);
    printf(",%llu,%llu,%llu,%llu", (unsigned long long)times[(n-1)*50/100],
           (unsigned long long)times[(n-1)*95/100], (unsigned long long)times[(n-1)*99/100],
           (unsigned long long)times[n-1]);
}
static void get(hybmem_pool_t *pool, enum codec codec, struct block *blocks,
                size_t id, unsigned char *out) {
    if (pool) check(hybmem_get_page(pool, id, out) == 0, "engine read");
    else unpack(codec, blocks[id], out);
}
int main(int argc, char **argv) {
    check(argc == 8, "usage: page_bench input dataset variant locality trial spill feature");
    const char *tag = argv[3], *feature = argv[7];
    check(!strcmp(feature, "off") || !strcmp(feature, "zstd") ||
          !strcmp(feature, "hot") || !strcmp(feature, "arena") || !strcmp(feature, "spill") ||
          !strcmp(feature, "no-basezero") || !strcmp(feature, "no-entropy") ||
          !strcmp(feature, "no-zero") || !strcmp(feature, "no-dedup") ||
          !strcmp(feature, "no-entropy+no-basezero") || !strcmp(feature, "no-zero+no-dedup"),
          "unknown feature");
    enum codec codec = !strcmp(tag,"lz4") ? LZ4 : !strcmp(tag,"lzav") ? LZAV :
                       !strcmp(tag,"zstd1") ? ZSTD1 : !strcmp(tag,"zstd-2") ? ZSTDFAST : HYB;
    size_t n;
    unsigned char *data = input(argv[1], &n);
    size_t reads = n < MAX_TRACES / 8 ? n * 8 : MAX_TRACES;
    size_t *trace = malloc(reads * sizeof(*trace));
    uint64_t *wt = calloc(n, sizeof(*wt)), *rt = calloc(reads, sizeof(*rt));
    check(trace && wt && rt, "trace allocations");
    for (size_t i = 0; i < n; i++) ((volatile uint64_t *)wt)[i] = 0;
    for (size_t i = 0; i < reads; i++) ((volatile uint64_t *)rt)[i] = 0;
    uint64_t seed = UINT64_C(0x67251ab341107);
    for (size_t i = 0; i < reads; i++) {
        unsigned hot = next(&seed) % 10;
        size_t lim = n;
        if (!strcmp(argv[4], "80-20") && hot < 8 && n >= 10) lim = n / 10;
        trace[i] = next(&seed) % lim;
    }
    _Alignas(64) unsigned char out[PAGE + 1024], scratch[PAGE + 1024];
    memset(out, 0, sizeof out);
    memset(scratch, 0, sizeof scratch);
    long rss_before = rss_kib();
    hybmem_pool_t *pool = NULL;
    struct block *blocks = NULL;
    if (codec == HYB) {
        pool = hybmem_create(n);
        check(pool != NULL, "pool");
        unsigned disabled = 0;
        if (strstr(feature, "no-entropy")) disabled |= HYBMEM_DISABLE_ENTROPY_GATE;
        if (strstr(feature, "no-basezero")) disabled |= HYBMEM_DISABLE_BASEZERO;
        if (strstr(feature, "no-zero")) disabled |= HYBMEM_DISABLE_ZERO;
        if (strstr(feature, "no-dedup")) disabled |= HYBMEM_DISABLE_DEDUP;
        check(hybmem_set_disabled_features(pool, disabled) == 0, "configure ablation");
        if (!strcmp(feature,"zstd")) check(hybmem_set_codec(pool, HYBMEM_CODEC_ZSTD) == 0, "zstd");
        if (strstr(feature,"hot")) check(hybmem_enable_hot_cache(pool, (n + 9) / 10) == 0, "hot");
        if (strstr(feature,"arena")) check(hybmem_enable_arena(pool, (n < 4 ? 4 : n) * PAGE * 2) == 0, "arena");
        if (strstr(feature,"spill")) check(hybmem_enable_spill(pool, argv[6], n * PAGE / 8) == 0, "spill");
        for (size_t i = 0; i < 128 && i < n; i++) {
            check(!hybmem_put_page(pool, i, data + i*PAGE), "warm write");
            check(!hybmem_get_page(pool, i, out), "warm read");
            check(!hybmem_free_page(pool, i), "warm free");
        }
    } else {
        blocks = calloc(n, sizeof(*blocks));
        check(blocks != NULL, "blocks");
        if (codec == ZSTD1 || codec == ZSTDFAST) {
            cc = ZSTD_createCCtx(); dc = ZSTD_createDCtx();
            check(cc && dc, "Zstd ctx");
            ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, codec == ZSTD1 ? 1 : -2);
            ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, 12);
            ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
        }
        for (size_t i = 0; i < 128 && i < n; i++) {
            size_t len = pack(codec, data + i*PAGE, scratch);
            struct block warm = {len == PAGE ? data + i*PAGE : scratch, len};
            unpack(codec, warm, out);
        }
    }
    uint64_t cpu0 = ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t wall0 = ns(CLOCK_MONOTONIC_RAW), payload = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned char *page = data + i*PAGE;
        uint64_t t = ns(CLOCK_MONOTONIC_RAW);
        if (pool) check(!hybmem_put_page(pool, i, page), "engine write");
        else {
            size_t len = pack(codec, page, scratch);
            blocks[i].data = malloc(len);
            check(blocks[i].data != NULL, "block");
            blocks[i].len = len;
            memcpy(blocks[i].data, len < PAGE ? scratch : page, len);
            payload += len;
        }
        wt[i] = ns(CLOCK_MONOTONIC_RAW) - t;
    }
    uint64_t put = ns(CLOCK_MONOTONIC_RAW) - wall0;
    uint64_t putcpu = ns(CLOCK_PROCESS_CPUTIME_ID) - cpu0;
    for (size_t i = 0; i < n; i++) {
        get(pool, codec, blocks, i, out);
        check(!memcmp(out, data + i*PAGE, PAGE), "round-trip mismatch");
    }
    for (size_t i = 0; i < reads / 4; i++) get(pool, codec, blocks, trace[i], out);
    hybmem_stats_t before = {0}, after = {0}, filled = {0};
    if (pool) hybmem_get_stats(pool, &before);
    uint64_t check_byte = 0;
    cpu0 = ns(CLOCK_PROCESS_CPUTIME_ID); wall0 = ns(CLOCK_MONOTONIC_RAW);
    for (size_t i = 0; i < reads; i++) {
        uint64_t t = ns(CLOCK_MONOTONIC_RAW);
        get(pool, codec, blocks, trace[i], out);
        rt[i] = ns(CLOCK_MONOTONIC_RAW) - t;
        check_byte += out[i % PAGE];
    }
    uint64_t gettime = ns(CLOCK_MONOTONIC_RAW) - wall0;
    uint64_t getcpu = ns(CLOCK_PROCESS_CPUTIME_ID) - cpu0;
    long rss_after = rss_kib();
    if (pool) hybmem_get_stats(pool, &after);
    if (pool) payload = after.stored_bytes;
    uint64_t model = pool ? payload + after.metadata_bytes : payload + n * sizeof(*blocks);
    printf("%s,%s,%s,%s,%zu,%zu,%llu,%llu,%ld,%ld,%.3f,%.3f,%.3f,%.3f",
           argv[2],tag,argv[4],argv[5],n,reads,(unsigned long long)payload,(unsigned long long)model,
           rss_after,rss_after-rss_before,
           (double)n*PAGE*1000/put,(double)reads*PAGE*1000/gettime,
           (double)putcpu*100/put,(double)getcpu*100/gettime);
    percentiles(wt,n); percentiles(rt,reads);
    printf(",%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
           (unsigned long long)(after.hot_hits-before.hot_hits),
           (unsigned long long)(after.hot_misses-before.hot_misses),
           (unsigned long long)after.spill_bytes_written,(unsigned long long)after.spill_bytes_read,
           (unsigned long long)after.count_zero,(unsigned long long)after.count_dedup,
           (unsigned long long)after.count_basezero,(unsigned long long)after.count_raw_bypass,
           (unsigned long long)check_byte);
    if (pool) {
        for (size_t i = 0; i < n; i++) check(!hybmem_free_page(pool, i), "engine free");
        hybmem_get_stats(pool, &filled);
        check(filled.live_pages == 0 && filled.stored_bytes == 0, "free counters");
        hybmem_destroy(pool);
        if (strstr(feature,"spill")) unlink(argv[6]);
    } else {
        for (size_t i = 0; i < n; i++) free(blocks[i].data);
        free(blocks); ZSTD_freeCCtx(cc); ZSTD_freeDCtx(dc);
    }
    free(data); free(trace); free(wt); free(rt);
    return 0;
}
