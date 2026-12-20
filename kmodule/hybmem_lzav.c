// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_lzav.c — Linux 7.0 scomp_alg kernel module (EntropyGate + BaseZero + LZAV 7.2)
 *
 * Uses pure ISO C99 LZAV 7.2 with per-CPU pre-allocated 64KB extbuf so the hot
 * compress/decompress paths perform ZERO heap allocations, ZERO floating-point,
 * and ZERO mutex locking.
 *
 * Wire format (1-byte header):
 *   0x00 RAW      : EntropyGate bypass (256B probe >= 150) or incompressible
 *   0x01 BASEZERO : 2-bit BDI + Zero-Mask + s16 delta (when sparse & <= 50%)
 *   0x02 LZAV     : LZAV 7.2 (mref=6) fallback for dense compressible pages
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/bitops.h>
#include <linux/types.h>
#include <crypto/internal/scompress.h>

/* Override LZAV malloc/free for strict kernel compatibility (unused on extbuf path!) */
#define LZAV_MALLOC(s, T) ((T *)kvzalloc((s), GFP_ATOMIC))
#define LZAV_FREE(p)      kvfree(p)
#define LZAV_NS_CUSTOM    1
#undef noinline
#include "../lzav.h"
#define noinline __attribute__((__noinline__))

#define HL_PAGE_SIZE     4096
#define HL_WORDS         (HL_PAGE_SIZE / 8)
#define HL_TAG_RAW       0x00
#define HL_TAG_BASEZERO  0x01
#define HL_TAG_LZAV      0x02
#define HL_ENTROPY_THR   150
#define HL_EXTBUF_SZ     16384 /* fits in 24KB L1D cache on Celeron N4020! */

static inline int hl_entropy_distinct_256(const u8 *p)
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
		     hweight64(bm[2]) + hweight64(bm[3])) >= HL_ENTROPY_THR)
			return HL_ENTROPY_THR;
	}
	return hweight64(bm[0]) + hweight64(bm[1]) +
	       hweight64(bm[2]) + hweight64(bm[3]);
}

static inline int hl_looks_sparse_or_ptr(const u8 *p)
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

static size_t hl_basezero_encode_4k(const u8 *src, u8 *dst, size_t dmax)
{
	const u64 *in = (const u64 *)src;
	u64 base = 0;
	u8 *tags, *out, *end;
	int i, k;

	if (dmax < 1 + 8 + 128)
		return 0;

	for (i = 0; i < HL_WORDS; i++) {
		if (in[i] != 0) {
			base = in[i];
			break;
		}
	}

	dst[0] = HL_TAG_BASEZERO;
	memcpy(dst + 1, &base, 8);
	tags = dst + 1 + 8;
	out  = tags + 128;
	end  = dst + dmax;

	for (i = 0; i < HL_WORDS; i += 4) {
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

static int hl_basezero_decode_4k(const u8 *src, unsigned int slen,
				 u8 *dst, unsigned int *dlen)
{
	u64 base;
	const u8 *tags, *in, *end;
	u64 *out = (u64 *)dst;
	int i, k;

	if (slen < 1 + 8 + 128 || *dlen < HL_PAGE_SIZE)
		return -EINVAL;

	memcpy(&base, src + 1, 8);
	tags = src + 1 + 8;
	in   = tags + 128;
	end  = src + slen;

	for (i = 0; i < HL_WORDS; i += 4) {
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
	*dlen = HL_PAGE_SIZE;
	return 0;
}

static void *hl_alloc_ctx(void)
{
	return kvzalloc(HL_EXTBUF_SZ, GFP_KERNEL);
}

static void hl_free_ctx(void *ctx)
{
	kvfree(ctx);
}

static int hl_compress(struct crypto_scomp *tfm, const u8 *src,
		       unsigned int slen, u8 *dst, unsigned int *dlen,
		       void *ctx)
{
	(void)tfm;

	if (slen == HL_PAGE_SIZE) {
		if (hl_entropy_distinct_256(src) >= HL_ENTROPY_THR) {
			if (*dlen < slen + 1)
				return -ENOSPC;
			dst[0] = HL_TAG_RAW;
			memcpy(dst + 1, src, slen);
			*dlen = slen + 1;
			return 0;
		}
		if (hl_looks_sparse_or_ptr(src)) {
			size_t bmax = min_t(size_t, *dlen, HL_PAGE_SIZE / 2);
			size_t bsz = hl_basezero_encode_4k(src, dst, bmax);

			if (bsz > 0 && bsz < slen) {
				*dlen = (unsigned int)bsz;
				return 0;
			}
		}
	}

	if (ctx && *dlen > 2) {
		int lsz = lzav_compress(src, dst + 1, (int)slen, (int)(*dlen - 1),
					ctx, HL_EXTBUF_SZ, 6);

		if (lsz > 0 && (unsigned int)(lsz + 1) < slen) {
			dst[0] = HL_TAG_LZAV;
			*dlen = (unsigned int)(lsz + 1);
			return 0;
		}
	}

	if (*dlen < slen + 1)
		return -ENOSPC;
	dst[0] = HL_TAG_RAW;
	memcpy(dst + 1, src, slen);
	*dlen = slen + 1;
	return 0;
}

static int hl_decompress(struct crypto_scomp *tfm, const u8 *src,
			 unsigned int slen, u8 *dst, unsigned int *dlen,
			 void *ctx)
{
	(void)tfm;
	(void)ctx;

	if (slen < 1)
		return -EINVAL;

	if (src[0] == HL_TAG_RAW) {
		if (*dlen < slen - 1)
			return -ENOSPC;
		memcpy(dst, src + 1, slen - 1);
		*dlen = slen - 1;
		return 0;
	}

	if (src[0] == HL_TAG_BASEZERO)
		return hl_basezero_decode_4k(src, slen, dst, dlen);

	if (src[0] == HL_TAG_LZAV) {
		int ret = lzav_decompress(src + 1, dst, (int)(slen - 1), (int)*dlen);

		if (ret < 0)
			return -EINVAL;
		*dlen = (unsigned int)ret;
		return 0;
	}

	return -EINVAL;
}

static struct scomp_alg hl_scomp = {
	.compress	= hl_compress,
	.decompress	= hl_decompress,
	.streams	= {
		.alloc_ctx = hl_alloc_ctx,
		.free_ctx  = hl_free_ctx,
	},
	.base		= {
		.cra_name        = "hybmem_lzav",
		.cra_driver_name = "hybmem_lzav-scomp",
		.cra_priority    = 250,
		.cra_module      = THIS_MODULE,
	}
};

static int __init hl_init(void)
{
	int ret = crypto_register_scomp(&hl_scomp);

	if (ret)
		pr_err("hybmem_lzav: register failed (%d)\n", ret);
	else
		pr_info("hybmem_lzav: registered 'hybmem_lzav' (EntropyGate + BaseZero + LZAV 7.2)\n");
	return ret;
}

static void __exit hl_exit(void)
{
	crypto_unregister_scomp(&hl_scomp);
	pr_info("hybmem_lzav: unregistered 'hybmem_lzav'\n");
}

module_init(hl_init);
module_exit(hl_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("Zero-malloc EntropyGate + BaseZero + LZAV 7.2 scomp_alg for Linux 7.0");
