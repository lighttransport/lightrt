/*
 * Biophysical skin albedo for the spectral LightBSDF subsurface lobe (EXT-004, "skin").
 * Model, fit and data: lightusd-assets/skin (README.md), design doc in the conformance
 * repository (doc/design/lightbsdf-spectral.md, "Skin subsurface").
 *
 *   tau = P de mu_ae,  Te = 1 / (1 + tau + tau^2/2 + tau^3/6),  u = mu_ad / (mu_ad + mu_sd)
 *   Rd = R0 (1 - u) / (1 + K1 u + K2 u^2),  rho = Te^2 Rd + B (1 - Te^2) (1 - u)^2
 * Only the absorption and scattering coefficients (power laws and the blood table) use pow;
 * the closed form is rational, and rho is in [0, 1] for R0, B in [0, 1] and K1, K2 >= 0.
 */
#ifndef MTLXRENDER_SKIN_H_
#define MTLXRENDER_SKIN_H_

#include "spectral.h"
#include "skin_tables.inc"

typedef struct {
    float weight;     /* 0 = off: subsurface_color is used unchanged; 1 = skin albedo */
    float melanin;    /* epidermal melanin volume fraction, [0.01, 0.40] */
    float eumelanin;  /* eumelanin share of the melanin, [0, 1] */
    float epidermis;  /* epidermis thickness [um], [20, 150] */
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

/* albedo in [0, 1] at wavelength nm; the parameters are clamped to their ranges */
SP_FN float lbs_skin_albedo(const LbsSkin *s, float nm) {
    float fm = fmaxf(0.01f, fminf(0.40f, s->melanin)), eu = lbs_skin_c01(s->eumelanin);
    float de = fmaxf(20.0f, fminf(150.0f, s->epidermis)) * 1e-4f; /* cm */
    float fb = fmaxf(0.002f, fminf(0.08f, s->blood)), sat = fmaxf(0.5f, fminf(1.0f, s->oxygen));
    float base = 7.84e8f * powf(nm, -3.255f);
    float eum = 6.6e11f * powf(nm, -3.33f);
    float pheo = (1.0f / 3.0f) * 6.6e11f * powf(500.0f, -3.33f) * powf(nm / 500.0f, -2.5f);
    float mua_e = fm * (eu * eum + (1.0f - eu) * pheo) + (1.0f - fm) * base;
    float mua_d = fb * lbs_skin_blood(nm, sat) + (1.0f - fb) * base;
    float musp_d = 46.0f * powf(nm / 500.0f, -1.3f);
    const float *c = LBS_SKIN_COEF;
    float tau = c[0] * de * mua_e;
    float te = 1.0f / (1.0f + tau + 0.5f * tau * tau + tau * tau * tau * (1.0f / 6.0f));
    float u = mua_d / (mua_d + musp_d);
    float rd = c[1] * (1.0f - u) / (1.0f + c[2] * u + c[3] * u * u);
    float t2 = te * te, w = (1.0f - u) * (1.0f - u);
    return lbs_skin_c01(t2 * rd + c[4] * (1.0f - t2) * w);
}

/* diffusion length [mm] at nm (dermis), for the subsurface radius */
SP_FN float lbs_skin_radius_mm(const LbsSkin *s, float nm) {
    float fb = fmaxf(0.002f, fminf(0.08f, s->blood)), sat = fmaxf(0.5f, fminf(1.0f, s->oxygen));
    float mua_d = fb * lbs_skin_blood(nm, sat) + (1.0f - fb) * 7.84e8f * powf(nm, -3.255f);
    float musp_d = 46.0f * powf(nm / 500.0f, -1.3f);
    return 10.0f * LBS_SKIN_COEF[5] / (mua_d + musp_d);
}

#endif
