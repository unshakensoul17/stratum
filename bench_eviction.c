#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Benchmarks 4 bounded hot-page eviction policies on identical traces:
 *   1. FIFO (plain ring buffer)
 *   2. Clock (second-chance 1-bit ref, our current v2.1+ default)
 *   3. SIEVE (NSDI'24: visited bit + moving hand, head insert)
 *   4. S3-FIFO (SOSP'23: 10% Small + 90% Main + 2-bit freq + Ghost ring)
 */

static uint64_t xrand(uint64_t *s) {
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545f4914f6cdd1dULL;
}

static double sim_fifo(const int *trace, size_t n, int cap) {
    int *q = malloc((size_t)cap * sizeof(int));
    int count = 0, head = 0, hits = 0;
    for (int i = 0; i < cap; i++) q[i] = -1;
    for (size_t i = 0; i < n; i++) {
        int key = trace[i], found = 0;
        for (int j = 0; j < count; j++) if (q[j] == key) { found = 1; break; }
        if (found) { hits++; continue; }
        if (count < cap) q[count++] = key;
        else { q[head] = key; head = (head + 1) % cap; }
    }
    free(q);
    return 100.0 * hits / n;
}

static double sim_clock(const int *trace, size_t n, int cap) {
    int *q = malloc((size_t)cap * sizeof(int));
    uint8_t *ref = calloc((size_t)cap, 1);
    int count = 0, hand = 0, hits = 0;
    for (size_t i = 0; i < n; i++) {
        int key = trace[i], found = -1;
        for (int j = 0; j < count; j++) if (q[j] == key) { found = j; break; }
        if (found >= 0) { ref[found] = 1; hits++; continue; }
        if (count < cap) { q[count] = key; ref[count] = 1; count++; }
        else {
            while (ref[hand]) { ref[hand] = 0; hand = (hand + 1) % cap; }
            q[hand] = key; ref[hand] = 1; hand = (hand + 1) % cap;
        }
    }
    free(ref); free(q);
    return 100.0 * hits / n;
}

static double sim_sieve(const int *trace, size_t n, int cap) {
    int *q = malloc((size_t)cap * sizeof(int)); /* circular doubly-linked via array shift */
    uint8_t *vis = calloc((size_t)cap, 1);
    int count = 0, hand = 0, hits = 0;
    for (size_t i = 0; i < n; i++) {
        int key = trace[i], found = -1;
        for (int j = 0; j < count; j++) if (q[j] == key) { found = j; break; }
        if (found >= 0) { vis[found] = 1; hits++; continue; }
        if (count < cap) {
            /* Insert at head (index 0) */
            memmove(q + 1, q, (size_t)count * sizeof(int));
            memmove(vis + 1, vis, (size_t)count);
            q[0] = key; vis[0] = 0; count++; hand++;
            if (hand >= count) hand = count - 1;
        } else {
            while (vis[hand]) {
                vis[hand] = 0;
                hand = (hand == 0) ? (cap - 1) : (hand - 1);
            }
            /* Evict hand, shift [0..hand-1] right by 1, insert new at 0 */
            if (hand > 0) {
                memmove(q + 1, q, (size_t)hand * sizeof(int));
                memmove(vis + 1, vis, (size_t)hand);
            }
            q[0] = key; vis[0] = 0;
        }
    }
    free(vis); free(q);
    return 100.0 * hits / n;
}

static double sim_s3fifo(const int *trace, size_t n, int cap) {
    int sc = cap / 10; if (sc < 1) sc = 1;
    int mc = cap - sc; if (mc < 1) mc = 1;
    int gc = cap;
    int *sm = malloc((size_t)sc * sizeof(int)), *sm_f = calloc((size_t)sc, sizeof(int));
    int *mn = malloc((size_t)mc * sizeof(int)), *mn_f = calloc((size_t)mc, sizeof(int));
    int *gh = malloc((size_t)gc * sizeof(int));
    int sn = 0, sh = 0, mn_n = 0, mh = 0, gn = 0, gh_h = 0, hits = 0;
    for (int i = 0; i < gc; i++) gh[i] = -1;

    for (size_t i = 0; i < n; i++) {
        int key = trace[i], idx = -1;
        for (int j = 0; j < sn; j++) if (sm[j] == key) { idx = j; break; }
        if (idx >= 0) { if (sm_f[idx] < 3) sm_f[idx]++; hits++; continue; }
        for (int j = 0; j < mn_n; j++) if (mn[j] == key) { idx = j; break; }
        if (idx >= 0) { if (mn_f[idx] < 3) mn_f[idx]++; hits++; continue; }

        int in_ghost = 0;
        for (int j = 0; j < gn; j++) if (gh[j] == key) { in_ghost = 1; break; }

        if (in_ghost) {
            /* Promote straight to Main */
            if (mn_n < mc) { mn[mn_n] = key; mn_f[mn_n] = 1; mn_n++; }
            else {
                while (mn_f[mh] > 0) { mn_f[mh]--; mh = (mh + 1) % mc; }
                mn[mh] = key; mn_f[mh] = 1; mh = (mh + 1) % mc;
            }
        } else {
            /* Admit to Small FIFO */
            if (sn < sc) { sm[sn] = key; sm_f[sn] = 0; sn++; }
            else {
                int ev = sm[sh], ev_f = sm_f[sh];
                sm[sh] = key; sm_f[sh] = 0; sh = (sh + 1) % sc;
                if (ev_f >= 1) {
                    if (mn_n < mc) { mn[mn_n] = ev; mn_f[mn_n] = 0; mn_n++; }
                    else {
                        while (mn_f[mh] > 0) { mn_f[mh]--; mh = (mh + 1) % mc; }
                        mn[mh] = ev; mn_f[mh] = 0; mh = (mh + 1) % mc;
                    }
                } else {
                    if (gn < gc) gh[gn++] = ev;
                    else { gh[gh_h] = ev; gh_h = (gh_h + 1) % gc; }
                }
            }
        }
    }
    free(sm); free(sm_f); free(mn); free(mn_f); free(gh);
    return 100.0 * hits / n;
}

static void run_trace(const char *name, const int *trace, size_t n, int cap) {
    printf("%-24s | FIFO=%5.2f%% | Clock=%5.2f%% | SIEVE=%5.2f%% | S3-FIFO=%5.2f%%\n",
           name, sim_fifo(trace, n, cap), sim_clock(trace, n, cap),
           sim_sieve(trace, n, cap), sim_s3fifo(trace, n, cap));
}

int main(void) {
    const size_t N = 100000;
    const int CAP = 128; /* ~10% of 1,280-page working set */
    int *tr = malloc(N * sizeof(int));
    uint64_t rng = 0xabcdef1234567890ULL;

    printf("=== HOT-CACHE EVICTION SHOOTOUT (cap=%d slots, %zu accesses) ===\n", CAP, N);

    /* 1. 80/20 hot/cold */
    for (size_t i = 0; i < N; i++) {
        tr[i] = ((xrand(&rng) % 100) < 80) ? (int)(xrand(&rng) % 100) : (int)(xrand(&rng) % 2000);
    }
    run_trace("80/20 hot/cold", tr, N, CAP);

    /* 2. Scan-heavy (70% one-shot sequential scan + 30% hot working set) */
    int scan = 10000;
    for (size_t i = 0; i < N; i++) {
        if ((xrand(&rng) % 100) < 70) tr[i] = scan++;
        else tr[i] = (int)(xrand(&rng) % 80);
    }
    run_trace("70% scan + 30% hot", tr, N, CAP);

    /* 3. Phase-shift (working set shifts mid-trace) */
    for (size_t i = 0; i < N; i++) {
        int base = (i < N / 2) ? 0 : 5000;
        tr[i] = base + (int)(xrand(&rng) % 140);
    }
    run_trace("Phase-shift (2 regimes)", tr, N, CAP);

    free(tr);
    return 0;
}
