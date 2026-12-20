#define _POSIX_C_SOURCE 200809L
#include "hybmem.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned fail_malloc_at;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if (fail_malloc_at && --fail_malloc_at == 0) {
        errno = ENOMEM;
        return NULL;
    }
    return __real_malloc(size);
}

static void fill_page(uint8_t *page, uint64_t seed) {
    for (size_t i = 0; i < HYBMEM_PAGE_SIZE; i++) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        page[i] = (uint8_t)seed;
    }
}

static void check_page(hybmem_pool_t *pool, size_t page_id, const uint8_t *expected) {
    _Alignas(64) uint8_t unaligned[HYBMEM_PAGE_SIZE + 1];
    assert(hybmem_read_page(pool, page_id, unaligned + 1) == 0);
    assert(memcmp(unaligned + 1, expected, HYBMEM_PAGE_SIZE) == 0);
}

int main(void) {
    _Alignas(64) uint8_t old[HYBMEM_PAGE_SIZE + 1], next[HYBMEM_PAGE_SIZE + 1];
    fill_page(old + 1, 117);
    fill_page(next + 1, 292);

    hybmem_pool_t *pool = hybmem_create(2);
    assert(pool);
    assert(hybmem_read_page(pool, 0, next + 1) == -ENOENT);
    assert(hybmem_get_page(pool, 0, next + 1) == -1);
    assert(hybmem_put_page(pool, 0, old + 1) == 0);
    assert(hybmem_put_page(pool, 1, next + 1) == 0);
    old[1] ^= 1;
    fail_malloc_at = 1;
    assert(hybmem_put_page(pool, 0, old + 1) == -1);
    old[1] ^= 1;
    check_page(pool, 0, old + 1);
    check_page(pool, 1, next + 1);
    hybmem_stats_t stats;
    hybmem_get_stats(pool, &stats);
    assert(stats.count_raw_bypass == 2 && stats.live_pages == 2 && stats.puts == 2);
    hybmem_destroy(pool);

    int dup_stdin = dup(STDIN_FILENO);
    assert(dup_stdin >= 0);
    fail_malloc_at = 1;
    assert(hybmem_create(2) == NULL);
    int check_stdin = dup(STDIN_FILENO);
    assert(check_stdin >= 0);
    close(check_stdin);
    close(dup_stdin);

    pool = hybmem_create(2);
    assert(pool);
    fail_malloc_at = 2;
    assert(hybmem_enable_arena(pool, 16384) == -1);
    assert(hybmem_enable_arena(pool, 16384) == 0);
    assert(hybmem_enable_arena(pool, 16384) == -1);
    assert(hybmem_put_page(pool, 0, old + 1) == 0);
    assert(hybmem_put_page(pool, 1, next + 1) == 0);
    fill_page(next + 1, 310);
    assert(hybmem_put_page(pool, 0, next + 1) == 0);
    check_page(pool, 0, next + 1);
    hybmem_destroy(pool);

    char path[] = "/tmp/stratum-faults-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    pool = hybmem_create(128);
    assert(pool);
    assert(write(fd, "old", 3) == 3);
    assert(hybmem_enable_spill(pool, path, HYBMEM_PAGE_SIZE) == -1);
    assert(lseek(fd, 0, SEEK_END) == 3);
    assert(ftruncate(fd, 0) == 0);
    assert(hybmem_enable_spill(pool, path, HYBMEM_PAGE_SIZE) == 0);
    assert(hybmem_enable_spill(pool, path, HYBMEM_PAGE_SIZE) == -1);
    for (size_t page = 0; page < 70; page++) {
        fill_page(next + 1, page + 32);
        assert(hybmem_put_page(pool, page, next + 1) == 0);
    }
    assert(ftruncate(fd, 0) == 0);
    assert(hybmem_read_page(pool, 0, next + 1) == -EIO);
    hybmem_destroy(pool);
    close(fd);
    unlink(path);
    puts("Allocation failures, unaligned pages and spill I/O errors: PASSED");
    return 0;
}
