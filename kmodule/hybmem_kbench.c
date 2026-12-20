// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_kbench.c — Real in-kernel Linux 7.0 crypto_acomp stress test & benchmark
 *
 * Calls crypto_alloc_acomp("hybmem_bz", 0, 0) through the exact same kernel
 * API used by zram/zswap, verifies 100% byte-for-byte round-trip integrity
 * across 5 page classes (ZERO, SPARSE_HEAP, POINTER_TBL, TEXT, HIGH_ENTROPY),
 * and logs exact ktime_get_ns() compress/decompress latency + ratios to dmesg.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/scatterlist.h>
#include <crypto/acompress.h>

#define KB_PAGE_SIZE 4096
#define KB_PAGES_PER_CLASS 512 /* 2 MiB per class = 10 MiB total */

static u64 rng_state = 0xdeadbeef12345678ULL;
static inline u64 krand64(void)
{
	u64 x = rng_state;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	rng_state = x;
	return x * 0x2545f4914f6cdd1dULL;
}

static void fill_page(u8 *p, int kind, int idx)
{
	int i;
	u64 *w = (u64 *)p;

	switch (kind) {
	case 0: /* ZERO */
		memset(p, 0, KB_PAGE_SIZE);
		break;
	case 1: /* SPARSE_HEAP */
		memset(p, 0, KB_PAGE_SIZE);
		for (i = 0; i < KB_PAGE_SIZE / 8; i += 8)
			w[i] = 0x000055aa00000000ULL | (krand64() & 0xfffffff);
		break;
	case 2: /* POINTER_TABLE */
		for (i = 0; i < KB_PAGE_SIZE / 8; i += 4) {
			u64 base = 0x00007f0010000000ULL + ((u64)(idx & 0x3f) << 12);

			w[i]     = base + (u64)i * 8;
			w[i + 1] = (i & 8) ? base : 0ULL;
			w[i + 2] = base + (u64)((i * 16) & 0x3ff0);
			w[i + 3] = 0ULL;
		}
		break;
	case 3: /* TEXT */
		for (i = 0; i < KB_PAGE_SIZE; i++)
			p[i] = (u8)('a' + ((i + idx) % 26));
		break;
	case 4: /* HIGH_ENTROPY */
	default:
		for (i = 0; i < KB_PAGE_SIZE / 8; i++)
			w[i] = krand64();
		break;
	}
}

static const char *const class_names[5] = {
	"ZERO", "SPARSE_HEAP", "POINTER_TBL", "TEXT", "HIGH_ENTROPY"
};

static int run_class_bench(struct acomp_req *req, int kind,
			   u8 *src, u8 *dst, u8 *chk)
{
	u64 comp_ns = 0, decomp_ns = 0;
	u64 total_in = 0, total_out = 0;
	struct scatterlist sg_src, sg_dst, sg_chk;
	int i;

	for (i = 0; i < KB_PAGES_PER_CLASS; i++) {
		unsigned int dlen = KB_PAGE_SIZE + 64;
		u64 t0, t1;
		int ret;

		fill_page(src, kind, i);

		sg_init_one(&sg_src, src, KB_PAGE_SIZE);
		sg_init_one(&sg_dst, dst, dlen);
		acomp_request_set_params(req, &sg_src, &sg_dst, KB_PAGE_SIZE, dlen);

		t0 = ktime_get_ns();
		ret = crypto_acomp_compress(req);
		t1 = ktime_get_ns();
		if (ret) {
			pr_err("hybmem_kbench: compress err=%d class=%s idx=%d\n",
			       ret, class_names[kind], i);
			return ret;
		}
		dlen = req->dlen;
		comp_ns += (t1 - t0);
		total_in += KB_PAGE_SIZE;
		total_out += dlen;

		sg_init_one(&sg_dst, dst, dlen);
		sg_init_one(&sg_chk, chk, KB_PAGE_SIZE);
		acomp_request_set_params(req, &sg_dst, &sg_chk, dlen, KB_PAGE_SIZE);

		t0 = ktime_get_ns();
		ret = crypto_acomp_decompress(req);
		t1 = ktime_get_ns();
		if (ret || req->dlen != KB_PAGE_SIZE || memcmp(src, chk, KB_PAGE_SIZE) != 0) {
			pr_err("hybmem_kbench: verify FAIL class=%s idx=%d ret=%d dlen=%u\n",
			       class_names[kind], i, ret, req->dlen);
			return -EIO;
		}
		decomp_ns += (t1 - t0);
	}

	{
		u64 avg_c = div64_u64(comp_ns, KB_PAGES_PER_CLASS);
		u64 avg_d = div64_u64(decomp_ns, KB_PAGES_PER_CLASS);
		u64 ratio_x100 = total_out ? div64_u64(total_in * 100ULL, total_out) : 0;

		pr_info("hybmem_kbench: %-12s ratio=%llu.%02llux | comp=%llu ns/pg | decomp=%llu ns/pg | %d/%d OK\n",
			class_names[kind],
			ratio_x100 / 100, ratio_x100 % 100,
			avg_c, avg_d,
			KB_PAGES_PER_CLASS, KB_PAGES_PER_CLASS);
	}
	return 0;
}

static int __init hybmem_kbench_init(void)
{
	struct crypto_acomp *tfm;
	struct acomp_req *req = NULL;
	u8 *src = NULL, *dst = NULL, *chk = NULL;
	int kind, ret = 0;

	tfm = crypto_alloc_acomp("hybmem_bz", 0, 0);
	if (IS_ERR(tfm)) {
		pr_err("hybmem_kbench: crypto_alloc_acomp('hybmem_bz') failed: %ld\n",
		       PTR_ERR(tfm));
		return PTR_ERR(tfm);
	}

	req = acomp_request_alloc(tfm);
	if (!req) {
		ret = -ENOMEM;
		goto out;
	}

	src = kmalloc(KB_PAGE_SIZE, GFP_KERNEL);
	dst = kmalloc(KB_PAGE_SIZE + 128, GFP_KERNEL);
	chk = kmalloc(KB_PAGE_SIZE, GFP_KERNEL);
	if (!src || !dst || !chk) {
		ret = -ENOMEM;
		goto out;
	}

	pr_info("hybmem_kbench: === IN-KERNEL BENCHMARK (hybmem_bz via crypto_acomp, 2560 x 4KB) ===\n");
	for (kind = 0; kind < 5; kind++) {
		ret = run_class_bench(req, kind, src, dst, chk);
		if (ret)
			break;
	}
	if (!ret)
		pr_info("hybmem_kbench: === ALL 2,560 IN-KERNEL ROUND-TRIPS PASSED ===\n");

out:
	kfree(chk);
	kfree(dst);
	kfree(src);
	if (req)
		acomp_request_free(req);
	crypto_free_acomp(tfm);
	return ret;
}

static void __exit hybmem_kbench_exit(void)
{
}

module_init(hybmem_kbench_init);
module_exit(hybmem_kbench_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("In-kernel crypto_acomp benchmark for hybmem_bz");
