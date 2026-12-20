#define _GNU_SOURCE
#include "hybmem.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/nbd.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static void print_stats(const hybmem_pool_t *pool, const char *label);

static volatile sig_atomic_t g_stop = 0;
static int g_nbd_fd = -1;
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;

static void on_sigterm(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_nbd_fd >= 0) ioctl(g_nbd_fd, NBD_DISCONNECT);
}

typedef struct {
    hybmem_pool_t *pool;
    sigset_t       mask;
} stats_arg_t;

/* Dedicated SIGUSR1 waiter thread: NEVER interrupts ioctl(NBD_DO_IT)! */
static void *stats_thread_fn(void *arg) {
    stats_arg_t *sa = (stats_arg_t *)arg;
    for (;;) {
        int sig = 0;
        if (sigwait(&sa->mask, &sig) != 0) break;
        if (g_stop) break;
        if (sig == SIGUSR1) {
            pthread_mutex_lock(&g_pool_mu);
            print_stats(sa->pool, "STATS");
            pthread_mutex_unlock(&g_pool_mu);
        }
    }
    return NULL;
}

static inline uint64_t be64_to_cpu(uint64_t x) {
    return ((uint64_t)ntohl((uint32_t)(x >> 32))) |
           ((uint64_t)ntohl((uint32_t)(x & 0xffffffffULL)) << 32);
}

static inline uint64_t cpu_to_be64(uint64_t x) {
    return be64_to_cpu(x);
}

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = write(fd, p + sent, n - sent);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)r;
    }
    return 0;
}

static void print_stats(const hybmem_pool_t *pool, const char *label) {
    hybmem_stats_t st;
    hybmem_get_stats(pool, &st);
    fprintf(stderr,
            "[hybmem-nbd %s] live=%zu/%zu (%.1f MiB -> %.2f MiB RAM, ratio=%.2fx, total=%.2fx) "
            "zero=%llu dedup=%llu raw=%llu bz=%llu lzav=%llu zstd=%llu spilled=%llu "
            "(flushes=%llu wr=%.2fMiB rd=%.2fMiB) arena=%.2f/%.2fMiB hot=%llu/%llu avg_put=%.0fns avg_get=%.0fns\n",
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
            (unsigned long long)st.spill_flushes,
            st.spill_bytes_written / 1048576.0,
            st.spill_bytes_read / 1048576.0,
            st.arena_used_bytes / 1048576.0,
            st.arena_cap_bytes / 1048576.0,
            (unsigned long long)st.hot_hits,
            (unsigned long long)(st.hot_hits + st.hot_misses),
            st.puts ? (double)st.total_put_ns / st.puts : 0.0,
            st.gets ? (double)st.total_get_ns / st.gets : 0.0);
}

/* ---------- Core NBD request server loop ---------- */
static int serve_nbd_socket(int sock, hybmem_pool_t *pool, uint64_t dev_bytes) {
    uint8_t page_buf[HYBMEM_PAGE_SIZE];
    uint8_t *io_buf = NULL;
    size_t io_cap = 0;

    for (;;) {
        if (g_stop) break;

        struct nbd_request req;
        if (read_all(sock, &req, sizeof(req)) != 0) break;

        uint32_t magic = ntohl(req.magic);
        uint32_t type  = ntohl(req.type) & 0x0000ffffU;
        uint64_t from  = be64_to_cpu(req.from);
        uint32_t len   = ntohl(req.len);

        struct nbd_reply rep;
        rep.magic = htonl(NBD_REPLY_MAGIC);
        rep.error = htonl(0);
        memcpy(rep.handle, req.handle, sizeof(rep.handle));

        if (magic != NBD_REQUEST_MAGIC) {
            fprintf(stderr, "hybmem-nbd: bad request magic 0x%x\n", magic);
            break;
        }

        if (type == NBD_CMD_DISC) {
            break;
        }

        if (type == NBD_CMD_FLUSH) {
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
            continue;
        }

        if (from > dev_bytes || len > dev_bytes - from) {
            rep.error = htonl(EIO);
            if (type == NBD_CMD_WRITE && len > 0) {
                /* drain payload */
                if (len > io_cap) {
                    uint8_t *nb = realloc(io_buf, len);
                    if (!nb) break;
                    io_buf = nb; io_cap = len;
                }
                if (read_all(sock, io_buf, len) != 0) break;
            }
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
            continue;
        }

        if (len > io_cap) {
            uint8_t *nb = realloc(io_buf, len ? len : 4096);
            if (!nb) {
                rep.error = htonl(ENOMEM);
                write_all(sock, &rep, sizeof(rep));
                break;
            }
            io_buf = nb;
            io_cap = len ? len : 4096;
        }

        if (type == NBD_CMD_WRITE) {
            if (len > 0 && read_all(sock, io_buf, len) != 0) break;
            uint64_t pos = from;
            uint32_t rem = len;
            uint32_t off = 0;
            pthread_mutex_lock(&g_pool_mu);
            while (rem > 0) {
                size_t pg = (size_t)(pos / HYBMEM_PAGE_SIZE);
                size_t pg_off = (size_t)(pos % HYBMEM_PAGE_SIZE);
                size_t chunk = HYBMEM_PAGE_SIZE - pg_off;
                if (chunk > rem) chunk = rem;

                if (pg_off == 0 && chunk == HYBMEM_PAGE_SIZE) {
                    if (hybmem_put_page(pool, pg, io_buf + off) != 0) {
                        rep.error = htonl(EIO);
                        break;
                    }
                } else {
                    int rc = hybmem_read_page(pool, pg, page_buf);
                    if (rc == -ENOENT) {
                        memset(page_buf, 0, HYBMEM_PAGE_SIZE);
                    } else if (rc != 0) {
                        rep.error = htonl(EIO);
                        break;
                    }
                    memcpy(page_buf + pg_off, io_buf + off, chunk);
                    if (hybmem_put_page(pool, pg, page_buf) != 0) {
                        rep.error = htonl(EIO);
                        break;
                    }
                }
                pos += chunk;
                off += (uint32_t)chunk;
                rem -= (uint32_t)chunk;
            }
            pthread_mutex_unlock(&g_pool_mu);
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
        } else if (type == NBD_CMD_READ) {
            uint64_t pos = from;
            uint32_t rem = len;
            uint32_t off = 0;
            pthread_mutex_lock(&g_pool_mu);
            while (rem > 0) {
                size_t pg = (size_t)(pos / HYBMEM_PAGE_SIZE);
                size_t pg_off = (size_t)(pos % HYBMEM_PAGE_SIZE);
                size_t chunk = HYBMEM_PAGE_SIZE - pg_off;
                if (chunk > rem) chunk = rem;

                int rc = hybmem_read_page(pool, pg, page_buf);
                if (rc == -ENOENT) {
                    memset(page_buf, 0, HYBMEM_PAGE_SIZE);
                } else if (rc != 0) {
                    rep.error = htonl(EIO);
                    break;
                }
                memcpy(io_buf + off, page_buf + pg_off, chunk);
                pos += chunk;
                off += (uint32_t)chunk;
                rem -= (uint32_t)chunk;
            }
            pthread_mutex_unlock(&g_pool_mu);
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
            if (rep.error == 0 && len > 0 && write_all(sock, io_buf, len) != 0) break;
        } else if (type == NBD_CMD_TRIM) {
            uint64_t start_pg = (from + HYBMEM_PAGE_SIZE - 1) / HYBMEM_PAGE_SIZE;
            uint64_t end_pg   = (from + len) / HYBMEM_PAGE_SIZE;
            pthread_mutex_lock(&g_pool_mu);
            for (uint64_t pg = start_pg; pg < end_pg; pg++) {
                hybmem_free_page(pool, (size_t)pg);
            }
            pthread_mutex_unlock(&g_pool_mu);
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
        } else {
            rep.error = htonl(EINVAL);
            if (write_all(sock, &rep, sizeof(rep)) != 0) break;
        }
    }

    free(io_buf);
    return 0;
}

/* ---------- Unprivileged End-to-End NBD Protocol Self-Test ---------- */
typedef struct {
    int sock;
    hybmem_pool_t *pool;
    uint64_t dev_bytes;
} server_arg_t;

static void *server_thread(void *arg) {
    server_arg_t *sa = (server_arg_t *)arg;
    serve_nbd_socket(sa->sock, sa->pool, sa->dev_bytes);
    return NULL;
}

static int nbd_client_cmd(int fd, uint32_t type, uint64_t handle, uint64_t from, uint32_t len, const void *wdata, void *rdata) {
    struct nbd_request req;
    req.magic = htonl(NBD_REQUEST_MAGIC);
    req.type  = htonl(type);
    memcpy(req.handle, &handle, 8);
    req.from  = cpu_to_be64(from);
    req.len   = htonl(len);
    if (write_all(fd, &req, sizeof(req)) != 0) return -1;
    if (type == NBD_CMD_WRITE && len > 0) {
        if (write_all(fd, wdata, len) != 0) return -1;
    }
    if (type == NBD_CMD_DISC) return 0;
    struct nbd_reply rep;
    if (read_all(fd, &rep, sizeof(rep)) != 0) return -1;
    if (ntohl(rep.magic) != NBD_REPLY_MAGIC || ntohl(rep.error) != 0) return -1;
    if (type == NBD_CMD_READ && len > 0) {
        if (read_all(fd, rdata, len) != 0) return -1;
    }
    return 0;
}

static int run_selftest(void) {
    const size_t size_mb = 16;
    const uint64_t dev_bytes = (uint64_t)size_mb * 1024 * 1024;
    const size_t num_pages = dev_bytes / HYBMEM_PAGE_SIZE;

    hybmem_pool_t *pool = hybmem_create(num_pages);
    if (!pool) return 1;

    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) {
        perror("socketpair");
        hybmem_destroy(pool);
        return 1;
    }

    server_arg_t sa = { .sock = sp[1], .pool = pool, .dev_bytes = dev_bytes };
    pthread_t th;
    pthread_create(&th, NULL, server_thread, &sa);

    uint8_t *wbuf = malloc(65536);
    uint8_t *rbuf = malloc(65536);

    /* 1. Multi-page aligned write & read (text/JSON) */
    for (size_t i = 0; i < 65536; i++) wbuf[i] = (uint8_t)('A' + (i % 26));
    if (nbd_client_cmd(sp[0], NBD_CMD_WRITE, 1, 0, 65536, wbuf, NULL) != 0) return 2;
    if (nbd_client_cmd(sp[0], NBD_CMD_READ,  2, 0, 65536, NULL, rbuf) != 0) return 3;
    if (memcmp(wbuf, rbuf, 65536) != 0) { fprintf(stderr, "fail test 1\n"); return 4; }

    /* 2. Partial unaligned sub-page write & read (read-modify-write path) */
    const char *msg = "HYBMEM-NBD-UNALIGNED-TEST!";
    size_t mlen = strlen(msg);
    if (nbd_client_cmd(sp[0], NBD_CMD_WRITE, 3, 4096 + 137, (uint32_t)mlen, msg, NULL) != 0) return 5;
    if (nbd_client_cmd(sp[0], NBD_CMD_READ,  4, 4096, 4096, NULL, rbuf) != 0) return 6;
    if (memcmp(rbuf + 137, msg, mlen) != 0 || rbuf[0] != wbuf[4096]) {
        fprintf(stderr, "fail test 2 (partial RMW)\n"); return 7;
    }

    /* 3. Flush & TRIM (discard frees pages back to 0 bytes!) */
    if (nbd_client_cmd(sp[0], NBD_CMD_FLUSH, 5, 0, 0, NULL, NULL) != 0) return 8;
    if (nbd_client_cmd(sp[0], NBD_CMD_TRIM,  6, 0, 65536, NULL, NULL) != 0) return 9;
    if (nbd_client_cmd(sp[0], NBD_CMD_READ,  7, 0, 4096, NULL, rbuf) != 0) return 10;
    for (int i = 0; i < 4096; i++) {
        if (rbuf[i] != 0) { fprintf(stderr, "fail test 3 (trim not zero)\n"); return 11; }
    }

    /* 4. Duplicate + sparse + high-entropy pages over NBD */
    uint8_t *sparse = calloc(1, 4096);
    uint64_t *sw = (uint64_t *)sparse;
    for (int i = 0; i < 512; i += 4) sw[i] = 0x000055aa00400000ULL + i * 8;
    for (int p = 0; p < 32; p++) {
        if (nbd_client_cmd(sp[0], NBD_CMD_WRITE, 100 + p, (uint64_t)p * 4096, 4096, sparse, NULL) != 0)
            return 12;
    }
    if (nbd_client_cmd(sp[0], NBD_CMD_READ, 200, 17 * 4096, 4096, NULL, rbuf) != 0) return 13;
    if (memcmp(sparse, rbuf, 4096) != 0) return 14;

    /* Clean disconnect */
    nbd_client_cmd(sp[0], NBD_CMD_DISC, 999, 0, 0, NULL, NULL);
    pthread_join(th, NULL);

    print_stats(pool, "SELFTEST-PASSED");
    hybmem_stats_t st;
    hybmem_get_stats(pool, &st);
    if (st.live_pages != 32 || st.count_dedup != 31 || st.count_basezero != 1) {
        fprintf(stderr, "unexpected stats: live=%zu dedup=%llu bz=%llu\n",
                st.live_pages, (unsigned long long)st.count_dedup, (unsigned long long)st.count_basezero);
        return 15;
    }

    free(sparse); free(wbuf); free(rbuf);
    close(sp[0]); close(sp[1]);
    hybmem_destroy(pool);
    printf("hybmem-nbd selftest: ALL NBD PROTOCOL CHECKS PASSED (WRITE/READ/RMW/FLUSH/TRIM/DEDUP/DISC)\n");
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --selftest\n"
            "  sudo %s --dev /dev/nbd0 --size-mb 1024 [--mlock] [--arena-mb 256] [--hot-cache-mb 16] [--spill-file /path --ram-budget-mb 256]\n\n"
            "Send SIGUSR1 to print live compression stats.\n",
            prog, prog);
}

int main(int argc, char **argv) {
    const char *dev = NULL;
    const char *spill_file = NULL;
    size_t ram_budget_mb = 0;
    size_t arena_mb = 0;
    size_t hot_cache_mb = 0;
    size_t size_mb = 512;
    const char *codec_name = "lzav";
    int do_selftest = 0;
    int do_mlock = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0) do_selftest = 1;
        else if (strcmp(argv[i], "--mlock") == 0) do_mlock = 1;
        else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) dev = argv[++i];
        else if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc) size_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--spill-file") == 0 && i + 1 < argc) spill_file = argv[++i];
        else if (strcmp(argv[i], "--ram-budget-mb") == 0 && i + 1 < argc) ram_budget_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--arena-mb") == 0 && i + 1 < argc) arena_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--hot-cache-mb") == 0 && i + 1 < argc) hot_cache_mb = (size_t)strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) codec_name = argv[++i];
        else { usage(argv[0]); return 1; }
    }

    if (do_selftest) return run_selftest();
    if (!dev || size_mb == 0) { usage(argv[0]); return 1; }

    /* Block SIGUSR1 on main & child threads so ioctl(NBD_DO_IT) is never interrupted! */
    sigset_t usr1_mask;
    sigemptyset(&usr1_mask);
    sigaddset(&usr1_mask, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1_mask, NULL);

    signal(SIGINT, on_sigterm);
    signal(SIGTERM, on_sigterm);

    if (do_mlock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        fprintf(stderr, "warning: mlockall failed (%s); avoid using as swap without --mlock\n",
                strerror(errno));
    }

    uint64_t dev_bytes = (uint64_t)size_mb * 1024 * 1024;
    size_t num_pages = (size_t)(dev_bytes / HYBMEM_PAGE_SIZE);
    hybmem_pool_t *pool = hybmem_create(num_pages);
    if (!pool) { fprintf(stderr, "hybmem_create failed\n"); return 1; }
    hybmem_set_codec(pool, strcmp(codec_name, "zstd") == 0 ? HYBMEM_CODEC_ZSTD : HYBMEM_CODEC_LZAV);

    if (arena_mb > 0) {
        if (hybmem_enable_arena(pool, arena_mb * 1024 * 1024) != 0) {
            perror("hybmem_enable_arena");
            hybmem_destroy(pool);
            return 1;
        }
        fprintf(stderr, "hybmem-nbd: zero-malloc slab arena enabled (%zu MiB)\n", arena_mb);
    }

    if (hot_cache_mb > 0) {
        size_t hp = (hot_cache_mb * 1024 * 1024) / HYBMEM_PAGE_SIZE;
        if (hybmem_enable_hot_cache(pool, hp) != 0) {
            perror("hybmem_enable_hot_cache");
            hybmem_destroy(pool);
            return 1;
        }
        fprintf(stderr, "hybmem-nbd: Hot-4KB raw LRU cache enabled (%zu MiB, %zu pages)\n",
                hot_cache_mb, hp);
    }

    if (spill_file && ram_budget_mb > 0) {
        if (hybmem_enable_spill(pool, spill_file, ram_budget_mb * 1024 * 1024) != 0) {
            perror("hybmem_enable_spill");
            hybmem_destroy(pool);
            return 1;
        }
        fprintf(stderr, "hybmem-nbd: cold-SSD spill enabled (%s, RAM budget=%zu MiB, 256KB coalescing)\n",
                spill_file, ram_budget_mb);
    }

    int nbd = open(dev, O_RDWR);
    if (nbd < 0) { perror(dev); hybmem_destroy(pool); return 1; }
    g_nbd_fd = nbd;

    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) {
        perror("socketpair");
        close(nbd); hybmem_destroy(pool); return 1;
    }

    if (ioctl(nbd, NBD_SET_BLKSIZE, (unsigned long)HYBMEM_PAGE_SIZE) < 0 ||
        ioctl(nbd, NBD_SET_SIZE_BLOCKS, (unsigned long)num_pages) < 0 ||
        ioctl(nbd, NBD_CLEAR_SOCK) < 0) {
        perror("nbd setup ioctl");
        close(sp[0]); close(sp[1]); close(nbd); hybmem_destroy(pool); return 1;
    }
#ifdef NBD_SET_FLAGS
    unsigned long flags = NBD_FLAG_SEND_FLUSH | NBD_FLAG_SEND_TRIM;
    ioctl(nbd, NBD_SET_FLAGS, flags);
#endif
    if (ioctl(nbd, NBD_SET_SOCK, sp[0]) < 0) {
        perror("NBD_SET_SOCK");
        close(sp[0]); close(sp[1]); close(nbd); hybmem_destroy(pool); return 1;
    }

    server_arg_t sa = { .sock = sp[1], .pool = pool, .dev_bytes = dev_bytes };
    stats_arg_t stat_arg = { .pool = pool, .mask = usr1_mask };
    pthread_t th, stats_th;
    pthread_create(&th, NULL, server_thread, &sa);
    pthread_create(&stats_th, NULL, stats_thread_fn, &stat_arg);

    fprintf(stderr, "hybmem-nbd: attached %s (%zu MiB, %zu pages). Send SIGUSR1 for stats, Ctrl+C to stop.\n",
            dev, size_mb, num_pages);
    while (!g_stop) {
        if (ioctl(nbd, NBD_DO_IT) < 0) {
            if (errno == EINTR && !g_stop) continue;
            if (!g_stop) perror("NBD_DO_IT");
        }
        break;
    }
    ioctl(nbd, NBD_CLEAR_SOCK);
    g_stop = 1;
    pthread_kill(stats_th, SIGUSR1); /* wake sigwait cleanly */
    shutdown(sp[0], SHUT_RDWR);
    pthread_join(th, NULL);
    pthread_join(stats_th, NULL);

    print_stats(pool, "FINAL");
    close(sp[0]); close(sp[1]); close(nbd);
    hybmem_destroy(pool);
    return 0;
}
