/*
 * lightbsdf.h - LightBSDF (lightbsdf_surface, EXT-003), header only, binary32.
 *
 * Follows materialx-conformance doc/design/lightbsdf.md and the Lean model
 * MtlxSpec/Extension/LightBsdf.lean. Directions are in the local frame of the
 * OUTWARD normal (z); wo.z < 0 is a view from inside the medium. Every lobe is
 * non-delta (alpha >= 1/64), so sampling is one-sample MIS over lb_eval.
 *
 * The albedo bounds are the model's formulas evaluated in binary32 without the
 * upward corrections of LightBsdfBinary32.lean, so they may round a few units
 * below the exact formula.
 *
 * Optional thick-glass compensation (LbParams.compensate) follows
 * LightBsdfCompensation.lean: both branches of a thick interface are scaled by
 * 1 / (E_up + reserve), E_up from the certified albedo table. It applies only
 * inside the table's IOR slabs (about 1.5 and 1.6) and for alpha >= 0.09, the
 * range the binary32 lobe error was measured over; elsewhere the gain is one.
 */
#ifndef MTLXRENDER_LIGHTBSDF_H_
#define MTLXRENDER_LIGHTBSDF_H_

#include <math.h>
#include "cert_albedo_table.h"

#define LB_PI 3.14159265358979323846f
#define LB_MU_MIN 1e-4f

typedef struct {
    float base_weight, base_color[3], base_metalness;
    float specular_weight, specular_roughness, specular_ior;
    float transmission_weight, transmission_color[3], transmission_depth;
    float subsurface_weight, subsurface_color[3];
    float coat_weight, coat_color[3], coat_roughness, coat_ior;
    int thin_walled;
    int compensate; /* certified thick-glass compensation */
} LbParams;

typedef struct { float x, y, z; } LbV;

static inline float lb_clamp01(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }
static inline float lb_alpha(float r) { r = lb_clamp01(r); return fmaxf(r * r, 1.0f / 64.0f); }
static inline float lb_ior(float n) { return fmaxf(1.05f, fminf(3.0f, n)); }
static inline float lb_f0(float n) {
    n = lb_ior(n);
    float r = (n - 1.0f) / (n + 1.0f);
    return r * r;
}

/* ---- albedo bounds ------------------------------------------------------ */

static inline float lb_ramp(float mu) { return fmaxf(0.0f, fminf(1.0f, 2.0f - 64.0f * mu)); }

static inline float lb_a_raw(float a, float mu) {
    float t = fmaxf(0.0f, a - .28f);
    float view = mu / (mu + .62f);
    float rough = (t * t) / (t + .075f);
    return 1.0f - 1.13f * view * rough;
}

static inline float lb_b_raw(float a, float mu) {
    float o = 1.0f - mu;
    float o2 = o * o;
    float poly = .017f + .044f * o + .122f * o2;
    float scale = .74f * a + 7.7f * a * a;
    return poly + (1.16f * o2 * o2 * o) / (1.0f + scale / (mu + .087f));
}

/* Albedo at f0 = 1, alpha in [1/64, 1]. */
static inline float lb_white_upper(float a, float mu) {
    return fminf(1.0f, fmaxf(lb_ramp(mu), lb_a_raw(a, mu)));
}

static inline float lb_albedo_upper(float a, float f0, float mu) {
    return fminf(1.0f, fmaxf(lb_ramp(mu), f0 * lb_a_raw(a, mu) + (1.0f - f0) * lb_b_raw(a, mu)));
}

/* ---- layer throughputs --------------------------------------------------- */

typedef struct {
    float coat_through[3]; /* coat tint times what the coat passes */
    float spec_through;    /* what the dielectric highlight passes */
    float white_through;   /* what a white highlight passes */
    float diffuse[3];      /* diffuse/subsurface coefficient below the coat */
    float metal_comp[3];   /* metal compensation coefficient below the coat */
} LbWeights;

static inline LbWeights lb_weights(const LbParams *p, float mu) {
    LbWeights w;
    float a = lb_alpha(p->specular_roughness);
    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float ss = lb_clamp01(p->subsurface_weight);
    float coat_pass = fmaxf(0.0f, 1.0f - cw * lb_albedo_upper(lb_alpha(p->coat_roughness),
                                                             lb_f0(p->coat_ior), mu));
    w.spec_through = fmaxf(0.0f, 1.0f - lb_albedo_upper(a,
        lb_clamp01(p->specular_weight) * lb_f0(p->specular_ior), mu));
    w.white_through = fmaxf(0.0f, 1.0f - lb_white_upper(a, mu));
    for (int i = 0; i < 3; ++i) {
        float bc = lb_clamp01(p->base_color[i]);
        w.coat_through[i] = (1.0f - cw * (1.0f - lb_clamp01(p->coat_color[i]))) * coat_pass;
        w.diffuse[i] = (1.0f - m) * (1.0f - tw) * w.spec_through *
            ((1.0f - ss) * (lb_clamp01(p->base_weight) * bc) +
             ss * lb_clamp01(p->subsurface_color[i]));
        w.metal_comp[i] = m * w.white_through * bc;
    }
    return w;
}

/* ---- microfacets --------------------------------------------------------- */

static inline float lb_dot(LbV a, LbV b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline LbV lb_v(float x, float y, float z) { LbV v = {x, y, z}; return v; }
static inline LbV lb_normalize(LbV a) {
    float l = sqrtf(lb_dot(a, a));
    return l > 0.0f ? lb_v(a.x / l, a.y / l, a.z / l) : lb_v(0.0f, 0.0f, 1.0f);
}

/* Visible normal from the stretched spherical cap; v.z > 0. */
static inline LbV lb_half(float a, LbV v, float u, float w) {
    LbV s = lb_normalize(lb_v(a * v.x, a * v.y, v.z));
    float z = (1.0f - w) * (1.0f + s.z) - s.z;
    float r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
    float phi = 2.0f * LB_PI * u;
    LbV h = lb_v(r * cosf(phi) + s.x, r * sinf(phi) + s.y, z + s.z);
    return lb_normalize(lb_v(a * h.x, a * h.y, fmaxf(h.z, 0.0f)));
}

static inline LbV lb_reflect(LbV v, LbV h) {
    float c = 2.0f * lb_dot(v, h);
    return lb_v(c * h.x - v.x, c * h.y - v.y, c * h.z - v.z);
}

/* eta = n_incident / n_transmitted; k = 1 - eta^2 (1 - c^2). */
static inline float lb_snell_k(float eta, float c) { return 1.0f - eta * eta * (1.0f - c * c); }

static inline LbV lb_refract(float eta, LbV v, LbV h) {
    float c = lb_dot(v, h);
    float s = eta * c - sqrtf(fmaxf(0.0f, lb_snell_k(eta, c)));
    return lb_v(s * h.x - eta * v.x, s * h.y - eta * v.y, s * h.z - eta * v.z);
}

static inline float lb_fresnel(float eta, float c) {
    float k = lb_snell_k(eta, c);
    if (k <= 0.0f) return 1.0f;
    float t = sqrtf(k);
    float a = (eta * c - t) / (eta * c + t), b = (c - eta * t) / (c + eta * t);
    return (a * a + b * b) / 2.0f;
}

static inline float lb_schlick(float f0, float c) {
    float o = fmaxf(0.0f, 1.0f - c), o2 = o * o;
    return f0 + (1.0f - f0) * (o2 * o2 * o);
}

static inline float lb_root(float a, float x, float y, float z) {
    return sqrtf((a * x) * (a * x) + (a * y) * (a * y) + z * z);
}

/* Smith weight G2/G1 of a direction with |cos| = cl. */
static inline float lb_mask(float a, LbV v, float lx, float ly, float cl) {
    if (cl <= 0.0f) return 0.0f;
    float rv = lb_root(a, v.x, v.y, v.z);
    return cl * (v.z + rv) / (v.z * lb_root(a, lx, ly, cl) + cl * rv);
}

/* Density of the visible normal h per solid angle. The GGX denominator uses
 * 1 - hz^2 = hx^2 + hy^2 to avoid cancellation near the normal. */
static inline float lb_visible_d(float a, LbV v, LbV h) {
    float t = h.x * h.x + h.y * h.y + a * a * h.z * h.z;
    float d = a * a / (LB_PI * t * t);
    float c = lb_dot(v, h);
    return c > 0.0f ? d * c * 2.0f / (v.z + lb_root(a, v.x, v.y, v.z)) : 0.0f;
}

/* ---- thick-glass compensation ------------------------------------------- */

#define LB_RESERVE 1.5e-3
#define LB_LOOKUP_EPS 1.0e-5
#define LB_COMP_ALPHA_MIN 0.09f

/* Largest E_up over every cell that may contain the exact (mu, alpha, eta);
 * one when unsupported. */
static inline double lb_table_upper(float mu, float alpha, float eta) {
    if (!(mu > 0.0f && mu <= 1.0f && alpha > 0.0f && alpha <= 1.0f)) return 1.0;
    int e = -1;
    for (int k = 0; k < CERT_ALBEDO_ETA_COUNT; ++k)
        if (fabs((double)eta - cert_albedo_eta[k]) <= CERT_ALBEDO_ETA_HALFWIDTH - LB_LOOKUP_EPS) e = k;
    if (e < 0) return 1.0;
    int i0 = (int)floor(((double)mu - LB_LOOKUP_EPS) * CERT_ALBEDO_MU);
    int i1 = (int)floor(((double)mu + LB_LOOKUP_EPS) * CERT_ALBEDO_MU);
    int j0 = (int)floor(((double)alpha - LB_LOOKUP_EPS) * CERT_ALBEDO_ALPHA);
    int j1 = (int)floor(((double)alpha + LB_LOOKUP_EPS) * CERT_ALBEDO_ALPHA);
    if (i0 < 0 || j0 < 0) return 1.0;
    if (i1 >= CERT_ALBEDO_MU) i1 = CERT_ALBEDO_MU - 1;
    if (j1 >= CERT_ALBEDO_ALPHA) j1 = CERT_ALBEDO_ALPHA - 1;
    double up = 0.0;
    for (int j = j0; j <= j1; ++j)
        for (int i = i0; i <= i1; ++i)
            up = fmax(up, (double)cert_albedo_upper_tab[e][j][i]);
    return up;
}

static inline float lb_glass_gain(float mu, float alpha, float eta) {
    if (alpha < LB_COMP_ALPHA_MIN) return 1.0f;
    double up = lb_table_upper(mu, alpha, eta);
    return up >= 1.0 ? 1.0f : (float)(1.0 / fmin(1.0, up + LB_RESERVE));
}

/* ---- evaluation ----------------------------------------------------------- */

enum { LB_COAT, LB_SPEC, LB_GLASS, LB_UP, LB_DOWN, LB_LOBES };

typedef struct {
    LbParams p;
    LbWeights w;
    LbV v;            /* view in the frame of its own side, v.z > 0 */
    int inside;
    float a, ac, f0s, f0c, eta, back, gain;
    float prob[LB_LOBES];
} LbState;

/* Returns 0 if the surface scatters nothing. */
static inline int lb_prepare(const LbParams *p, LbV wo, LbState *s) {
    s->p = *p;
    s->inside = wo.z < 0.0f;
    s->v = lb_normalize(lb_v(wo.x, wo.y, fabsf(wo.z)));
    if (s->v.z < LB_MU_MIN) s->v.z = LB_MU_MIN;
    s->a = lb_alpha(p->specular_roughness);
    s->ac = lb_alpha(p->coat_roughness);
    s->f0s = lb_clamp01(p->specular_weight) * lb_f0(p->specular_ior);
    s->f0c = lb_f0(p->coat_ior);
    float n = lb_ior(p->specular_ior);
    s->eta = s->inside && !p->thin_walled ? n : 1.0f / n;
    s->back = lb_fresnel(s->eta, s->v.z);
    s->w = lb_weights(p, s->v.z);
    s->gain = p->compensate && !p->thin_walled ? lb_glass_gain(s->v.z, s->a, s->eta) : 1.0f;

    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float below = (s->w.coat_through[0] + s->w.coat_through[1] + s->w.coat_through[2]) / 3.0f;
    float diff = 0.0f;
    for (int i = 0; i < 3; ++i) diff += (s->w.diffuse[i] + s->w.metal_comp[i]) / 3.0f;
    float thin = p->thin_walled ? below * (1.0f - m) * tw * s->w.white_through : 0.0f;
    s->prob[LB_COAT] = cw * lb_albedo_upper(s->ac, s->f0c, s->v.z);
    s->prob[LB_SPEC] = below * ((1.0f - m) * (1.0f - tw) *
                                lb_albedo_upper(s->a, s->f0s, s->v.z) + m);
    s->prob[LB_GLASS] = below * (1.0f - m) * tw;
    s->prob[LB_UP] = below * diff + thin * s->back;
    s->prob[LB_DOWN] = thin * (1.0f - s->back);
    float sum = 0.0f;
    for (int i = 0; i < LB_LOBES; ++i) sum += s->prob[i];
    if (!(sum > 0.0f)) return 0;
    for (int i = 0; i < LB_LOBES; ++i) s->prob[i] /= sum;
    return 1;
}

/* value * |cos| into out[3] and the sampling density. wi is in the frame of the
 * view's side (wi.z < 0 is transmission). *diffuse_out, if set, gets the part
 * of out[] that comes from the cosine lobes. */
static inline float lb_eval_local(const LbState *s, LbV wi, float out[3], float diffuse_out[3]) {
    const LbParams *p = &s->p;
    LbV v = s->v;
    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float pdf = 0.0f;
    for (int i = 0; i < 3; ++i) { out[i] = 0.0f; if (diffuse_out) diffuse_out[i] = 0.0f; }
    if (wi.z > 0.0f) {
        LbV h = lb_normalize(lb_v(v.x + wi.x, v.y + wi.y, v.z + wi.z));
        float voh = lb_dot(v, h);
        if (voh <= 0.0f) return 0.0f;
        float lam = wi.z / LB_PI;
        float d = lb_visible_d(s->a, v, h) / (4.0f * voh);
        float dc = lb_visible_d(s->ac, v, h) / (4.0f * voh);
        float g = lb_mask(s->a, v, wi.x, wi.y, wi.z) * d;
        float coat = cw * lb_schlick(s->f0c, voh) * lb_mask(s->ac, v, wi.x, wi.y, wi.z) * dc;
        float f = lb_fresnel(s->eta, voh);
        float glass = s->gain * f * g + (p->thin_walled ? s->w.white_through * s->back * lam : 0.0f);
        for (int i = 0; i < 3; ++i) {
            float bc = lb_clamp01(p->base_color[i]);
            float cos_part = s->w.diffuse[i] * lam + s->w.metal_comp[i] * lam;
            float spec = (1.0f - m) * (1.0f - tw) * lb_schlick(s->f0s, voh) * g +
                         m * lb_schlick(bc, voh) * g;
            out[i] = coat + s->w.coat_through[i] * (spec + (1.0f - m) * tw * glass + cos_part);
            if (diffuse_out) diffuse_out[i] = s->w.coat_through[i] * cos_part;
        }
        pdf = s->prob[LB_COAT] * dc + s->prob[LB_SPEC] * d + s->prob[LB_GLASS] * f * d +
              s->prob[LB_UP] * lam;
    } else if (wi.z < 0.0f) {
        float ci = -wi.z, val = 0.0f, comp = 0.0f, lam = ci / LB_PI;
        /* The surface tint; with a positive depth the volume tints instead. */
        int tint = p->thin_walled || p->transmission_depth <= 0.0f;
        if (p->thin_walled) {
            LbV h = lb_normalize(lb_v(v.x + wi.x, v.y + wi.y, v.z + ci));
            float voh = lb_dot(v, h);
            if (voh > 0.0f) {
                float d = lb_visible_d(s->a, v, h) / (4.0f * voh);
                float f = lb_fresnel(s->eta, voh);
                val = (1.0f - f) * lb_mask(s->a, v, wi.x, wi.y, ci) * d;
                pdf = s->prob[LB_GLASS] * (1.0f - f) * d;
            }
            comp = s->w.white_through * (1.0f - s->back) * lam;
            pdf += s->prob[LB_DOWN] * lam;
        } else {
            float e = 1.0f / s->eta;
            LbV raw = lb_v(v.x + e * wi.x, v.y + e * wi.y, v.z + e * wi.z);
            float sign = raw.z < 0.0f ? -1.0f : 1.0f;
            LbV hn = lb_normalize(raw);
            LbV h = lb_v(sign * hn.x, sign * hn.y, sign * hn.z);
            float voh = lb_dot(v, h), vih = lb_dot(wi, h);
            if (voh > 0.0f && vih < 0.0f) {
                float jac = e * e * -vih / ((voh + e * vih) * (voh + e * vih));
                float d = lb_visible_d(s->a, v, h) * jac;
                float f = lb_fresnel(s->eta, voh);
                val = s->gain * (1.0f - f) * lb_mask(s->a, v, wi.x, wi.y, ci) * d;
                pdf = s->prob[LB_GLASS] * (1.0f - f) * d;
            }
        }
        for (int i = 0; i < 3; ++i) {
            float t = tint ? lb_clamp01(p->transmission_color[i]) : 1.0f;
            float k = s->w.coat_through[i] * (1.0f - m) * tw * t;
            out[i] = k * (val + comp);
            if (diffuse_out) diffuse_out[i] = k * comp;
        }
    }
    return pdf;
}

/* wo, wi in the outward-normal frame. */
static inline float lb_eval(const LbParams *p, LbV wo, LbV wi, float out[3]) {
    LbState s;
    if (!lb_prepare(p, wo, &s)) { out[0] = out[1] = out[2] = 0.0f; return 0.0f; }
    if (s.inside) wi.z = -wi.z;
    return lb_eval_local(&s, wi, out, 0);
}

typedef struct {
    LbV wi;          /* outward-normal frame */
    float weight[3]; /* value * |cos| / pdf */
    float pdf;
    int transmitted; /* wi is on the other side of the surface */
} LbSample;

/* r0 picks the lobe, (r1, r2) the direction, r3 reflection or refraction.
 * Returns 0 for an absorbed sample. */
static inline int lb_sample(const LbParams *p, LbV wo, float r0, float r1, float r2, float r3,
                            LbSample *out) {
    LbState s;
    if (!lb_prepare(p, wo, &s)) return 0;
    int lobe = 0;
    float acc = 0.0f;
    for (int i = 0; i < LB_LOBES; ++i) {
        if (s.prob[i] <= 0.0f) continue;
        lobe = i;
        acc += s.prob[i];
        if (r0 < acc) break;
    }
    LbV wi;
    if (lobe == LB_UP || lobe == LB_DOWN) {
        float r = sqrtf(r1), phi = 2.0f * LB_PI * r2;
        float z = sqrtf(fmaxf(0.0f, 1.0f - r1));
        wi = lb_v(r * cosf(phi), r * sinf(phi), lobe == LB_UP ? z : -z);
    } else {
        LbV h = lb_half(lobe == LB_COAT ? s.ac : s.a, s.v, r1, r2);
        wi = lb_reflect(s.v, h);
        if (lobe == LB_GLASS && r3 >= lb_fresnel(s.eta, lb_dot(s.v, h))) {
            if (p->thin_walled) wi.z = -wi.z;
            else wi = lb_refract(s.eta, s.v, h);
            if (!(wi.z < 0.0f)) return 0;
        } else if (!(wi.z > 0.0f)) {
            return 0;
        }
    }
    wi = lb_normalize(wi);
    float val[3];
    float pdf = lb_eval_local(&s, wi, val, 0);
    if (!(pdf > 0.0f)) return 0;
    for (int i = 0; i < 3; ++i) out->weight[i] = val[i] / pdf;
    out->pdf = pdf;
    out->transmitted = wi.z < 0.0f;
    if (s.inside) wi.z = -wi.z;
    out->wi = wi;
    return 1;
}

#endif /* MTLXRENDER_LIGHTBSDF_H_ */
