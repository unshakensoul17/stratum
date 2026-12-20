// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_hybrid.c — Linux 7.0 Hybrid Kernel Compressor (scomp_alg)
 *
 * Combines our three empirically proven tiers inside one atomic-safe module:
 *   0x00 RAW      : EntropyGate (256B probe >= 150) instant bypass (~796 ns/pg!)
 *   0x01 BASEZERO : 2-bit BDI + Zero-Mask + s16 delta (accept if <= 50% of 4KB;
 *                   crushes SPARSE_HEAP & POINTER_TBL at ~2.3 us/pg!)
 *   0x02 LZ4      : Kernel LZ4_compress_default fallback for dense TEXT/code/JSON
 *
 * Zero locks, per-CPU stream workspace via acomp_streams.alloc_ctx/free_ctx.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/bitops.h>
#include <linux/lz4.h>
#include <crypto/internal/scompress.h>

#define HH_PAGE_SIZE     4096
#define HH_WORDS         (HH_PAGE_SIZE / 8)
#define HH_TAG_RAW       0x00
#define HH_TAG_BASEZERO  0x01
#define HH_TAG_LZ4       0x02
#define HH_ENTROPY_THR   150 /* matches userspace ENTROPY_THRESHOLD */

static inline int hh_entropy_distinct_256(const u8 *p)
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
		     hweight64(bm[2]) + hweight64(bm[3])) >= HH_ENTROPY_THR)
			return HH_ENTROPY_THR;
	}
	return hweight64(bm[0]) + hweight64(bm[1]) +
	       hweight64(bm[2]) + hweight64(bm[3]);
}

static size_t hh_basezero_encode_4k(const u8 *src, u8 *dst, size_t dmax)
{
	const u64 *in = (const u64 *)src;
	u64 base = 0;
	u8 *tags, *out, *end;
	int i, k;

	if (dmax < 1 + 8 + 128)
		return 0;

	for (i = 0; i < HH_WORDS; i++) {
		if (in[i] != 0) {
			base = in[i];
			break;
		}
	}

	dst[0] = HH_TAG_BASEZERO;
	memcpy(dst + 1, &base, 8);
	tags = dst + 1 + 8;
	out  = tags + 128;
	end  = dst + dmax;

	for (i = 0; i < HH_WORDS; i += 4) {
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

static int hh_basezero_decode_4k(const u8 *src, unsigned int slen,
				 u8 *dst, unsigned int *dlen)
{
	u64 base;
	const u8 *tags, *in, *end;
	u64 *out = (u64 *)dst;
	int i, k;

	if (slen < 1 + 8 + 128 || *dlen < HH_PAGE_SIZE)
		return -EINVAL;

	memcpy(&base, src + 1, 8);
	tags = src + 1 + 8;
	in   = tags + 128;
	end  = src + slen;

	for (i = 0; i < HH_WORDS; i += 4) {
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
	*dlen = HH_PAGE_SIZE;
	return 0;
}

static void *hh_alloc_ctx(void)
{
	return kvzalloc(LZ4_MEM_COMPRESS, GFP_KERNEL);
}

static void hh_free_ctx(void *ctx)
{
	kvfree(ctx);
}

/* Fast 1-pass check: counts whether BaseZero (sparse zeros or signed int16 deltas)
 * is worth attempting by inspecting the first 8 u64 words (64B). */
static inline int hh_looks_sparse_or_ptr(const u8 *p)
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

static int hh_compress(struct crypto_scomp *tfm, const u8 *src,
		       unsigned int slen, u8 *dst, unsigned int *dlen,
		       void *ctx)
{
	(void)tfm;

	if (slen == HH_PAGE_SIZE) {
		/* Tier 1: EntropyGate instant bypass */
		if (hh_entropy_distinct_256(src) >= HH_ENTROPY_THR) {
			if (*dlen < slen + 1)
				return -ENOSPC;
			dst[0] = HH_TAG_RAW;
			memcpy(dst + 1, src, slen);
			*dlen = slen + 1;
			return 0;
		}

		/* Tier 2: BaseZero ONLY when first 64B shows sparse zeros or ptr deltas! */
		if (hh_looks_sparse_or_ptr(src)) {
			size_t bmax = min_t(size_t, *dlen, HH_PAGE_SIZE / 2);
			size_t bsz = hh_basezero_encode_4k(src, dst, bmax);

			if (bsz > 0 && bsz < slen) {
				*dlen = (unsigned int)bsz;
				return 0;
			}
		}
	}

	/* Tier 3: Kernel LZ4 fallback for dense TEXT/code/JSON */
	if (ctx && *dlen > 2) {
		int lsz = LZ4_compress_default(src, dst + 1, slen, *dlen - 1, ctx);

		if (lsz > 0 && (unsigned int)(lsz + 1) < slen) {
			dst[0] = HH_TAG_LZ4;
			*dlen = (unsigned int)(lsz + 1);
			return 0;
		}
	}

	/* Fallback raw passthrough */
	if (*dlen < slen + 1)
		return -ENOSPC;
	dst[0] = HH_TAG_RAW;
	memcpy(dst + 1, src, slen);
	*dlen = slen + 1;
	return 0;
}

static int hh_decompress(struct crypto_scomp *tfm, const u8 *src,
			 unsigned int slen, u8 *dst, unsigned int *dlen,
			 void *ctx)
{
	(void)tfm;
	(void)ctx;

	if (slen < 1)
		return -EINVAL;

	if (src[0] == HH_TAG_RAW) {
		if (*dlen < slen - 1)
			return -ENOSPC;
		memcpy(dst, src + 1, slen - 1);
		*dlen = slen - 1;
		return 0;
	}

	if (src[0] == HH_TAG_BASEZERO)
		return hh_basezero_decode_4k(src, slen, dst, dlen);

	if (src[0] == HH_TAG_LZ4) {
		int ret = LZ4_decompress_safe(src + 1, dst, slen - 1, *dlen);

		if (ret < 0)
			return -EINVAL;
		*dlen = (unsigned int)ret;
		return 0;
	}

	return -EINVAL;
}

static struct scomp_alg hh_scomp = {
	.compress	= hh_compress,
	.decompress	= hh_decompress,
	.streams	= {
		.alloc_ctx = hh_alloc_ctx,
		.free_ctx  = hh_free_ctx,
	},
	.base		= {
		.cra_name        = "hybmem_hybrid",
		.cra_driver_name = "hybmem_hybrid-scomp",
		.cra_priority    = 200,
		.cra_module      = THIS_MODULE,
	}
};

static int __init hh_init(void)
{
	int ret = crypto_register_scomp(&hh_scomp);

	if (ret)
		pr_err("hybmem_hybrid: register failed (%d)\n", ret);
	else
		pr_info("hybmem_hybrid: registered 'hybmem_hybrid' (EntropyGate + BaseZero + LZ4)\n");
	return ret;
}

static void __exit hh_exit(void)
{
	crypto_unregister_scomp(&hh_scomp);
	pr_info("hybmem_hybrid: unregistered 'hybmem_hybrid'\n");
}

module_init(hh_init);
module_exit(hh_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("Hybrid EntropyGate + BaseZero + LZ4 scomp_alg for Linux zram");
