#ifndef LIGHTRT_ROULETTE_GRID_H
#define LIGHTRT_ROULETTE_GRID_H

#include <math.h>

/* For u = k / 2^24 exactly ceil(q * 2^24) draws satisfy u < q.
 * Keep the comparison against q and use the grid probability on survival.
 * Applies only to the high-24-bit uniform generators, with 0 < q <= 1. */
#ifdef __CUDACC__
__host__ __device__
#endif
static inline float rr_grid_probability(float q) {
    return ceilf(q * 16777216.0f) * (1.0f / 16777216.0f);
}

#endif
