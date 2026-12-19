/*
 * wavelength_sampler.h - hero wavelength sets drawn from a density on 380-780 nm (EXT-004).
 *
 * The density is a defensive mixture p = 0.8 q + 0.2 / 400, where q is proportional to the
 * light spectrum times (xbar + ybar + zbar): wavelengths the scene is bright at and the eye is
 * sensitive to get more samples, and the uniform part keeps p > 0 everywhere, so the estimator
 * stays unbiased for every integrand. A hero set takes the three CDF values u, u + 1/3, u + 2/3
 * (mod 1), so each wavelength is marginally distributed as p and the three are stratified.
 * Estimator of a spectral radiance L(l): (1/3) sum_i  w(l_i) L(l_i) / p(l_i).
 */
#ifndef MTLXRENDER_WAVELENGTH_SAMPLER_H_
#define MTLXRENDER_WAVELENGTH_SAMPLER_H_

#include "spectral.h"

typedef struct {
    float pdf[400];  /* density per nm on the 400 one-nm cells (cell i: 380 + i .. 381 + i) */
    float cdf[401];
} WlSampler;

/* light: spectrum of the lights on the 400 cells (NULL or importance = 0 gives uniform). */
void wl_build(WlSampler *w, const float light[400], int importance);
/* Device-safe (SP_FN) so the CUDA / HIP integrators share it; the table is built on the host. */
SP_FN float wl_pdf(const WlSampler *w, float nm) {
    int c = (int)floorf(nm - SP_LAMBDA_MIN);
    if (c < 0 || c > 399) return 0.0f;
    return w->pdf[c];
}
SP_FN float wl_invert(const WlSampler *w, float f, float *pdf) {
    int lo = 0, hi = 399;
    while (lo < hi) {
        int mid = (lo + hi + 1) >> 1;
        if (w->cdf[mid] <= f) lo = mid; else hi = mid - 1;
    }
    float m = w->cdf[lo + 1] - w->cdf[lo], t = m > 0.0f ? (f - w->cdf[lo]) / m : 0.5f;
    if (t < 0.0f) t = 0.0f;
    if (t > 0.999999f) t = 0.999999f;
    *pdf = w->pdf[lo];
    return SP_LAMBDA_MIN + (float)lo + t;
}
/* Hero set for u in [0,1): nm[i] and its density pdf[i] (per nm). */
SP_FN void wl_hero(const WlSampler *w, float u, float nm[SP_NWL], float pdf[SP_NWL]) {
    for (int i = 0; i < SP_NWL; ++i) {
        float f = u + (float)i / (float)SP_NWL;
        f -= floorf(f);
        nm[i] = wl_invert(w, f, &pdf[i]);
    }
}

#endif
