#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PAGE_SIZE 4096
#define ALLOC_MB 1600
#define NUM_PAGES ((size_t)ALLOC_MB * 1024 * 1024 / PAGE_SIZE)

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t rng = 0x123456789abcdef0ULL;
static inline uint64_t xorshift64(void) {
    uint64_t x = rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng = x;
    return x * 0x2545f4914f6cdd1dULL;
}

static void print_mm_stat(const char *label) {
    FILE *f = fopen("/sys/block/zram0/mm_stat", "r");
    if (!f) { perror("mm_stat"); return; }
    unsigned long long orig=0, compr=0, mem_used=0, limit=0, max_used=0;
    unsigned long long same=0, comp_failed=0, mem_zero=0, huge=0;
    if (fscanf(f, "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
               &orig, &compr, &mem_used, &limit, &max_used,
               &same, &comp_failed, &mem_zero, &huge) >= 9) {
        double raw_ratio = compr ? (double)orig / compr : 0.0;
        double eff_ratio = mem_used ? (double)orig / mem_used : 0.0;
        double bloat = compr ? 100.0 * ((double)mem_used - compr) / compr : 0.0;
        printf("[%s] orig=%.1f MiB | compr=%.1f MiB (%.2fx) | mem_used=%.1f MiB (eff %.2fx, bloat +%.1f%%) | same=%llu huge=%llu\n",
               label, orig / 1048576.0, compr / 1048576.0, raw_ratio,
               mem_used / 1048576.0, eff_ratio, bloat, same, huge);
    }
    fclose(f);
}

int main(void) {
    printf("=== LIVE /dev/zram0 (zstd) STRESS BENCH (%d MiB mixed working set) ===\n", ALLOC_MB);
    print_mm_stat("BEFORE");

    uint8_t *buf = malloc(NUM_PAGES * PAGE_SIZE);
    if (!buf) { perror("malloc"); return 1; }

    /* Populate realistic mix: 30% text/JSON, 30% sparse heap, 20% pointers, 20% incompressible */
    static const char json_tmpl[] =
        "{\"id\":%zu,\"state\":\"active\",\"tier\":\"warm\",\"val\":%u,\"ok\":true,\"tag\":\"mem_%08x\"}\n";
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NUM_PAGES; i++) {
        uint8_t *p = buf + i * PAGE_SIZE;
        uint32_t r = (uint32_t)(i % 10);
        if (r < 3) {
            size_t off = 0;
            while (off < PAGE_SIZE) {
                char tmp[160];
                int n = snprintf(tmp, sizeof(tmp), json_tmpl, i, (unsigned)(i * 31), (unsigned)xorshift64());
                size_t cp = (size_t)n;
                if (off + cp > PAGE_SIZE) cp = PAGE_SIZE - off;
                memcpy(p + off, tmp, cp);
                off += cp;
            }
        } else if (r < 6) {
            memset(p, 0, PAGE_SIZE);
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < 512; j += 8) w[j] = 0x000055aa00000000ULL | (xorshift64() & 0xfffffff);
        } else if (r < 8) {
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x00007f0020000000ULL + ((i & 0xff) << 12);
            for (int j = 0; j < 512; j += 4) {
                w[j] = base + j * 8;
                w[j+1] = (uint64_t)j;
                w[j+2] = 1;
                w[j+3] = 0;
            }
        } else {
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < 512; j++) w[j] = xorshift64();
        }
    }
    double pop_ms = (now_ns() - t0) / 1e6;
    printf("Populate + swap-out took: %.1f ms (%.0f MB/s)\n",
           pop_ms, (double)ALLOC_MB / (pop_ms / 1000.0));
    print_mm_stat("PEAK  ");

    /* Read back every page sequentially to force zram swap-in & verify first bytes */
    t0 = now_ns();
    volatile uint64_t checksum = 0;
    for (size_t i = 0; i < NUM_PAGES; i++) {
        checksum += buf[i * PAGE_SIZE];
    }
    double read_ms = (now_ns() - t0) / 1e6;
    printf("Sequential touch/read-back took: %.1f ms (%.0f MB/s, chk=%llu)\n",
           read_ms, (double)ALLOC_MB / (read_ms / 1000.0), (unsigned long long)checksum);
    print_mm_stat("AFTER ");

    free(buf);
    return 0;
}
