// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_blk.c — Standalone Linux 7.0 blk-mq compressed RAM/swap block driver (v2)
 *
 * Exposes /dev/hybmem0 powered by the zero-malloc hybmem pipeline:
 *   Tier 0 : Fast 1-word-guarded all-zero check (0 bytes stored)
 *   Tier 1 : EntropyGate (4x64B stripe bitmap, early-exit >= 150) -> RAW
 *   Tier 2 : BaseZero (2-bit BDI + Zero-Mask + s16 delta, <= 2048 B)
 *   Tier 3 : Kernel LZ4 (default, ~2.2x faster than LZAV) or LZAV 7.2 (codec=lzav)
 *   Fallback: RAW (4096 B)
 *
 * v2 improvements over v1:
 *   - Default codec=lz4 (LZ4_compress_default / LZ4_decompress_safe)
 *   - 8-class kmem_cache slab pool (256..4096 B) instead of power-of-2 kmalloc()
 *   - Honest alloc_bytes & real_ratio_x100 accounting in /sys/kernel/hybmem/stats
 *   - 1-word guard skips full 4 KB memchr_inv scan on non-zero pages
 *   - Non-blocking GFP_ATOMIC alloc under ctx->lock (deadlock-proof under kswapd)
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/highmem.h>
#include <linux/bitops.h>
#include <linux/string.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/lz4.h>

/* Override LZAV malloc/free for strict kernel compatibility (unused on extbuf path) */
#define LZAV_MALLOC(s, T) ((T *)kvzalloc((s), GFP_NOIO))
#define LZAV_FREE(p)      kvfree(p)
#define LZAV_NS_CUSTOM    1
#undef noinline
#include "../lzav.h"
#define noinline __attribute__((__noinline__))

#define HB_PAGE_SIZE      4096
#define HB_WORDS          (HB_PAGE_SIZE / 8)
#define HB_SECTORS_PER_PG (HB_PAGE_SIZE >> SECTOR_SHIFT)
#define HB_ENTROPY_THR    150
#define HB_LZAV_EXTBUF_SZ 16384
#define HB_COMP_BUF_SZ    (HB_PAGE_SIZE + 1024)
#define HB_LOCK_STRIPES   64
#define HB_LOCK_MASK      (HB_LOCK_STRIPES - 1)
#define HB_NUM_POOLS      8
#define HB_POOL_NONE      0xff

static const size_t hb_pool_sizes[HB_NUM_POOLS] = {
	256, 512, 768, 1024, 1536, 2048, 3072, 4096
};

static const char *const hb_pool_names[HB_NUM_POOLS] = {
	"hybmem_256", "hybmem_512", "hybmem_768", "hybmem_1024",
	"hybmem_1536", "hybmem_2048", "hybmem_3072", "hybmem_4096"
};

static inline u8 hb_pick_pool(unsigned int len)
{
	int i;

	for (i = 0; i < HB_NUM_POOLS; i++) {
		if (len <= hb_pool_sizes[i])
			return (u8)i;
	}
	return HB_NUM_POOLS - 1;
}

enum hb_tag {
	HB_TAG_EMPTY    = 0,
	HB_TAG_ZERO     = 1,
	HB_TAG_RAW      = 2,
	HB_TAG_BASEZERO = 3,
	HB_TAG_LZAV     = 4,
	HB_TAG_LZ4      = 5,
};

struct hb_slot {
	u8  *data;
	u16  len;
	u8   tag;
	u8   pool_idx;
};

struct hb_ctx {
	struct mutex lock;
	u8 *wrkmem;   /* LZ4_MEM_COMPRESS or HB_LZAV_EXTBUF_SZ */
	u8 *comp_buf;
	u8 *page_buf;
};

struct hb_dev {
	struct blk_mq_tag_set tag_set;
	struct gendisk       *disk;
	struct hb_slot       *slots;
	struct kmem_cache    *pools[HB_NUM_POOLS];
	struct mutex          slot_locks[HB_LOCK_STRIPES];
	struct hb_ctx        *ctxs;
	unsigned int          num_ctxs;
	unsigned long         num_pages;
	unsigned int          disksize_mb;
	int                   major;
	bool                  use_lzav;

	atomic64_t live_pages;
	atomic64_t orig_bytes;
	atomic64_t compr_bytes;
	atomic64_t alloc_bytes;
	atomic64_t zero_pages;
	atomic64_t raw_pages;
	atomic64_t bz_pages;
	atomic64_t lz4_pages;
	atomic64_t lzav_pages;
	atomic64_t discards;
	atomic64_t read_reqs;
	atomic64_t write_reqs;
	atomic64_t alloc_fails;
};

static unsigned int disksize_mb = 1024;
module_param(disksize_mb, uint, 0444);
MODULE_PARM_DESC(disksize_mb, "Virtual disk size in MiB (default: 1024)");

static char *codec = "lz4";
module_param(codec, charp, 0444);
MODULE_PARM_DESC(codec, "Tier-3 codec: 'lz4' (default, fast) or 'lzav' (higher ratio)");

static struct hb_dev *g_hb;
static struct kobject *g_hb_kobj;

static inline int hb_entropy_distinct_256(const u8 *p)
{
	u64 bm[4] = { 0, 0, 0, 0 };
	static const int offsets[4] = { 0, 1024, 2048, 3072 };
	int s, j;

	for (s = 0; s < 4; s++) {
		const u8 *q = p + offsets[s];

		for (j = 0; j < 64; j++) {
			u8 b = q[j];

			bm[b >> 6] |= (1ULL << (b & 63));
		}
		if (s >= 2 &&
		    (hweight64(bm[0]) + hweight64(bm[1]) +
		     hweight64(bm[2]) + hweight64(bm[3])) >= HB_ENTROPY_THR)
			return HB_ENTROPY_THR;
	}
	return hweight64(bm[0]) + hweight64(bm[1]) +
	       hweight64(bm[2]) + hweight64(bm[3]);
}

static inline int hb_looks_sparse_or_ptr(const u8 *p)
{
	const u64 *w = (const u64 *)p;
	u64 base = 0;
	int zeros = 0, deltas = 0, i;

	for (i = 0; i < 8; i++) {
		u64 v = w[i];

		if (v == 0) {
			zeros++;
		} else if (base == 0) {
			base = v;
		} else {
			s64 diff = (s64)(v - base);

			if (diff >= -32768 && diff <= 32767)
				deltas++;
		}
	}
	return (zeros >= 2 || deltas >= 2);
}

static size_t hb_basezero_encode_4k(const u8 *src, u8 *dst, size_t dmax)
{
	const u64 *in = (const u64 *)src;
	u64 base = 0;
	u8 *tags, *out, *end;
	int i, k;

	if (dmax < 8 + 128)
		return 0;

	for (i = 0; i < HB_WORDS; i++) {
		if (in[i] != 0) {
			base = in[i];
			break;
		}
	}

	memcpy(dst, &base, 8);
	tags = dst + 8;
	out  = tags + 128;
	end  = dst + dmax;

	for (i = 0; i < HB_WORDS; i += 4) {
		u8 tbyte = 0;

		for (k = 0; k < 4; k++) {
			u64 v = in[i + k];
			u8 code;

			if (v == 0) {
				code = 0;
			} else if (v == base) {
				code = 1;
			} else {
				s64 diff = (s64)(v - base);

				if (diff >= -32768 && diff <= 32767) {
					s16 d = (s16)diff;

					if (out + 2 > end)
						return 0;
					memcpy(out, &d, 2);
					out += 2;
					code = 2;
				} else {
					if (out + 8 > end)
						return 0;
					memcpy(out, &v, 8);
					out += 8;
					code = 3;
				}
			}
			tbyte |= (u8)(code << (k * 2));
		}
		tags[i >> 2] = tbyte;
	}
	return (size_t)(out - dst);
}

static int hb_basezero_decode_4k(const u8 *src, unsigned int slen, u8 *dst)
{
	u64 base;
	const u8 *tags, *in, *end;
	u64 *out = (u64 *)dst;
	int i, k;

	if (slen < 8 + 128)
		return -EINVAL;

	memcpy(&base, src, 8);
	tags = src + 8;
	in   = tags + 128;
	end  = src + slen;

	for (i = 0; i < HB_WORDS; i += 4) {
		u8 tbyte = tags[i >> 2];

		for (k = 0; k < 4; k++) {
			u8 code = (tbyte >> (k * 2)) & 3;

			if (code == 0) {
				out[i + k] = 0;
			} else if (code == 1) {
				out[i + k] = base;
			} else if (code == 2) {
				s16 d;

				if (in + 2 > end)
					return -EINVAL;
				memcpy(&d, in, 2);
				in += 2;
				out[i + k] = base + (u64)(s64)d;
			} else {
				u64 v;

				if (in + 8 > end)
					return -EINVAL;
				memcpy(&v, in, 8);
				in += 8;
				out[i + k] = v;
			}
		}
	}
	return 0;
}

static inline void hb_pool_free(struct hb_dev *dev, u8 *ptr, u8 pool_idx)
{
	if (!ptr)
		return;
	if (pool_idx < HB_NUM_POOLS)
		kmem_cache_free(dev->pools[pool_idx], ptr);
	else
		kvfree(ptr);
}

static void hb_stat_sub(struct hb_dev *dev, u8 tag, u16 len, u8 pool_idx)
{
	if (tag == HB_TAG_EMPTY)
		return;
	atomic64_dec(&dev->live_pages);
	atomic64_sub(HB_PAGE_SIZE, &dev->orig_bytes);
	atomic64_sub(len, &dev->compr_bytes);
	if (pool_idx < HB_NUM_POOLS)
		atomic64_sub(hb_pool_sizes[pool_idx], &dev->alloc_bytes);
	else if (tag != HB_TAG_ZERO)
		atomic64_sub(len, &dev->alloc_bytes);
	switch (tag) {
	case HB_TAG_ZERO:     atomic64_dec(&dev->zero_pages); break;
	case HB_TAG_RAW:      atomic64_dec(&dev->raw_pages);  break;
	case HB_TAG_BASEZERO: atomic64_dec(&dev->bz_pages);   break;
	case HB_TAG_LZ4:      atomic64_dec(&dev->lz4_pages);  break;
	case HB_TAG_LZAV:     atomic64_dec(&dev->lzav_pages); break;
	default: break;
	}
}

static void hb_stat_add(struct hb_dev *dev, u8 tag, u16 len, u8 pool_idx)
{
	atomic64_inc(&dev->live_pages);
	atomic64_add(HB_PAGE_SIZE, &dev->orig_bytes);
	atomic64_add(len, &dev->compr_bytes);
	if (pool_idx < HB_NUM_POOLS)
		atomic64_add(hb_pool_sizes[pool_idx], &dev->alloc_bytes);
	else if (tag != HB_TAG_ZERO)
		atomic64_add(len, &dev->alloc_bytes);
	switch (tag) {
	case HB_TAG_ZERO:     atomic64_inc(&dev->zero_pages); break;
	case HB_TAG_RAW:      atomic64_inc(&dev->raw_pages);  break;
	case HB_TAG_BASEZERO: atomic64_inc(&dev->bz_pages);   break;
	case HB_TAG_LZ4:      atomic64_inc(&dev->lz4_pages);  break;
	case HB_TAG_LZAV:     atomic64_inc(&dev->lzav_pages); break;
	default: break;
	}
}

static void hb_slot_clear_locked(struct hb_dev *dev, struct hb_slot *s)
{
	if (s->tag == HB_TAG_EMPTY)
		return;
	hb_stat_sub(dev, s->tag, s->len, s->pool_idx);
	hb_pool_free(dev, s->data, s->pool_idx);
	s->data     = NULL;
	s->len      = 0;
	s->tag      = HB_TAG_EMPTY;
	s->pool_idx = HB_POOL_NONE;
}

static int hb_read_page(struct hb_dev *dev, unsigned long pfn, u8 *dst)
{
	struct hb_slot *s;
	struct mutex *lk;
	int ret = 0;

	if (pfn >= dev->num_pages)
		return -EIO;

	lk = &dev->slot_locks[pfn & HB_LOCK_MASK];
	mutex_lock(lk);
	s = &dev->slots[pfn];

	switch (s->tag) {
	case HB_TAG_EMPTY:
	case HB_TAG_ZERO:
		memset(dst, 0, HB_PAGE_SIZE);
		break;
	case HB_TAG_RAW:
		memcpy(dst, s->data, HB_PAGE_SIZE);
		break;
	case HB_TAG_BASEZERO:
		ret = hb_basezero_decode_4k(s->data, s->len, dst);
		break;
	case HB_TAG_LZ4: {
		int dec = LZ4_decompress_safe((const char *)s->data, (char *)dst,
					      (int)s->len, HB_PAGE_SIZE);

		if (dec != HB_PAGE_SIZE)
			ret = -EIO;
		break;
	}
	case HB_TAG_LZAV: {
		int dec = lzav_decompress(s->data, dst, (int)s->len, HB_PAGE_SIZE);

		if (dec != HB_PAGE_SIZE)
			ret = -EIO;
		break;
	}
	default:
		ret = -EIO;
		break;
	}

	mutex_unlock(lk);
	return ret;
}

static int hb_write_page(struct hb_dev *dev, unsigned long pfn,
			 const u8 *src, unsigned int ctx_idx)
{
	struct hb_ctx *ctx = &dev->ctxs[ctx_idx % dev->num_ctxs];
	struct hb_slot *s;
	struct mutex *lk;
	u8 tag = HB_TAG_RAW;
	const u8 *payload = src;
	unsigned int plen = HB_PAGE_SIZE;
	u8 pool_idx = HB_NUM_POOLS - 1;
	u8 *new_data = NULL;

	if (pfn >= dev->num_pages)
		return -EIO;

	/* Tier 0: 1-word guard skips full 4 KB scan on >99% of non-zero pages */
	if (*(const u64 *)src == 0 && !memchr_inv(src, 0, HB_PAGE_SIZE)) {
		lk = &dev->slot_locks[pfn & HB_LOCK_MASK];
		mutex_lock(lk);
		s = &dev->slots[pfn];
		hb_slot_clear_locked(dev, s);
		s->tag      = HB_TAG_ZERO;
		s->len      = 0;
		s->pool_idx = HB_POOL_NONE;
		hb_stat_add(dev, HB_TAG_ZERO, 0, HB_POOL_NONE);
		mutex_unlock(lk);
		return 0;
	}

	/* Tiers 1-3 under per-queue scratch mutex (zero alloc, fast) */
	mutex_lock(&ctx->lock);

	if (hb_entropy_distinct_256(src) < HB_ENTROPY_THR) {
		size_t bsz = 0;

		if (hb_looks_sparse_or_ptr(src))
			bsz = hb_basezero_encode_4k(src, ctx->comp_buf, HB_PAGE_SIZE / 2);

		if (bsz > 0 && bsz < HB_PAGE_SIZE) {
			tag = HB_TAG_BASEZERO;
			payload = ctx->comp_buf;
			plen = (unsigned int)bsz;
		} else if (!dev->use_lzav) {
			int lsz = LZ4_compress_default((const char *)src,
						       (char *)ctx->comp_buf,
						       HB_PAGE_SIZE,
						       HB_PAGE_SIZE - 1,
						       ctx->wrkmem);
			if (lsz > 0 && (unsigned int)lsz < HB_PAGE_SIZE) {
				tag = HB_TAG_LZ4;
				payload = ctx->comp_buf;
				plen = (unsigned int)lsz;
			}
		} else {
			int lsz = lzav_compress(src, ctx->comp_buf, HB_PAGE_SIZE,
						HB_COMP_BUF_SZ, ctx->wrkmem,
						HB_LZAV_EXTBUF_SZ, 6);
			if (lsz > 0 && (unsigned int)lsz < HB_PAGE_SIZE) {
				tag = HB_TAG_LZAV;
				payload = ctx->comp_buf;
				plen = (unsigned int)lsz;
			}
		}
	}

	pool_idx = hb_pick_pool(plen);
	/* Fast path: non-blocking slab alloc under ctx->lock (never stalls kswapd) */
	new_data = kmem_cache_alloc(dev->pools[pool_idx], GFP_ATOMIC | __GFP_NOWARN);
	if (new_data) {
		memcpy(new_data, payload, plen);
		mutex_unlock(&ctx->lock);
	} else {
		/* Rare fallback: release ctx->lock BEFORE blocking GFP_NOIO alloc */
		u8 *spill = NULL;

		if (tag != HB_TAG_RAW) {
			spill = kvmalloc(plen, GFP_NOWAIT | __GFP_NOWARN);
			if (spill)
				memcpy(spill, payload, plen);
		}
		mutex_unlock(&ctx->lock);

		if (tag == HB_TAG_RAW) {
			pool_idx = HB_NUM_POOLS - 1;
			new_data = kmem_cache_alloc(dev->pools[pool_idx], GFP_NOIO);
			if (new_data)
				memcpy(new_data, src, plen);
		} else if (spill) {
			pool_idx = HB_POOL_NONE;
			new_data = spill;
		} else {
			tag = HB_TAG_RAW;
			plen = HB_PAGE_SIZE;
			pool_idx = HB_NUM_POOLS - 1;
			new_data = kmem_cache_alloc(dev->pools[pool_idx], GFP_NOIO);
			if (new_data)
				memcpy(new_data, src, plen);
		}
	}

	if (!new_data) {
		atomic64_inc(&dev->alloc_fails);
		return -ENOMEM;
	}

	lk = &dev->slot_locks[pfn & HB_LOCK_MASK];
	mutex_lock(lk);
	s = &dev->slots[pfn];
	hb_slot_clear_locked(dev, s);
	s->data     = new_data;
	s->len      = (u16)plen;
	s->tag      = tag;
	s->pool_idx = pool_idx;
	hb_stat_add(dev, tag, (u16)plen, pool_idx);
	mutex_unlock(lk);
	return 0;
}

static void hb_discard_range(struct hb_dev *dev, sector_t sector, unsigned int bytes)
{
	unsigned long start_pfn = (sector << SECTOR_SHIFT) / HB_PAGE_SIZE;
	unsigned long end_pfn   = ((sector << SECTOR_SHIFT) + bytes) / HB_PAGE_SIZE;
	unsigned long pfn;

	if (end_pfn > dev->num_pages)
		end_pfn = dev->num_pages;

	for (pfn = start_pfn; pfn < end_pfn; pfn++) {
		struct mutex *lk = &dev->slot_locks[pfn & HB_LOCK_MASK];

		mutex_lock(lk);
		hb_slot_clear_locked(dev, &dev->slots[pfn]);
		mutex_unlock(lk);
		atomic64_inc(&dev->discards);
	}
}

static int hb_rw_bio(struct hb_dev *dev, struct bio *bio,
		     bool is_write, unsigned int ctx_idx)
{
	struct bio_vec bvec;
	struct bvec_iter iter;
	u64 pos = (u64)bio->bi_iter.bi_sector << SECTOR_SHIFT;
	struct hb_ctx *ctx = &dev->ctxs[ctx_idx % dev->num_ctxs];
	int ret = 0;

	bio_for_each_segment(bvec, bio, iter) {
		u8 *kaddr = bvec_kmap_local(&bvec);
		unsigned int rem = bvec.bv_len;
		unsigned int off = 0;

		while (rem > 0) {
			unsigned long pfn = (unsigned long)(pos / HB_PAGE_SIZE);
			unsigned int pgoff = (unsigned int)(pos & (HB_PAGE_SIZE - 1));
			unsigned int chunk = min_t(unsigned int, rem, HB_PAGE_SIZE - pgoff);

			if (is_write) {
				if (pgoff == 0 && chunk == HB_PAGE_SIZE) {
					ret = hb_write_page(dev, pfn, kaddr + off, ctx_idx);
				} else {
					u8 *tmp = kmalloc(HB_PAGE_SIZE, GFP_NOIO);

					if (!tmp) {
						ret = -ENOMEM;
					} else {
						ret = hb_read_page(dev, pfn, tmp);
						if (!ret) {
							memcpy(tmp + pgoff, kaddr + off, chunk);
							ret = hb_write_page(dev, pfn, tmp, ctx_idx);
						}
						kfree(tmp);
					}
				}
			} else {
				if (pgoff == 0 && chunk == HB_PAGE_SIZE) {
					ret = hb_read_page(dev, pfn, kaddr + off);
				} else {
					mutex_lock(&ctx->lock);
					ret = hb_read_page(dev, pfn, ctx->page_buf);
					if (!ret)
						memcpy(kaddr + off, ctx->page_buf + pgoff, chunk);
					mutex_unlock(&ctx->lock);
				}
			}

			if (ret) {
				kunmap_local(kaddr);
				return ret;
			}
			pos += chunk;
			off += chunk;
			rem -= chunk;
		}
		kunmap_local(kaddr);
	}
	return 0;
}

static blk_status_t hb_queue_rq(struct blk_mq_hw_ctx *hctx,
				const struct blk_mq_queue_data *bd)
{
	struct request *req = bd->rq;
	struct hb_dev *dev = req->q->queuedata;
	struct bio *bio = req->bio;
	int ret = 0;

	blk_mq_start_request(req);

	switch (req_op(req)) {
	case REQ_OP_READ:
		atomic64_inc(&dev->read_reqs);
		while (bio) {
			ret = hb_rw_bio(dev, bio, false, hctx->queue_num);
			if (ret)
				break;
			bio = bio->bi_next;
		}
		break;
	case REQ_OP_WRITE:
		atomic64_inc(&dev->write_reqs);
		while (bio) {
			ret = hb_rw_bio(dev, bio, true, hctx->queue_num);
			if (ret)
				break;
			bio = bio->bi_next;
		}
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		hb_discard_range(dev, blk_rq_pos(req), blk_rq_bytes(req));
		break;
	case REQ_OP_FLUSH:
		break;
	default:
		ret = -EIO;
		break;
	}

	blk_mq_end_request(req, errno_to_blk_status(ret));
	return BLK_STS_OK;
}

static const struct blk_mq_ops hb_mq_ops = {
	.queue_rq = hb_queue_rq,
};

static const struct block_device_operations hb_fops = {
	.owner = THIS_MODULE,
};

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct hb_dev *dev = g_hb;
	s64 orig  = atomic64_read(&dev->orig_bytes);
	s64 comp  = atomic64_read(&dev->compr_bytes);
	s64 alloc = atomic64_read(&dev->alloc_bytes);
	u64 ratio_x100 = (comp > 0) ? div64_u64((u64)orig * 100ULL, (u64)comp) : 0;
	u64 real_x100  = (alloc > 0) ? div64_u64((u64)orig * 100ULL, (u64)alloc) : 0;

	return sysfs_emit(buf,
		"codec=%s\n"
		"disksize_mb=%u\n"
		"live_pages=%lld\n"
		"orig_bytes=%lld\n"
		"compr_bytes=%lld\n"
		"alloc_bytes=%lld\n"
		"ratio_x100=%llu\n"
		"real_ratio_x100=%llu\n"
		"zero_pages=%lld\n"
		"raw_pages=%lld\n"
		"bz_pages=%lld\n"
		"lz4_pages=%lld\n"
		"lzav_pages=%lld\n"
		"discards=%lld\n"
		"read_reqs=%lld\n"
		"write_reqs=%lld\n"
		"alloc_fails=%lld\n",
		dev->use_lzav ? "lzav" : "lz4",
		dev->disksize_mb,
		atomic64_read(&dev->live_pages),
		orig,
		comp,
		alloc,
		ratio_x100,
		real_x100,
		atomic64_read(&dev->zero_pages),
		atomic64_read(&dev->raw_pages),
		atomic64_read(&dev->bz_pages),
		atomic64_read(&dev->lz4_pages),
		atomic64_read(&dev->lzav_pages),
		atomic64_read(&dev->discards),
		atomic64_read(&dev->read_reqs),
		atomic64_read(&dev->write_reqs),
		atomic64_read(&dev->alloc_fails));
}

static struct kobj_attribute stats_attr = __ATTR_RO(stats);

static void hb_free_all(struct hb_dev *dev)
{
	unsigned long i;

	if (dev->slots) {
		for (i = 0; i < dev->num_pages; i++)
			hb_pool_free(dev, dev->slots[i].data, dev->slots[i].pool_idx);
		vfree(dev->slots);
		dev->slots = NULL;
	}
	for (i = 0; i < HB_NUM_POOLS; i++) {
		kmem_cache_destroy(dev->pools[i]);
		dev->pools[i] = NULL;
	}
	if (dev->ctxs) {
		for (i = 0; i < dev->num_ctxs; i++) {
			kvfree(dev->ctxs[i].wrkmem);
			kfree(dev->ctxs[i].comp_buf);
			kfree(dev->ctxs[i].page_buf);
		}
		kfree(dev->ctxs);
		dev->ctxs = NULL;
	}
}

static int __init hb_init(void)
{
	struct queue_limits lim = {
		.logical_block_size  = HB_PAGE_SIZE,
		.physical_block_size = HB_PAGE_SIZE,
		.max_hw_discard_sectors = UINT_MAX >> SECTOR_SHIFT,
		.discard_granularity = HB_PAGE_SIZE,
		.io_min              = HB_PAGE_SIZE,
		.io_opt              = HB_PAGE_SIZE,
	};
	size_t wrk_sz;
	unsigned int i;
	int ret;

	if (disksize_mb == 0 || disksize_mb > 32768) {
		pr_err("hybmem_blk: invalid disksize_mb=%u (1..32768)\n", disksize_mb);
		return -EINVAL;
	}

	g_hb = kzalloc(sizeof(*g_hb), GFP_KERNEL);
	if (!g_hb)
		return -ENOMEM;

	g_hb->use_lzav    = (strcmp(codec, "lzav") == 0);
	g_hb->disksize_mb = disksize_mb;
	g_hb->num_pages   = ((unsigned long)disksize_mb * 1024UL * 1024UL) / HB_PAGE_SIZE;
	g_hb->num_ctxs    = max_t(unsigned int, 1, num_possible_cpus());
	wrk_sz            = g_hb->use_lzav ? HB_LZAV_EXTBUF_SZ : LZ4_MEM_COMPRESS;

	for (i = 0; i < HB_LOCK_STRIPES; i++)
		mutex_init(&g_hb->slot_locks[i]);

	for (i = 0; i < HB_NUM_POOLS; i++) {
		g_hb->pools[i] = kmem_cache_create(hb_pool_names[i],
						   hb_pool_sizes[i], 0,
						   0, NULL);
		if (!g_hb->pools[i]) {
			ret = -ENOMEM;
			goto err_free_all;
		}
	}

	g_hb->slots = vzalloc(g_hb->num_pages * sizeof(*g_hb->slots));
	if (!g_hb->slots) {
		ret = -ENOMEM;
		goto err_free_all;
	}

	g_hb->ctxs = kcalloc(g_hb->num_ctxs, sizeof(*g_hb->ctxs), GFP_KERNEL);
	if (!g_hb->ctxs) {
		ret = -ENOMEM;
		goto err_free_all;
	}

	for (i = 0; i < g_hb->num_ctxs; i++) {
		mutex_init(&g_hb->ctxs[i].lock);
		g_hb->ctxs[i].wrkmem   = kvzalloc(wrk_sz, GFP_KERNEL);
		g_hb->ctxs[i].comp_buf = kmalloc(HB_COMP_BUF_SZ, GFP_KERNEL);
		g_hb->ctxs[i].page_buf = kmalloc(HB_PAGE_SIZE, GFP_KERNEL);
		if (!g_hb->ctxs[i].wrkmem || !g_hb->ctxs[i].comp_buf ||
		    !g_hb->ctxs[i].page_buf) {
			ret = -ENOMEM;
			goto err_free_all;
		}
	}

	g_hb->major = register_blkdev(0, "hybmem");
	if (g_hb->major < 0) {
		ret = g_hb->major;
		goto err_free_all;
	}

	g_hb->tag_set.ops          = &hb_mq_ops;
	g_hb->tag_set.nr_hw_queues = g_hb->num_ctxs;
	g_hb->tag_set.queue_depth  = 64;
	g_hb->tag_set.numa_node    = NUMA_NO_NODE;
	g_hb->tag_set.flags        = BLK_MQ_F_BLOCKING;

	ret = blk_mq_alloc_tag_set(&g_hb->tag_set);
	if (ret)
		goto err_unreg;

	g_hb->disk = blk_mq_alloc_disk(&g_hb->tag_set, &lim, g_hb);
	if (IS_ERR(g_hb->disk)) {
		ret = PTR_ERR(g_hb->disk);
		goto err_tagset;
	}

	g_hb->disk->major        = g_hb->major;
	g_hb->disk->first_minor  = 0;
	g_hb->disk->minors       = 1;
	g_hb->disk->fops         = &hb_fops;
	g_hb->disk->private_data = g_hb;
	snprintf(g_hb->disk->disk_name, DISK_NAME_LEN, "hybmem0");
	set_capacity(g_hb->disk, g_hb->num_pages * HB_SECTORS_PER_PG);

	ret = add_disk(g_hb->disk);
	if (ret)
		goto err_disk;

	g_hb_kobj = kobject_create_and_add("hybmem", kernel_kobj);
	if (g_hb_kobj) {
		if (sysfs_create_file(g_hb_kobj, &stats_attr.attr))
			pr_warn("hybmem_blk: failed to create /sys/kernel/hybmem/stats\n");
	}

	pr_info("hybmem_blk v2: /dev/hybmem0 ready (%u MiB, codec=%s, 8-class slab pool, EntropyGate+BaseZero)\n",
		g_hb->disksize_mb, g_hb->use_lzav ? "lzav" : "lz4");
	return 0;

err_disk:
	put_disk(g_hb->disk);
err_tagset:
	blk_mq_free_tag_set(&g_hb->tag_set);
err_unreg:
	unregister_blkdev(g_hb->major, "hybmem");
err_free_all:
	hb_free_all(g_hb);
	kfree(g_hb);
	g_hb = NULL;
	return ret;
}

static void __exit hb_exit(void)
{
	if (!g_hb)
		return;
	if (g_hb_kobj) {
		sysfs_remove_file(g_hb_kobj, &stats_attr.attr);
		kobject_put(g_hb_kobj);
		g_hb_kobj = NULL;
	}
	del_gendisk(g_hb->disk);
	put_disk(g_hb->disk);
	blk_mq_free_tag_set(&g_hb->tag_set);
	unregister_blkdev(g_hb->major, "hybmem");
	hb_free_all(g_hb);
	kfree(g_hb);
	g_hb = NULL;
	pr_info("hybmem_blk v2: /dev/hybmem0 removed\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("Standalone blk-mq compressed RAM/swap device v2 (8-class slab + EntropyGate + BaseZero + LZ4/LZAV)");
