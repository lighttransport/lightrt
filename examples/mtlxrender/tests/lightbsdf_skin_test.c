/*
 * Biophysical skin albedo (skin.h) in the spectral LightBSDF.
 *  1. the closed form against Monte Carlo reference points (lightusd-assets/skin)
 *  2. albedo in [0, 1] for random and out-of-range parameters at random wavelengths
 *  3. monotone in melanin; fewer photons return from a thicker epidermis
 *  4. skin.weight = 0 leaves the lane parameters bit-identical, whatever the skin fields hold
 *  5. skin.weight = 1 puts the model albedo into the subsurface colour of every hero lane
 *  6. a skin material through lbs_eval stays finite and below the Lambert bound
 *  7. the angular factor: a pure skin lobe is the cosine lobe times f(mu_o) f(mu_i) (symmetric); sampled
 *     weights equal eval / pdf; directional albedo never above the albedo, 85 degrees at the MC value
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

static void t_angular(void) {
    LbsParams p;
    memset(&p, 0, sizeof p);
    p.subsurface_weight = 1; p.specular_ior = 1.4f; p.coat_ior = 1.6f; p.specular_roughness = 0.4f;
    sp_s8_flat(0.3f, p.subsurface_color); sp_s8_flat(1.0f, p.transmission_color); sp_s8_flat(1.0f, p.coat_color);
    p.skin = mk(0.08f, 0.9f, 60, 0.02f, 0.75f); p.skin.weight = 1.0f;
    const float nm[3] = {450.0f, 550.0f, 650.0f};
    /* pure skin (weight 1): the lobe is the unchanged cosine lobe times f(mu_o) f(mu_i) */
    float worst = 0.0f;
    for (int k = 0; k < 200; ++k) {
        float co = 0.02f + 0.98f * rnd(), ci = 0.02f + 0.98f * rnd(), ph = 6.2831853f * rnd();
        LbV wo = lb_v(sqrtf(1 - co * co), 0, co), wi = lb_v(sqrtf(1 - ci * ci) * cosf(ph), sqrtf(1 - ci * ci) * sinf(ph), ci);
        float a[3];
        lbs_eval(&p, wo, wi, nm, a);
        LbParams q; LbState s;
        lbs_lane_params(&p, nm, &q); lb_prepare(&q, wo, &s);
        float spec[3], tmp[3]; /* the specular part: eval of the same state minus its cosine lobe */
        lb_eval_local(&s, wi, tmp, spec);
        for (int i = 0; i < 3; ++i) {
            float e = (tmp[i] - spec[i]) + lbs_diffuse_cos(&s, wi, i) * lbs_skin_angular(co) * lbs_skin_angular(ci);
            worst = fmaxf(worst, fabsf(a[i] - e) / e);
        }
    }
    CHECK(worst < 1e-5f, "lobe shape off by %g", worst);
    float f0 = lbs_skin_angular(1.0f);
    CHECK(fabsf(lbs_skin_angular(cosf(85.0f * 3.14159265f / 180.0f)) / f0 - 0.431f / 0.590f) < 2e-3f, "85 deg factor");
    CHECK(fabsf(lbs_skin_angular(cosf(50.0f * 3.14159265f / 180.0f)) / f0 - 1.0f) < 2e-3f, "50 deg factor");
    double mean = 0.0; /* cosine-weighted mean 1 (midpoint rule) */
    for (int k = 0; k < 100000; ++k) { double mu = (k + 0.5) / 100000.0; mean += 2.0 * mu * lbs_skin_angular((float)mu) / 100000.0; }
    CHECK(fabs(mean - 1.0) < 1e-5, "cosine-weighted mean %g", mean);
    /* with specular and coat on: sampled weight = eval / pdf, directional albedo below the albedo */
    p.specular_weight = 1.0f; p.coat_weight = 0.3f; p.coat_roughness = 0.2f;
    for (int d = 0; d < 4; ++d) {
        float co = d == 0 ? 1.0f : d == 1 ? 0.7f : d == 2 ? 0.3f : 0.08f;
        LbV wo = lb_v(sqrtf(1 - co * co), 0, co);
        double alb[3] = {0, 0, 0};
        int n = 200000, bad = 0;
        for (int k = 0; k < n; ++k) {
            LbSample s;
            if (!lbs_sample(&p, wo, rnd(), rnd(), rnd(), rnd(), (uint32_t)k, nm, &s)) continue;
            for (int i = 0; i < 3; ++i) alb[i] += s.weight[i];
            if (!s.delta && !s.transmitted && s.pdf > 0.0f && k % 50 == 0) {
                float o[3]; float pdf = lbs_eval(&p, wo, s.wi, nm, o);
                for (int i = 0; i < 3; ++i)
                    if (fabsf(o[i] / pdf - s.weight[i]) > 1e-4f * (1.0f + fabsf(s.weight[i]))) ++bad;
            }
        }
        CHECK(bad == 0, "mu %g: %d sampled weights differ from eval/pdf", co, bad);
        for (int i = 0; i < 3; ++i)
            CHECK(alb[i] / n <= 1.0 + 0.01, "mu %g lane %d directional albedo %g", co, i, alb[i] / n);
    }
}

/* exit radius: the value of the fitted form at the defaults (lightusd-assets skin/scripts/render_diffusion.py
 * computes 0.922 mm at 650 nm, melanin 0.03), finite and positive over the parameter box, longer in red */
static void t_radius(void) {
    LbsSkin s;
    lbs_skin_defaults(&s); s.melanin = 0.03f;
    float r = lbs_skin_radius_mm(&s, 650.0f);
    CHECK(fabsf(r - 0.9216f) < 2e-3f, "radius at defaults %g mm", r);
    unsigned seed = 7u;
    for (int k = 0; k < 20000; ++k) {
        seed = seed * 1664525u + 1013904223u; s.melanin = 0.002f + 0.398f * (float)(seed >> 8) / 16777216.0f;
        seed = seed * 1664525u + 1013904223u; s.epidermis = 10.0f + 140.0f * (float)(seed >> 8) / 16777216.0f;
        seed = seed * 1664525u + 1013904223u; s.blood = 0.002f + 0.078f * (float)(seed >> 8) / 16777216.0f;
        seed = seed * 1664525u + 1013904223u; s.oxygen = 0.5f + 0.5f * (float)(seed >> 8) / 16777216.0f;
        seed = seed * 1664525u + 1013904223u; float nm = 380.0f + 400.0f * (float)(seed >> 8) / 16777216.0f;
        float q = lbs_skin_radius_mm(&s, nm);
        CHECK(isfinite(q) && q > 0.0f && q < 20.0f, "radius %g at nm %g", q, nm);
        CHECK(lbs_skin_radius_mm(&s, 700.0f) > lbs_skin_radius_mm(&s, 450.0f), "red radius not longer");
        if (fails > 5) return;
    }
}

int main(void) {
    t_vs_mc(); t_range_and_monotone(); t_weight(); t_angular(); t_radius();
    printf("%d failures\n", fails);
    return fails != 0;
}
