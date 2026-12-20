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
    size_t   metadata_bytes;    /* estimated overhead, excluding allocator internals and resident file cache */
    double   effective_ratio;   /* payload-only: logical / stored */
    double   total_ram_ratio;   /* logical / (stored + modeled overhead) */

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

/* A pool requires external serialization. The sharded wrapper provides locking.
 * Page pointers may be byte-aligned and must cover at least HYBMEM_PAGE_SIZE bytes. */

/* Store/overwrite a 4KB page. A failed replacement preserves the existing page. */
int hybmem_put_page(hybmem_pool_t *pool, size_t page_id, const uint8_t *src4k);

/* Legacy read API: 0 on success, -1 for empty pages or any error. */
int hybmem_get_page(hybmem_pool_t *pool, size_t page_id, uint8_t *dst4k);

/* Read with errno-style results: 0, -ENOENT (empty), -EINVAL, or -EIO. */
int hybmem_read_page(hybmem_pool_t *pool, size_t page_id, uint8_t *dst4k);

/* Free a logical page slot. Returns 0 on ok. */
int hybmem_free_page(hybmem_pool_t *pool, size_t page_id);

/* Enable volatile spill storage once per pool. The backing file must be empty
 * or absent. The caller owns its cleanup. The budget applies to resident
 * payload only, and the pool can exceed it if spill I/O fails. */
int hybmem_enable_spill(hybmem_pool_t *pool, const char *spill_path, size_t ram_budget_bytes);

/* Optional: enable pre-allocated zero-malloc slab arena (512/1024/2048/4096 classes).
 * Arena mode avoids per-object heap allocations. Spill, codec workspace and
 * dedup table maintenance have separate allocation requirements. */
int hybmem_enable_arena(hybmem_pool_t *pool, size_t arena_bytes);

/* Optional: enable bounded Hot-4KB Clock (second-chance) promotion tier with
 * O(1) hole reuse (promotes on 2nd read for ~0.3-0.5us hot reads; invalidated on write/free). */
int hybmem_enable_hot_cache(hybmem_pool_t *pool, size_t max_hot_pages);

enum hybmem_disabled_feature {
    HYBMEM_DISABLE_ZERO = 1u << 0,
    HYBMEM_DISABLE_DEDUP = 1u << 1,
    HYBMEM_DISABLE_ENTROPY_GATE = 1u << 2,
    HYBMEM_DISABLE_BASEZERO = 1u << 3
};

/* Ablation controls for an empty pool. All four fast paths are enabled by default.
 * Disabling dedup skips hash/table operations while retaining the table allocation. */
int hybmem_set_disabled_features(hybmem_pool_t *pool, unsigned flags);

/* Select Tier-3 fallback codec (HYBMEM_CODEC_LZAV default, or HYBMEM_CODEC_ZSTD). */
int hybmem_set_codec(hybmem_pool_t *pool, hybmem_codec_t codec);

/* Populate summary statistics. */
void hybmem_get_stats(const hybmem_pool_t *pool, hybmem_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* HYBMEM_H */
