#define _GNU_SOURCE
#include "hybmem.h"
#include "hybmem_entropy.h"
#include "lzav.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>
#ifdef __SSE4_2__
#include <nmmintrin.h>
#endif

#define WORDS_PER_PAGE (HYBMEM_PAGE_SIZE / 8) /* 512 */
#define ENTROPY_THRESHOLD 150
#define SPILL_COALESCE_BYTES (256 * 1024) /* 256 KB sequential coalesced flush */
#define HYB_NUM_CLASSES 4
static const uint32_t g_slab_sizes[HYB_NUM_CLASSES] = { 512, 1024, 2048, 4096 };

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t load_word(const uint8_t *page, size_t index) {
    uint64_t value;
    memcpy(&value, page + index * sizeof(value), sizeof(value));
    return value;
}

static inline uint64_t hash_page(const uint8_t *p) {
#ifdef __SSE4_2__
    uint64_t h0 = 0x9e3779b97f4a7c15ULL;
    uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
    for (int i = 0; i < WORDS_PER_PAGE; i += 16) {
        h0 = _mm_crc32_u64(h0, load_word(p, i));
        h1 = _mm_crc32_u64(h1, load_word(p, i + 8));
    }
    return (h0 << 32) ^ h1 ^ (h0 * 0x94d049bb133111ebULL);
#else
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < WORDS_PER_PAGE; i += 16) {
        h ^= load_word(p, i) ^ (load_word(p, i + 4) << 11) ^ (load_word(p, i + 8) >> 7) ^ load_word(p, i + 12);
        h *= 0xbf58476d1ce4e5b9ULL;
    }
    h ^= h >> 30;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h;
#endif
}

/* Fast 64B probe: only attempt BaseZero if >= 2 zero words or >= 2 signed int16 deltas.
 * NOTE: Does NOT skip EntropyGate on ASCII headers (avoids false misses on ASCII+random pages). */
static inline int looks_sparse_or_ptr(const uint8_t *p) {
    uint64_t base = 0;
    int zeros = 0, deltas = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t v = load_word(p, i);
        if (v == 0) {
            zeros++;
        } else if (base == 0) {
            base = v;
        } else {
            int64_t diff = (int64_t)(v - base);
            if (diff >= -32768 && diff <= 32767) deltas++;
        }
    }
    return (zeros >= 2 || deltas >= 2);
}

static inline int page_is_all_zero(const uint8_t *p) {
    for (int i = 0; i < WORDS_PER_PAGE; i += 8) {
        if (load_word(p, i) | load_word(p, i + 1) | load_word(p, i + 2) | load_word(p, i + 3) |
            load_word(p, i + 4) | load_word(p, i + 5) | load_word(p, i + 6) | load_word(p, i + 7))
            return 0;
    }
    return 1;
}

/* ---------- BaseZero: 2-bit BDI + Zero-Mask + int16 delta ---------- */
static size_t basezero_compress(const uint8_t *src, uint8_t *dst) {
    uint64_t base = 0;
    for (int i = 0; i < WORDS_PER_PAGE; i++) {
        base = load_word(src, i);
        if (base != 0) break;
    }
    memcpy(dst, &base, 8);
    uint8_t *tags = dst + 8;
    uint8_t *out = dst + 8 + 128;

    for (int i = 0; i < WORDS_PER_PAGE; i += 4) {
        uint8_t tbyte = 0;
        for (int k = 0; k < 4; k++) {
            uint64_t v = load_word(src, i + k);
            uint8_t code;
            if (v == 0) {
                code = 0;
            } else if (v == base) {
                code = 1;
            } else {
                int64_t diff = (int64_t)(v - base);
                if (diff >= -32768 && diff <= 32767) {
                    int16_t d = (int16_t)diff;
                    memcpy(out, &d, 2);
                    out += 2;
                    code = 2;
                } else {
                    memcpy(out, &v, 8);
                    out += 8;
                    code = 3;
                }
            }
            tbyte |= (uint8_t)(code << (k * 2));
        }
        tags[i >> 2] = tbyte;
    }
    return (size_t)(out - dst);
}

static int basezero_decompress(const uint8_t *src, size_t size, uint8_t *dst) {
    const size_t header_size = sizeof(uint64_t) + WORDS_PER_PAGE / 4;
    if (size < header_size) return -1;

    uint64_t base = load_word(src, 0);
    const uint8_t *tags = src + sizeof(base);
    const uint8_t *in = src + header_size;
    const uint8_t *end = src + size;
    for (size_t i = 0; i < WORDS_PER_PAGE; i += 4) {
        uint8_t tag = tags[i / 4];
        for (size_t j = 0; j < 4; j++, tag >>= 2) {
            uint64_t word = 0;
            switch (tag & 3) {
            case 1:
                word = base;
                break;
            case 2: {
                int16_t delta;
                if ((size_t)(end - in) < sizeof(delta)) return -1;
                memcpy(&delta, in, sizeof(delta));
                in += sizeof(delta);
                word = base + (uint64_t)(int64_t)delta;
                break;
            }
            case 3:
                if ((size_t)(end - in) < sizeof(word)) return -1;
                memcpy(&word, in, sizeof(word));
                in += sizeof(word);
                break;
            }
            memcpy(dst + (i + j) * sizeof(word), &word, sizeof(word));
        }
    }
    return in == end ? 0 : -1;
}

/* ---------- Refcounted deduplicated block storage ---------- */
typedef struct {
    uint64_t hash;
    uint8_t *data;
    uint32_t size;
    uint32_t refcount;
    uint8_t  mode;      /* RAW, BASEZERO, or ZSTD */
    uint8_t  spilled;   /* 0 = in RAM, 1 = on SSD spill file (or in coalesce buf) */
    int8_t   slab_cls;  /* -1 = heap malloc, 0..3 = zero-malloc slab class */
    uint32_t slab_idx;
    uint64_t spill_off;
} hyb_obj_t;

typedef struct {
    uint8_t    mode;   /* EMPTY, ZERO, or DEDUP->obj_idx */
    int32_t    obj_id; /* index into pool->objs when mode != EMPTY && != ZERO */
} hyb_slot_t;

typedef struct {
    uint64_t hash;
    int32_t  obj_id; /* -1 = empty, -2 = tombstone */
} dedup_ent_t;

struct hybmem_pool {
    size_t      max_pages;
    hyb_slot_t *slots;

    hyb_obj_t  *objs;
    size_t      obj_cap;
    int32_t    *free_objs;
    size_t      free_top;
    size_t      next_obj;

    dedup_ent_t *dedup;
    size_t       dedup_cap;
    size_t       dedup_tombstones;

    ZSTD_CCtx  *cctx;
    ZSTD_DCtx  *dctx;
    uint8_t     scratch[HYBMEM_PAGE_SIZE + 1024];
    uint8_t     verify_buf[HYBMEM_PAGE_SIZE];
    _Alignas(64) uint8_t lzav_ht[65536]; /* reusable zero-malloc LZAV hash table */

    /* Optional Cold-SSD Spill Tier (fixed 4KB slots with O(1) free-list + 256KB coalesce) */
    int         spill_fd;
    size_t      ram_budget_bytes;
    uint64_t    spill_base_off; /* file offset corresponding to coalesce_buf[0] */
    size_t      coalesce_len;
    uint8_t    *coalesce_buf;
    size_t      evict_cursor;
    uint32_t   *spill_free;     /* stack of reclaimed 4KB slot indices */
    size_t      spill_free_top;
    size_t      spill_free_cap;
    uint32_t    spill_next_slot;

    /* Optional Zero-malloc Pre-allocated Slab Arena (512/1024/2048/4096) */
    uint8_t    *arena_buf;
    uint8_t    *slab_base[HYB_NUM_CLASSES];
    uint32_t    slab_cap[HYB_NUM_CLASSES];
    uint32_t   *slab_free[HYB_NUM_CLASSES];
    uint32_t    slab_free_top[HYB_NUM_CLASSES];
    int         arena_enabled;

    /* Optional Bounded Hot-4KB Clock (Second-Chance) Promotion Tier */
    size_t      hot_cap;
    size_t      hot_count;
    size_t      hot_hand;
    size_t     *hot_page_ids;
    uint8_t    *hot_data;
    int32_t    *hot_slot_of;
    uint8_t    *hot_read_cnt;
    uint8_t    *hot_ref;       /* second-chance ref-bit per hot slot */
    uint32_t   *hot_free;      /* stack of invalidated slots for O(1) reuse */
    size_t      hot_free_top;

    unsigned disabled_features;
    hybmem_codec_t codec;      /* HYBMEM_CODEC_LZAV (default) or HYBMEM_CODEC_ZSTD */

    hybmem_stats_t stats;
};

static size_t next_pow2(size_t x) {
    size_t p = 1;
    while (p < x) p <<= 1;
    return p;
}

hybmem_pool_t *hybmem_create(size_t max_pages) {
    if (max_pages == 0 || max_pages > INT32_MAX ||
        max_pages > SIZE_MAX / HYBMEM_PAGE_SIZE) return NULL;
    size_t dedup_cap = next_pow2(max_pages * 2);
    if (dedup_cap > SIZE_MAX / sizeof(dedup_ent_t)) return NULL;

    hybmem_pool_t *p = aligned_alloc(_Alignof(hybmem_pool_t), sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->spill_fd = -1;

    p->max_pages = max_pages;
    p->slots = calloc(max_pages, sizeof(hyb_slot_t));
    p->obj_cap = max_pages;
    p->objs = calloc(p->obj_cap, sizeof(hyb_obj_t));
    p->free_objs = malloc(p->obj_cap * sizeof(int32_t));
    p->dedup_cap = dedup_cap;
    p->dedup = malloc(p->dedup_cap * sizeof(dedup_ent_t));
    p->cctx = ZSTD_createCCtx();
    p->dctx = ZSTD_createDCtx();

    if (!p->slots || !p->objs || !p->free_objs || !p->dedup || !p->cctx || !p->dctx) {
        hybmem_destroy(p);
        return NULL;
    }
    for (size_t i = 0; i < p->dedup_cap; i++) p->dedup[i].obj_id = -1;
    /* Strip per-4KB frame header bloat (known fixed 4KB page size!) */
    ZSTD_CCtx_setParameter(p->cctx, ZSTD_c_compressionLevel, -2);
    ZSTD_CCtx_setParameter(p->cctx, ZSTD_c_windowLog, 12);
    ZSTD_CCtx_setParameter(p->cctx, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(p->cctx, ZSTD_c_checksumFlag, 0);
    ZSTD_CCtx_setParameter(p->cctx, ZSTD_c_dictIDFlag, 0);
    p->codec = HYBMEM_CODEC_LZAV;
    p->stats.total_pages = max_pages;
    return p;
}

void hybmem_destroy(hybmem_pool_t *pool) {
    if (!pool) return;
    if (pool->objs) {
        for (size_t i = 0; i < pool->next_obj; i++) {
            if (pool->objs[i].slab_cls < 0) free(pool->objs[i].data);
        }
        free(pool->objs);
    }
    if (pool->spill_fd >= 0) close(pool->spill_fd);
    free(pool->coalesce_buf);
    free(pool->spill_free);
    for (int c = 0; c < HYB_NUM_CLASSES; c++) free(pool->slab_free[c]);
    free(pool->arena_buf);
    free(pool->hot_page_ids);
    free(pool->hot_data);
    free(pool->hot_slot_of);
    free(pool->hot_read_cnt);
    free(pool->hot_ref);
    free(pool->hot_free);
    free(pool->slots);
    free(pool->free_objs);
    free(pool->dedup);
    if (pool->cctx) ZSTD_freeCCtx(pool->cctx);
    if (pool->dctx) ZSTD_freeDCtx(pool->dctx);
    free(pool);
}

static int spill_flush(hybmem_pool_t *p) {
    if (p->spill_fd < 0 || p->coalesce_len == 0) return 0;
    size_t sent = 0;
    while (sent < p->coalesce_len) {
        ssize_t w = pwrite(p->spill_fd, p->coalesce_buf + sent,
                           p->coalesce_len - sent,
                           (off_t)(p->spill_base_off + sent));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    p->stats.spill_bytes_written += p->coalesce_len;
    p->stats.spill_flushes++;
    p->spill_base_off += p->coalesce_len;
    p->coalesce_len = 0;
    return 0;
}

int hybmem_enable_arena(hybmem_pool_t *pool, size_t arena_bytes) {
    if (!pool || pool->arena_enabled || arena_bytes < 16384 ||
        arena_bytes > SIZE_MAX / 60) return -1;
    /* Split arena for realistic mixed RAM workloads: 10% 512B, 15% 1024B, 15% 2048B, 60% 4096B */
    static const uint32_t pct[HYB_NUM_CLASSES] = { 10, 15, 15, 60 };
    size_t total = 0;
    uint32_t caps[HYB_NUM_CLASSES];
    for (int c = 0; c < HYB_NUM_CLASSES; c++) {
        size_t share = (arena_bytes * pct[c]) / 100;
        size_t count = share / g_slab_sizes[c];
        if (count > UINT32_MAX) return -1;
        caps[c] = (uint32_t)count;
        total += (size_t)caps[c] * g_slab_sizes[c];
    }
    uint8_t *buf = aligned_alloc(HYBMEM_PAGE_SIZE, (total + HYBMEM_PAGE_SIZE - 1) & ~(size_t)(HYBMEM_PAGE_SIZE - 1));
    if (!buf) return -1;

    uint32_t *freelists[HYB_NUM_CLASSES];
    for (int c = 0; c < HYB_NUM_CLASSES; c++) {
        freelists[c] = malloc(caps[c] * sizeof(*freelists[c]));
        if (!freelists[c]) {
            for (int k = 0; k < c; k++) free(freelists[k]);
            free(buf);
            return -1;
        }
        for (uint32_t i = 0; i < caps[c]; i++)
            freelists[c][i] = caps[c] - 1 - i;
    }

    uint8_t *cur = buf;
    for (int c = 0; c < HYB_NUM_CLASSES; c++) {
        pool->slab_cap[c] = caps[c];
        pool->slab_base[c] = cur;
        pool->slab_free[c] = freelists[c];
        pool->slab_free_top[c] = caps[c];
        cur += (size_t)caps[c] * g_slab_sizes[c];
    }
    pool->arena_buf = buf;
    pool->arena_enabled = 1;
    pool->stats.arena_cap_bytes = total;
    pool->stats.arena_used_bytes = 0;
    return 0;
}

static uint8_t *arena_alloc_obj(hybmem_pool_t *p, size_t sz, int8_t *out_cls, uint32_t *out_idx) {
    int start = 0;
    while (start < HYB_NUM_CLASSES && g_slab_sizes[start] < sz) start++;
    for (int c = start; c < HYB_NUM_CLASSES; c++) {
        if (p->slab_free_top[c] > 0) {
            uint32_t idx = p->slab_free[c][--p->slab_free_top[c]];
            *out_cls = (int8_t)c;
            *out_idx = idx;
            p->stats.arena_used_bytes += g_slab_sizes[c];
            p->stats.arena_allocs++;
            return p->slab_base[c] + (size_t)idx * g_slab_sizes[c];
        }
    }
    return NULL;
}

static void obj_free_mem(hybmem_pool_t *p, hyb_obj_t *obj) {
    if (!obj->data) return;
    if (obj->slab_cls >= 0) {
        int c = obj->slab_cls;
        p->slab_free[c][p->slab_free_top[c]++] = obj->slab_idx;
        p->stats.arena_used_bytes -= g_slab_sizes[c];
    } else {
        free(obj->data);
    }
    obj->data = NULL;
    obj->slab_cls = -1;
}

static void spill_reclaim_slot(hybmem_pool_t *p, uint64_t spill_off) {
    if (p->spill_fd < 0 || !p->spill_free) return;
    uint32_t slot = (uint32_t)(spill_off / HYBMEM_PAGE_SIZE);
    if (p->spill_free_top < p->spill_free_cap) {
        p->spill_free[p->spill_free_top++] = slot;
    }
    if (p->stats.spill_slots_used > 0) p->stats.spill_slots_used--;
}

static int spill_evict_one(hybmem_pool_t *p, int prefer_raw) {
    if (p->spill_fd < 0 || p->next_obj == 0) return 0;
    for (size_t step = 0; step < p->next_obj; step++) {
        size_t id = (p->evict_cursor + step) % p->next_obj;
        hyb_obj_t *obj = &p->objs[id];
        if (obj->refcount == 0 || obj->spilled || !obj->data) continue;
        if (prefer_raw && obj->mode != HYBMEM_MODE_RAW) continue;

        uint32_t slot;
        if (p->spill_free_top > 0) {
            /* Reuse a reclaimed 4KB slot -> zero monotonic disk growth! */
            slot = p->spill_free[--p->spill_free_top];
            uint64_t off = (uint64_t)slot * HYBMEM_PAGE_SIZE;
            if (off >= p->spill_base_off &&
                off + HYBMEM_PAGE_SIZE <= p->spill_base_off + p->coalesce_len) {
                /* CRITICAL FIX: slot is still resident in unflushed coalesce_buf!
                 * Overwrite in-memory buffer directly so decode_obj & spill_flush stay coherent. */
                uint8_t *dst = p->coalesce_buf + (off - p->spill_base_off);
                memcpy(dst, obj->data, obj->size);
                if (obj->size < HYBMEM_PAGE_SIZE) {
                    memset(dst + obj->size, 0, HYBMEM_PAGE_SIZE - obj->size);
                }
            } else {
                size_t sent = 0;
                while (sent < obj->size) {
                    ssize_t w = pwrite(p->spill_fd, obj->data + sent,
                                       obj->size - sent, (off_t)(off + sent));
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) {
                        p->spill_free[p->spill_free_top++] = slot;
                        return -1;
                    }
                    sent += (size_t)w;
                }
                p->stats.spill_bytes_written += obj->size;
            }
            p->stats.spill_slots_reused++;
            obj->spill_off = off;
        } else {
            /* Append path: 256KB sequential write-coalescing! */
            if (p->coalesce_len + HYBMEM_PAGE_SIZE > SPILL_COALESCE_BYTES) {
                if (spill_flush(p) != 0) return -1;
            }
            slot = p->spill_next_slot++;
            memcpy(p->coalesce_buf + p->coalesce_len, obj->data, obj->size);
            if (obj->size < HYBMEM_PAGE_SIZE) {
                memset(p->coalesce_buf + p->coalesce_len + obj->size, 0,
                       HYBMEM_PAGE_SIZE - obj->size);
            }
            obj->spill_off = p->spill_base_off + p->coalesce_len;
            p->coalesce_len += HYBMEM_PAGE_SIZE;
        }

        p->stats.spill_slots_used++;
        if (p->stats.spill_slots_used > p->stats.spill_slots_peak) {
            p->stats.spill_slots_peak = p->stats.spill_slots_used;
        }
        obj_free_mem(p, obj);
        obj->spilled = 1;
        p->stats.stored_bytes -= obj->size;
        p->stats.count_spilled++;
        p->evict_cursor = (id + 1) % p->next_obj;
        return 1;
    }
    return 0;
}

static void maybe_evict_for_budget(hybmem_pool_t *p) {
    if (p->spill_fd < 0 || p->ram_budget_bytes == 0) return;
    while (p->stats.stored_bytes > p->ram_budget_bytes) {
        /* Smart entropy-aware eviction: spill incompressible RAW pages FIRST! */
        int r = spill_evict_one(p, 1);
        if (r == 0) r = spill_evict_one(p, 0);
        if (r <= 0) break;
    }
}

int hybmem_enable_spill(hybmem_pool_t *pool, const char *spill_path, size_t ram_budget_bytes) {
    if (!pool || pool->spill_fd >= 0 || !spill_path || ram_budget_bytes == 0) return -1;
    uint8_t *cb = aligned_alloc(HYBMEM_PAGE_SIZE, SPILL_COALESCE_BYTES);
    uint32_t *fl = malloc(pool->max_pages * sizeof(uint32_t));
    if (!cb || !fl) { free(cb); free(fl); return -1; }

    int fd = open(spill_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat statbuf;
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0 || fstat(fd, &statbuf) != 0 ||
        !S_ISREG(statbuf.st_mode) || statbuf.st_size != 0) {
        if (fd >= 0) close(fd);
        free(cb);
        free(fl);
        return -1;
    }
    pool->spill_fd = fd;
    pool->coalesce_buf = cb;
    pool->spill_free = fl;
    pool->spill_free_top = 0;
    pool->spill_free_cap = pool->max_pages;
    pool->spill_next_slot = 0;
    pool->coalesce_len = 0;
    pool->spill_base_off = 0;
    pool->ram_budget_bytes = ram_budget_bytes;
    pool->evict_cursor = 0;
    return 0;
}

static int decode_obj(hybmem_pool_t *p, const hyb_obj_t *obj, uint8_t *dst4k) {
    if (obj->size == 0 || obj->size > HYBMEM_PAGE_SIZE) return -1;
    const uint8_t *src = obj->data;
    uint8_t tmp[HYBMEM_PAGE_SIZE];
    if (obj->spilled) {
        if (obj->spill_off >= p->spill_base_off &&
            obj->spill_off + obj->size <= p->spill_base_off + p->coalesce_len) {
            /* Still warm in the 256KB coalescing buffer! Zero SSD I/O! */
            src = p->coalesce_buf + (obj->spill_off - p->spill_base_off);
        } else {
            size_t got = 0;
            while (got < obj->size) {
                ssize_t r = pread(p->spill_fd, tmp + got, obj->size - got,
                                  (off_t)(obj->spill_off + got));
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) return -1;
                got += (size_t)r;
            }
            p->stats.spill_bytes_read += obj->size;
            src = tmp;
        }
    }
    if (!src) return -1;
    if (obj->mode == HYBMEM_MODE_RAW) {
        if (obj->size != HYBMEM_PAGE_SIZE) return -1;
        memcpy(dst4k, src, HYBMEM_PAGE_SIZE);
        return 0;
    } else if (obj->mode == HYBMEM_MODE_BASEZERO) {
        return basezero_decompress(src, obj->size, dst4k);
    } else if (obj->mode == HYBMEM_MODE_ZSTD) {
        size_t r = ZSTD_decompressDCtx(p->dctx, dst4k, HYBMEM_PAGE_SIZE, src, obj->size);
        return (ZSTD_isError(r) || r != HYBMEM_PAGE_SIZE) ? -1 : 0;
    } else if (obj->mode == HYBMEM_MODE_LZAV) {
        int r = lzav_decompress(src, dst4k, (int)obj->size, HYBMEM_PAGE_SIZE);
        return (r == HYBMEM_PAGE_SIZE) ? 0 : -1;
    }
    return -1;
}

static void dedup_rehash(hybmem_pool_t *p) {
    size_t cap = p->dedup_cap;
    size_t mask = cap - 1;
    dedup_ent_t *fresh = malloc(cap * sizeof(dedup_ent_t));
    if (!fresh) return;
    for (size_t i = 0; i < cap; i++) fresh[i].obj_id = -1;
    for (size_t i = 0; i < cap; i++) {
        if (p->dedup[i].obj_id >= 0) {
            size_t idx = (size_t)p->dedup[i].hash & mask;
            while (fresh[idx].obj_id >= 0) idx = (idx + 1) & mask;
            fresh[idx] = p->dedup[i];
        }
    }
    free(p->dedup);
    p->dedup = fresh;
    p->dedup_tombstones = 0;
}

static void dedup_remove(hybmem_pool_t *p, uint64_t h, int32_t obj_id) {
    size_t mask = p->dedup_cap - 1;
    size_t idx = (size_t)h & mask;
    for (size_t probe = 0; probe < p->dedup_cap; probe++) {
        dedup_ent_t *e = &p->dedup[(idx + probe) & mask];
        if (e->obj_id == obj_id) {
            e->obj_id = -2; /* tombstone */
            p->dedup_tombstones++;
            if (p->dedup_tombstones > p->dedup_cap / 4) dedup_rehash(p);
            return;
        }
        if (e->obj_id == -1) return;
    }
}

static void dedup_insert(hybmem_pool_t *p, uint64_t h, int32_t obj_id) {
    size_t mask = p->dedup_cap - 1;
    size_t idx = (size_t)h & mask;
    for (size_t probe = 0; probe < p->dedup_cap; probe++) {
        dedup_ent_t *e = &p->dedup[(idx + probe) & mask];
        if (e->obj_id < 0) {
            if (e->obj_id == -2 && p->dedup_tombstones > 0) p->dedup_tombstones--;
            e->hash = h;
            e->obj_id = obj_id;
            return;
        }
    }
}

static int32_t dedup_lookup(hybmem_pool_t *p, uint64_t h, const uint8_t *src4k) {
    size_t mask = p->dedup_cap - 1;
    size_t idx = (size_t)h & mask;
    for (size_t probe = 0; probe < p->dedup_cap; probe++) {
        dedup_ent_t *e = &p->dedup[(idx + probe) & mask];
        if (e->obj_id == -1) return -1;
        if (e->obj_id >= 0 && e->hash == h) {
            hyb_obj_t *obj = &p->objs[e->obj_id];
            if (decode_obj(p, obj, p->verify_buf) == 0 &&
                memcmp(p->verify_buf, src4k, HYBMEM_PAGE_SIZE) == 0) {
                return e->obj_id;
            }
        }
    }
    return -1;
}

static void release_slot(hybmem_pool_t *p, hyb_slot_t *s) {
    if (s->mode == HYBMEM_MODE_EMPTY) return;
    p->stats.live_pages--;
    if (s->mode == HYBMEM_MODE_ZERO) {
        p->stats.count_zero--;
    } else if (s->mode == HYBMEM_MODE_DEDUP) {
        p->stats.count_dedup--;
        hyb_obj_t *obj = &p->objs[s->obj_id];
        if (--obj->refcount == 0) {
            if (!(p->disabled_features & HYBMEM_DISABLE_DEDUP))
                dedup_remove(p, obj->hash, s->obj_id);
            if (obj->spilled) {
                spill_reclaim_slot(p, obj->spill_off);
                p->stats.count_spilled--;
                obj->spilled = 0;
            } else {
                p->stats.stored_bytes -= obj->size;
            }
            obj_free_mem(p, obj);
            obj->size = 0;
            p->free_objs[p->free_top++] = s->obj_id;
        }
    } else {
        hyb_obj_t *obj = &p->objs[s->obj_id];
        if (s->mode == HYBMEM_MODE_RAW) p->stats.count_raw_bypass--;
        else if (s->mode == HYBMEM_MODE_BASEZERO) p->stats.count_basezero--;
        else if (s->mode == HYBMEM_MODE_ZSTD) p->stats.count_zstd--;
        else if (s->mode == HYBMEM_MODE_LZAV) p->stats.count_lzav--;
        if (--obj->refcount == 0) {
            if (!(p->disabled_features & HYBMEM_DISABLE_DEDUP))
                dedup_remove(p, obj->hash, s->obj_id);
            if (obj->spilled) {
                spill_reclaim_slot(p, obj->spill_off);
                p->stats.count_spilled--;
                obj->spilled = 0;
            } else {
                p->stats.stored_bytes -= obj->size;
            }
            obj_free_mem(p, obj);
            obj->size = 0;
            p->free_objs[p->free_top++] = s->obj_id;
        }
    }
    s->mode = HYBMEM_MODE_EMPTY;
    s->obj_id = -1;
}

static void hot_invalidate(hybmem_pool_t *p, size_t page_id) {
    if (p->hot_cap == 0 || !p->hot_slot_of) return;
    int32_t hs = p->hot_slot_of[page_id];
    if (hs >= 0) {
        p->hot_page_ids[hs] = (size_t)-1;
        p->hot_ref[hs] = 0;
        p->hot_slot_of[page_id] = -1;
        p->hot_free[p->hot_free_top++] = (uint32_t)hs; /* O(1) hole reuse */
    }
    p->hot_read_cnt[page_id] = 0;
}

static void hot_promote(hybmem_pool_t *p, size_t page_id, const uint8_t *src4k) {
    if (p->hot_cap == 0 || p->hot_slot_of[page_id] >= 0) return;
    size_t slot;
    if (p->hot_free_top > 0) {
        slot = p->hot_free[--p->hot_free_top];          /* 1. immediate hole reuse */
    } else if (p->hot_count < p->hot_cap) {
        slot = p->hot_count++;                          /* 2. cold fill */
    } else {
        for (;;) {                                      /* 3. Clock second-chance */
            size_t cand = p->hot_hand;
            p->hot_hand = (p->hot_hand + 1) % p->hot_cap;
            if (p->hot_page_ids[cand] == (size_t)-1) { slot = cand; break; }
            if (p->hot_ref[cand]) { p->hot_ref[cand] = 0; continue; }
            p->hot_slot_of[p->hot_page_ids[cand]] = -1;
            slot = cand;
            break;
        }
    }
    p->hot_page_ids[slot] = page_id;
    p->hot_ref[slot] = 0; /* SIEVE (NSDI'24) quick demotion: only hits earn visited=1! */
    p->hot_slot_of[page_id] = (int32_t)slot;
    memcpy(p->hot_data + slot * HYBMEM_PAGE_SIZE, src4k, HYBMEM_PAGE_SIZE);
    p->stats.hot_promotions++;
}

int hybmem_set_codec(hybmem_pool_t *pool, hybmem_codec_t codec) {
    if (!pool || (codec != HYBMEM_CODEC_LZAV && codec != HYBMEM_CODEC_ZSTD)) return -1;
    pool->codec = codec;
    return 0;
}

int hybmem_set_disabled_features(hybmem_pool_t *pool, unsigned flags) {
    const unsigned allowed = HYBMEM_DISABLE_ZERO | HYBMEM_DISABLE_DEDUP |
                             HYBMEM_DISABLE_ENTROPY_GATE | HYBMEM_DISABLE_BASEZERO;
    if (!pool || (flags & ~allowed) || pool->stats.live_pages != 0) return -1;
    pool->disabled_features = flags;
    return 0;
}

int hybmem_enable_hot_cache(hybmem_pool_t *pool, size_t max_hot_pages) {
    if (!pool || max_hot_pages == 0) return -1;
    if (max_hot_pages > pool->max_pages) max_hot_pages = pool->max_pages;

    size_t   *pids = malloc(max_hot_pages * sizeof(size_t));
    uint8_t  *data = aligned_alloc(HYBMEM_PAGE_SIZE, max_hot_pages * HYBMEM_PAGE_SIZE);
    int32_t  *sof  = malloc(pool->max_pages * sizeof(int32_t));
    uint8_t  *cnt  = calloc(pool->max_pages, 1);
    uint8_t  *href = calloc(max_hot_pages, 1);
    uint32_t *hfr  = malloc(max_hot_pages * sizeof(uint32_t));
    if (!pids || !data || !sof || !cnt || !href || !hfr) {
        free(pids); free(data); free(sof); free(cnt); free(href); free(hfr);
        return -1;
    }
    for (size_t i = 0; i < max_hot_pages; i++) pids[i] = (size_t)-1;
    for (size_t i = 0; i < pool->max_pages; i++) sof[i] = -1;

    free(pool->hot_page_ids); free(pool->hot_data);
    free(pool->hot_slot_of);  free(pool->hot_read_cnt);
    free(pool->hot_ref);      free(pool->hot_free);
    pool->hot_cap = max_hot_pages;
    pool->hot_count = 0;
    pool->hot_hand = 0;
    pool->hot_free_top = 0;
    pool->hot_page_ids = pids;
    pool->hot_data = data;
    pool->hot_slot_of = sof;
    pool->hot_read_cnt = cnt;
    pool->hot_ref = href;
    pool->hot_free = hfr;
    pool->stats.hot_cap_pages = max_hot_pages;
    return 0;
}

int hybmem_put_page(hybmem_pool_t *pool, size_t page_id, const uint8_t *src4k) {
    if (!pool || !src4k || page_id >= pool->max_pages) return -1;
    uint64_t t0 = now_ns();
    hyb_slot_t *s = &pool->slots[page_id];

    /* Tier 0a: All-zero page (0 bytes stored) */
    if (!(pool->disabled_features & HYBMEM_DISABLE_ZERO) && page_is_all_zero(src4k)) {
        hot_invalidate(pool, page_id);
        release_slot(pool, s);
        s->mode = HYBMEM_MODE_ZERO;
        s->obj_id = -1;
        pool->stats.live_pages++;
        pool->stats.count_zero++;
        pool->stats.total_put_ns += (now_ns() - t0);
        pool->stats.puts++;
        return 0;
    }

    /* Tier 0b: Exact SSE4.2 CRC32C same-page deduplication (0 extra bytes).
     * Hardware CRC32C costs ~20ns/page and avoids missing duplicate bursts
     * after long unique streams (e.g. copying two identical 56MB files). */
    int dedup_enabled = !(pool->disabled_features & HYBMEM_DISABLE_DEDUP);
    uint64_t h = dedup_enabled ? hash_page(src4k) : 0;
    int32_t dup_id = dedup_enabled ? dedup_lookup(pool, h, src4k) : -1;
    if (dup_id >= 0) {
        if (s->mode == HYBMEM_MODE_EMPTY || s->obj_id != dup_id) {
            pool->objs[dup_id].refcount++;
            hot_invalidate(pool, page_id);
            release_slot(pool, s);
            s->mode = HYBMEM_MODE_DEDUP;
            s->obj_id = dup_id;
            pool->stats.live_pages++;
            pool->stats.count_dedup++;
        }
        pool->stats.total_put_ns += (now_ns() - t0);
        pool->stats.puts++;
        return 0;
    }

    hyb_obj_t *old = NULL;
    if (s->mode != HYBMEM_MODE_EMPTY && s->mode != HYBMEM_MODE_ZERO)
        old = &pool->objs[s->obj_id];
    if (pool->free_top == 0 && pool->next_obj == pool->obj_cap &&
        (!old || old->refcount != 1)) return -1;

    uint8_t mode = HYBMEM_MODE_RAW;
    const uint8_t *payload = src4k;
    size_t payload_sz = HYBMEM_PAGE_SIZE;

    /* Tier 1: EntropyGate (early-exit 256B probe, threshold 150) */
    if ((pool->disabled_features & HYBMEM_DISABLE_ENTROPY_GATE) ||
        hybmem_sample_distinct(src4k, ENTROPY_THRESHOLD) < ENTROPY_THRESHOLD) {
        /* Tier 2: BaseZero ONLY if first 64B looks sparse/signed-int16-delta */
        size_t bz_sz = HYBMEM_PAGE_SIZE;
        if (!(pool->disabled_features & HYBMEM_DISABLE_BASEZERO) && looks_sparse_or_ptr(src4k)) {
            bz_sz = basezero_compress(src4k, pool->scratch);
        }
        if (bz_sz <= (HYBMEM_PAGE_SIZE * 55) / 100) {
            mode = HYBMEM_MODE_BASEZERO;
            payload = pool->scratch;
            payload_sz = bz_sz;
        } else if (pool->codec == HYBMEM_CODEC_LZAV) {
            /* Tier 3 (default): zero-malloc LZAV 7.2 via reusable pool->lzav_ht (L1/L2 hot!) */
            int bound = lzav_compress_bound(HYBMEM_PAGE_SIZE);
            int dmax = bound <= (int)sizeof(pool->scratch) ? bound : (int)sizeof(pool->scratch);
            int lsz = lzav_compress(src4k, pool->scratch, HYBMEM_PAGE_SIZE, dmax,
                                    pool->lzav_ht, (int)sizeof(pool->lzav_ht), 6);
            if (lsz > 0 && lsz < HYBMEM_PAGE_SIZE) {
                mode = HYBMEM_MODE_LZAV;
                payload = pool->scratch;
                payload_sz = (size_t)lsz;
            }
        } else {
            /* Tier 3 (opt-in): zstd fast=2 with stripped frame header */
            size_t zsz = ZSTD_compress2(pool->cctx, pool->scratch,
                                        HYBMEM_PAGE_SIZE + 128,
                                        src4k, HYBMEM_PAGE_SIZE);
            if (!ZSTD_isError(zsz) && zsz < HYBMEM_PAGE_SIZE) {
                mode = HYBMEM_MODE_ZSTD;
                payload = pool->scratch;
                payload_sz = zsz;
            }
        }
    }

    uint8_t *copy = NULL;
    int8_t slab_cls = -1;
    uint32_t slab_idx = 0;
    if (pool->arena_enabled) {
        copy = arena_alloc_obj(pool, payload_sz, &slab_cls, &slab_idx);
        /* A full class can still overwrite an exclusive slot of sufficient size. */
        if (!copy && old && old->refcount == 1 && old->data && old->slab_cls >= 0 &&
            payload_sz <= g_slab_sizes[old->slab_cls]) {
            copy = old->data;
            slab_cls = old->slab_cls;
            slab_idx = old->slab_idx;
            old->data = NULL;
        }
    } else {
        copy = malloc(payload_sz);
    }
    if (!copy) return -1;
    memcpy(copy, payload, payload_sz);

    hot_invalidate(pool, page_id);
    release_slot(pool, s);
    int32_t obj_id = pool->free_top ? pool->free_objs[--pool->free_top]
                                    : (int32_t)pool->next_obj++;

    hyb_obj_t *obj = &pool->objs[obj_id];
    obj->hash = h;
    obj->data = copy;
    obj->size = (uint32_t)payload_sz;
    obj->refcount = 1;
    obj->mode = mode;
    obj->spilled = 0;
    obj->slab_cls = slab_cls;
    obj->slab_idx = slab_idx;
    obj->spill_off = 0;

    if (dedup_enabled) dedup_insert(pool, h, obj_id);

    s->mode = mode;
    s->obj_id = obj_id;
    pool->stats.live_pages++;
    pool->stats.stored_bytes += payload_sz;
    switch (mode) {
    case HYBMEM_MODE_BASEZERO: pool->stats.count_basezero++; break;
    case HYBMEM_MODE_ZSTD: pool->stats.count_zstd++; break;
    case HYBMEM_MODE_LZAV: pool->stats.count_lzav++; break;
    default: pool->stats.count_raw_bypass++; break;
    }
    maybe_evict_for_budget(pool);
    pool->stats.total_put_ns += (now_ns() - t0);
    pool->stats.puts++;
    return 0;
}

int hybmem_read_page(hybmem_pool_t *pool, size_t page_id, uint8_t *dst4k) {
    if (!pool || !dst4k || page_id >= pool->max_pages) return -EINVAL;
    uint64_t t0 = now_ns();

    hyb_slot_t *s = &pool->slots[page_id];
    if (s->mode == HYBMEM_MODE_EMPTY) return -ENOENT;

    /* Fast path: Hot-4KB Clock cache hit (~0.3us memcpy, sets second-chance ref-bit!) */
    if (pool->hot_cap > 0 && pool->hot_slot_of[page_id] >= 0) {
        size_t hs = (size_t)pool->hot_slot_of[page_id];
        pool->hot_ref[hs] = 1;
        memcpy(dst4k, pool->hot_data + hs * HYBMEM_PAGE_SIZE, HYBMEM_PAGE_SIZE);
        pool->stats.hot_hits++;
        pool->stats.total_get_ns += (now_ns() - t0);
        pool->stats.gets++;
        return 0;
    }

    int rc = 0;
    if (s->mode == HYBMEM_MODE_ZERO) {
        memset(dst4k, 0, HYBMEM_PAGE_SIZE);
    } else {
        rc = decode_obj(pool, &pool->objs[s->obj_id], dst4k);
    }
    if (rc == 0 && pool->hot_cap > 0) {
        pool->stats.hot_misses++;
        if (pool->hot_read_cnt[page_id] < 255) pool->hot_read_cnt[page_id]++;
        if (pool->hot_read_cnt[page_id] >= 2) hot_promote(pool, page_id, dst4k);
    }
    pool->stats.total_get_ns += (now_ns() - t0);
    pool->stats.gets++;
    return rc == 0 ? 0 : -EIO;
}

int hybmem_get_page(hybmem_pool_t *pool, size_t page_id, uint8_t *dst4k) {
    return hybmem_read_page(pool, page_id, dst4k) == 0 ? 0 : -1;
}

int hybmem_free_page(hybmem_pool_t *pool, size_t page_id) {
    if (!pool || page_id >= pool->max_pages) return -1;
    hot_invalidate(pool, page_id);
    release_slot(pool, &pool->slots[page_id]);
    return 0;
}

void hybmem_get_stats(const hybmem_pool_t *pool, hybmem_stats_t *out) {
    if (!pool || !out) return;
    *out = pool->stats;
    out->logical_bytes = out->live_pages * HYBMEM_PAGE_SIZE;
    size_t meta = sizeof(*pool) + ZSTD_sizeof_CCtx(pool->cctx) + ZSTD_sizeof_DCtx(pool->dctx)
                + pool->max_pages * (sizeof(hyb_slot_t) + sizeof(hyb_obj_t) + sizeof(int32_t))
                + pool->dedup_cap * sizeof(dedup_ent_t);
    if (pool->spill_fd >= 0) {
        meta += SPILL_COALESCE_BYTES + pool->spill_free_cap * sizeof(uint32_t);
    }
    if (pool->arena_enabled) {
        for (int c = 0; c < HYB_NUM_CLASSES; c++) {
            meta += (size_t)pool->slab_cap[c] * sizeof(uint32_t);
        }
        if (pool->stats.arena_used_bytes > pool->stats.stored_bytes) {
            meta += (size_t)(pool->stats.arena_used_bytes - pool->stats.stored_bytes);
        }
    }
    if (pool->hot_cap > 0) {
        meta += pool->hot_cap * (HYBMEM_PAGE_SIZE + sizeof(size_t) + sizeof(uint8_t) + sizeof(uint32_t))
              + pool->max_pages * (sizeof(int32_t) + 1);
    }
    out->metadata_bytes = meta;
    out->effective_ratio = (out->stored_bytes > 0)
        ? (double)out->logical_bytes / (double)out->stored_bytes
        : 0.0;
    out->total_ram_ratio = (out->stored_bytes + meta > 0)
        ? (double)out->logical_bytes / (double)(out->stored_bytes + meta)
        : 0.0;
}
