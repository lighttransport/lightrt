/* Replay the Lean-generated LightBSDF response vectors (tests/generated/lightbsdf.inc). */
#include <math.h>
#include <stdio.h>
#include "lightbsdf.h"

static int g_rows, g_fail;
static double g_worst[4];

static void check(int kind, const char *what, int id, double got, double want, double tol) {
    double e = fabs(got - want) / (kind == 0 ? fmax(fabs(want), 1e-3) : fmax(1.0, fabs(want)));
    if (e > g_worst[kind]) g_worst[kind] = e;
    if (!(e <= tol)) {
        if (g_fail++ < 20) printf("FAIL %s %d: got %.9g want %.9g\n", what, id, got, want);
    }
}

#define F(x) ((float)(x))
#define PARAMS(bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin) \
    { F(bw), {F(bc0), F(bc1), F(bc2)}, F(m), F(sw), F(sr), F(ior), F(tw), {F(t0), F(t1), F(t2)}, 1.0f, \
      F(ssw), {F(s0), F(s1), F(s2)}, F(cw), {F(c0), F(c1), F(c2)}, F(cr), F(ci), thin, 0 }

static void bound_row(int id, double a, double f0, double mu, double albedo, double white) {
    ++g_rows;
    check(0, "bound", id, lb_albedo_upper(F(a), F(f0), F(mu)), albedo, 2e-7);
    check(0, "white", id, lb_white_upper(F(a), F(mu)), white, 2e-7);
}

static void weights_row(int id, LbParams p, double mu, const double *x) {
    LbWeights w = lb_weights(&p, F(mu));
    ++g_rows;
    for (int i = 0; i < 3; ++i) {
        check(1, "coat", id, w.coat_through[i], x[i], 2e-7);
        check(1, "diffuse", id, w.diffuse[i], x[5 + i], 2e-7);
        check(1, "metal", id, w.metal_comp[i], x[8 + i], 2e-7);
    }
    check(1, "spec", id, w.spec_through, x[3], 2e-7);
    check(1, "white_t", id, w.white_through, x[4], 2e-7);
}

static LbV view(double mu) { return lb_v(F(sqrt(1 - mu * mu)), 0.0f, F(mu)); }

static void refl_row(int id, int metal, double r, double f0c, double sw, double ior, double mu,
                     double u, double v, double x, double y, double z, double weight) {
    float a = lb_alpha(F(r));
    float f0 = metal ? lb_clamp01(F(f0c)) : lb_clamp01(F(sw)) * lb_f0(F(ior));
    LbV vw = view(mu), h = lb_half(a, vw, F(u), F(v)), wi = lb_reflect(vw, h);
    ++g_rows;
    check(2, "refl.x", id, wi.x, x, 1e-6);
    check(2, "refl.y", id, wi.y, y, 1e-6);
    check(2, "refl.z", id, wi.z, z, 1e-6);
    check(2, "refl.w", id, lb_schlick(f0, lb_dot(vw, h)) * lb_mask(a, vw, wi.x, wi.y, wi.z), weight, 1e-6);
}

static void glass_row(int id, int thin, int inside, double r, double ior, double mu, double u,
                      double v, const double *x) {
    float a = lb_alpha(F(r)), n = lb_ior(F(ior));
    float eta = inside && !thin ? n : 1.0f / n;
    LbV vw = view(mu), h = lb_half(a, vw, F(u), F(v));
    float c = lb_dot(vw, h), f = lb_fresnel(eta, c);
    LbV wr = lb_reflect(vw, h), wt = lb_v(0, 0, -1);
    float mr = lb_mask(a, vw, wr.x, wr.y, wr.z), mt = 0.0f;
    if (thin) { wt = lb_v(wr.x, wr.y, -wr.z); mt = mr; }
    else if (lb_snell_k(eta, c) > 0.0f) {
        wt = lb_refract(eta, vw, h);
        mt = lb_mask(a, vw, wt.x, wt.y, -wt.z);
    }
    float got[10] = {wr.x, wr.y, wr.z, wt.x, wt.y, wt.z, f, mr, mt, f * mr + (1 - f) * mt};
    ++g_rows;
    for (int i = 0; i < 10; ++i) check(2, "glass", id, got[i], x[i], 1e-6);
}

static void eval_row(int id, LbParams p, int inside, const double *x) {
    (void)inside; /* given by the sign of wo.z */
    float out[3];
    lb_eval(&p, lb_v(F(x[0]), F(x[1]), F(x[2])), lb_v(F(x[3]), F(x[4]), F(x[5])), out);
    ++g_rows;
    for (int i = 0; i < 3; ++i) check(3, "eval", id, out[i], x[6 + i], 7e-6);
}

int main(void) {
#define MTLX_LIGHTBSDF_BOUND(id, a, f0, mu, albedo, white) bound_row(id, a, f0, mu, albedo, white);
#define MTLX_LIGHTBSDF_WEIGHTS(id, bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin, mu, ...) \
    { LbParams p = PARAMS(bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin); \
      const double x[11] = {__VA_ARGS__}; weights_row(id, p, mu, x); }
#define MTLX_LIGHTBSDF_REFL(id, metal, r, f, s, n, mu, u, v, x, y, z, w) \
    refl_row(id, metal, r, f, s, n, mu, u, v, x, y, z, w);
#define MTLX_LIGHTBSDF_GLASS(id, thin, inside, r, n, mu, u, v, ...) \
    { const double x[10] = {__VA_ARGS__}; glass_row(id, thin, inside, r, n, mu, u, v, x); }
#define MTLX_LIGHTBSDF_EVAL(id, bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin, inside, ...) \
    { LbParams p = PARAMS(bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin); \
      const double x[9] = {__VA_ARGS__}; eval_row(id, p, inside, x); }
#include "generated/lightbsdf.inc"
    printf("%d rows, %d failures; worst bound %.2g weights %.2g sample %.2g eval %.2g\n",
           g_rows, g_fail, g_worst[0], g_worst[1], g_worst[2], g_worst[3]);
    return g_fail != 0 || g_rows != 73;
}
