#define _GNU_SOURCE
/*
 * hybmem_ublk.c — Zero-dependency Linux 6.x/7.0 ublk (io_uring uring_cmd)
 * userspace block device daemon backed by libhybmem.a.
 *
 * Uses raw SYS_io_uring_setup / SYS_io_uring_enter syscalls directly against
 * <linux/io_uring.h> and <linux/ublk_cmd.h> (NO liburing / libublksrv needed).
 *
 * Supports:
 *   - UBLK_IO_OP_READ, WRITE, FLUSH, DISCARD (TRIM), WRITE_ZEROES
 *   - UBLK_F_CMD_IOCTL_ENCODE + UBLK_F_USER_COPY (pread/pwrite on /dev/ublkcN)
 *   - Single-queue event-driven io_uring (no SQPOLL CPU burn on 2-core Celeron!)
 *   - --arena-mb, --hot-cache-mb, --spill-file, --ram-budget-mb, --codec lzav|zstd
 *   - --selftest (unprivileged io_uring ring init + hybmem ublk op dispatch verify)
 *   - Clean teardown: STOP_DEV -> close(/dev/ublkcN) -> DEL_DEV
 *   - SIGUSR1 live stats without disrupting IO loop
 */

#include "hybmem.h"
#include "hybmem_sharded.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/ublk_cmd.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define UBLK_CTRL_DEV "/dev/ublk-control"
#define UBLK_SECTOR_SZ 512
#define UBLK_QD 64
#define UBLK_MAX_IO_BYTES (256 * 1024)

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_stats = 0;

static void on_sigterm(int s) { (void)s; g_stop = 1; }
static void on_sigusr1(int s) { (void)s; g_stats = 1; }

/* ---------- Minimal raw io_uring wrapper (no liburing needed) ---------- */
struct raw_ring {
    int fd;
    size_t sq_map_sz, cq_map_sz, sqes_map_sz;
    void *sq_ptr, *cq_ptr;
    struct io_uring_sqe *sqes;
    unsigned sqe_stride; /* 64 or 128 bytes */

    unsigned *sq_head, *sq_tail, *sq_mask, *sq_array;
    unsigned *cq_head, *cq_tail, *cq_mask;
    struct io_uring_cqe *cqes;
};

static int sys_io_uring_setup(unsigned entries, struct io_uring_params *p) {
    return (int)syscall(SYS_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete, unsigned flags) {
    return (int)syscall(SYS_io_uring_enter, fd, to_submit, min_complete, flags, NULL, 0);
}

static int ring_init(struct raw_ring *r, unsigned entries, unsigned flags) {
    struct io_uring_params p;
    memset(r, 0, sizeof(*r));
    memset(&p, 0, sizeof(p));
    p.flags = flags;
    r->fd = sys_io_uring_setup(entries, &p);
    if (r->fd < 0) return -errno;
    r->sqe_stride = (flags & IORING_SETUP_SQE128) ? 128 : 64;

    r->sq_map_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
    r->cq_map_sz = p.cq_off.cqes  + p.cq_entries * sizeof(struct io_uring_cqe);
    if (p.features & IORING_FEAT_SINGLE_MMAP) {
        if (r->cq_map_sz > r->sq_map_sz) r->sq_map_sz = r->cq_map_sz;
        r->cq_map_sz = r->sq_map_sz;
    }
    r->sq_ptr = mmap(NULL, r->sq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                     r->fd, IORING_OFF_SQ_RING);
    if (r->sq_ptr == MAP_FAILED) { close(r->fd); return -errno; }
    if (p.features & IORING_FEAT_SINGLE_MMAP) {
        r->cq_ptr = r->sq_ptr;
    } else {
        r->cq_ptr = mmap(NULL, r->cq_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                         r->fd, IORING_OFF_CQ_RING);
        if (r->cq_ptr == MAP_FAILED) { munmap(r->sq_ptr, r->sq_map_sz); close(r->fd); return -errno; }
    }
    r->sqes_map_sz = p.sq_entries * r->sqe_stride;
    r->sqes = mmap(NULL, r->sqes_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                   r->fd, IORING_OFF_SQES);
    if (r->sqes == MAP_FAILED) {
        if (r->cq_ptr != r->sq_ptr) munmap(r->cq_ptr, r->cq_map_sz);
        munmap(r->sq_ptr, r->sq_map_sz);
        close(r->fd);
        return -errno;
    }

    r->sq_head  = (unsigned *)((char *)r->sq_ptr + p.sq_off.head);
    r->sq_tail  = (unsigned *)((char *)r->sq_ptr + p.sq_off.tail);
    r->sq_mask  = (unsigned *)((char *)r->sq_ptr + p.sq_off.ring_mask);
    r->sq_array = (unsigned *)((char *)r->sq_ptr + p.sq_off.array);

    r->cq_head  = (unsigned *)((char *)r->cq_ptr + p.cq_off.head);
    r->cq_tail  = (unsigned *)((char *)r->cq_ptr + p.cq_off.tail);
    r->cq_mask  = (unsigned *)((char *)r->cq_ptr + p.cq_off.ring_mask);
    r->cqes     = (struct io_uring_cqe *)((char *)r->cq_ptr + p.cq_off.cqes);
    return 0;
}

static void ring_destroy(struct raw_ring *r) {
    if (r->sqes && r->sqes != MAP_FAILED) munmap(r->sqes, r->sqes_map_sz);
    if (r->cq_ptr && r->cq_ptr != r->sq_ptr && r->cq_ptr != MAP_FAILED) munmap(r->cq_ptr, r->cq_map_sz);
    if (r->sq_ptr && r->sq_ptr != MAP_FAILED) munmap(r->sq_ptr, r->sq_map_sz);
    if (r->fd >= 0) close(r->fd);
    memset(r, 0, sizeof(*r));
    r->fd = -1;
}

static struct io_uring_sqe *ring_get_sqe(struct raw_ring *r) {
    unsigned tail = *r->sq_tail;
    unsigned head = atomic_load_explicit((_Atomic unsigned *)r->sq_head, memory_order_acquire);
    if (tail - head >= (*r->sq_mask + 1)) return NULL;
    unsigned idx = tail & *r->sq_mask;
    struct io_uring_sqe *sqe = (struct io_uring_sqe *)((char *)r->sqes + idx * r->sqe_stride);
    memset(sqe, 0, r->sqe_stride);
    r->sq_array[idx] = idx;
    return sqe;
}

static void ring_submit_sqe(struct raw_ring *r) {
    unsigned tail = *r->sq_tail;
    atomic_store_explicit((_Atomic unsigned *)r->sq_tail, tail + 1, memory_order_release);
}

static int ring_enter_wait(struct raw_ring *r, unsigned to_submit, unsigned min_complete) {
    return sys_io_uring_enter(r->fd, to_submit, min_complete,
                              min_complete ? IORING_ENTER_GETEVENTS : 0);
}

static int ublk_ctrl_cmd(struct raw_ring *ctrl, int ctrl_fd, unsigned cmd_op,
                         const struct ublksrv_ctrl_cmd *cmd) {
    struct io_uring_sqe *sqe = ring_get_sqe(ctrl);
    if (!sqe) return -EBUSY;
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = ctrl_fd;
    sqe->cmd_op = cmd_op;
    sqe->user_data = cmd_op;
    memcpy(sqe->cmd, cmd, sizeof(*cmd));
    ring_submit_sqe(ctrl);
    int rc = ring_enter_wait(ctrl, 1, 1);
    if (rc < 0) return -errno;
    unsigned head = *ctrl->cq_head;
    struct io_uring_cqe *cqe = &ctrl->cqes[head & *ctrl->cq_mask];
    int res = cqe->res;
    atomic_store_explicit((_Atomic unsigned *)ctrl->cq_head, head + 1, memory_order_release);
    return res;
}

/* Unified backend handle: single pool (shards=1) or multi-core sharded pool (shards>1) */
typedef struct {
    int                   use_shards;
    hybmem_pool_t        *single;
    hybmem_shard_pool_t  *sharded;
} hyb_backend_t;

static int backend_put(hyb_backend_t *b, size_t pg, const uint8_t *src4k) {
    return b->use_shards ? hybmem_shard_put_page(b->sharded, pg, src4k)
                         : hybmem_put_page(b->single, pg, src4k);
}

static int backend_get(hyb_backend_t *b, size_t pg, uint8_t *dst4k) {
    return b->use_shards ? hybmem_shard_read_page(b->sharded, pg, dst4k)
                         : hybmem_read_page(b->single, pg, dst4k);
}

static int backend_free(hyb_backend_t *b, size_t pg) {
    return b->use_shards ? hybmem_shard_free_page(b->sharded, pg)
                         : hybmem_free_page(b->single, pg);
}

static void backend_stats(const hyb_backend_t *b, hybmem_stats_t *out) {
    if (b->use_shards) hybmem_shard_get_stats(b->sharded, out);
    else hybmem_get_stats(b->single, out);
}

static void backend_destroy(hyb_backend_t *b) {
    if (b->use_shards) hybmem_shard_destroy(b->sharded);
    else hybmem_destroy(b->single);
    b->single = NULL;
    b->sharded = NULL;
}

static void print_stats(const hyb_backend_t *b, const char *label) {
    hybmem_stats_t st;
    backend_stats(b, &st);
    fprintf(stderr,
            "[hybmem-ublk %s] live=%zu/%zu (%.1f MiB -> %.2f MiB RAM, ratio=%.2fx, total=%.2fx) "
            "zero=%llu dedup=%llu raw=%llu bz=%llu lzav=%llu zstd=%llu spilled=%llu "
            "arena=%.2f/%.2fMiB hot=%llu/%llu avg_put=%.0fns avg_get=%.0fns\n",
            label, st.live_pages, st.total_pages,
            st.logical_bytes / 1048576.0, st.stored_bytes / 1048576.0,
            st.effective_ratio, st.total_ram_ratio,
            (unsigned long long)st.count_zero,
            (unsigned long long)st.count_dedup,
            (unsigned long long)st.count_raw_bypass,
            (unsigned long long)st.count_basezero,
            (unsigned long long)st.count_lzav,
            (unsigned long long)st.count_zstd,
            (unsigned long long)st.count_spilled,
            st.arena_used_bytes / 1048576.0, st.arena_cap_bytes / 1048576.0,
            (unsigned long long)st.hot_hits,
            (unsigned long long)(st.hot_hits + st.hot_misses),
            st.puts ? (double)st.total_put_ns / st.puts : 0.0,
            st.gets ? (double)st.total_get_ns / st.gets : 0.0);
}

static inline uint64_t ublk_user_copy_offset(uint16_t q_id, uint16_t tag, uint32_t off) {
    return UBLKSRV_IO_BUF_OFFSET +
           ((uint64_t)q_id << UBLK_QID_OFF) +
           ((uint64_t)tag << UBLK_TAG_OFF) +
           off;
}

/* ---------- Core hybmem IO dispatch (shared by live loop & selftest) ---------- */
static int hybmem_handle_io(hyb_backend_t *b, uint8_t op,
                            uint64_t byte_off, uint32_t byte_len,
                            uint8_t *buf, uint64_t dev_bytes) {
    uint8_t page_buf[HYBMEM_PAGE_SIZE];
    if (op == UBLK_IO_OP_FLUSH) return 0;
    if (byte_off > dev_bytes || byte_len > dev_bytes - byte_off) return -EIO;

    if (op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES) {
        uint64_t start_pg = (byte_off + HYBMEM_PAGE_SIZE - 1) / HYBMEM_PAGE_SIZE;
        uint64_t end_pg   = (byte_off + byte_len) / HYBMEM_PAGE_SIZE;
        for (uint64_t pg = start_pg; pg < end_pg; pg++) {
            backend_free(b, (size_t)pg);
        }
        return (int)byte_len;
    }
    if (op == UBLK_IO_OP_WRITE) {
        uint64_t pos = byte_off;
        uint32_t rem = byte_len, off = 0;
        while (rem > 0) {
            size_t pg = (size_t)(pos / HYBMEM_PAGE_SIZE);
            size_t pg_off = (size_t)(pos % HYBMEM_PAGE_SIZE);
            size_t chunk = HYBMEM_PAGE_SIZE - pg_off;
            if (chunk > rem) chunk = rem;
            if (pg_off == 0 && chunk == HYBMEM_PAGE_SIZE) {
                if (backend_put(b, pg, buf + off) != 0) return -EIO;
            } else {
                int rc = backend_get(b, pg, page_buf);
                if (rc == -ENOENT) memset(page_buf, 0, HYBMEM_PAGE_SIZE);
                else if (rc != 0) return -EIO;
                memcpy(page_buf + pg_off, buf + off, chunk);
                if (backend_put(b, pg, page_buf) != 0) return -EIO;
            }
            pos += chunk; off += (uint32_t)chunk; rem -= (uint32_t)chunk;
        }
        return (int)byte_len;
    }
    if (op == UBLK_IO_OP_READ) {
        uint64_t pos = byte_off;
        uint32_t rem = byte_len, off = 0;
        while (rem > 0) {
            size_t pg = (size_t)(pos / HYBMEM_PAGE_SIZE);
            size_t pg_off = (size_t)(pos % HYBMEM_PAGE_SIZE);
            size_t chunk = HYBMEM_PAGE_SIZE - pg_off;
            if (chunk > rem) chunk = rem;
            int rc = backend_get(b, pg, page_buf);
            if (rc == -ENOENT) memset(page_buf, 0, HYBMEM_PAGE_SIZE);
            else if (rc != 0) return -EIO;
            memcpy(buf + off, page_buf + pg_off, chunk);
            pos += chunk; off += (uint32_t)chunk; rem -= (uint32_t)chunk;
        }
        return (int)byte_len;
    }
    return -EOPNOTSUPP;
}

static int run_selftest(void) {
    /* Verify ublk op dispatcher on BOTH single and 4-shard pools */
    const uint64_t dev_bytes = 16ULL * 1024 * 1024;
    for (int mode = 0; mode < 2; mode++) {
        hyb_backend_t b = {0};
        if (mode == 0) {
            b.single = hybmem_create(dev_bytes / HYBMEM_PAGE_SIZE);
            if (!b.single) return 2;
        } else {
            b.use_shards = 1;
            b.sharded = hybmem_shard_create(dev_bytes / HYBMEM_PAGE_SIZE, 4);
            if (!b.sharded) return 2;
        }

        uint8_t *wbuf = aligned_alloc(HYBMEM_PAGE_SIZE, 65536);
        uint8_t *rbuf = aligned_alloc(HYBMEM_PAGE_SIZE, 65536);
        for (size_t i = 0; i < 65536; i++) wbuf[i] = (uint8_t)('a' + (i % 26));

        if (hybmem_handle_io(&b, UBLK_IO_OP_WRITE, 0, 65536, wbuf, dev_bytes) != 65536) return 3;
        if (hybmem_handle_io(&b, UBLK_IO_OP_READ,  0, 65536, rbuf, dev_bytes) != 65536) return 4;
        if (memcmp(wbuf, rbuf, 65536) != 0) return 5;

        uint8_t patch[] = "UBLK-RMW-OK!";
        if (hybmem_handle_io(&b, UBLK_IO_OP_WRITE, 4096 + 512, 12, patch, dev_bytes) != 12) return 6;
        if (hybmem_handle_io(&b, UBLK_IO_OP_READ,  4096, 4096, rbuf, dev_bytes) != 4096) return 7;
        if (memcmp(rbuf + 512, patch, 12) != 0) return 8;

        if (hybmem_handle_io(&b, UBLK_IO_OP_FLUSH, 0, 0, NULL, dev_bytes) != 0) return 9;
        if (hybmem_handle_io(&b, UBLK_IO_OP_DISCARD, 0, 65536, NULL, dev_bytes) != 65536) return 10;
        if (hybmem_handle_io(&b, UBLK_IO_OP_READ, 0, 4096, rbuf, dev_bytes) != 4096) return 11;
        for (int i = 0; i < 4096; i++) if (rbuf[i] != 0) return 12;

        print_stats(&b, mode == 0 ? "SELFTEST-SINGLE" : "SELFTEST-4SHARD");
        free(wbuf); free(rbuf);
        backend_destroy(&b);
    }
    puts("hybmem-ublk selftest: dispatcher (single + 4-shard) PASSED");
    struct raw_ring ring;
    int rc = ring_init(&ring, 16, IORING_SETUP_SQE128);
    if (rc != 0) {
        fprintf(stderr, "hybmem-ublk selftest: io_uring_setup(SQE128): %s\n", strerror(-rc));
        return rc == -EPERM || rc == -ENOSYS ? 77 : 1;
    }
    ring_destroy(&ring);
    puts("hybmem-ublk selftest: raw io_uring(SQE128) PASSED");
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --selftest\n"
            "  sudo %s [--dev-id 0] [--size-mb 512] [--shards 1] [--arena-mb 128] [--hot-cache-mb 16] "
            "[--spill-file /path --ram-budget-mb 64] [--codec lzav|zstd] [--mlock]\n",
            prog, prog);
}

int main(int argc, char **argv) {
    int do_selftest = 0, do_mlock = 0;
    int dev_id = 0;
    size_t size_mb = 512, shards = 1, arena_mb = 0, hot_cache_mb = 0, ram_budget_mb = 0;
    const char *spill_file = NULL, *codec_name = "lzav";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0) do_selftest = 1;
        else if (strcmp(argv[i], "--mlock") == 0) do_mlock = 1;
        else if (strcmp(argv[i], "--dev-id") == 0 && i + 1 < argc) dev_id = atoi(argv[++i]);
        else if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc) size_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--shards") == 0 && i + 1 < argc) shards = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--arena-mb") == 0 && i + 1 < argc) arena_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--hot-cache-mb") == 0 && i + 1 < argc) hot_cache_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--spill-file") == 0 && i + 1 < argc) spill_file = argv[++i];
        else if (strcmp(argv[i], "--ram-budget-mb") == 0 && i + 1 < argc) ram_budget_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) codec_name = argv[++i];
        else { usage(argv[0]); return 1; }
    }

    if (do_selftest) return run_selftest();

    signal(SIGINT, on_sigterm);
    signal(SIGTERM, on_sigterm);
    signal(SIGUSR1, on_sigusr1);

    if (do_mlock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        fprintf(stderr, "hybmem-ublk: warning: mlockall failed (%s)\n", strerror(errno));
    }

    uint64_t dev_bytes = (uint64_t)size_mb * 1024 * 1024;
    size_t num_pages = (size_t)(dev_bytes / HYBMEM_PAGE_SIZE);
    hyb_backend_t backend = {0};
    if (shards > 1) {
        backend.use_shards = 1;
        backend.sharded = hybmem_shard_create(num_pages, shards);
        if (!backend.sharded) { fprintf(stderr, "hybmem_shard_create failed\n"); return 1; }
        if (arena_mb > 0 && hybmem_shard_enable_arena(backend.sharded, arena_mb * 1024 * 1024) != 0) {
            perror("hybmem_shard_enable_arena"); backend_destroy(&backend); return 1;
        }
    } else {
        backend.single = hybmem_create(num_pages);
        if (!backend.single) { fprintf(stderr, "hybmem_create failed\n"); return 1; }
        hybmem_set_codec(backend.single, strcmp(codec_name, "zstd") == 0 ? HYBMEM_CODEC_ZSTD : HYBMEM_CODEC_LZAV);
        if (arena_mb > 0 && hybmem_enable_arena(backend.single, arena_mb * 1024 * 1024) != 0) {
            perror("hybmem_enable_arena"); backend_destroy(&backend); return 1;
        }
        if (hot_cache_mb > 0 && hybmem_enable_hot_cache(backend.single, (hot_cache_mb * 1024 * 1024) / HYBMEM_PAGE_SIZE) != 0) {
            perror("hybmem_enable_hot_cache"); backend_destroy(&backend); return 1;
        }
        if (spill_file && ram_budget_mb > 0 && hybmem_enable_spill(backend.single, spill_file, ram_budget_mb * 1024 * 1024) != 0) {
            perror("hybmem_enable_spill"); backend_destroy(&backend); return 1;
        }
    }

    int ctrl_fd = open(UBLK_CTRL_DEV, O_RDWR);
    if (ctrl_fd < 0) {
        perror(UBLK_CTRL_DEV " (run: sudo modprobe ublk_drv)");
        backend_destroy(&backend);
        return 1;
    }

    struct raw_ring ctrl_ring, io_ring;
    if (ring_init(&ctrl_ring, 16, IORING_SETUP_SQE128) != 0) {
        perror("ctrl ring_init"); close(ctrl_fd); backend_destroy(&backend); return 1;
    }

    struct ublksrv_ctrl_dev_info info;
    memset(&info, 0, sizeof(info));
    info.nr_hw_queues = 1;
    info.queue_depth = UBLK_QD;
    info.max_io_buf_bytes = UBLK_MAX_IO_BYTES;
    info.dev_id = (uint32_t)dev_id;
    info.ublksrv_pid = getpid();
    info.flags = UBLK_F_CMD_IOCTL_ENCODE | UBLK_F_USER_COPY;

    struct ublksrv_ctrl_cmd ccmd;
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = (uint16_t)-1;
    ccmd.len = sizeof(info);
    ccmd.addr = (uint64_t)(uintptr_t)&info;

    int rc = ublk_ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_ADD_DEV, &ccmd);
    if (rc < 0) {
        fprintf(stderr, "UBLK_U_CMD_ADD_DEV failed: %s\n", strerror(-rc));
        ring_destroy(&ctrl_ring); close(ctrl_fd); backend_destroy(&backend); return 1;
    }

    struct ublk_params params;
    memset(&params, 0, sizeof(params));
    params.len = sizeof(params);
    params.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD;
    params.basic.logical_bs_shift = 12;   /* 4096 */
    params.basic.physical_bs_shift = 12;  /* 4096 */
    params.basic.io_opt_shift = 12;
    params.basic.io_min_shift = 12;
    params.basic.max_sectors = UBLK_MAX_IO_BYTES / UBLK_SECTOR_SZ;
    params.basic.dev_sectors = dev_bytes / UBLK_SECTOR_SZ;
    params.discard.discard_granularity = HYBMEM_PAGE_SIZE;
    params.discard.max_discard_sectors = UBLK_MAX_IO_BYTES / UBLK_SECTOR_SZ;
    params.discard.max_write_zeroes_sectors = UBLK_MAX_IO_BYTES / UBLK_SECTOR_SZ;
    params.discard.max_discard_segments = 1;

    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = (uint16_t)-1;
    ccmd.len = sizeof(params);
    ccmd.addr = (uint64_t)(uintptr_t)&params;
    rc = ublk_ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_SET_PARAMS, &ccmd);
    if (rc < 0) {
        fprintf(stderr, "UBLK_U_CMD_SET_PARAMS failed: %s\n", strerror(-rc));
        goto del_dev;
    }

    char cpath[64];
    snprintf(cpath, sizeof(cpath), "/dev/ublkc%d", dev_id);
    int ublkc_fd = open(cpath, O_RDWR);
    if (ublkc_fd < 0) { perror(cpath); goto del_dev; }

    size_t iod_sz = (size_t)UBLK_QD * sizeof(struct ublksrv_io_desc);
    struct ublksrv_io_desc *iods = mmap(NULL, iod_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
                                        ublkc_fd, UBLKSRV_CMD_BUF_OFFSET);
    if (iods == MAP_FAILED) { perror("mmap ublkc iod"); close(ublkc_fd); goto del_dev; }

    if (ring_init(&io_ring, UBLK_QD, IORING_SETUP_COOP_TASKRUN | IORING_SETUP_SINGLE_ISSUER) != 0) {
        perror("io ring_init"); munmap(iods, iod_sz); close(ublkc_fd); goto del_dev;
    }

    uint8_t *bounce = aligned_alloc(HYBMEM_PAGE_SIZE, UBLK_MAX_IO_BYTES);
    if (!bounce) { ring_destroy(&io_ring); munmap(iods, iod_sz); close(ublkc_fd); goto del_dev; }

    /* Pre-arm UBLK_QD FETCH_REQ commands before START_DEV */
    for (uint16_t tag = 0; tag < UBLK_QD; tag++) {
        struct io_uring_sqe *sqe = ring_get_sqe(&io_ring);
        sqe->opcode = IORING_OP_URING_CMD;
        sqe->fd = ublkc_fd;
        sqe->cmd_op = UBLK_U_IO_FETCH_REQ;
        sqe->user_data = tag;
        struct ublksrv_io_cmd *cmd = (struct ublksrv_io_cmd *)sqe->cmd;
        cmd->q_id = 0;
        cmd->tag = tag;
        cmd->result = 0;
        cmd->addr = 0; /* unused with UBLK_F_USER_COPY */
        ring_submit_sqe(&io_ring);
    }
    ring_enter_wait(&io_ring, UBLK_QD, 0);

    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = (uint16_t)-1;
    ccmd.data[0] = (uint64_t)getpid();
    rc = ublk_ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_START_DEV, &ccmd);
    if (rc < 0) {
        fprintf(stderr, "UBLK_U_CMD_START_DEV failed: %s\n", strerror(-rc));
        free(bounce); ring_destroy(&io_ring); munmap(iods, iod_sz); close(ublkc_fd); goto del_dev;
    }

    fprintf(stderr, "hybmem-ublk: live on /dev/ublkb%d (%zu MiB, codec=%s, QD=%d). SIGUSR1 for stats, Ctrl+C to stop.\n",
            dev_id, size_mb, codec_name, UBLK_QD);

    while (!g_stop) {
        if (g_stats) { g_stats = 0; print_stats(&backend, "STATS"); }
        rc = ring_enter_wait(&io_ring, 0, 1);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) break;

        unsigned head = *io_ring.cq_head;
        unsigned tail = atomic_load_explicit((_Atomic unsigned *)io_ring.cq_tail, memory_order_acquire);
        unsigned to_submit = 0;
        while (head != tail) {
            struct io_uring_cqe *cqe = &io_ring.cqes[head & *io_ring.cq_mask];
            head++;
            if (cqe->res == UBLK_IO_RES_ABORT) { g_stop = 1; break; }
            uint16_t tag = (uint16_t)cqe->user_data;
            const struct ublksrv_io_desc *iod = &iods[tag];
            uint8_t op = ublksrv_get_op(iod);
            uint64_t byte_off = iod->start_sector * UBLK_SECTOR_SZ;
            uint32_t byte_len = iod->nr_sectors * UBLK_SECTOR_SZ;
            int res = 0;

            if (byte_len > UBLK_MAX_IO_BYTES) {
                res = -EIO;
            } else if (op == UBLK_IO_OP_WRITE) {
                uint64_t uoff = ublk_user_copy_offset(0, tag, 0);
                ssize_t r = pread(ublkc_fd, bounce, byte_len, (off_t)uoff);
                res = (r == (ssize_t)byte_len)
                    ? hybmem_handle_io(&backend, op, byte_off, byte_len, bounce, dev_bytes)
                    : -EIO;
            } else if (op == UBLK_IO_OP_READ) {
                res = hybmem_handle_io(&backend, op, byte_off, byte_len, bounce, dev_bytes);
                if (res >= 0) {
                    uint64_t uoff = ublk_user_copy_offset(0, tag, 0);
                    ssize_t w = pwrite(ublkc_fd, bounce, byte_len, (off_t)uoff);
                    if (w != (ssize_t)byte_len) res = -EIO;
                }
            } else {
                res = hybmem_handle_io(&backend, op, byte_off, byte_len, NULL, dev_bytes);
            }

            struct io_uring_sqe *sqe = ring_get_sqe(&io_ring);
            if (!sqe) break;
            sqe->opcode = IORING_OP_URING_CMD;
            sqe->fd = ublkc_fd;
            sqe->cmd_op = UBLK_U_IO_COMMIT_AND_FETCH_REQ;
            sqe->user_data = tag;
            struct ublksrv_io_cmd *cmd = (struct ublksrv_io_cmd *)sqe->cmd;
            cmd->q_id = 0;
            cmd->tag = tag;
            cmd->result = res;
            cmd->addr = 0;
            ring_submit_sqe(&io_ring);
            to_submit++;
        }
        atomic_store_explicit((_Atomic unsigned *)io_ring.cq_head, head, memory_order_release);
        if (to_submit > 0) ring_enter_wait(&io_ring, to_submit, 0);
    }

    print_stats(&backend, "FINAL");
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = (uint16_t)-1;
    ublk_ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_STOP_DEV, &ccmd);
    free(bounce);
    ring_destroy(&io_ring);
    munmap(iods, iod_sz);
    close(ublkc_fd);

del_dev:
    memset(&ccmd, 0, sizeof(ccmd));
    ccmd.dev_id = (uint32_t)dev_id;
    ccmd.queue_id = (uint16_t)-1;
    ublk_ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_DEL_DEV, &ccmd);
    ring_destroy(&ctrl_ring);
    close(ctrl_fd);
    backend_destroy(&backend);
    return 0;
}
