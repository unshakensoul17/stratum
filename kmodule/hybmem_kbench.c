// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_kbench.c — Industry-style in-kernel Linux 7.0 crypto_acomp shootout
 *
 * Benchmarks hybmem_bz head-to-head against Linux built-in lz4 and zstd
 * through the exact same crypto_alloc_acomp() path used by zram/zswap.
 * Measures ratio, avg compress/decompress ns/page, and mixed-workload totals.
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
#define KB_PAGES_PER_CLASS 512 /* 2 MiB per class = 10 MiB per algo */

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

static int bench_one_algo(const char *algo, u8 *src, u8 *dst, u8 *chk)
{
	struct crypto_acomp *tfm;
	struct acomp_req *req;
	struct scatterlist sg_src, sg_dst, sg_chk;
	u64 grand_in = 0, grand_out = 0, grand_cns = 0, grand_dns = 0;
	int kind;

	tfm = crypto_alloc_acomp(algo, 0, 0);
	if (IS_ERR(tfm)) {
		pr_info("hybmem_kbench: SKIP algo='%s' (err=%ld)\n", algo, PTR_ERR(tfm));
		return 0;
	}
	req = acomp_request_alloc(tfm);
	if (!req) {
		crypto_free_acomp(tfm);
		return -ENOMEM;
	}

	/* Deterministic PRNG seed per algorithm for strict apples-to-apples */
	rng_state = 0xdeadbeef12345678ULL;
	pr_info("hybmem_kbench: --- ALGO: %s (2,560 x 4KB = 10 MiB) ---\n", algo);

	for (kind = 0; kind < 5; kind++) {
		u64 comp_ns = 0, decomp_ns = 0, total_in = 0, total_out = 0;
		int i;

		for (i = 0; i < KB_PAGES_PER_CLASS; i++) {
			unsigned int dlen = KB_PAGE_SIZE + 128;
			u64 t0, t1;
			int ret;

			fill_page(src, kind, i);

			sg_init_one(&sg_src, src, KB_PAGE_SIZE);
			sg_init_one(&sg_dst, dst, dlen);
			acomp_request_set_params(req, &sg_src, &sg_dst, KB_PAGE_SIZE, dlen);

			t0 = ktime_get_ns();
			ret = crypto_acomp_compress(req);
			t1 = ktime_get_ns();
			comp_ns += (t1 - t0);

			if (ret == -ENOSPC || ret == -E2BIG || req->dlen >= KB_PAGE_SIZE) {
				/* Same behavior as zram: store incompressible page raw */
				total_in += KB_PAGE_SIZE;
				total_out += KB_PAGE_SIZE;
				continue;
			}
			if (ret) {
				pr_err("hybmem_kbench: %s compress err=%d class=%s\n",
				       algo, ret, class_names[kind]);
				break;
			}
			dlen = req->dlen;
			total_in += KB_PAGE_SIZE;
			total_out += dlen;

			sg_init_one(&sg_dst, dst, dlen);
			sg_init_one(&sg_chk, chk, KB_PAGE_SIZE);
			acomp_request_set_params(req, &sg_dst, &sg_chk, dlen, KB_PAGE_SIZE);

			t0 = ktime_get_ns();
			ret = crypto_acomp_decompress(req);
			t1 = ktime_get_ns();
			if (ret || req->dlen != KB_PAGE_SIZE ||
			    memcmp(src, chk, KB_PAGE_SIZE) != 0) {
				pr_err("hybmem_kbench: %s verify FAIL class=%s idx=%d\n",
				       algo, class_names[kind], i);
				break;
			}
			decomp_ns += (t1 - t0);
		}

		grand_in  += total_in;
		grand_out += total_out;
		grand_cns += comp_ns;
		grand_dns += decomp_ns;

		{
			u64 avg_c = div64_u64(comp_ns, KB_PAGES_PER_CLASS);
			u64 avg_d = div64_u64(decomp_ns, KB_PAGES_PER_CLASS);
			u64 rx100 = total_out ? div64_u64(total_in * 100ULL, total_out) : 0;

			pr_info("hybmem_kbench:   %-12s ratio=%llu.%02llux | comp=%5llu ns | decomp=%5llu ns\n",
				class_names[kind], rx100 / 100, rx100 % 100, avg_c, avg_d);
		}
	}

	{
		u64 rx100 = grand_out ? div64_u64(grand_in * 100ULL, grand_out) : 0;
		u64 avg_c = div64_u64(grand_cns, KB_PAGES_PER_CLASS * 5);
		u64 avg_d = div64_u64(grand_dns, KB_PAGES_PER_CLASS * 5);

		pr_info("hybmem_kbench: TOTAL %-9s ratio=%llu.%02llux | avg_comp=%5llu ns/pg | avg_decomp=%5llu ns/pg\n",
			algo, rx100 / 100, rx100 % 100, avg_c, avg_d);
	}

	acomp_request_free(req);
	crypto_free_acomp(tfm);
	return 0;
}

static int __init hybmem_kbench_init(void)
{
	static const char *const algos[4] = { "hybmem_hybrid", "hybmem_bz", "lz4", "zstd" };
	u8 *src, *dst, *chk;
	int a;

	src = kmalloc(KB_PAGE_SIZE, GFP_KERNEL);
	dst = kmalloc(KB_PAGE_SIZE + 512, GFP_KERNEL);
	chk = kmalloc(KB_PAGE_SIZE, GFP_KERNEL);
	if (!src || !dst || !chk) {
		kfree(chk);
		kfree(dst);
		kfree(src);
		return -ENOMEM;
	}

	pr_info("hybmem_kbench: === LINUX 7.0 IN-KERNEL SHOOTOUT (hybmem_hybrid vs hybmem_bz vs lz4 vs zstd) ===\n");
	for (a = 0; a < 4; a++)
		bench_one_algo(algos[a], src, dst, chk);
	pr_info("hybmem_kbench: === SHOOTOUT COMPLETE ===\n");

	kfree(chk);
	kfree(dst);
	kfree(src);
	return 0;
}

static void __exit hybmem_kbench_exit(void)
{
}

module_init(hybmem_kbench_init);
module_exit(hybmem_kbench_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("In-kernel crypto_acomp shootout: hybmem_bz vs lz4 vs zstd");
