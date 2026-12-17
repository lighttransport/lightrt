/*
 * Bit-exact replay of the walk kernels of lightbsdf.h against the Lean binary32
 * model (verif/lean/MtlxSpec/Extension/LightBsdfBits.lean, materialx-conformance):
 * lb_half, lb_reflect, lb_refract, lb_fresnel, lb_mask.
 * Build: cc -O2 -ffp-contract=off -std=c11 lightbsdf_kernel_test.c -lm
 */
#include <stdint.h>
#include <stdio.h>
#include "../lightbsdf.h"

#define ROW 22
static const uint32_t vec_flat[] = {
#include "lightbsdf_kernel_vectors.inc"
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
    return bad != 0;
}
