/*
 * Biophysical skin albedo for the spectral LightBSDF subsurface lobe (EXT-004, "skin").
 * Model, fit and data: lightusd-assets/skin (README.md), design doc in the conformance
 * repository (doc/design/lightbsdf-spectral.md, "Skin subsurface").
 *
 *   tau = P de mu_ae,  Te = 1 / (1 + tau + tau^2/2 + tau^3/6),  v = sqrt(mu_ad / (mu_ad + mu_sd))
 *   Rd = R0 (1 - v) / (1 + K1 v + K2 v^2),  rho = Te^2 Rd + B (1 - Te^2) (1 - v)^2
 * The dermal optics are calibrated on the NIST skin reflectance set (KB, AD, VD in the table); blood
 * sits in vessels of diameter VD and absorbs mu (1 - exp(-mu VD)) / (mu VD) (packaging). The
 * absorption and scattering use pow and v one sqrt; the closed form in v is rational, and rho is in
 * [0, 1] for R0, B in [0, 1] and K1, K2 >= 0.
 */
#ifndef MTLXRENDER_SKIN_H_
#define MTLXRENDER_SKIN_H_

#include "spectral.h"
#include "skin_tables.inc"

typedef struct {
    float weight;     /* 0 = off: subsurface_color is used unchanged; 1 = skin albedo */
    float melanin;    /* epidermal melanin volume fraction, [0.002, 0.40] */
    float eumelanin;  /* eumelanin share of the melanin, [0, 1] */
    float epidermis;  /* epidermis thickness [um], [10, 150] */
    float blood;      /* dermal blood volume fraction, [0.002, 0.08] */
    float oxygen;     /* haemoglobin oxygen saturation, [0.5, 1] */
} LbsSkin;

SP_FN float lbs_skin_c01(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }

SP_FN void lbs_skin_defaults(LbsSkin *s) {
    s->weight = 0.0f; s->melanin = 0.05f; s->eumelanin = 0.9f; s->epidermis = 60.0f;
    s->blood = 0.02f; s->oxygen = 0.75f;
}

/* blood absorption [cm^-1] at nm and saturation sat (linear table interpolation) */
SP_FN float lbs_skin_blood(float nm, float sat) {
    /* d = nm - 380 and d - 5 i are exact in float, so f is (d - 5 i) / 5 rounded once (skin_exhaustive.c) */
    float d = fminf(400.0f, fmaxf(0.0f, nm - 380.0f));
    int i = (int)(d / 5.0f); if (i > 79) i = 79;
    float f = (d - 5.0f * (float)i) / 5.0f;
    float o2 = LBS_SKIN_HBO2[i] * (1.0f - f) + LBS_SKIN_HBO2[i + 1] * f;
    float hb = LBS_SKIN_HB[i] * (1.0f - f) + LBS_SKIN_HB[i + 1] * f;
    return sat * o2 + (1.0f - sat) * hb;
}

/* packaging factor (1 - exp(-x)) / x of blood in vessels, x = mu VD (skin.glsl: series below 0.5, no expm1) */
SP_FN float lbs_skin_pack(float x) {
    return x > 0.0f ? -expm1f(-x) / x : 1.0f; /* expm1f: no cancellation near 0 */
}

/* epidermal optical depth tau, dermal diffusion variable v and dermal extinction mu_a + mu_s' [cm^-1]
 * at wavelength nm; parameters clamped */
SP_FN void lbs_skin_tve(const LbsSkin *s, float nm, float *tau, float *v, float *ext) {
    float fm = fmaxf(0.002f, fminf(0.40f, s->melanin)), eu = lbs_skin_c01(s->eumelanin);
    float de = fmaxf(10.0f, fminf(150.0f, s->epidermis)) * 1e-4f; /* cm */
    float fb = fmaxf(0.002f, fminf(0.08f, s->blood)), sat = fmaxf(0.5f, fminf(1.0f, s->oxygen));
    const float *c = LBS_SKIN_COEF;
    float base = 7.84e8f * powf(nm, -3.255f);
    float eum = 6.6e11f * powf(nm, -3.33f);
    float pheo = (1.0f / 3.0f) * 6.6e11f * powf(500.0f, -3.33f) * powf(nm / 500.0f, -2.5f);
    float mua_e = fm * (eu * eum + (1.0f - eu) * pheo) + (1.0f - fm) * base;
    float bl = lbs_skin_blood(nm, sat);
    bl *= lbs_skin_pack(bl * c[7]);
    float mua_d = fb * bl + (1.0f - fb) * c[5] * base;
    float musp_d = c[6] * powf(nm / 500.0f, -1.3f);
    *tau = c[0] * de * mua_e;
    *v = sqrtf(mua_d / (mua_d + musp_d));
    *ext = mua_d + musp_d;
}

/* epidermal optical depth tau and dermal diffusion variable v at wavelength nm; parameters clamped */
SP_FN void lbs_skin_tv(const LbsSkin *s, float nm, float *tau, float *v) {
    float ext;
    lbs_skin_tve(s, nm, tau, v, &ext);
}

/* the rational closed form in (tau, v): Lean MtlxSpec.LightBsdfSkin.albedo with fittedCoef */
SP_FN float lbs_skin_albedo_tv(float tau, float v) {
    const float *c = LBS_SKIN_COEF;
    float te = 1.0f / (1.0f + tau + 0.5f * tau * tau + tau * tau * tau * (1.0f / 6.0f));
    float rd = c[1] * (1.0f - v) / (1.0f + c[2] * v + c[3] * v * v);
    float t2 = te * te, w = (1.0f - v) * (1.0f - v);
    return lbs_skin_c01(t2 * rd + c[4] * (1.0f - t2) * w);
}

#include "skin_profile.inc"

/* Normal-incidence mean exit radius [mm], fitted to packaged MC. */
SP_FN float lbs_skin_radius_rough_mm(const LbsSkin *s, float nm, float roughness) {
    float tau, v, ext;
    lbs_skin_tve(s, nm, &tau, &v, &ext);
    float h = tau / (1.0f + tau), r = lbs_skin_c01(roughness);
    float b = 1.0f + LBS_RADIUS_4 * v;
    float scale = 1.0f + tau * (LBS_RADIUS_2 + LBS_RADIUS_3 * h) * b * b;
    float de = fmaxf(10.0f, fminf(150.0f, s->epidermis)) * 1e-4f;
    float cm = (LBS_RADIUS_0 / fmaxf(v, 1e-4f) + LBS_RADIUS_1) / (ext * scale) + LBS_RADIUS_5 * de;
    return 10.0f * cm * (1.0f + LBS_RADIUS_6 * r * r);
}

SP_FN float lbs_skin_radius_mm(const LbsSkin *s, float nm) {
    return lbs_skin_radius_rough_mm(s, nm, 0.3f);
}

/* albedo in [0, 1] at wavelength nm */
SP_FN float lbs_skin_albedo(const LbsSkin *s, float nm) {
    float tau, v;
    lbs_skin_tv(s, nm, &tau, &v);
    return lbs_skin_albedo_tv(tau, v);
}

/* Nonnegative angular basis, cosine means 5/6, 1/10, 17/330 and 1/66.
 * Interpolate the optical regression between roughness knots, saturating at .7. */
SP_FN float lbs_skin_basis(float b, float c, float g, float mu) {
    float x = 1.0f - lbs_skin_c01(mu), x2 = x * x, x4 = x2 * x2, x10 = x4 * x4 * x2;
    return ((1.0f - x2) + b * (x2 - x4) + c * (x4 - x10) + g * x10) /
           (5.0f/6.0f + b/10.0f + c*(17.0f/330.0f) + g/66.0f);
}

SP_FN float lbs_skin_coef(int j, int k, float t, float D, float v, float h) {
    float lo = lbs_profile_knot(j, k, D, v, h), hi = lbs_profile_knot(j+1, k, D, v, h);
    return fminf(3.5f, fmaxf(0.01f, lo + t * (hi - lo)));
}

SP_FN float lbs_skin_profile(float tau, float v, float rho, float roughness, float mi, float mo) {
    float te = 1.0f / (1.0f + tau + 0.5f * tau * tau + tau * tau * tau * (1.0f/6.0f));
    float derm = te * te * LBS_SKIN_COEF[1] * (1.0f - v) /
                 (1.0f + LBS_SKIN_COEF[2] * v + LBS_SKIN_COEF[3] * v * v);
    float D = rho > 0.0f ? lbs_skin_c01(derm/rho) : 0.0f;
    float h = tau / (1.0f + tau), r = lbs_skin_c01(roughness);
    int j = r < 0.2f ? 0 : (r < 0.4f ? 1 : 2);
    float t = lbs_skin_c01(j == 2 ? (r-0.4f)/0.3f : (r-0.2f*j)*5.0f);
    float b = lbs_skin_coef(j, 0, t, D, v, h);
    float c = lbs_skin_coef(j, 1, t, D, v, h);
    float g = lbs_skin_coef(j, 2, t, D, v, h);
    /* Anchor at normal: the basis is 1/normalizer at mu = 1, so multiplying by the normalizer
     * makes the normal return the NIST-calibrated C rho (LBS_SKIN_NORMAL_GAIN = C / normal pass
     * at IOR 1.4); the angular shape is unchanged. */
    float n = 5.0f/6.0f + b/10.0f + c*(17.0f/330.0f) + g/66.0f;
    return lbs_skin_basis(b,c,g,mi) * lbs_skin_basis(b,c,g,mo) * (n * LBS_SKIN_NORMAL_GAIN);
}

#endif
