#include "wavelength_sampler.h"

#include <math.h>

void wl_build(WlSampler *w, const float light[400], int importance) {
    double q[400], sum = 0.0;
    for (int i = 0; i < 400; ++i) {
        float c[3];
        sp_cmf(SP_LAMBDA_MIN + (float)i + 0.5f, c);
        q[i] = (importance && light) ? (double)light[i] * (double)(c[0] + c[1] + c[2]) : 1.0;
        if (!(q[i] > 0.0)) q[i] = 0.0;
        sum += q[i];
    }
    int imp = importance && light && sum > 0.0;
    w->cdf[0] = 0.0f;
    double acc = 0.0;
    for (int i = 0; i < 400; ++i) {
        double p = imp ? 0.8 * q[i] / sum + 0.2 / 400.0 : 1.0 / 400.0; /* mass of the cell */
        w->pdf[i] = (float)p;     /* the cell is 1 nm wide: mass = density per nm */
        acc += p;
        w->cdf[i + 1] = (float)acc;
    }
    w->cdf[400] = 1.0f;
}

float wl_pdf(const WlSampler *w, float nm) {
    int c = (int)floorf(nm - SP_LAMBDA_MIN);
    if (c < 0 || c > 399) return 0.0f;
    return w->pdf[c];
}

static float invert(const WlSampler *w, float f, float *pdf) {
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

void wl_hero(const WlSampler *w, float u, float nm[SP_NWL], float pdf[SP_NWL]) {
    for (int i = 0; i < SP_NWL; ++i) {
        float f = u + (float)i / (float)SP_NWL;
        f -= floorf(f);
        nm[i] = invert(w, f, &pdf[i]);
    }
}
