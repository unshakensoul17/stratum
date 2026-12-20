// SPDX-License-Identifier: GPL-2.0
/*
 * hybmem_kbench.c — Real-Corpus Linux 7.0 crypto_acomp shootout
 *
 * Reads real binary/PDF/JSON files from the KVM initramfs (/corpus_*.bin)
 * and benchmarks hybmem_hybrid vs hybmem_bz vs lz4 vs zstd through the
 * exact crypto_alloc_acomp() path used by zram/zswap.
 * Verifies 100% byte-for-byte round-trip integrity on every compressed page.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/scatterlist.h>
#include <crypto/acompress.h>

#define KB_PAGE_SIZE 4096

struct corpus_file {
	const char *name;
	const char *path;
	u8         *buf;
	size_t      pages;
};

static struct corpus_file g_files[4] = {
	{ "libc.so.6", "/corpus_libc.bin", NULL, 0 },
	{ "python3",   "/corpus_py.bin",   NULL, 0 },
	{ "guide.pdf", "/corpus_pdf.bin",  NULL, 0 },
	{ "json",      "/corpus_json.bin", NULL, 0 },
};

static int load_corpus_file(struct corpus_file *cf)
{
	struct file *f;
	loff_t sz, pos = 0;
	ssize_t n;

	f = filp_open(cf->path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);

	sz = i_size_read(file_inode(f));
	if (sz < KB_PAGE_SIZE) {
		filp_close(f, NULL);
		return -EINVAL;
	}
	/* Cap each file at 2 MiB (512 pages) so shootout finishes fast in KVM */
	if (sz > 2 * 1024 * 1024)
		sz = 2 * 1024 * 1024;
	sz &= ~((loff_t)KB_PAGE_SIZE - 1);

	cf->buf = vmalloc(sz);
	if (!cf->buf) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	n = kernel_read(f, cf->buf, sz, &pos);
	filp_close(f, NULL);
	if (n < KB_PAGE_SIZE) {
		vfree(cf->buf);
		cf->buf = NULL;
		return -EIO;
	}
	cf->pages = (size_t)n / KB_PAGE_SIZE;
	return 0;
}

static int bench_one_algo(const char *algo, u8 *dst, u8 *chk)
{
	struct crypto_acomp *tfm;
	struct acomp_req *req;
	struct scatterlist sg_src, sg_dst, sg_chk;
	u64 grand_in = 0, grand_out = 0, grand_cns = 0, grand_dns = 0, grand_pg = 0;
	u64 grand_raw = 0;
	int fi, result = 0;

	tfm = crypto_alloc_acomp(algo, 0, 0);
	if (IS_ERR(tfm)) {
		pr_err("hybmem_kbench: missing algo='%s' (err=%ld)\n", algo, PTR_ERR(tfm));
		return PTR_ERR(tfm);
	}
	req = acomp_request_alloc(tfm);
	if (!req) {
		crypto_free_acomp(tfm);
		return -ENOMEM;
	}

	pr_info("hybmem_kbench: --- REAL CORPUS: %s ---\n", algo);
	for (fi = 0; fi < 4; fi++) {
		struct corpus_file *cf = &g_files[fi];
		u64 comp_ns = 0, decomp_ns = 0, total_in = 0, total_out = 0, raw_pg = 0;
		size_t i;

		if (!cf->buf || cf->pages == 0)
			continue;

		for (i = 0; i < cf->pages; i++) {
			u8 *src = cf->buf + i * KB_PAGE_SIZE;
			unsigned int dlen = KB_PAGE_SIZE + 128;
			u64 t0, t1;
			int ret;

			sg_init_table(&sg_src, 1);
			sg_set_page(&sg_src, vmalloc_to_page(src), KB_PAGE_SIZE, offset_in_page(src));
			sg_init_one(&sg_dst, dst, dlen);
			acomp_request_set_params(req, &sg_src, &sg_dst, KB_PAGE_SIZE, dlen);

			t0 = ktime_get_ns();
			ret = crypto_acomp_compress(req);
			t1 = ktime_get_ns();
			comp_ns += (t1 - t0);

			if (ret == -ENOSPC || ret == -E2BIG || req->dlen >= KB_PAGE_SIZE) {
				total_in += KB_PAGE_SIZE;
				total_out += KB_PAGE_SIZE;
				raw_pg++;
				continue;
			}
			if (ret) {
				pr_err("hybmem_kbench: %s compress err=%d file=%s\n",
				       algo, ret, cf->name);
				result = ret;
				goto out;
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
				pr_err("hybmem_kbench: %s verify FAIL file=%s pg=%zu\n",
				       algo, cf->name, i);
				result = ret ? ret : -EIO;
				goto out;
			}
			decomp_ns += (t1 - t0);
		}

		grand_in  += total_in;
		grand_out += total_out;
		grand_cns += comp_ns;
		grand_dns += decomp_ns;
		grand_pg  += cf->pages;
		grand_raw += raw_pg;

		{
			u64 avg_c = div64_u64(comp_ns, cf->pages);
			u64 avg_d = (cf->pages > raw_pg) ?
				    div64_u64(decomp_ns, cf->pages - raw_pg) : 0;
			u64 rx100 = total_out ? div64_u64(total_in * 100ULL, total_out) : 0;

			pr_info("hybmem_kbench:   %-10s (%3zu pg, raw=%3llu) ratio=%llu.%02llux | comp=%5llu ns | dec=%5llu ns\n",
				cf->name, cf->pages, raw_pg,
				rx100 / 100, rx100 % 100, avg_c, avg_d);
		}
	}

	if (grand_pg > 0) {
		u64 rx100 = grand_out ? div64_u64(grand_in * 100ULL, grand_out) : 0;
		u64 avg_c = div64_u64(grand_cns, grand_pg);
		u64 avg_d = (grand_pg > grand_raw) ?
			    div64_u64(grand_dns, grand_pg - grand_raw) : 0;

		pr_info("hybmem_kbench: TOTAL %-13s (%4llu pg) ratio=%llu.%02llux | comp=%5llu ns/pg | dec=%5llu ns/pg\n",
			algo, grand_pg, rx100 / 100, rx100 % 100, avg_c, avg_d);
	}

out:
	acomp_request_free(req);
	crypto_free_acomp(tfm);
	return result;
}

static int __init hybmem_kbench_init(void)
{
	static const char *const algos[5] = { "hybmem_lzav", "hybmem_hybrid", "hybmem_bz", "lz4", "zstd" };
	u8 *dst, *chk;
	int i, loaded = 0, result = 0;

	dst = kmalloc(KB_PAGE_SIZE + 1024, GFP_KERNEL);
	chk = kmalloc(KB_PAGE_SIZE, GFP_KERNEL);
	if (!dst || !chk) {
		kfree(chk);
		kfree(dst);
		return -ENOMEM;
	}

	for (i = 0; i < 4; i++) {
		if (load_corpus_file(&g_files[i]) == 0)
			loaded++;
		else
			pr_warn("hybmem_kbench: missing %s\n", g_files[i].path);
	}

	pr_info("hybmem_kbench: === REAL-CORPUS LINUX 7.0 SHOOTOUT (%d files loaded) ===\n", loaded);
	if (!loaded) {
		result = -ENOENT;
		goto cleanup;
	}
	for (i = 0; i < ARRAY_SIZE(algos); i++) {
		result = bench_one_algo(algos[i], dst, chk);
		if (result)
			goto cleanup;
	}
	pr_info("hybmem_kbench: === REAL-CORPUS SHOOTOUT COMPLETE ===\n");

cleanup:
	for (i = 0; i < 4; i++)
		vfree(g_files[i].buf);
	kfree(chk);
	kfree(dst);
	return result;
}

static void __exit hybmem_kbench_exit(void)
{
}

module_init(hybmem_kbench_init);
module_exit(hybmem_kbench_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("memlab");
MODULE_DESCRIPTION("Real-corpus in-kernel crypto_acomp shootout");
