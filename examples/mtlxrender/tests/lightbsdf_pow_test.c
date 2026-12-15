/*
 * lb_pow of lightbsdf.h against (1) the Lean model of LightBsdfPow.lean, bit for bit, on the
 * vectors of lightbsdf_pow_vectors.inc, and (2) long double pow, against the proved relative
 * error bound 36 u + 13 u |y| + 3 u |tau| (u = 2^-24, |tau| <= 100, |y| <= 1000).
 * Build: cc -O2 -ffp-contract=off -std=c11 lightbsdf_pow_test.c -lm. Exit status 1 on any failure.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../lightbsdf.h"

static const uint32_t vec_flat[] = {
#include "lightbsdf_pow_vectors.inc"
};

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 20000000;
    int fail = 0;
    size_t nv = sizeof vec_flat / sizeof vec_flat[0] / 3;
    for (size_t i = 0; i < nv; ++i) {
        const uint32_t *v = vec_flat + 3 * i;
        float r = lb_pow(lb_u2f(v[0]), lb_u2f(v[1]));
        if (lb_f2u(r) != v[2]) {
            if (fail < 5) printf("MISMATCH %zu: x=%a y=%a got %08x model %08x\n", i,
                                 lb_u2f(v[0]), lb_u2f(v[1]), lb_f2u(r), v[2]);
            ++fail;
        }
    }
    printf("model vectors: %zu, mismatches %d\n", nv, fail);

    const long double u = 0x1p-24L;
    double worst = 0, worst_ratio = 0, libm_worst = 0;
    uint64_t s = 88172645463325252ull;
    long viol = 0, tested = 0;
    for (long i = 0; i < n; ++i) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double a = (double)(s >> 11) * 0x1p-53;
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double b = (double)(s >> 11) * 0x1p-53;
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double c = (double)(s >> 11) * 0x1p-53;
        float x = (float)exp2(-30.0 * a + (c < 0.3 ? 30.0 * a : 0.0)); /* mostly (2^-30, 1] */
        float y = (float)(c < 0.5 ? (b - 0.5) * 8.0 : copysign(pow(10.0, 3.0 * b - 3.0), c - 0.75));
        if (!(x >= 0x1p-120f) || fabsf(y) > 1000.0f) continue;
        long double tau = (long double)y * log2l((long double)x);
        if (fabsl(tau) > 100.0L) continue;
        ++tested;
        long double ref = powl((long double)x, (long double)y);
        long double got = lb_pow(x, y);
        double rel = (double)(fabsl(got - ref) / ref);
        double bound = (double)(u * (36.0L + 13.0L * fabsl(y) + 3.0L * fabsl(tau)));
        if (rel > bound) { if (viol < 5) printf("VIOLATION x=%a y=%a rel %.3g bound %.3g\n", x, y, rel, bound); ++viol; }
        if (rel > worst) worst = rel;
        if (rel / bound > worst_ratio) worst_ratio = rel / bound;
        double lr = (double)(fabsl((long double)powf(x, y) - ref) / ref);
        if (lr > libm_worst) libm_worst = lr;
    }
    printf("random: %ld cases, worst relative error %.3g (= %.2f u), worst fraction of the bound %.3f, "
           "libm powf worst %.3g\n", tested, worst, worst / (double)u, worst_ratio, libm_worst);
    printf("bound violations %ld\n", viol);
    return (fail || viol) ? 1 : 0;
}
