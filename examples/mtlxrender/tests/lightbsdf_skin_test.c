/*
 * Biophysical skin albedo (skin.h) in the spectral LightBSDF.
 *  1. the closed form against Monte Carlo reference points (lightusd-assets/skin)
 *  2. albedo in [0, 1] for random and out-of-range parameters at random wavelengths
 *  3. monotone in melanin; fewer photons return from a thicker epidermis
 *  4. skin.weight = 0 leaves the lane parameters bit-identical, whatever the skin fields hold
 *  5. skin.weight = 1 puts the model albedo into the subsurface colour of every hero lane
 *  6. a skin material through lbs_eval stays finite and below the Lambert bound
 *  7. the symmetric skin profile respects both layer transmission caps; sampled
 *     weights equal eval / pdf; directional energy at most one, 70 and 85 degrees near MC means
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

/* Independent mirror of the strip pass branch layout in lightbsdf_spectral.h. */
static float mirror_strip_pass(float a, float f0, float mu, float pass) {
    if (mu < 1.0f/16384.0f) return pass;
    float x = 4.0f * a;
    float strip = (1.0f - f0) * (x / (1.0f + x));
    int ext = a < 5.0f/64.0f && mu <= 11.0f/128.0f;
    if (!ext && mu >= 1.0f/32.0f) return pass;
    if (!ext && mu <= 1.0f/64.0f) return strip;
    float raw = f0 * lb_a_raw(a, mu) + (1.0f - f0) * lb_b_raw(a, mu);
    float previous = fmaxf(0.0f, 1.0f - fmaxf(9.0f - 512.0f * mu, raw));
    if (ext) return fmaxf(previous, strip);
    return fmaxf(previous, fminf(2.0f - 64.0f * mu, strip));
}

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
    /* Pure skin: validate both directions including active caps and colored coat. */
    float worst = 0.0f;
    for (int k = 0; k < 200; ++k) {
        float co = 0.02f + 0.98f * rnd(), ci = 0.02f + 0.98f * rnd(), ph = 6.2831853f * rnd();
        if (k < 2) ci = k ? 0.01f : LB_MU_MIN;
        if (k >= 2 && k < 8) ci = (k + 6) / 512.0f;
        LbV wo = lb_v(sqrtf(1 - co * co), 0, co), wi = lb_v(sqrtf(1 - ci * ci) * cosf(ph), sqrtf(1 - ci * ci) * sinf(ph), ci);
        p.specular_weight = 1;
        p.coat_weight = (k % 2) * 0.5f;
        p.coat_roughness = 0.3f;
        sp_s8_flat(0.65f, p.coat_color);
        float a[3], rev[3];
        lbs_eval(&p, wo, wi, nm, a);
        lbs_eval(&p, wi, wo, nm, rev);
        LbParams q; LbState s;
        lbs_lane_params(&p, nm, &q); lb_prepare(&q, wo, &s);
        float spec[3], tmp[3]; /* the specular part: eval of the same state minus its cosine lobe */
        lb_eval_terms_mode(&s, wi, tmp, spec, 1, 1);
        /* Check the isolated skin and the full coated reflection separately. */
        LbState back;
        float rev_all[3], rev_cos[3];
        lb_prepare(&q, wi, &back);
        lb_eval_terms_mode(&back, wo, rev_all, rev_cos, 1, 1);
        for (int i = 0; i < 3; ++i) {
            LbWeights in_w = lb_weights(&q, ci), n = lb_weights(&q, 1);
            float f0_eff = lbs_skin_f0(&q);
            float pi = lbs_skin_pass(&q, &s, ci);
            float po = lbs_skin_pass(&q, &s, co);
            float skin_pass_i = fmaxf(0.0f, 1.0f - lb_albedo_upper(s.a, f0_eff, ci));
            float expected = mirror_strip_pass(s.a, f0_eff, ci, skin_pass_i);
            CHECK(fabsf(pi - expected) < 2e-6f, "skin guard %d", k);
            CHECK(lbs_skin_pass(&q, &s, 1.f/32768) == 0, "outside certificate");
            CHECK(lbs_skin_pass(&q, &s, 1.f/16384) > 0, "strip lower endpoint");
            CHECK(f0_eff >= 0.0f && f0_eff <= 1.0f, "skin interface f0 %g", f0_eff);
            /* The coat passes tint * ((1 - w) + w Pc) on the strip, Pc its own certified pass;
             * outside the strip exactly lb_weights' coat_through. */
            float cw = lb_clamp01(q.coat_weight), tint = 1 - cw * (1 - lb_clamp01(q.coat_color[i]));
            float ci_c, co_c;
            for (int d = 0; d < 2; ++d) {
                float mu = d ? co : ci;
                float u = lb_albedo_upper(s.ac, s.f0c, mu), f;
                int strip_ext = s.ac < 5.f/64 && mu <= 11.f/128;
                if (mu < 1.f/16384 || (!strip_ext && mu >= 1.f/32)) f = tint * fmaxf(0, 1 - cw * u);
                else {
                    float pc = mirror_strip_pass(s.ac, s.f0c, mu, fmaxf(0, 1 - u));
                    f = tint * ((1 - cw) + cw * pc);
                }
                if (d) co_c = f; else ci_c = f;
            }
            CHECK(fabsf(ci_c - lbs_coat_skin_through(&s, ci, i)) < 2e-6f, "coat skin pass %d", k);
            float cap = fminf(pi * ci_c, po * co_c);
            float tau, v;
            lbs_skin_tv(&p.skin, nm[i], &tau, &v);
            float target = lbs_skin_pass(&q, &s, 1.0f) * n.coat_through[i] * q.subsurface_color[i] *
                           lbs_skin_profile(tau, v, q.subsurface_color[i], p.specular_roughness, ci, co);
            float e = (tmp[i] - spec[i]) + fminf(cap, target) * ci / LB_PI;
            worst = fmaxf(worst, fabsf(a[i] - e) / (1 + e));
            float forward = (a[i] - (tmp[i] - spec[i])) / ci;
            float reverse = (rev[i] - (rev_all[i] - rev_cos[i])) / co;
            CHECK(forward >= -2e-5f && forward <= cap / LB_PI + 2e-5f, "layer budget %d", k);
            CHECK(fabsf(forward - reverse) < 2e-5f, "skin reciprocity %d", k);
            CHECK(fabsf(a[i]/ci - rev[i]/co) < 2e-5f * (1 + a[i]/ci), "layered reciprocity %d", k);
        }
    }
    CHECK(worst < 1e-5f, "lobe shape off by %g", worst);
    /* Full coat weight: the coat's own strip pass keeps the skin at grazing (it used to be zero for
     * every cosine up to 1/64), while the coat reflection plus what it passes stays within one unit. */
    {
        LbsParams c = p;
        c.specular_weight = 1; c.coat_weight = 1; c.coat_roughness = 0.3f; c.coat_ior = 1.5f;
        sp_s8_flat(1.0f, c.coat_color);
        LbParams cq; LbState cs;
        /* The skin interface under a coat uses the coat-relative Fresnel F0:
         * (n_c - n_s)/(n_c + n_s) squared instead of the air/skin (n_s - 1)/(n_s + 1). */
        {
            LbsParams k1 = c, k2 = c;
            k1.coat_ior = 1.5f; k2.coat_ior = 2.0f;
            LbParams q1, q2;
            lbs_lane_params(&k1, nm, &q1); lbs_lane_params(&k2, nm, &q2);
            float e1 = (1.5f - 1.4f) / (1.5f + 1.4f), e2 = (2.0f - 1.4f) / (2.0f + 1.4f);
            float f1 = lbs_skin_f0(&q1), f2 = lbs_skin_f0(&q2);
            CHECK(fabsf(f1 - e1 * e1) < 2e-6f, "coat 1.5 interface f0 %g vs %g", f1, e1 * e1);
            CHECK(fabsf(f2 - e2 * e2) < 2e-6f, "coat 2.0 interface f0 %g vs %g", f2, e2 * e2);
            CHECK(f1 < f2, "coat interface f0 not increasing with coat ior");
            LbsParams k0 = c; k0.coat_weight = 0.0f;
            LbParams q0; lbs_lane_params(&k0, nm, &q0);
            float f0_air = lb_clamp01(q0.specular_weight) * lb_f0(q0.specular_ior);
            CHECK(fabsf(lbs_skin_f0(&q0) - f0_air) < 1e-7f, "uncoated interface f0 changed");
            LbsParams kh = c; kh.coat_weight = 0.5f;
            LbParams qh; lbs_lane_params(&kh, nm, &qh);
            float mix = 0.5f * f0_air + 0.5f * e1 * e1;
            CHECK(fabsf(lbs_skin_f0(&qh) - mix) < 2e-6f, "half coat interface f0 %g vs %g", lbs_skin_f0(&qh), mix);
        }
        for (int d = 0; d < 4; ++d) {
            float mu = d == 0 ? 1.f/16384 : d == 1 ? 1.f/1024 : d == 2 ? 1.f/64 : 1.f/48;
            LbV wo = lb_v(sqrtf(1 - mu * mu), 0, mu);
            lbs_lane_params(&c, nm, &cq); lb_prepare(&cq, wo, &cs);
            float through = lbs_coat_skin_through(&cs, mu, 2);
            CHECK(through > 0.0f, "full coat passes nothing to the skin at mu %g", mu);
            CHECK(lb_albedo_upper(cs.ac, cs.f0c, mu) >= 1.0f || through <= 1.0f, "coat pass above one");
            double skin = 0;
            for (int a = 0; a < 64; ++a) for (int b = 0; b < 32; ++b) {
                double z = (a + 0.5) / 64, ph = 6.283185307 * (b + 0.5) / 32, st = sqrt(1 - z * z);
                skin += lbs_lobe_cos(&c, 1, &cs, lb_v((float)(st * cos(ph)), (float)(st * sin(ph)), (float)z), nm[2], 2)
                        * (1.0 / 64) * (6.283185307 / 32);
            }
            CHECK(skin > 0.01, "skin return %g under a full coat at mu %g", skin, mu);
        }
    }
    /* Smooth coat: the certified extension above 1/32 keeps the coat pass positive instead of
     * fading to zero at 1/32. */
    {
        LbsParams c = p;
        c.specular_weight = 1; c.coat_weight = 1; c.coat_roughness = 0.05f; c.coat_ior = 1.5f;
        sp_s8_flat(1.0f, c.coat_color);
        LbParams cq; LbState cs;
        const float mus[4] = {1.f/32, 1.f/16, 0.08f, 11.f/128};
        for (int d = 0; d < 4; ++d) {
            float mu = mus[d];
            LbV wo = lb_v(sqrtf(1 - mu * mu), 0, mu);
            lbs_lane_params(&c, nm, &cq); lb_prepare(&cq, wo, &cs);
            float th = lbs_coat_skin_through(&cs, mu, 2);
            float u = lb_albedo_upper(cs.ac, cs.f0c, mu);
            float pc = mirror_strip_pass(cs.ac, cs.f0c, mu, fmaxf(0, 1 - u));
            float expected = (1 - lb_clamp01(cs.p.coat_weight)) +
                lb_clamp01(cs.p.coat_weight) * pc;
            CHECK(fabsf(th - expected) < 2e-6f, "smooth coat extension at mu %g: %g vs %g", mu, th, expected);
            CHECK(th > 0.01f, "smooth coat extension vanished at mu %g: %g", mu, th);
        }
        CHECK(cs.ac < 5.f/64, "smooth coat roughness did not map below the extension limit");
        CHECK(lb_albedo_upper(cs.ac, cs.f0c, 1.f/32) >= 1.0f,
              "old coat pass should be zero at the 1/32 dip");
    }
    /* Within the extension's original-strip overlap the previous narrow guard pass can exceed
     * both the direct strip and the layer's own bound; the extension must not lower it. */
    {
        LbsParams c = p;
        c.specular_weight = 1; c.coat_weight = 1; c.coat_roughness = 0.27386128f; c.coat_ior = 1.5f;
        sp_s8_flat(1.0f, c.coat_color);
        const float mu = 0.0177f;
        LbV wo = lb_v(sqrtf(1 - mu * mu), 0, mu);
        LbParams cq; LbState cs;
        lbs_lane_params(&c, nm, &cq); lb_prepare(&cq, wo, &cs);
        float raw = cs.f0c * lb_a_raw(cs.ac, mu) + (1 - cs.f0c) * lb_b_raw(cs.ac, mu);
        float guard_pass = fmaxf(0, 1 - fmaxf(9 - 512 * mu, raw));
        float strip = (1 - cs.f0c) * 4 * cs.ac / (1 + 4 * cs.ac);
        CHECK(fabsf(cs.ac - 0.075f) < 1e-4f && cs.ac < 5.f/64, "overlap test alpha %g", cs.ac);
        CHECK(guard_pass > strip + 0.02f, "overlap test does not separate passes: %g vs %g",
              guard_pass, strip);
        CHECK(fabsf(lbs_coat_skin_through(&cs, mu, 2) - guard_pass) < 2e-6f,
              "extension lowered the narrow guard pass: %g vs %g",
              lbs_coat_skin_through(&cs, mu, 2), guard_pass);
    }
    /* Normal anchoring: at normal incidence the profile integrates to the NIST gain over exits,
     * for any skin and roughness (the basis is 1/normalizer at mu = 1). */
    for (int j = 0; j < 12; ++j) {
        float nmj = 380 + 36.0f * j, r = 0.07f * j, tau, v;
        lbs_skin_tv(&p.skin, nmj, &tau, &v);
        float rho = lbs_skin_albedo_tv(tau, v);
        double m = 0;
        for (int i = 0; i < 20000; ++i) { double mu = (i + 0.5) / 20000; m += 2 * mu * lbs_skin_profile(tau, v, rho, r, 1.0f, (float)mu) / 20000; }
        CHECK(fabs(m - LBS_SKIN_NORMAL_GAIN) < 2e-5, "normal anchoring %g at %g nm", m, nmj);
    }
    /* Across roughness knots, both endpoints and extreme optical coefficients. */
    for (int j = 0; j < 8; ++j) {
        float b = j & 1 ? 3.5f : 0.01f, c = j & 2 ? 3.5f : 0.01f, g = j & 4 ? 3.5f : 0.01f;
        double mean = 0;
        for (int i=0; i<10000; ++i) {
            double mu = (i + 0.5)/10000;
            mean += 2*mu*lbs_skin_basis(b,c,g,(float)mu)/10000;
        }
        CHECK(fabs(mean - 1) < 1e-6, "cosine mean %g", mean);
    }
    /* with specular and coat on: sampled weight = eval / pdf, directional albedo below the albedo */
    p.specular_weight = 1.0f; p.coat_weight = 0.3f; p.coat_roughness = 0.2f;
    for (int d = 0; d < 6; ++d) {
        float co = d == 0 ? 1.0f : d == 1 ? 0.7f : d == 2 ? 0.3f : d == 3 ? 0.08f : d == 4 ? 0.017452406f : 0.005f;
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
 * computes 0.821 mm at 650 nm, melanin 0.03), finite and positive over the parameter box, longer in red */
static void t_radius(void) {
    LbsSkin s;
    lbs_skin_defaults(&s); s.melanin = 0.03f;
    float r = lbs_skin_radius_mm(&s, 650.0f);
    CHECK(fabsf(r - 0.8213f) < 2e-3f, "radius at defaults %g mm", r);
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
