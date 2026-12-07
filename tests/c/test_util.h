/*
 * test_util.h - small deterministic helpers shared by the C tests.
 *
 * Tests use a fixed-seed xorshift64* generator instead of rand() so that every
 * run on every platform sees exactly the same "random" inputs.
 */
#ifndef WAVESTORE_TEST_UTIL_H
#define WAVESTORE_TEST_UTIL_H

#include <stdint.h>

typedef struct test_rng {
    uint64_t state;
} test_rng;

static inline void rng_seed(test_rng *r, uint64_t seed) {
    r->state = seed ? seed : 0x9E3779B97F4A7C15ULL; /* xorshift must not start at 0 */
}

static inline uint64_t rng_next(test_rng *r) {
    uint64_t x = r->state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    r->state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* Uniform integer in [lo, hi], inclusive. Slight modulo bias is fine for tests. */
static inline int64_t rng_range(test_rng *r, int64_t lo, int64_t hi) {
    uint64_t span = (uint64_t)(hi - lo) + 1u;
    if (span == 0) { /* full 64-bit range */
        return (int64_t)rng_next(r);
    }
    return lo + (int64_t)(rng_next(r) % span);
}

#endif /* WAVESTORE_TEST_UTIL_H */
