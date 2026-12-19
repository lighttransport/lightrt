/*
 * Exhaustive accuracy of the libm-dependent factors of skin.h, for Lean LightBsdfSkinInputs.
 * Every float wavelength nm in [380, 780] (about 8.6 million values): the float factors that depend on nm
 * only (baseline, eumelanin, pheomelanin, dermal scattering, the two haemoglobin interpolations) against
 * double references with the decimal constants; every float x in the packaging range: lbs_skin_pack(x)
 * against (1 - exp(-x)) / x in double (expm1). Prints the largest relative error of each, rounded up.
 * The double references are within about 1e-15 relative of the exact values; the printed bounds add 1e-12.
 * Exits non-zero if a bound exceeds what Lean LightBsdfSkinInputs assumes (8.6e-7; packaging 1.01e-7).
 * Build: cc -O2 -std=c11 -ffp-contract=off -fopenmp -I.. skin_exhaustive.c -o skin_exhaustive -lm
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "skin.h"

static float next_up(float x) { unsigned u; memcpy(&u, &x, 4); ++u; memcpy(&x, &u, 4); return x; }
static double rel(double a, double b) { return fabs(a / b - 1.0); }
static double tab(const float *T, double t) {            /* exact interpolation at exact position t */
    if (t < 0) t = 0;
    if (t > 80) t = 80;
    int i = (int)t; if (i > 79) i = 79;
    double f = t - i;
    return T[i] * (1.0 - f) + T[i + 1] * f;
}

int main(void) {
    const float *c = LBS_SKIN_COEF;
    double e[6] = {0}; /* base eum pheo musp o2 hb */
    double tmin = 1e30, tmax = 0;
    long n = 0;
    for (float nm = 380.0f; nm <= 780.0f; nm = next_up(nm), ++n) {
        float base = 7.84e8f * powf(nm, -3.255f);
        float eum = 6.6e11f * powf(nm, -3.33f);
        float pheo = (1.0f / 3.0f) * 6.6e11f * powf(500.0f, -3.33f) * powf(nm / 500.0f, -2.5f);
        float musp = c[6] * powf(nm / 500.0f, -1.3f);
        float o2 = lbs_skin_blood(nm, 1.0f), hb = lbs_skin_blood(nm, 0.0f) ;
        double x = nm;
        double rb = 7.84e8 * pow(x, -3.255), re = 6.6e11 * pow(x, -3.33);
        double rp = 6.6e11 / 3.0 * pow(500.0, -3.33) * pow(x / 500.0, -2.5), rm = 64.0 * pow(x / 500.0, -1.3);
        double t = (x - 380.0) / 5.0;
        double ro = tab(LBS_SKIN_HBO2, t), rh = tab(LBS_SKIN_HB, t);
        double r[6] = {rel(base, rb), rel(eum, re), rel(pheo, rp), rel(musp, rm), rel(o2, ro), rel(hb, rh)};
        for (int k = 0; k < 6; ++k) if (r[k] > e[k]) e[k] = r[k];
        double lo = fmin(ro, rh), hi = fmax(ro, rh);
        if (lo < tmin) tmin = lo;
        if (hi > tmax) tmax = hi;
    }
    /* packaging: every float x the code can form, bl * c7 with bl in [tmin, tmax] (with a 1e-5 margin) */
    float x0 = (float)(tmin * 0.0015 * 0.99999), x1 = (float)(tmax * 0.0015 * 1.00001);
    double ep = 0; long m = 0;
    for (float x = x0; x <= x1; x = next_up(x), ++m) {
        double ref = -expm1(-(double)x) / (double)x;
        double r = rel(lbs_skin_pack(x), ref);
        if (r > ep) ep = r;
    }
    const char *nmz[6] = {"base", "eumelanin", "pheomelanin", "musp", "hbo2", "hb"};
    printf("%ld wavelengths in [380, 780]\n", n);
    for (int k = 0; k < 6; ++k) printf("%-12s max relative error %.6e  (bound %.6e)\n", nmz[k], e[k], e[k] + 1e-12);
    printf("haemoglobin range [%.6g, %.6g] cm^-1\n", tmin, tmax);
    printf("%ld packaging arguments in [%.6g, %.6g]: max relative error %.6e (bound %.6e)\n", m, x0, x1, ep, ep + 1e-12);
    /* the bounds Lean LightBsdfSkinInputs assumes: eps = 8.6e-7 for the six factors, 1.01e-7 for packaging */
    int bad = ep + 1e-12 > 1.01e-7;
    for (int k = 0; k < 6; ++k) bad |= e[k] + 1e-12 > 8.6e-7;
    printf(bad ? "FAIL: above the Lean bounds\n" : "within the Lean bounds\n");
    return bad;
}
