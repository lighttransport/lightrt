/*
 * Biophysical skin albedo (skin.h) in the spectral LightBSDF.
 *  1. the closed form against Monte Carlo reference points (lightusd-assets/skin)
 *  2. albedo in [0, 1] for random and out-of-range parameters at random wavelengths
 *  3. monotone in melanin; fewer photons return from a thicker epidermis
 *  4. skin.weight = 0 leaves the lane parameters bit-identical, whatever the skin fields hold
 *  5. skin.weight = 1 puts the model albedo into the subsurface colour of every hero lane
 *  6. a skin material through lbs_eval stays finite and below the Lambert bound
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "lightbsdf_spectral.h"
#include "lightbsdf_skin_vectors.inc"

static uint64_t g_state = 0x9e3779b97f4a7c15ULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static LbsSkin mk(float fm, float eu, float de, float fb, float s) {
    LbsSkin k; lbs_skin_defaults(&k);
    k.weight = 1; k.melanin = fm; k.eumelanin = eu; k.epidermis = de; k.blood = fb; k.oxygen = s;
    return k;
}

static void t_vs_mc(void) {
    double se = 0, mx = 0; int n = 0;
    for (int v = 0; v < SKIN_NV; ++v) {
        const float *q = SKIN_VEC_PARAMS[v];
        LbsSkin k = mk(q[0], q[1], q[2], q[3], q[4]);
        for (int j = 0; j < 21; ++j) {
            double e = lbs_skin_albedo(&k, 380.0f + 20.0f * j) - SKIN_VEC_R[v][j];
            se += e * e; ++n; if (fabs(e) > mx) mx = fabs(e);
        }
    }
    double rms = sqrt(se / n);
    printf("vs MC: %d points, rms %.4f, max %.4f\n", n, rms, mx);
    CHECK(rms < 0.03 && mx < 0.15, "model drifted from the MC reference");
}

static void t_range_and_monotone(void) {
    for (int i = 0; i < 100000; ++i) {
        LbsSkin k = mk(-0.2f + 0.8f * rnd(), 1.4f * rnd() - 0.2f, 300.0f * rnd() - 20.0f,
                       0.2f * rnd() - 0.05f, 1.6f * rnd() - 0.3f);
        float a = lbs_skin_albedo(&k, 380.0f + 400.0f * rnd());
        CHECK(a >= 0.0f && a <= 1.0f && a == a, "albedo %g out of [0,1]", a);
    }
    int bad = 0;
    for (int i = 0; i < 20000; ++i) {
        float eu = rnd(), de = 20.0f + 130.0f * rnd(), fb = 0.002f + 0.078f * rnd(), s = 0.5f + 0.5f * rnd();
        float nm = 380.0f + 400.0f * rnd(), m1 = 0.01f + 0.39f * rnd(), m2 = 0.01f + 0.39f * rnd();
        if (m1 > m2) { float t = m1; m1 = m2; m2 = t; }
        LbsSkin a = mk(m1, eu, de, fb, s), b = mk(m2, eu, de, fb, s);
        if (lbs_skin_albedo(&b, nm) > lbs_skin_albedo(&a, nm) + 1e-6f) ++bad;
        LbsSkin c = mk(m1, eu, de, fb, s), d = mk(m1, eu, de * 1.5f > 150 ? 150 : de * 1.5f, fb, s);
        if (lbs_skin_albedo(&d, nm) > lbs_skin_albedo(&c, nm) + 1e-6f) ++bad;
    }
    CHECK(bad == 0, "%d monotonicity violations (melanin, thickness)", bad);
}

static void t_weight(void) {
    LbsParams p, r;
    memset(&p, 0, sizeof p);
    p.base_weight = 1; p.specular_weight = 1; p.specular_roughness = 0.4f; p.specular_ior = 1.4f;
    p.subsurface_weight = 1; p.coat_ior = 1.6f; p.fluor_norm = 0.0f;
    sp_s8_flat(0.6f, p.base_color); sp_s8_flat(0.3f, p.subsurface_color);
    sp_s8_flat(1.0f, p.transmission_color); sp_s8_flat(1.0f, p.coat_color);
    r = p;
    p.skin = mk(0.2f, 0.5f, 100, 0.05f, 0.9f); p.skin.weight = 0.0f; /* garbage but off */
    const float nm[3] = {450.0f, 550.0f, 650.0f};
    LbParams a, b;
    lbs_lane_params(&p, nm, &a); lbs_lane_params(&r, nm, &b);
    CHECK(memcmp(&a, &b, sizeof a) == 0, "weight 0 changed the lane parameters");
    p.skin.weight = 1.0f;
    lbs_lane_params(&p, nm, &a);
    for (int i = 0; i < 3; ++i) {
        float e = lbs_skin_albedo(&p.skin, nm[i]);
        CHECK(fabsf(a.subsurface_color[i] - e) < 1e-7f, "lane %d: %g vs %g", i, a.subsurface_color[i], e);
    }
    p.skin.weight = 0.5f;
    lbs_lane_params(&p, nm, &a);
    float e = 0.5f * (lbs_skin_albedo(&p.skin, nm[1]) + b.subsurface_color[1]);
    CHECK(fabsf(a.subsurface_color[1] - e) < 1e-4f, "half weight mix %g vs %g", a.subsurface_color[1], e);

    /* through lbs_eval: finite, never above the Lambert bound 1/pi * cos on a skin base */
    p.skin.weight = 1.0f; p.specular_weight = 0.0f;
    LbV wo = lb_normalize(lb_v(0.3f, 0.1f, 0.9f)), wi = lb_normalize(lb_v(-0.2f, 0.4f, 0.7f));
    float out[3]; lbs_eval(&p, wo, wi, nm, out);
    for (int i = 0; i < 3; ++i)
        CHECK(out[i] == out[i] && out[i] >= 0.0f && out[i] <= wi.z / LB_PI + 1e-5f, "eval %g", out[i]);
    /* red returns more than blue */
    CHECK(out[2] > out[0], "skin should be redder than blue: %g %g", out[2], out[0]);
}

int main(void) {
    t_vs_mc(); t_range_and_monotone(); t_weight();
    printf("%d failures\n", fails);
    return fails != 0;
}
