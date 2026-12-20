#ifndef HYBMEM_H
#define HYBMEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HYBMEM_PAGE_SIZE 4096

typedef enum {
    HYBMEM_MODE_EMPTY    = 0,
    HYBMEM_MODE_ZERO     = 1,
    HYBMEM_MODE_DEDUP    = 2,
    HYBMEM_MODE_RAW      = 3,
    HYBMEM_MODE_BASEZERO = 4,
    HYBMEM_MODE_ZSTD     = 5,
    HYBMEM_MODE_LZAV     = 6
} hybmem_mode_t;

typedef enum {
    HYBMEM_CODEC_LZAV = 0, /* Default: 2.0-2.6x faster decode than zstd -2 */
    HYBMEM_CODEC_ZSTD = 1  /* Optional: higher density via zstd -2 (windowLog=12) */
} hybmem_codec_t;

typedef struct {
    size_t   total_pages;
    size_t   live_pages;
    size_t   logical_bytes;
    size_t   stored_bytes;      /* payload bytes in RAM */
    size_t   metadata_bytes;    /* honest overhead: slots+objs+free+dedup+spill_meta */
    double   effective_ratio;   /* payload-only: logical / stored */
    double   total_ram_ratio;   /* honest: logical / (stored + metadata) */

    uint64_t count_zero;
    uint64_t count_dedup;
    uint64_t count_raw_bypass;
    uint64_t count_basezero;
    uint64_t count_zstd;
    uint64_t count_lzav;
    uint64_t count_spilled;

    uint64_t spill_bytes_written;
    uint64_t spill_bytes_read;
    uint64_t spill_flushes;
    uint64_t spill_slots_used;
    uint64_t spill_slots_peak;
    uint64_t spill_slots_reused;

    uint64_t arena_cap_bytes;
    uint64_t arena_used_bytes;
    uint64_t arena_allocs;

    uint64_t hot_cap_pages;
    uint64_t hot_hits;
    uint64_t hot_misses;
    uint64_t hot_promotions;

    uint64_t total_put_ns;
    uint64_t total_get_ns;
    uint64_t puts;
    uint64_t gets;
} hybmem_stats_t;

typedef struct hybmem_pool hybmem_pool_t;

hybmem_pool_t *hybmem_create(size_t max_pages);
void           hybmem_destroy(hybmem_pool_t *pool);

/* Store/overwrite a 4KB page at logical page_id [0, max_pages). Returns 0 on ok. */
int hybmem_put_page(hybmem_pool_t *pool, size_t page_id, const uint8_t *src4k);

/* Read a 4KB page into dst4k. Returns 0 on ok, -1 if empty/out of range. */
int hybmem_get_page(hybmem_pool_t *pool, size_t page_id, uint8_t *dst4k);

/* Free a logical page slot. Returns 0 on ok. */
int hybmem_free_page(hybmem_pool_t *pool, size_t page_id);

/* Optional: enable cold-SSD spill tier with 256KB sequential write coalescing.
 * When live RAM payload exceeds ram_budget_bytes, cold/incompressible objects
 * are automatically evicted to spill_path. Returns 0 on ok. */
int hybmem_enable_spill(hybmem_pool_t *pool, const char *spill_path, size_t ram_budget_bytes);

/* Optional: enable pre-allocated zero-malloc slab arena (512/1024/2048/4096 classes).
 * Once enabled, hybmem_put_page/get_page/free_page perform ZERO heap allocations! */
int hybmem_enable_arena(hybmem_pool_t *pool, size_t arena_bytes);

/* Optional: enable bounded Hot-4KB Clock (second-chance) promotion tier with
 * O(1) hole reuse (promotes on 2nd read for ~0.3-0.5us hot reads; invalidated on write/free). */
int hybmem_enable_hot_cache(hybmem_pool_t *pool, size_t max_hot_pages);

/* Select Tier-3 fallback codec (HYBMEM_CODEC_LZAV default, or HYBMEM_CODEC_ZSTD). */
int hybmem_set_codec(hybmem_pool_t *pool, hybmem_codec_t codec);

/* Populate summary statistics. */
void hybmem_get_stats(const hybmem_pool_t *pool, hybmem_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* HYBMEM_H */
