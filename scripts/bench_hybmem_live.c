#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void print_hybmem_stats(const char *label) {
    FILE *f = fopen("/sys/kernel/hybmem/stats", "r");
    printf("=== hybmem stats (%s) ===\n", label);
    if (!f) {
        printf("(not available)\n");
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), f))
        fputs(line, stdout);
    fclose(f);
}

static void print_swaps(const char *label) {
    FILE *f = fopen("/proc/swaps", "r");
    printf("=== /proc/swaps (%s) ===\n", label);
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f))
        fputs(line, stdout);
    fclose(f);
}

int main(int argc, char **argv) {
    size_t mb = (argc > 1) ? (size_t)strtoul(argv[1], NULL, 10) : 1600;
    if (mb < 64 || mb > 3072) {
        fprintf(stderr, "Usage: %s [mb: 64..3072] (default 1600)\n", argv[0]);
        return 1;
    }

    size_t bytes = mb * 1024UL * 1024UL;
    size_t pages = bytes / 4096UL;

    print_swaps("BEFORE");
    print_hybmem_stats("BEFORE");

    uint8_t *buf = malloc(bytes);
    if (!buf) {
        fprintf(stderr, "malloc(%zu MiB) failed\n", mb);
        return 1;
    }

    printf("\n[1/3] Writing %zu MiB (%zu pages) to push real RAM into /dev/hybmem0...\n",
           mb, pages);
    fflush(stdout);

    uint64_t t0 = now_ns();
    for (size_t p = 0; p < pages; p++) {
        uint8_t *q = buf + p * 4096UL;
        unsigned mode = (unsigned)(p & 3U);
        if (mode == 0) {
            /* Sparse zero-padded struct page (BaseZero-friendly) */
            memset(q, 0, 4096);
            uint64_t *w = (uint64_t *)q;
            for (int i = 0; i < 64; i += 8)
                w[i] = 0x55aa000000000000ULL + (p << 4) + (uint64_t)i;
        } else if (mode == 1) {
            /* Pointer array page (BaseZero-friendly) */
            uint64_t *w = (uint64_t *)q;
            uint64_t base = 0xffff888000000000ULL + (p << 12);
            for (int i = 0; i < 512; i++)
                w[i] = (i % 3 == 0) ? 0 : (base + (uint64_t)(i * 8));
        } else if (mode == 2) {
            /* Dense JSON/text-like page (LZAV-friendly) */
            for (int i = 0; i < 4096; i++)
                q[i] = (uint8_t)('a' + ((i / 12 + p) % 26));
        } else {
            /* High-entropy pseudo-random page (EntropyGate RAW path) */
            uint64_t x = 0x9e3779b97f4a7c15ULL ^ p;
            uint64_t *w = (uint64_t *)q;
            for (int i = 0; i < 512; i++) {
                x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
                w[i] = x * 0x2545f4914f6cdd1dULL;
            }
        }
    }
    uint64_t t1 = now_ns();
    double fill_s = (double)(t1 - t0) / 1e9;
    printf("      Fill done in %.2f s (%.1f MiB/s)\n", fill_s, (double)mb / fill_s);

    print_swaps("PEAK (after fill)");
    print_hybmem_stats("PEAK (after fill)");

    printf("\n[2/3] Reading back & verifying all %zu MiB byte-for-byte...\n", mb);
    fflush(stdout);

    uint64_t t2 = now_ns();
    size_t errors = 0;
    for (size_t p = 0; p < pages; p++) {
        const uint8_t *q = buf + p * 4096UL;
        unsigned mode = (unsigned)(p & 3U);
        if (mode == 0) {
            const uint64_t *w = (const uint64_t *)q;
            for (int i = 0; i < 512; i++) {
                uint64_t exp = (i < 64 && (i & 7) == 0)
                    ? (0x55aa000000000000ULL + (p << 4) + (uint64_t)i) : 0;
                if (w[i] != exp) { errors++; break; }
            }
        } else if (mode == 1) {
            const uint64_t *w = (const uint64_t *)q;
            uint64_t base = 0xffff888000000000ULL + (p << 12);
            for (int i = 0; i < 512; i++) {
                uint64_t exp = (i % 3 == 0) ? 0 : (base + (uint64_t)(i * 8));
                if (w[i] != exp) { errors++; break; }
            }
        } else if (mode == 2) {
            for (int i = 0; i < 4096; i++) {
                uint8_t exp = (uint8_t)('a' + ((i / 12 + p) % 26));
                if (q[i] != exp) { errors++; break; }
            }
        } else {
            uint64_t x = 0x9e3779b97f4a7c15ULL ^ p;
            const uint64_t *w = (const uint64_t *)q;
            for (int i = 0; i < 512; i++) {
                x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
                if (w[i] != x * 0x2545f4914f6cdd1dULL) { errors++; break; }
            }
        }
    }
    uint64_t t3 = now_ns();
    double ver_s = (double)(t3 - t2) / 1e9;
    printf("      Verify done in %.2f s (%.1f MiB/s) | errors=%zu\n",
           ver_s, (double)mb / ver_s, errors);

    printf("\n[3/3] Freeing %zu MiB and verifying discard reclamation...\n", mb);
    free(buf);
    struct timespec pause = { .tv_sec = 0, .tv_nsec = 300000000L };
    nanosleep(&pause, NULL);

    print_swaps("AFTER FREE");
    print_hybmem_stats("AFTER FREE");

    if (errors == 0) {
        printf("\nRESULT: PASS (%zu MiB verified byte-for-byte, 0 errors)\n", mb);
        return 0;
    } else {
        printf("\nRESULT: FAIL (%zu page mismatches)\n", errors);
        return 2;
    }
}
