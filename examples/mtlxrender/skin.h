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
    float t = (nm - 380.0f) * 0.2f;
    t = t < 0.0f ? 0.0f : (t > 79.999f ? 79.999f : t);
    int i = (int)t; float f = t - (float)i;
    float o2 = LBS_SKIN_HBO2[i] * (1.0f - f) + LBS_SKIN_HBO2[i + 1] * f;
    float hb = LBS_SKIN_HB[i] * (1.0f - f) + LBS_SKIN_HB[i + 1] * f;
    return sat * o2 + (1.0f - sat) * hb;
}

/* packaging factor (1 - exp(-x)) / x of blood in vessels, x = mu VD; series below 0.01 (same in skin.glsl) */
SP_FN float lbs_skin_pack(float x) {
    return x < 0.01f ? 1.0f - 0.5f * x + x * x * (1.0f / 6.0f) : (1.0f - expf(-x)) / x;
}

/* epidermal optical depth tau and dermal diffusion variable v at wavelength nm; parameters clamped */
SP_FN void lbs_skin_tv(const LbsSkin *s, float nm, float *tau, float *v) {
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
}

/* the rational closed form in (tau, v): Lean MtlxSpec.LightBsdfSkin.albedo with fittedCoef */
SP_FN float lbs_skin_albedo_tv(float tau, float v) {
    const float *c = LBS_SKIN_COEF;
    float te = 1.0f / (1.0f + tau + 0.5f * tau * tau + tau * tau * tau * (1.0f / 6.0f));
    float rd = c[1] * (1.0f - v) / (1.0f + c[2] * v + c[3] * v * v);
    float t2 = te * te, w = (1.0f - v) * (1.0f - v);
    return lbs_skin_c01(t2 * rd + c[4] * (1.0f - t2) * w);
}

/* albedo in [0, 1] at wavelength nm */
SP_FN float lbs_skin_albedo(const LbsSkin *s, float nm) {
    float tau, v;
    lbs_skin_tv(s, nm, &tau, &v);
    return lbs_skin_albedo_tv(tau, v);
}

/* Angular factor of the skin lobe, f(mu) = (1 - a (1 - mu)^10) / (1 - a / 66): its cosine-weighted mean
 * (int 2 mu f dmu) is 1, so the lobe's albedo under diffuse light stays the model albedo the calibration fits,
 * and f <= 1 / (1 - a / 66) = 1.0103. The lobe is multiplied by f(mu_i) f(mu_o) (reciprocal); a = 0.671 makes
 * its grazing value at 85 degrees, relative to normal incidence, match the layered MC (lightusd-assets
 * skin/reports/angular_probe.md) and leaves the 0-50 degree ratios unchanged within 0.1%. The skin albedo is
 * at most R0 = 0.807, so albedo * f <= 0.816: no energy is created (LightBsdfSkin.skin_angular_energy). */
#define LBS_SKIN_ANG_A 0.671f
SP_FN float lbs_skin_angular(float mu) {
    float x = 1.0f - lbs_skin_c01(mu), x2 = x * x, x4 = x2 * x2;
    return (1.0f - LBS_SKIN_ANG_A * x4 * x4 * x2) * (1.0f / (1.0f - LBS_SKIN_ANG_A / 66.0f));
}

#endif
