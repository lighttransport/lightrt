/*
 * dispersion.h - an Abbe number as Sellmeier coefficients for LightBSDF (host).
 *
 * n^2 = 1 + B l^2 / (l^2 - C), l in micrometres, with n(587.56 nm) = nd and
 * V = (nd - 1) / (n(486.13 nm) - n(656.27 nm)). For given C the index at d
 * fixes B, and the F-C difference grows with C, so bisection finds C
 * (materialx-conformance MtlxSpec/Extension/SpectralTransport.lean, abbe_fit).
 */
#ifndef MTLXRENDER_DISPERSION_H_
#define MTLXRENDER_DISPERSION_H_

#include <math.h>

#define LB_LD2 (0.58756 * 0.58756)
#define LB_LF2 (0.48613 * 0.48613)
#define LB_LC2 (0.65627 * 0.65627)
#define LB_ABBE_CMAX 0.13 /* resonance below 361 nm, outside the rendered range */

static inline double lb_abbe_spread(double nd, double C) {
    double B = (nd * nd - 1.0) * (LB_LD2 - C) / LB_LD2;
    return sqrt(1.0 + B * LB_LF2 / (LB_LF2 - C)) - sqrt(1.0 + B * LB_LC2 / (LB_LC2 - C));
}

/* Returns 0, leaving b and c, if there is no dispersion to apply; 2 if the
 * curve cannot disperse that much and the strongest one is used. */
static inline int lb_sellmeier_from_abbe(double nd, double V, float b[3], float c[3]) {
    if (!(V > 0.0) || !isfinite(V) || !(nd > 1.0)) return 0;
    double want = (nd - 1.0) / V, lo = 0.0, hi = LB_ABBE_CMAX;
    int r = lb_abbe_spread(nd, hi) < want ? 2 : 1;
    for (int i = 0; i < 60; i++) {
        double m = 0.5 * (lo + hi);
        if (lb_abbe_spread(nd, m) < want) lo = m; else hi = m;
    }
    b[0] = (float)((nd * nd - 1.0) * (LB_LD2 - hi) / LB_LD2);
    c[0] = (float)hi;
    b[1] = b[2] = c[1] = c[2] = 0.0f;
    return r;
}

#endif
