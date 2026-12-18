/*
 * Bit-exact replay of the walk kernels of lightbsdf.h against the Lean binary32
 * model (verif/lean/MtlxSpec/Extension/LightBsdfBits.lean, materialx-conformance):
 * lb_half, lb_reflect, lb_refract, lb_fresnel, lb_mask and lb_walk.
 * Build: cc -O2 -ffp-contract=off -std=c11 lightbsdf_kernel_test.c -lm
 */
#include <stdint.h>
#include <stdio.h>
#define LB_HALF_LEAN /* these check the formula the Lean model replays and bounds */
#include "../lightbsdf.h"

#define ROW 22
static const uint32_t vec_flat[] = {
#include "lightbsdf_kernel_vectors.inc"
};

#define WALK_ROW 13
static const uint32_t walk_flat[] = {
#include "lightbsdf_walk_vectors.inc"
};

static int check(const char *name, size_t row, float got, uint32_t want, int *bad) {
    if (lb_f2u(got) == want) return 0;
    if (++*bad <= 8) printf("MISMATCH row %zu %s: got %08x model %08x\n", row, name, lb_f2u(got), want);
    return 1;
}

int main(void) {
    size_t n = sizeof vec_flat / sizeof vec_flat[0] / ROW;
    int bad = 0, per[5] = {0};
    for (size_t i = 0; i < n; ++i) {
        const uint32_t *w = vec_flat + ROW * i;
        float a = lb_u2f(w[0]), u = lb_u2f(w[4]), r = lb_u2f(w[5]), eta = lb_u2f(w[6]), c = lb_u2f(w[7]);
        LbV v = lb_v(lb_u2f(w[1]), lb_u2f(w[2]), lb_u2f(w[3]));
        LbV h = lb_half(a, v, u, r), rf = lb_reflect(v, h), rr = lb_refract(eta, v, h);
        per[0] += check("half.x", i, h.x, w[11], &bad) + check("half.y", i, h.y, w[12], &bad) +
                  check("half.z", i, h.z, w[13], &bad);
        per[1] += check("reflect.x", i, rf.x, w[14], &bad) + check("reflect.y", i, rf.y, w[15], &bad) +
                  check("reflect.z", i, rf.z, w[16], &bad);
        per[2] += check("refract.x", i, rr.x, w[17], &bad) + check("refract.y", i, rr.y, w[18], &bad) +
                  check("refract.z", i, rr.z, w[19], &bad);
        per[3] += check("fresnel", i, lb_fresnel(eta, c), w[20], &bad);
        per[4] += check("mask", i, lb_mask(a, v, lb_u2f(w[8]), lb_u2f(w[9]), lb_u2f(w[10])), w[21], &bad);
    }
    printf("model vectors: %zu rows; mismatches half %d reflect %d refract %d fresnel %d mask %d\n", n, per[0],
           per[1], per[2], per[3], per[4]);
    /* inputs a v eta seed; outputs ok wi bounces crossings seed */
    size_t nw = sizeof walk_flat / sizeof walk_flat[0] / WALK_ROW;
    int bad_walk = 0;
    for (size_t i = 0; i < nw; ++i) {
        const uint32_t *w = walk_flat + WALK_ROW * i;
        uint32_t seed = w[5];
        LbWalk o;
        int ok = lb_walk(lb_u2f(w[0]), lb_u2f(w[4]), lb_v(lb_u2f(w[1]), lb_u2f(w[2]), lb_u2f(w[3])), &seed, &o);
        int diff = (uint32_t)ok != w[6] || (uint32_t)o.bounces != w[10] || (uint32_t)o.crossings != w[11] ||
                   seed != w[12] ||
                   (ok && (lb_f2u(o.wi.x) != w[7] || lb_f2u(o.wi.y) != w[8] || lb_f2u(o.wi.z) != w[9]));
        if (diff && ++bad_walk <= 8)
            printf("MISMATCH walk row %zu: ok %d/%u bounces %d/%u wi %08x %08x %08x\n", i, ok, w[6], o.bounces,
                   w[10], lb_f2u(o.wi.x), lb_f2u(o.wi.y), lb_f2u(o.wi.z));
    }
    printf("walk vectors: %zu rows; mismatching rows %d\n", nw, bad_walk);
    return bad != 0 || bad_walk != 0;
}
