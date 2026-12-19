/*
 * LightBSDF spectral (EXT-004) against its RGB code and its own invariants.
 *  1. flat spectra, no dispersion: bitwise equal to reciprocal three-channel evaluation
 *  2. three wavelengths in one call equal three separate calls
 *  3. dispersion: the reflection follows F0(n(l)) from the Sellmeier index
 *  4. per-wavelength furnace: sampled albedo <= 1 for random spectral materials
 *  5. fluorescence: the kernel integrates to yield * absorbed; sampling matches the density
 *  6. rgb <-> spectrum8, 7. wavelength-sampled XYZ of a D65 white
 *  8. cost relative to the RGB evaluation
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "lightbsdf_spectral.h"

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static void random_colour(float c[8]) {
    float rgb[3] = {0.05f + 0.9f * rnd(), 0.05f + 0.9f * rnd(), 0.05f + 0.9f * rnd()};
    sp_s8_from_rgb(rgb, c);
}
static const float BK7_B[3] = {1.03961212f, 0.231792344f, 1.01046945f};
static const float BK7_C[3] = {0.00600069867f, 0.0200179144f, 103.560653f};

static void random_params(LbsParams *p, int dispersive, int fluor, int flat) {
    memset(p, 0, sizeof *p);
    p->base_weight = rnd(); p->base_metalness = rnd() < 0.3f ? rnd() : 0.0f;
    p->specular_weight = rnd(); p->specular_roughness = rnd();
    p->specular_ior = 1.05f + 1.95f * rnd();
    p->transmission_weight = rnd() < 0.4f ? rnd() : 0.0f; p->transmission_depth = rnd() < 0.5f ? 0.0f : 1.0f;
    p->subsurface_weight = rnd() < 0.3f ? rnd() : 0.0f;
    p->coat_weight = rnd() < 0.4f ? rnd() : 0.0f; p->coat_roughness = rnd();
    p->coat_ior = 1.05f + 1.95f * rnd(); p->thin_walled = rnd() < 0.3f;
    float *cols[4] = {p->base_color, p->transmission_color, p->subsurface_color, p->coat_color};
    for (int i = 0; i < 4; ++i) {
        if (flat) sp_s8_flat(rnd(), cols[i]); else random_colour(cols[i]);
    }
    if (dispersive) {
        float s = 0.6f + 0.8f * rnd();
        for (int i = 0; i < 3; ++i) {
            p->specular_b[i] = BK7_B[i] * s; p->specular_c[i] = BK7_C[i];
            if (p->coat_weight > 0.0f) { p->coat_b[i] = BK7_B[i]; p->coat_c[i] = BK7_C[i]; }
        }
    }
    if (fluor) {
        p->fluor_yield = rnd();
        float ex[3] = {rnd(), rnd(), rnd()};
        sp_s8_from_rgb(ex, p->fluor_excitation);
        /* emission shape: smooth, peaked in green by construction of the uplift */
        float em[3] = {0.1f, 0.9f * rnd() + 0.05f, 0.1f};
        sp_s8_from_rgb(em, p->fluor_emission);
    }
    lbs_prepare(p);
}
static LbV random_wo(void) {
    float mu = 0.02f + 0.98f * rnd();
    return lb_v(sqrtf(1.0f - mu * mu), 0.0f, rnd() < 0.3f ? -mu : mu);
}
static LbV random_wi(void) {
    float z = 2.0f * rnd() - 1.0f, phi = 2.0f * LB_PI * rnd(), r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
    return lb_v(r * cosf(phi), r * sinf(phi), z);
}

static void t_identity_and_packing(void) {
    int bad1 = 0, bad2 = 0;
    for (int m = 0; m < 300; ++m) {
        LbsParams p;
        random_params(&p, 0, 0, m % 2);
        LbV wo = random_wo(), wi = random_wi();
        float nm[3] = {380.0f + 400.0f * rnd(), 380.0f + 400.0f * rnd(), 380.0f + 400.0f * rnd()};
        float out[3];
        lbs_eval(&p, wo, wi, nm, out);
        /* 1: against reciprocal evaluation on the same per-wavelength colours */
        LbParams q;
        lbs_lane_params(&p, nm, &q);
        float ref[3];
        LbState state;
        if (!lb_prepare(&q, wo, &state)) memset(ref, 0, sizeof ref);
        else {
            LbV local = wi;
            if (state.inside) local.z = -local.z;
            lb_eval_terms_mode(&state, local, ref, 0, 1, 1);
        }
        for (int i = 0; i < 3; ++i) if (memcmp(&out[i], &ref[i], 4)) ++bad1;
        /* 2: one wavelength per call */
        for (int i = 0; i < 3; ++i) {
            float n3[3] = {nm[i], nm[i], nm[i]}, o[3];
            lbs_eval(&p, wo, wi, n3, o);
            if (fabsf(o[0] - out[i]) > 1e-6f * (1.0f + fabsf(out[i]))) ++bad2;
        }
    }
    CHECK(bad1 == 0, "%d channels differ from reciprocal RGB", bad1);
    CHECK(bad2 == 0, "%d packed channels differ from single-wavelength calls", bad2);
    /* flat grey: the spectral result is the RGB result of the same grey */
    LbsParams p; LbParams g;
    random_params(&p, 0, 0, 1);
    float nm[3] = {450, 550, 650};
    lbs_lane_params(&p, nm, &g);
    CHECK(g.base_color[0] == g.base_color[1] && g.base_color[1] == g.base_color[2], "flat not grey");
}

static void t_dispersion(void) {
    LbsParams p;
    memset(&p, 0, sizeof p);
    p.specular_weight = 1.0f; p.specular_roughness = 0.0f;
    for (int i = 0; i < 3; ++i) { p.specular_b[i] = BK7_B[i]; p.specular_c[i] = BK7_C[i]; }
    p.specular_ior = 1.5f;
    sp_s8_flat(0.0f, p.base_color); sp_s8_flat(1.0f, p.coat_color);
    sp_s8_flat(1.0f, p.transmission_color); sp_s8_flat(0.0f, p.subsurface_color);
    lbs_prepare(&p);
    LbV wo = lb_v(0.0f, 0.0f, 1.0f), wi = wo;
    float a[3] = {450, 450, 450}, b[3] = {650, 650, 650}, oa[3], ob[3];
    lbs_eval(&p, wo, wi, a, oa);
    lbs_eval(&p, wo, wi, b, ob);
    float na = sp_sellmeier(BK7_B, BK7_C, 450), nb = sp_sellmeier(BK7_B, BK7_C, 650);
    float want = lb_f0(na) / lb_f0(nb);
    CHECK(na > nb && fabsf(na - 1.5253f) < 5e-3f, "BK7 n(450) = %f", na);
    CHECK(fabsf(oa[0] / ob[0] - want) < 1e-4f * want, "reflection ratio %f, F0 ratio %f", oa[0] / ob[0], want);
    printf("dispersion: n(450) %.4f n(650) %.4f, reflection ratio %.4f (F0 ratio %.4f)\n", na, nb, oa[0] / ob[0], want);
}

static void albedo(const LbsParams *p, LbV wo, const float nm[3], int n, double mean[3], double err[3]) {
    double s[3] = {0}, q[3] = {0};
    for (int k = 0; k < n; ++k) {
        LbSample b;
        float r0 = rnd(), r1 = rnd(), r2 = rnd(), r3 = rnd();
        if (!lbs_sample(p, wo, r0, r1, r2, r3, (uint32_t)(rnd() * 16777216.0f), nm, &b)) continue;
        for (int i = 0; i < 3; ++i) { s[i] += b.weight[i]; q[i] += (double)b.weight[i] * b.weight[i]; }
    }
    for (int i = 0; i < 3; ++i) {
        mean[i] = s[i] / n;
        err[i] = sqrt(fmax(0.0, q[i] / n - mean[i] * mean[i]) / n);
    }
}

static void t_furnace(void) {
    double largest = 0.0;
    int n = 0;
    for (int m = 0; m < 300; ++m) {
        LbsParams p;
        random_params(&p, m % 3 == 0, m % 4 == 1, 0);
        LbV wo = random_wo();
        float nm[3];
        sp_hero(rnd(), nm);
        double mean[3], err[3];
        albedo(&p, wo, nm, 20000, mean, err);
        for (int i = 0; i < SP_NWL; ++i, ++n) {
            if (mean[i] > largest) largest = mean[i];
            CHECK(mean[i] <= 1.0 + 4.0 * err[i] + 1e-5, "albedo %f +- %f (material %d, lane %d, nm %.0f)",
                  mean[i], err[i], m, i, nm[i]);
        }
    }
    printf("furnace: %d wavelength samples, largest albedo %.4f\n", n, largest);
}

static void t_fluorescence(void) {
    int checked = 0;
    for (int m = 0; m < 60; ++m) {
        LbsParams p;
        random_params(&p, m % 2, 1, 0);
        p.base_metalness = 0.0f; p.transmission_weight = 0.0f; p.coat_weight = 0.0f;
        p.base_weight = 0.3f + 0.7f * rnd();
        lbs_prepare(&p);
        float nm_in = 380.0f + 400.0f * rnd();
        LbV wo = lb_v(0.0f, 0.0f, 1.0f), wi = random_wi();
        wi.z = fabsf(wi.z) + 0.05f; wi = lb_normalize(wi);
        float n3[3] = {nm_in, nm_in, nm_in}, with[3], without[3];
        lbs_eval(&p, wo, wi, n3, with);
        LbsParams p0 = p; p0.fluor_yield = 0.0f;
        lbs_eval(&p0, wo, wi, n3, without);
        float absorbed = without[0] - with[0]; /* a(l_in) * diffuse lobe value * cos */
        double sum = 0.0;
        for (int j = 0; j < 400; ++j) sum += lbs_fluor_kernel(&p, wo, wi, nm_in, SP_LAMBDA_MIN + (float)j + 0.5f);
        if (absorbed > 1e-6f) {
            ++checked;
            CHECK(fabs(sum - p.fluor_yield * absorbed) < 1e-4 * absorbed + 1e-7,
                  "kernel integral %g, yield * absorbed %g", sum, p.fluor_yield * absorbed);
            CHECK(sum <= absorbed * (1.0 + 1e-4) + 1e-7, "re-emitted %g exceeds absorbed %g", sum, absorbed);
        }
        /* sampling follows the density: mean emission wavelength */
        double want = 0.0, got = 0.0, sq = 0.0, var = 0.0;
        for (int j = 0; j < 400; ++j) {
            float c = SP_LAMBDA_MIN + (float)j + 0.5f, e = lbs_fluor_emission(&p, c);
            want += c * e; var += c * c * e;
        }
        var -= want * want;
        const int N = 100000;
        for (int k = 0; k < N; ++k) {
            float w;
            float d = lbs_fluor_pick(&p, rnd(), &w);
            if (d > 0.0f) { got += w; sq += w * w; }
        }
        got /= N;
        CHECK(fabs(got - want) < 4.0 * sqrt(var / N) + 0.05, "mean emission wavelength sampled %f analytic %f", got, want);
    }
    printf("fluorescence: %d kernels checked\n", checked);
}

static void t_rgb(void) {
    float white[3] = {1, 1, 1}, c[8];
    sp_s8_from_rgb(white, c);
    CHECK(fabsf(c[0] - 1.0f) < 1e-5f, "white c0 %f", c[0]);
    for (int k = 1; k < 8; ++k) CHECK(fabsf(c[k]) < 1e-5f, "white c%d %g", k, c[k]);
    float worst = 0.0f;
    for (int m = 0; m < 1000; ++m) {
        float rgb[3] = {0.1f + 0.8f * rnd(), 0.1f + 0.8f * rnd(), 0.1f + 0.8f * rnd()}, back[3];
        sp_s8_from_rgb(rgb, c);
        sp_s8_to_rgb(c, back);
        for (int i = 0; i < 3; ++i) worst = fmaxf(worst, fabsf(back[i] - rgb[i]));
    }
    CHECK(worst < 2e-5f, "rgb round trip %g", worst);
    printf("rgb -> spectrum8 -> rgb: worst %.2g\n", worst);
}

static void t_xyz(void) {
    /* wavelength-sampled estimate with stratified hero sets (deterministic u grid) */
    const int N = 4000;
    float xyz[3] = {0, 0, 0}, xyz2[3] = {0, 0, 0}, c[8], rgb[3] = {0.7f, 0.3f, 0.2f};
    sp_s8_from_rgb(rgb, c);
    for (int k = 0; k < N; ++k) {
        float nm[3];
        sp_hero((k + 0.5f) / N, nm);
        for (int i = 0; i < SP_NWL; ++i) {
            float L = sp_d65(nm[i]) * SP_YBAR_INTEGRAL / SP_D65_Y;
            sp_xyz_add(nm[i], L, xyz);
            sp_xyz_add(nm[i], L * sp_refl(c, nm[i]), xyz2);
        }
    }
    for (int i = 0; i < 3; ++i) { xyz[i] /= N * SP_NWL; xyz2[i] /= N * SP_NWL; }
    float w[3], s[3];
    sp_xyz_to_rgb(xyz, w); sp_xyz_to_rgb(xyz2, s);
    CHECK(fabsf(xyz[1] - 1.0f) < 2e-3f, "white Y %f", xyz[1]);
    for (int i = 0; i < 3; ++i) {
        CHECK(fabsf(w[i] - 1.0f) < 3e-3f, "D65 white rgb[%d] = %f", i, w[i]);
        CHECK(fabsf(s[i] - rgb[i]) < 3e-3f, "uplifted colour rgb[%d] = %f, want %f", i, s[i], rgb[i]);
    }
    printf("xyz estimate: white (%.4f %.4f %.4f), colour (%.4f %.4f %.4f) from (0.7 0.3 0.2)\n",
           w[0], w[1], w[2], s[0], s[1], s[2]);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}
static void t_cost(void) {
    enum { N = 400000 };
    static LbV wos[256], wis[256];
    for (int i = 0; i < 256; ++i) { wos[i] = random_wo(); wis[i] = random_wi(); }
    LbsParams p;
    random_params(&p, 0, 0, 0);
    p.transmission_weight = 0.0f; p.thin_walled = 0;
    LbsParams d = p;
    for (int i = 0; i < 3; ++i) { d.specular_b[i] = BK7_B[i]; d.specular_c[i] = BK7_C[i]; }
    float nm[3] = {450, 550, 650}, sink = 0.0f, out[3];
    LbParams rgb;
    lbs_lane_params(&p, nm, &rgb);
    double t0 = now();
    for (int i = 0; i < N; ++i) { lb_eval(&rgb, wos[i & 255], wis[(i * 7) & 255], out); sink += out[0]; }
    double t_eval = (now() - t0) / N;
    /* per shading point: decode the colours of one hero set */
    t0 = now();
    for (int i = 0; i < N; ++i) {
        float n3[3] = {380.0f + (float)(i & 255), 500.0f + (float)(i & 127), 600.0f + (float)(i & 63)};
        lbs_lane_params(&p, n3, &rgb);
        sink += rgb.base_color[1];
    }
    double t_prep = (now() - t0) / N;
    /* dispersive: one wavelength per evaluation, three evaluations per hero set */
    LbParams lanes[3];
    for (int k = 0; k < 3; ++k) { float n3[3] = {nm[k], nm[k], nm[k]}; lbs_lane_params(&d, n3, &lanes[k]); }
    t0 = now();
    for (int i = 0; i < N; ++i)
        for (int k = 0; k < 3; ++k) { lb_eval(&lanes[k], wos[i & 255], wis[(i * 7) & 255], out); sink += out[0]; }
    double t_disp = (now() - t0) / N;
    printf("cost (%.0f): RGB evaluation %.0f ns; spectral hero set of 3 wavelengths: evaluation %.0f ns (same code),\n"
           "  plus %.0f ns per shading point to decode the colours; with 2 evaluations per point x%.2f of RGB;\n"
           "  dispersive material: 3 evaluations, %.0f ns (x%.2f)\n",
           (double)sink * 0.0, t_eval * 1e9, t_eval * 1e9, t_prep * 1e9, (2 * t_eval + t_prep) / (2 * t_eval),
           t_disp * 1e9, t_disp / t_eval);
}

/* All elastic reflection terms, including metal compensation, rough
 * dielectric, thin sheet and the underlying highlight seen through coat. */
static void t_layer_reciprocity(void) {
    float worst = 0;
    for (int k=0; k<20000; ++k) {
        LbsParams p;
        random_params(&p, k%3 == 0, 0, 0);
        p.coat_weight = .1f + .9f*rnd();
        p.subsurface_weight = rnd();
        p.base_metalness = rnd();
        p.transmission_weight = rnd();
        p.thin_walled = k%2;
        lbs_skin_defaults(&p.skin);
        p.skin.weight = rnd();
        LbV wo = random_wo(), wi = random_wi();
        if (fabsf(wi.z) < .01f) continue;
        wi.z = copysignf(fabsf(wi.z), wo.z);
        float nm[3]={450,550,650}, a[3], b[3];
        lbs_eval(&p,wo,wi,nm,a);
        lbs_eval(&p,wi,wo,nm,b);
        for (int i=0;i<3;i++) {
            float x=a[i]/fabsf(wi.z), y=b[i]/fabsf(wo.z);
            CHECK(isfinite(x+y) && x>=-1e-6f && y>=-1e-6f, "reflection range %d",k);
            worst=fmaxf(worst,fabsf(x-y)/(1+fmaxf(x,y)));
        }
    }
    printf("coated mixed reflection: worst scaled swap error %g\n",worst);
    CHECK(worst<2e-4f, "mixed reflection reciprocity %g",worst);
}

int main(void) {
    t_identity_and_packing();
    t_layer_reciprocity();
    t_dispersion();
    t_furnace();
    t_fluorescence();
    t_rgb();
    t_xyz();
    t_cost();
    printf("%d failures\n", fails);
    return fails != 0;
}
