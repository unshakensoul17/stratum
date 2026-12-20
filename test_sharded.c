#include "hybmem_sharded.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NPAGES 8192 /* 32 MiB */
#define NTHREADS 4
#define NSHARDS 4

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
    int id;
    hybmem_shard_pool_t *sp;
    uint8_t *data;
} worker_arg_t;

static void *worker_put_get(void *arg) {
    worker_arg_t *w = (worker_arg_t *)arg;
    uint8_t out[HYBMEM_PAGE_SIZE];
    for (size_t i = w->id; i < NPAGES; i += NTHREADS) {
        assert(hybmem_shard_put_page(w->sp, i, w->data + i * HYBMEM_PAGE_SIZE) == 0);
    }
    for (size_t i = w->id; i < NPAGES; i += NTHREADS) {
        assert(hybmem_shard_get_page(w->sp, i, out) == 0);
        if (memcmp(out, w->data + i * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE) != 0) {
            fprintf(stderr, "SHARD MISMATCH thread=%d page=%zu\n", w->id, i);
            exit(1);
        }
    }
    return NULL;
}

int main(void) {
    uint8_t *data = aligned_alloc(HYBMEM_PAGE_SIZE, (size_t)NPAGES * HYBMEM_PAGE_SIZE);
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (size_t i = 0; i < NPAGES; i++) {
        uint8_t *p = data + i * HYBMEM_PAGE_SIZE;
        if (i % 8 == 0) {
            memset(p, 0, HYBMEM_PAGE_SIZE);
        } else if (i % 4 == 0) {
            uint64_t *w = (uint64_t *)p;
            uint64_t base = 0x000055aa00400000ULL + ((i & 0x3f) << 12);
            for (int j = 0; j < 512; j += 4) { w[j] = base + j * 8; w[j+1] = 0; w[j+2] = base; w[j+3] = 0; }
        } else if (i % 3 == 0) {
            for (int j = 0; j < HYBMEM_PAGE_SIZE; j++) p[j] = (uint8_t)('a' + ((i + j) % 26));
        } else {
            uint64_t *w = (uint64_t *)p;
            for (int j = 0; j < 512; j++) {
                rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
                w[j] = rng * 0x2545f4914f6cdd1dULL;
            }
        }
    }

    hybmem_shard_pool_t *sp = hybmem_shard_create(NPAGES, NSHARDS);
    assert(sp != NULL);
    assert(hybmem_shard_enable_arena(sp, 32 * 1024 * 1024) == 0);

    pthread_t th[NTHREADS];
    worker_arg_t args[NTHREADS];
    uint64_t t0 = now_ns();
    for (int t = 0; t < NTHREADS; t++) {
        args[t].id = t; args[t].sp = sp; args[t].data = data;
        pthread_create(&th[t], NULL, worker_put_get, &args[t]);
    }
    for (int t = 0; t < NTHREADS; t++) pthread_join(th[t], NULL);
    double ms = (now_ns() - t0) / 1e6;

    hybmem_stats_t st;
    hybmem_shard_get_stats(sp, &st);
    assert(st.live_pages == NPAGES);
    printf("=== SHARDED POOL TEST PASSED (4 threads, 4 shards, 8,192/8,192 byte-for-byte) ===\n");
    printf("Logical: %.2f MiB -> Stored: %.2f MiB (ratio=%.2fx) | Combined PUT+GET: %.1f ms\n",
           st.logical_bytes / 1048576.0, st.stored_bytes / 1048576.0, st.effective_ratio, ms);
    printf("Tiers: zero=%llu dedup=%llu raw=%llu bz=%llu zstd=%llu | arena=%.2f/%.2f MiB\n",
           (unsigned long long)st.count_zero, (unsigned long long)st.count_dedup,
           (unsigned long long)st.count_raw_bypass, (unsigned long long)st.count_basezero,
           (unsigned long long)st.count_zstd,
           st.arena_used_bytes / 1048576.0, st.arena_cap_bytes / 1048576.0);

    for (size_t i = 0; i < NPAGES; i++) assert(hybmem_shard_free_page(sp, i) == 0);
    hybmem_shard_get_stats(sp, &st);
    assert(st.live_pages == 0 && st.stored_bytes == 0 && st.arena_used_bytes == 0);
    printf("Sharded free-all leak check: PASSED (live=0, stored=0, arena_used=0)\n");

    hybmem_shard_destroy(sp);
    free(data);
    return 0;
}
