#ifndef HYBMEM_SHARDED_H
#define HYBMEM_SHARDED_H

#include "hybmem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hybmem_shard_pool hybmem_shard_pool_t;

/* Create a multi-core sharded pool with num_shards independent lock domains
 * (rounded up to a power of two). */
hybmem_shard_pool_t *hybmem_shard_create(size_t max_pages, size_t num_shards);
void                 hybmem_shard_destroy(hybmem_shard_pool_t *sp);

/* Optional: enable a pre-allocated zero-malloc slab arena split across shards. */
int hybmem_shard_enable_arena(hybmem_shard_pool_t *sp, size_t total_arena_bytes);

int  hybmem_shard_put_page(hybmem_shard_pool_t *sp, size_t page_id, const uint8_t *src4k);
int  hybmem_shard_get_page(hybmem_shard_pool_t *sp, size_t page_id, uint8_t *dst4k);
int  hybmem_shard_read_page(hybmem_shard_pool_t *sp, size_t page_id, uint8_t *dst4k);
int  hybmem_shard_free_page(hybmem_shard_pool_t *sp, size_t page_id);
void hybmem_shard_get_stats(const hybmem_shard_pool_t *sp, hybmem_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* HYBMEM_SHARDED_H */
