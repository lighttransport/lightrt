/*
 * lightbsdf_spectral_var.h - the spectral LightBSDF with adaptive colours (EXT-004), device-safe:
 * the same source runs on the CPU path tracer (bsdf_spec.c) and in CUDA / HIP kernels.
 * Local-frame entry points (wo, wi in the outward-normal frame); the host wrappers add the frame.
 */
#ifndef MTLXRENDER_LIGHTBSDF_SPECTRAL_VAR_H_
#define MTLXRENDER_LIGHTBSDF_SPECTRAL_VAR_H_

#include "lightbsdf_spectral.h"
#include "spectrum_var.h"

enum { SPEC_BASE = 0, SPEC_TRANSMISSION = 1, SPEC_SUBSURFACE = 2, SPEC_COAT = 3 };

typedef struct SpecSurface {
    LbsParams lp;          /* scalars; the cosine-8 colours when use_var[k] == 0 */
    SpVar var[4];          /* curve colours, used when use_var[k] != 0 */
    int use_var[4];
    int any_var;
    int medium_thin;       /* thin-walled: no interior medium */
    float wave[12];        /* EXT-006 controls: LbsWave, with the brush rotation in turns before its last two */
    float du[3];           /* the hit's dP/du, for a brushed surface */
} SpecSurface;

SP_FN float spec_colour(const SpecSurface *s, int slot, float nm) {
    if (!(nm >= SP_LAMBDA_MIN && nm <= SP_LAMBDA_MAX)) return 0.0f;
    if (s->use_var[slot]) return spv_eval(&s->var[slot], nm, 0.0f, 1.0f);
    const float *c = slot == SPEC_BASE ? s->lp.base_color : slot == SPEC_TRANSMISSION ? s->lp.transmission_color
                   : slot == SPEC_SUBSURFACE ? s->lp.subsurface_color : s->lp.coat_color;
    return sp_s8_eval(c, nm, 0.0f, 1.0f);
}

SP_FN void spec_lane_params(const SpecSurface *s, const float nm[3], LbParams *q) {
    lbs_lane_params(&s->lp, nm, q);
    if (s->wave[0] > 0 || s->wave[3] > 0)
        for (int i = 0; i < 3; ++i) q->film_nm[i] = 0;
    if (!s->any_var) return;
    int disp = lbs_dispersive(&s->lp);
    for (int slot = 0; slot < 4; ++slot) {
        if (!s->use_var[slot]) continue;
        float *dst = slot == SPEC_BASE ? q->base_color : slot == SPEC_TRANSMISSION ? q->transmission_color
                   : slot == SPEC_SUBSURFACE ? q->subsurface_color : q->coat_color;
        for (int i = 0; i < 3; ++i) dst[i] = spec_colour(s, slot, disp ? nm[0] : nm[i]);
    }
}

/* value * |cos| per lane (out) and the sampling density; fluorescence subtracts the absorbed part. */
SP_FN float spec_eval_local(const SpecSurface *s, LbV wo, LbV wi, const float nm[3], float out[3]) {
    LbParams q;
    LbState st;
    spec_lane_params(s, nm, &q);
    out[0] = out[1] = out[2] = 0.0f;
    if (!lb_prepare(&q, wo, &st)) return 0.0f;
    if (st.inside) wi.z = -wi.z;
    float pdf = lb_eval_terms_mode(&st, wi, out, 0, 1, 1);
    if (s->lp.fluor_yield > 0.0f || s->lp.skin.weight > 0.0f)
        for (int i = 0; i < 3; ++i) out[i] -= lbs_lobe_sub(&s->lp, !s->use_var[SPEC_SUBSURFACE], &st, wi, nm, i);
    return pdf;
}

SP_FN int spec_sample_local(const SpecSurface *s, LbV wo, float r0, float r1, float r2, float r3,
                            uint32_t seed, const float nm[3], LbSample *out) {
    LbParams q;
    spec_lane_params(s, nm, &q);
    if (!lb_sample_mode(&q, 1, wo, r0, r1, r2, r3, seed, out)) return 0;
    if ((s->lp.fluor_yield > 0.0f || s->lp.skin.weight > 0.0f) && !out->delta && !out->transmitted && out->pdf > 0.0f) {
        LbState st;
        lb_prepare(&q, wo, &st);
        LbV wl = out->wi;
        if (st.inside) wl.z = -wl.z;
        for (int i = 0; i < 3; ++i)
            out->weight[i] -= lbs_lobe_sub(&s->lp, !s->use_var[SPEC_SUBSURFACE], &st, wl, nm, i) / out->pdf;
    }
    return 1;
}

/* Absorbed incident energy Phi = sum_l yield a(l) diffuse*cos(l) L(l) on a 5 nm grid, for a light
 * given as a table of 400 one-nm cells (light[cell] radiance), wavelength-changing term:
 * lane i then emits lbs_fluor_emission(nm_i) * Phi. */
SP_FN float spec_fluor_phi(const LbsParams *p, LbV wo, LbV wi, const float *light) {
    double phi = 0.0;
    for (int j = 0; j < 80; ++j) {
        float nm = SP_LAMBDA_MIN + 5.0f * (float)j + 2.5f, n3[3] = {nm, nm, nm};
        LbParams q;
        LbState st;
        lbs_lane_params(p, n3, &q);
        if (!lb_prepare(&q, wo, &st)) continue;
        LbV l = wi;
        if (st.inside) l.z = -l.z;
        phi += 5.0 * (double)(p->fluor_yield * lbs_absorb(p, nm) * lbs_lobe_cos(p, 1, &st, l, nm, 0)) * light[(int)(nm - SP_LAMBDA_MIN)];
    }
    return (float)phi;
}

#endif
