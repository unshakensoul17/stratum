#define _GNU_SOURCE
#include "hybmem_sharded.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    _Alignas(64) pthread_mutex_t mu;
    hybmem_pool_t *pool;
} shard_t;

struct hybmem_shard_pool {
    size_t   max_pages;
    size_t   num_shards;
    size_t   mask;
    size_t   initialized;
    shard_t *shards;
};

static size_t next_pow2_sz(size_t x) {
    size_t p = 1;
    while (p < x) p <<= 1;
    return p;
}

hybmem_shard_pool_t *hybmem_shard_create(size_t max_pages, size_t num_shards) {
    if (max_pages == 0 || max_pages > INT32_MAX || !num_shards) return NULL;
    size_t ns = num_shards > max_pages ? 1 : next_pow2_sz(num_shards);
    if (ns > max_pages) ns = 1;
    if (ns > SIZE_MAX / sizeof(shard_t)) return NULL;

    hybmem_shard_pool_t *sp = calloc(1, sizeof(*sp));
    if (!sp) return NULL;
    sp->max_pages = max_pages;
    sp->num_shards = ns;
    sp->mask = ns - 1;
    sp->shards = aligned_alloc(64, ns * sizeof(shard_t));
    if (!sp->shards) { free(sp); return NULL; }
    memset(sp->shards, 0, ns * sizeof(shard_t));

    size_t per_shard = (max_pages + ns - 1) / ns;
    for (size_t i = 0; i < ns; i++) {
        if (pthread_mutex_init(&sp->shards[i].mu, NULL) != 0) {
            hybmem_shard_destroy(sp);
            return NULL;
        }
        sp->initialized++;
        sp->shards[i].pool = hybmem_create(per_shard);
        if (!sp->shards[i].pool) {
            hybmem_shard_destroy(sp);
            return NULL;
        }
    }
    return sp;
}

void hybmem_shard_destroy(hybmem_shard_pool_t *sp) {
    if (!sp) return;
    if (sp->shards) {
        for (size_t i = 0; i < sp->initialized; i++) {
            hybmem_destroy(sp->shards[i].pool);
            pthread_mutex_destroy(&sp->shards[i].mu);
        }
        free(sp->shards);
    }
    free(sp);
}

int hybmem_shard_enable_arena(hybmem_shard_pool_t *sp, size_t total_arena_bytes) {
    if (!sp || total_arena_bytes == 0) return -1;
    size_t per = total_arena_bytes / sp->num_shards;
    for (size_t i = 0; i < sp->num_shards; i++) {
        pthread_mutex_lock(&sp->shards[i].mu);
        int rc = hybmem_enable_arena(sp->shards[i].pool, per);
        pthread_mutex_unlock(&sp->shards[i].mu);
        if (rc != 0) return -1;
    }
    return 0;
}

static inline size_t shard_of(const hybmem_shard_pool_t *sp, size_t page_id) {
    size_t q = page_id / sp->num_shards;
    return (page_id ^ q) & sp->mask; /* bijective for fixed q, spreads stride-2^k evenly! */
}

int hybmem_shard_put_page(hybmem_shard_pool_t *sp, size_t page_id, const uint8_t *src4k) {
    if (!sp || !src4k || page_id >= sp->max_pages) return -1;
    size_t s = shard_of(sp, page_id);
    size_t local = page_id / sp->num_shards;
    shard_t *sh = &sp->shards[s];
    pthread_mutex_lock(&sh->mu);
    int rc = hybmem_put_page(sh->pool, local, src4k);
    pthread_mutex_unlock(&sh->mu);
    return rc;
}

int hybmem_shard_read_page(hybmem_shard_pool_t *sp, size_t page_id, uint8_t *dst4k) {
    if (!sp || !dst4k || page_id >= sp->max_pages) return -EINVAL;
    size_t s = shard_of(sp, page_id);
    size_t local = page_id / sp->num_shards;
    shard_t *sh = &sp->shards[s];
    pthread_mutex_lock(&sh->mu);
    int rc = hybmem_read_page(sh->pool, local, dst4k);
    pthread_mutex_unlock(&sh->mu);
    return rc;
}

int hybmem_shard_get_page(hybmem_shard_pool_t *sp, size_t page_id, uint8_t *dst4k) {
    return hybmem_shard_read_page(sp, page_id, dst4k) == 0 ? 0 : -1;
}

int hybmem_shard_free_page(hybmem_shard_pool_t *sp, size_t page_id) {
    if (!sp || page_id >= sp->max_pages) return -1;
    size_t s = shard_of(sp, page_id);
    size_t local = page_id / sp->num_shards;
    shard_t *sh = &sp->shards[s];
    pthread_mutex_lock(&sh->mu);
    int rc = hybmem_free_page(sh->pool, local);
    pthread_mutex_unlock(&sh->mu);
    return rc;
}

void hybmem_shard_get_stats(const hybmem_shard_pool_t *sp, hybmem_stats_t *out) {
    if (!sp || !out) return;
    memset(out, 0, sizeof(*out));
    out->metadata_bytes = sizeof(*sp) + sp->num_shards * sizeof(shard_t);
    for (size_t i = 0; i < sp->num_shards; i++) {
        shard_t *sh = &sp->shards[i];
        hybmem_stats_t tmp;
        pthread_mutex_lock(&sh->mu);
        hybmem_get_stats(sh->pool, &tmp);
        pthread_mutex_unlock(&sh->mu);

        out->total_pages      += tmp.total_pages;
        out->live_pages       += tmp.live_pages;
        out->logical_bytes    += tmp.logical_bytes;
        out->stored_bytes     += tmp.stored_bytes;
        out->metadata_bytes   += tmp.metadata_bytes;
        out->count_zero       += tmp.count_zero;
        out->count_dedup      += tmp.count_dedup;
        out->count_raw_bypass += tmp.count_raw_bypass;
        out->count_basezero   += tmp.count_basezero;
        out->count_zstd       += tmp.count_zstd;
        out->count_lzav       += tmp.count_lzav;
        out->count_spilled    += tmp.count_spilled;
        out->spill_bytes_written += tmp.spill_bytes_written;
        out->spill_bytes_read    += tmp.spill_bytes_read;
        out->spill_flushes       += tmp.spill_flushes;
        out->spill_slots_used    += tmp.spill_slots_used;
        out->spill_slots_peak    += tmp.spill_slots_peak;
        out->spill_slots_reused  += tmp.spill_slots_reused;
        out->arena_cap_bytes     += tmp.arena_cap_bytes;
        out->arena_used_bytes    += tmp.arena_used_bytes;
        out->arena_allocs        += tmp.arena_allocs;
        out->total_put_ns        += tmp.total_put_ns;
        out->total_get_ns        += tmp.total_get_ns;
        out->puts                += tmp.puts;
        out->gets                += tmp.gets;
    }
    out->total_pages = sp->max_pages;
    out->total_ram_ratio = (double)out->logical_bytes / (out->stored_bytes + out->metadata_bytes);
    out->effective_ratio = (out->stored_bytes > 0)
        ? (double)out->logical_bytes / (double)out->stored_bytes
        : 0.0;
}
