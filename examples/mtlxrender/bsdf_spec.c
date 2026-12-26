#include "bsdf_spec.h"
#include "dispersion.h"

#include <string.h>

#include "bsdf.h"
#include "lightbsdf_wave.h"

/* One vertex evaluates the same directions many times (light samples, the skin
 * split, the bounce). Entries are pure functions of their key, so nothing has
 * to be cleared between surfaces. */
#ifdef _MSC_VER
static __declspec(thread) LbsWaveCache wave_cache;
#else
static _Thread_local LbsWaveCache wave_cache;
#endif

static LbsWave spec_wave(const SpecSurface *s) {
    LbsWave w = {s->wave[0], s->wave[1], s->wave[2],
                 s->wave[3], s->wave[4], s->wave[5], s->wave[6], s->wave[7], s->wave[8], s->wave[10], s->wave[11]};
    return w;
}

static float spec_wave_eval(const SpecSurface *s, LbV wo, LbV wi,
                            const float nm[3], float out[3]) {
    float pdf = spec_eval_local(s, wo, wi, nm, out);
    if (!lbs_wave_mix(&s->lp, spec_wave(s), wo)) return pdf;
    LbParams q;
    spec_lane_params(s, nm, &q);
    return lbs_wave_terms_prepared(&s->lp, spec_wave(s), wo, wi, nm, out, NULL, pdf, &q, &wave_cache);
}

static int spec_wave_sample(const SpecSurface *s, LbV wo, float u, float x, float y,
                            float z, uint32_t seed, const float nm[3], LbSample *o) {
    LbsWave w = spec_wave(s);
    float t = lbs_wave_mix(&s->lp, w, wo);
    if (!t) return spec_sample_local(s, wo, u, x, y, z, seed, nm, o);
    t = lbs_wave_pick(&s->lp, t);
    if (u < 1-t) {
        if (!spec_sample_local(s, wo, u/(1-t), x, y, z, seed, nm, o)) return 0;
        float pdf = spec_wave_eval(s, wo, o->wi, nm, o->weight);
        if (!(pdf > 0)) return 0;
        o->pdf = pdf;
        for (int i=0; i<3; i++) o->weight[i] /= pdf;
    } else {
        u = (u-(1-t))/(t > 0 ? t : 1);
        wo = lb_normalize(wo);
        o->transmitted = 0;
        o->wi = lb_v(-wo.x,-wo.y,wo.z);
        if (u < .5f) {
            LbParams q;
            spec_lane_params(s, nm, &q);
            o->delta = 1;
            o->pdf = t*.5f;
            lbs_wave_terms_prepared(&s->lp, w, wo, o->wi, nm, NULL, o->weight, 0, &q, &wave_cache);
            for (int i=0; i<3; i++) o->weight[i] /= o->pdf;
            return 1;
        }
        o->delta = 0;
        if (!lbs_wave_draw(&s->lp,w,wo,x,y,z,nm,&o->wi,&wave_cache)) return 0;
    }
    o->pdf = spec_wave_eval(s, wo, o->wi, nm, o->weight);
    if (!(o->pdf>0)) return 0;
    for (int i=0; i<3; i++) o->weight[i] /= o->pdf;
    return 1;
}

static void clamp3(const v3 c, float out[3]) {
    out[0] = clampf(c.x, 0.0f, 1.0f); out[1] = clampf(c.y, 0.0f, 1.0f); out[2] = clampf(c.z, 0.0f, 1.0f);
}

/* Local frame: x along the brush of a brushed surface, else any tangent. */
static void spec_frame(const SpecSurface *s, v3 N, v3 *t, v3 *b) {
    onb(N, t, b);
    if (!(s->wave[7] > 0.0f || s->wave[8] > 0.0f)) return;
    v3 du = v3_make(s->du[0], s->du[1], s->du[2]), u = v3_sub(du, v3_scale(N, v3_dot(du, N)));
    if (!(v3_len(u) > 1e-6f * v3_len(du))) return;
    u = v3_normalize(u);
    float a = 2.0f * LB_PI * s->wave[9];
    *t = v3_add(v3_scale(u, cosf(a)), v3_scale(v3_cross(N, u), sinf(a)));
    *b = v3_cross(N, *t);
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
    if (p->transmission > 0.0f) { /* a film is modelled on glass only */
        l->film_weight = p->thin_film_weight; l->film_ior = p->thin_film_ior;
        l->film_thickness = p->thin_film_thickness;
    }
    l->compensate = bsdf_energy_mode() >= 1;
    float c[3];
    clamp3(p->base_color, c); sp_s8_from_rgb(c, l->base_color);
    clamp3(p->transmission_color, c); sp_s8_from_rgb(c, l->transmission_color);
    clamp3(p->subsurface_color, c); sp_s8_from_rgb(c, l->subsurface_color);
    clamp3(p->coat_color, c); sp_s8_from_rgb(c, l->coat_color);
    if (l->transmission_weight != 0.0f && p->abbe > 0.0f)
        lb_sellmeier_from_abbe(lb_ior(l->specular_ior), p->abbe, l->specular_b, l->specular_c);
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

float spec_eval(const SpecSurface *s, v3 Ns, v3 wo, v3 wi, const float nm[3], float f[3]) {
    v3 N = v3_normalize(Ns), t, b;
    spec_frame(s, N, &t, &b);
    f[0] = f[1] = f[2] = 0.0f;
    float cl = fabsf(v3_dot(wi, N));
    if (!(cl > 0.0f)) return 0.0f;
    float val[3];
    float pdf = spec_wave_eval(s, lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)),
                                lb_v(v3_dot(wi, t), v3_dot(wi, b), v3_dot(wi, N)), nm, val);
    for (int i = 0; i < 3; ++i) f[i] = val[i] / cl;
    return pdf;
}

int spec_sample(const SpecSurface *s, v3 Ns, v3 wo, pcg32 *rng, const float nm[3], SpecSample *out) {
    v3 N = v3_normalize(Ns), t, b;
    spec_frame(s, N, &t, &b);
    float r0 = pcg32_f(rng), r1 = pcg32_f(rng), r2 = pcg32_f(rng), r3 = pcg32_f(rng);
    uint32_t seed = s->lp.compensate ? (uint32_t)(pcg32_f(rng) * 16777216.0f) : 0u;
    LbSample ls;
    if (!spec_wave_sample(s, lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)), r0, r1, r2, r3, seed, nm, &ls)) return 0;
    out->wi = v3_normalize(to_world(v3_make(ls.wi.x, ls.wi.y, ls.wi.z), t, b, N));
    for (int i = 0; i < 3; ++i) out->weight[i] = ls.weight[i];
    out->pdf = ls.pdf;
    out->delta = ls.delta;
    out->transmitted = ls.transmitted;
    out->crossed = ls.transmitted && !s->lp.thin_walled;
    return 1;
}
