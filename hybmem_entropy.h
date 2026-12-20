#ifndef HYBMEM_ENTROPY_H
#define HYBMEM_ENTROPY_H

#include <stdint.h>

static inline unsigned hybmem_sample_distinct(const uint8_t *p, unsigned stop_at) {
    uint64_t bm[4] = {0, 0, 0, 0};
    static const int offsets[4] = {0, 1024, 2048, 3072};
    for (int s = 0; s < 4; s++) {
        const uint8_t *q = p + offsets[s];
        for (int j = 0; j < 64; j++) {
            uint8_t b = q[j];
            bm[b >> 6] |= (1ULL << (b & 63));
        }
        if (s >= 2 &&
            (__builtin_popcountll(bm[0]) + __builtin_popcountll(bm[1]) +
             __builtin_popcountll(bm[2]) + __builtin_popcountll(bm[3])) >= (int)stop_at) {
            return stop_at;
        }
    }
    return __builtin_popcountll(bm[0]) + __builtin_popcountll(bm[1]) +
           __builtin_popcountll(bm[2]) + __builtin_popcountll(bm[3]);
}

#endif
