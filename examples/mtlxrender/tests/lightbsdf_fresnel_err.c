/*
 * Error of lb_fresnel (binary32) against the exact dielectric Fresnel term in long double, by
 * eta and by incidence cosine c. Measured behaviour, not a proof:
 *  - eta < 1 (no total internal reflection): at most about 5 u everywhere, even for c -> 0;
 *  - eta > 1: the error grows towards the critical angle, where the binary32 Snell discriminant
 *    k = 1 - eta^2 (1 - c^2) has an absolute error of a few u and sqrt(k) amplifies it: the worst
 *    error found grows with the number of samples as they approach the critical angle (1.1e4 u =
 *    7e-4 at 2 million, 3.3e4 u = 2e-3 at 20 million); the proved bound below is the guarantee;
 *  - eta = 1 exactly: k = 1 - (1 - c^2) cancels, so F = 1 (instead of 0) for c < 2^-12 (about
 *    2.4e-4). Writing k = (1 - eta)(1 + eta) + (eta c)^2 removes that case but raises the
 *    critical-angle error for eta = 3 (up to 3e4 u in a trial), so lb_snell_k is unchanged.
 * Proved (LightBsdfFresnelRel.lean, `lb_fresnel_error`): for eta <= 4, m = min(c, eta c) with
 * 100 u <= m, |F^ - F| <= (135 u + 10 (sqrt(120 u) + 1.1 u)) / m. The test checks it too; the
 * largest error is a few percent of it (sqrt amplifies a 120 u error of the discriminant).
 * Exit status 1 if a measured or proved bound is exceeded. Build: cc -O2 -ffp-contract=off -std=c11
 * lightbsdf_fresnel_err.c -lm.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../lightbsdf.h"

#define fresnel_under_test lb_fresnel

static long double exact(long double eta, long double c) {
    long double k = 1 - eta * eta * (1 - c * c);
    if (k <= 0) return 1;
    long double t = sqrtl(k), a = (eta * c - t) / (eta * c + t), b = (c - eta * t) / (c + eta * t);
    return (a * a + b * b) / 2;
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 2000000;
    const double u = 0x1p-24;
    const double lo[8] = {1e-5, 1e-4, 1e-3, 1e-2, 1e-1, 0.5, 0.9, 1.0};
    int fail = 0;
    uint64_t s = 88172645463325252ull;
    /* eta below one, above one, and one itself */
    const double below[] = {1.0 / 3, 0.5, 0.7, 0.95}, above[] = {1.05, 1.5, 2.0, 3.0};
    double worst_below = 0, worst_above = 0, worst_one = 0, worst_one_c = 0, worst_frac = 0;
    long proved_viol = 0;
    for (int pass = 0; pass < 3; ++pass) {
        int ne = pass == 2 ? 1 : 4;
        for (int ei = 0; ei < ne; ++ei) {
            float eta = (float)(pass == 0 ? below[ei] : pass == 1 ? above[ei] : 1.0);
            for (long i = 0; i < n; ++i) {
                s ^= s << 13; s ^= s >> 7; s ^= s << 17;
                double a = (double)(s >> 11) * 0x1p-53;
                s ^= s << 13; s ^= s >> 7; s ^= s << 17;
                double b = (double)(s >> 11) * 0x1p-53;
                int bi = (int)(a * 7);
                float c = (float)(bi == 0 ? 1e-5 * b : lo[bi - 1] + b * (lo[bi] - lo[bi - 1]));
                if (!(c > 1e-12f)) continue;
                double e = (double)fabsl((long double)fresnel_under_test(eta, c) - exact(eta, c));
                if (pass < 2) {
                    double m = fmin((double)c, (double)eta * (double)c);
                    if (m >= 100 * u) {
                        double bound = (135 * u + 10 * (sqrt(120 * u) + 1.1 * u)) / m;
                        if (e / bound > worst_frac) worst_frac = e / bound;
                        if (e > bound) ++proved_viol;
                    }
                }
                if (pass == 0 && e > worst_below) worst_below = e;
                if (pass == 1 && e > worst_above) worst_above = e;
                if (pass == 2 && e > worst_one) { worst_one = e; worst_one_c = c; }
            }
        }
    }
    printf("eta < 1: worst error %.2f u; eta in [1.05, 3]: worst %.0f u (%.2g); eta = 1: worst %.3g at c = %.3g\n",
           worst_below / u, worst_above / u, worst_above, worst_one, worst_one_c);
    printf("proved bound: %ld violations, largest error is %.3g of it\n", proved_viol, worst_frac);
    if (proved_viol) { puts("FAIL proved bound of lb_fresnel_error exceeded"); fail = 1; }
    if (worst_below > 8 * u) { puts("FAIL eta < 1 above 8 u"); fail = 1; }
    if (worst_one < 0.5) puts("note: the eta = 1 cancellation no longer appears; tighten this test");
    return fail;
}
