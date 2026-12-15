/*
 * lb_sincos_turn of lightbsdf.h: (1) the vectors of lightbsdf_sincos_vectors.inc, which are the
 * Lean model turnSincos, must match bit for bit; (2) all 2^24 + 1 binary32 values u = k 2^-24 in
 * [0, 1] must give sin(2 pi u) and cos(2 pi u) within the proved 2^-20 (against long double);
 * (3) the largest error is reported next to libm sinf/cosf.
 * Build: cc -O2 -ffp-contract=off -std=c11 lightbsdf_sincos_test.c -lm -fopenmp
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "../lightbsdf.h"

static const uint32_t vec_flat[] = {
#include "lightbsdf_sincos_vectors.inc"
};

int main(void) {
    int bad = 0;
    size_t nv = sizeof vec_flat / sizeof vec_flat[0] / 3;
    for (size_t i = 0; i < nv; ++i) {
        const uint32_t *v = vec_flat + 3 * i;
        float s, c;
        lb_sincos_turn(lb_u2f(v[0]), &s, &c);
        if (lb_f2u(s) != v[1] || lb_f2u(c) != v[2]) {
            if (bad < 5) printf("MISMATCH u=%a got %08x %08x model %08x %08x\n", lb_u2f(v[0]),
                                lb_f2u(s), lb_f2u(c), v[1], v[2]);
            ++bad;
        }
    }
    printf("model vectors: %zu, mismatches %d\n", nv, bad);

    const long double two_pi = 6.283185307179586476925286766559L;
    double worst = 0, libm_worst = 0;
    long over = 0;
#pragma omp parallel for reduction(max : worst, libm_worst) reduction(+ : over)
    for (long k = 0; k <= (1L << 24); ++k) {
        float u = (float)k * 0x1p-24f, s, c;
        lb_sincos_turn(u, &s, &c);
        long double a = two_pi * (long double)u;
        double es = (double)fabsl((long double)s - sinl(a)), ec = (double)fabsl((long double)c - cosl(a));
        double e = es > ec ? es : ec;
        if (e > worst) worst = e;
        if (e > 0x1p-20) ++over;
        float ph = 2.0f * (float)3.14159265358979323846 * u;
        double ls = (double)fabsl((long double)sinf(ph) - sinl(a)), lc = (double)fabsl((long double)cosf(ph) - cosl(a));
        double le = ls > lc ? ls : lc;
        if (le > libm_worst) libm_worst = le;
    }
    printf("all 2^24+1 inputs: worst abs error %.3g (bound 2^-20 = %.3g), over the bound: %ld, "
           "libm sinf/cosf of the rounded 2 pi u: %.3g\n", worst, 0x1p-20, over, libm_worst);
    return bad || over;
}
