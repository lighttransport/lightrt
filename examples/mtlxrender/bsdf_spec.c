#include "bsdf_spec.h"

#include <string.h>

#include "bsdf.h"

static void clamp3(const v3 c, float out[3]) {
    out[0] = clampf(c.x, 0.0f, 1.0f); out[1] = clampf(c.y, 0.0f, 1.0f); out[2] = clampf(c.z, 0.0f, 1.0f);
}

void spec_surface_from_rgb(SpecSurface *s, const OpenPBRParams *p) {
    memset(s, 0, sizeof *s);
    LbsParams *l = &s->lp;
    l->base_weight = p->base_weight; l->base_metalness = p->metalness;
    l->specular_weight = p->specular_weight; l->specular_roughness = p->specular_roughness;
    l->specular_ior = p->specular_ior;
    l->transmission_weight = p->transmission; l->transmission_depth = p->transmission_depth;
    l->subsurface_weight = p->subsurface;
    l->coat_weight = p->coat_weight; l->coat_roughness = p->coat_roughness; l->coat_ior = p->coat_ior;
    l->thin_walled = p->thin_walled;
    l->compensate = bsdf_energy_mode() >= 1;
    float c[3];
    clamp3(p->base_color, c); sp_s8_from_rgb(c, l->base_color);
    clamp3(p->transmission_color, c); sp_s8_from_rgb(c, l->transmission_color);
    clamp3(p->subsurface_color, c); sp_s8_from_rgb(c, l->subsurface_color);
    clamp3(p->coat_color, c); sp_s8_from_rgb(c, l->coat_color);
    lbs_prepare(l);
    s->medium_thin = p->thin_walled;
}

void spec_surface_set(SpecSurface *s, int slot, const SpVar *v) {
    s->var[slot] = *v;
    s->use_var[slot] = v->kind == SPV_CURVE;
    if (v->kind == SPV_S8) {
        float *dst = slot == SPEC_BASE ? s->lp.base_color : slot == SPEC_TRANSMISSION ? s->lp.transmission_color
                   : slot == SPEC_SUBSURFACE ? s->lp.subsurface_color : s->lp.coat_color;
        memcpy(dst, v->s8, sizeof v->s8);
    }
    s->any_var = s->use_var[0] || s->use_var[1] || s->use_var[2] || s->use_var[3];
}

float spec_colour(const SpecSurface *s, int slot, float nm) {
    if (!(nm >= SP_LAMBDA_MIN && nm <= SP_LAMBDA_MAX)) return 0.0f;
    if (s->use_var[slot]) return spv_eval(&s->var[slot], nm, 0.0f, 1.0f);
    const float *c = slot == SPEC_BASE ? s->lp.base_color : slot == SPEC_TRANSMISSION ? s->lp.transmission_color
                   : slot == SPEC_SUBSURFACE ? s->lp.subsurface_color : s->lp.coat_color;
    return sp_s8_eval(c, nm, 0.0f, 1.0f);
}

static void lane_params(const SpecSurface *s, const float nm[3], LbParams *q) {
    lbs_lane_params(&s->lp, nm, q);
    if (!s->any_var) return;
    int disp = lbs_dispersive(&s->lp);
    for (int slot = 0; slot < 4; ++slot) {
        if (!s->use_var[slot]) continue;
        float *dst = slot == SPEC_BASE ? q->base_color : slot == SPEC_TRANSMISSION ? q->transmission_color
                   : slot == SPEC_SUBSURFACE ? q->subsurface_color : q->coat_color;
        for (int i = 0; i < 3; ++i) dst[i] = spec_colour(s, slot, disp ? nm[0] : nm[i]);
    }
}

float spec_eval(const SpecSurface *s, v3 Ns, v3 wo, v3 wi, const float nm[3], float f[3]) {
    v3 N = v3_normalize(Ns), t, b;
    onb(N, &t, &b);
    f[0] = f[1] = f[2] = 0.0f;
    float cl = fabsf(v3_dot(wi, N));
    if (!(cl > 0.0f)) return 0.0f;
    LbParams q;
    LbState st;
    lane_params(s, nm, &q);
    if (!lb_prepare(&q, lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)), &st)) return 0.0f;
    LbV l = lb_v(v3_dot(wi, t), v3_dot(wi, b), v3_dot(wi, N));
    if (st.inside) l.z = -l.z;
    float val[3] = {0, 0, 0};
    float pdf = lb_eval_local(&st, l, val, 0);
    if (s->lp.fluor_yield > 0.0f) /* the absorbed part is re-emitted by the wavelength-changing term */
        for (int i = 0; i < 3; ++i)
            val[i] -= lbs_absorb(&s->lp, nm[lbs_dispersive(&s->lp) ? 0 : i]) * lbs_diffuse_cos(&st, l, i);
    for (int i = 0; i < 3; ++i) f[i] = val[i] / cl;
    return pdf;
}

int spec_sample(const SpecSurface *s, v3 Ns, v3 wo, pcg32 *rng, const float nm[3], SpecSample *out) {
    v3 N = v3_normalize(Ns), t, b;
    onb(N, &t, &b);
    LbParams q;
    lane_params(s, nm, &q);
    float r0 = pcg32_f(rng), r1 = pcg32_f(rng), r2 = pcg32_f(rng), r3 = pcg32_f(rng);
    uint32_t seed = q.compensate ? (uint32_t)(pcg32_f(rng) * 16777216.0f) : 0u;
    LbSample ls;
    if (!lb_sample(&q, lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)), r0, r1, r2, r3, seed, &ls)) return 0;
    out->wi = v3_normalize(to_world(v3_make(ls.wi.x, ls.wi.y, ls.wi.z), t, b, N));
    for (int i = 0; i < 3; ++i) out->weight[i] = ls.weight[i];
    if (s->lp.fluor_yield > 0.0f && !ls.delta && !ls.transmitted && ls.pdf > 0.0f) {
        LbState st;
        lb_prepare(&q, lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)), &st);
        LbV wl = ls.wi;
        if (st.inside) wl.z = -wl.z;
        for (int i = 0; i < 3; ++i)
            out->weight[i] -= lbs_absorb(&s->lp, nm[lbs_dispersive(&s->lp) ? 0 : i]) * lbs_diffuse_cos(&st, wl, i) / ls.pdf;
    }
    out->pdf = ls.pdf;
    out->delta = ls.delta;
    out->transmitted = ls.transmitted;
    out->crossed = ls.transmitted && !s->lp.thin_walled;
    return 1;
}
