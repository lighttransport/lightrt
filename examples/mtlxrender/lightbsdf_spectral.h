/*
 * LightBSDF spectral (EXT-004): the lobes and layering of lightbsdf.h evaluated per wavelength.
 * Design: doc/design/lightbsdf-spectral.md in the conformance repository.
 *
 * lightbsdf.h treats its three colour channels independently: every channel value depends
 * only on its own colour, and only the lobe-selection probabilities average the channels. So a
 * hero set of three wavelengths is evaluated by loading one wavelength per channel, and the
 * shared code uses reciprocal reflection weights. A dispersive index (Sellmeier) changes F0, Fresnel and the
 * refraction direction, which are shared by the channels; then the call carries one
 * wavelength (nm[0]) in all three channels.
 *
 * Fluorescence acts on the diffuse and subsurface cosine lobes only:
 *   out(l) = rho(l) (1 - a(l)) L(l) + yield E(l) integral a rho L
 * lbs_eval and lbs_sample return the first term; lbs_fluor_kernel and lbs_fluor_pick give the
 * second, which changes wavelength.
 */
#ifndef MTLXRENDER_LIGHTBSDF_SPECTRAL_H_
#define MTLXRENDER_LIGHTBSDF_SPECTRAL_H_

#include "lightbsdf.h"
#include "spectral.h"
#include "skin.h"

typedef struct {
    float base_weight, base_color[8], base_metalness;
    float specular_weight, specular_roughness, specular_ior;
    float specular_b[3], specular_c[3]; /* Sellmeier; all B zero = use specular_ior */
    float transmission_weight, transmission_color[8], transmission_depth;
    float subsurface_weight, subsurface_color[8];
    float coat_weight, coat_color[8], coat_roughness, coat_ior;
    float coat_b[3], coat_c[3];
    int thin_walled;
    int compensate;
    float fluor_yield;                  /* 0 = off */
    float fluor_excitation[8];          /* absorbed fraction a(l), decoded to [0,1] */
    float fluor_emission[8];            /* shape E(l), decoded to >= 0 */
    LbsSkin skin;                       /* skin.weight = 0: off */
    float fluor_norm;                   /* 1 / sum of E over the 400 one-nm cells; lbs_prepare */
    float film_weight, film_ior, film_thickness; /* thin film on the base, nm; 0 = off */
} LbsParams;

/* Call after filling the parameters and before any other lbs_ function. */
SP_FN void lbs_prepare(LbsParams *p) {
    float sum = 0.0f;
    for (int i = 0; i < 400; ++i) sum += sp_s8_eval(p->fluor_emission, SP_LAMBDA_MIN + (float)i + 0.5f, 0.0f, 1e30f);
    p->fluor_norm = sum > 0.0f ? 1.0f / sum : 0.0f;
}

/* One wavelength per path: an index or a film on glass that varies with it. */
SP_FN int lbs_dispersive(const LbsParams *p) {
    return sp_sellmeier_on(p->specular_b) || sp_sellmeier_on(p->coat_b) ||
           (p->film_weight > 0.0f && p->film_thickness > 0.0f && p->transmission_weight > 0.0f);
}
/* Wavelengths carried by one call: 3 for a non-dispersive material, else 1 (nm[0]). */
SP_FN int lbs_lanes(const LbsParams *p) { return lbs_dispersive(p) ? 1 : SP_NWL; }

SP_FN float lbs_index(float scalar, const float b[3], const float c[3], float nm) {
    return sp_sellmeier_on(b) ? sp_sellmeier(b, c, nm) : scalar;
}

/* The RGB parameter block for the wavelengths nm[]: channel i holds nm[i], or nm[0] when
 * dispersive. */
SP_FN void lbs_lane_params(const LbsParams *p, const float nm[SP_NWL], LbParams *q) {
    int disp = lbs_dispersive(p);
    q->base_weight = p->base_weight; q->base_metalness = p->base_metalness;
    q->specular_weight = p->specular_weight; q->specular_roughness = p->specular_roughness;
    q->specular_ior = lbs_index(p->specular_ior, p->specular_b, p->specular_c, nm[0]);
    q->transmission_weight = p->transmission_weight; q->transmission_depth = p->transmission_depth;
    q->subsurface_weight = p->subsurface_weight;
    q->coat_weight = p->coat_weight; q->coat_roughness = p->coat_roughness;
    q->coat_ior = lbs_index(p->coat_ior, p->coat_b, p->coat_c, nm[0]);
    q->thin_walled = p->thin_walled; q->compensate = p->compensate;
    LbStack empty = {{0},{0}};
    q->film.layers = q->coat_layers = empty;
    q->film.outside = q->film.inside = 0;
    q->film.rev = 0;
    q->film.weight = p->film_weight; q->film.ior = p->film_ior;
    q->film.thickness = p->film_thickness; q->film.nm = nm[0];
    for (int i = 0; i < 3; ++i) q->metal_n[i] = q->metal_k[i] = 0.0f;
    /* the skin model has its own highlight budget, which knows no film */
    for (int i = 0; i < 3; ++i) q->film_nm[i] = p->skin.weight > 0.0f ? 0.0f : nm[disp ? 0 : i];
    float x[3], T[3][8], v[4];
    int inband[3];
    for (int i = 0; i < 3; ++i) {
        float l = disp ? nm[0] : nm[i];
        inband[i] = l >= SP_LAMBDA_MIN && l <= SP_LAMBDA_MAX;
        x[i] = inband[i] ? sp_s8_x(l) : 1.0f;
    }
    sp_s8_basis3(x, T); /* one cosine and one recurrence per lane, shared by the four colours */
    for (int i = 0; i < 3; ++i) {
        if (!inband[i]) { /* outside the interval: no light */
            q->base_color[i] = q->transmission_color[i] = q->subsurface_color[i] = q->coat_color[i] = 0.0f;
            continue;
        }
        sp_s8_dot4(p->base_color, p->transmission_color, p->subsurface_color, p->coat_color,
                   T[i], 0.0f, 1.0f, v);
        q->base_color[i] = v[0]; q->transmission_color[i] = v[1];
        q->subsurface_color[i] = v[2]; q->coat_color[i] = v[3];
        if (p->skin.weight > 0.0f) {
            float w = lbs_skin_c01(p->skin.weight);
            q->subsurface_color[i] = (1.0f - w) * v[2] + w * lbs_skin_albedo(&p->skin, disp ? nm[0] : nm[i]);
        }
    }
    q->outer_ior = 0.0f;
}

SP_FN float lbs_absorb(const LbsParams *p, float nm) {
    return p->fluor_yield > 0.0f ? sp_s8_eval(p->fluor_excitation, nm, 0.0f, 1.0f) : 0.0f;
}
/* Diffuse and subsurface cosine lobe, value * cos, channel i; wi in the view's side frame. */
SP_FN float lbs_diffuse_cos(const LbState *s, LbV wi, int i) {
    if (!(wi.z > 0.0f)) return 0.0f;
    LbWeights w = lb_weights(&s->p, wi.z);
    return fminf(s->w.coat_through[i] * s->w.diffuse[i], w.coat_through[i] * w.diffuse[i]) * (wi.z / LB_PI);
}

/* Strip certificates bound Schlick black by 1/(1+4 alpha) for any alpha in [1/64, 1]. White is
 * bounded by one. For alpha < 5/64 the certified extension covers mu in [1/16384, 11/128] and
 * takes the larger of the previous guard pass and the direct strip pass; larger alpha fades the
 * extra pass out over the original overlap [1/16384, 1/32]. pass is the layer's own unweighted
 * pass (1 - its albedo bound), returned unchanged outside the certified strip. */
SP_FN float lbs_strip_pass(float a, float f0, float mu, float pass) {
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

/* Interface F0 of the skin surface. Without a coat it is the air/skin Fresnel F0;
 * under a coat the skin surface sees the coat index, blended by the coat weight.
 * Inside [0, 1], so the strip certificates apply with the same alpha. */
SP_FN float lbs_skin_f0(const LbParams *p) {
    float sw = lb_clamp01(p->specular_weight);
    float ns = lb_ior(p->specular_ior);
    float f0 = lb_f0(ns);
    float cw = lb_clamp01(p->coat_weight);
    if (cw > 0.0f) {
        float nc = lb_ior(p->coat_ior);
        float r = (nc - ns) / (nc + ns);
        f0 = (1.0f - cw) * f0 + cw * (r * r);
    }
    return sw * f0;
}

/* The skin interface pass at mu: 1 minus the GGX reflection upper bound at the
 * interface F0, then the certified grazing pass. */
SP_FN float lbs_skin_pass(const LbParams *p, const LbState *s, float mu) {
    float f0 = lbs_skin_f0(p);
    float pass = fmaxf(0.0f, 1.0f - lb_albedo_upper(s->a, f0, mu));
    return lbs_strip_pass(s->a, f0, mu, pass);
}

/* What the coat passes to the skin, tint included: tint * ((1 - w) + w P), with P the coat's own
 * certified strip pass (its alpha and F0). Outside the strip this is exactly coat_through. */
SP_FN float lbs_coat_skin_through(const LbState *s, float mu, int i) {
    float cw = lb_clamp01(s->p.coat_weight);
    float tint = 1.0f - cw * (1.0f - lb_clamp01(s->p.coat_color[i]));
    float u = lb_albedo_upper(s->ac, s->f0c, mu);
    float strip_ext = s->ac < 5.0f/64.0f && mu <= 11.0f/128.0f;
    if (mu < 1.0f/16384.0f || (!strip_ext && mu >= 1.0f/32.0f))   /* as lb_weights' coat_through */
        return tint * fmaxf(0.0f, 1.0f - cw * u);
    return tint * ((1.0f - cw) + cw * lbs_strip_pass(s->ac, s->f0c, mu, fmaxf(0.0f, 1.0f - u)));
}

/* Replace only the skin share of the reciprocally attenuated diffuse term.
 * Target the normal layer transmission times the calibrated angular profile,
 * bounded pointwise by BOTH directions' available diffuse budgets. The
 * signed difference is shared by eval, sample and fluorescence. */
SP_FN float lbs_skin_ang_loss(const LbsParams *p, int skin_on, const LbState *s, LbV wi, float nm, int i) {
    if (!skin_on || !(p->skin.weight > 0.0f) || !(wi.z > 0.0f)) return 0.0f;
    float m = lb_clamp01(s->p.base_metalness), tw = lb_clamp01(s->p.transmission_weight);
    float k = (1.0f - m) * (1.0f - tw) * lb_clamp01(s->p.subsurface_weight) * lbs_skin_c01(p->skin.weight);
    if (!(k > 0.0f)) return 0.0f;
    LbWeights in_w = lb_weights(&s->p, wi.z), normal = lb_weights(&s->p, 1.0f);
    float ti = in_w.spec_through * in_w.coat_through[i];
    float to = s->w.spec_through * s->w.coat_through[i];
    float tau, v;
    lbs_skin_tv(&p->skin, nm, &tau, &v);
    float rho = lbs_skin_albedo_tv(tau, v);
    float g = lbs_skin_profile(tau, v, rho, s->p.specular_roughness, wi.z, s->v.z);
    float old = fminf(k * rho * fminf(ti, to), fminf(s->w.diffuse[i] * s->w.coat_through[i],
                                                      in_w.diffuse[i] * in_w.coat_through[i]));
    ti = lbs_skin_pass(&s->p, s, wi.z) * lbs_coat_skin_through(s, wi.z, i);
    to = lbs_skin_pass(&s->p, s, s->v.z) * lbs_coat_skin_through(s, s->v.z, i);
    float tn = lbs_skin_pass(&s->p, s, 1.0f) * normal.coat_through[i];
    float skin = k * fminf(fminf(ti, to), tn * rho * g);
    return (old - skin) * (wi.z / LB_PI);
}

/* Total subtracted from the cosine lobe of lane i: the skin angular loss, then the fluorescent
 * absorption of what is left; what remains, (1 - a) (cosine lobe - loss), is never negative. */
SP_FN float lbs_lobe_sub(const LbsParams *p, int skin_on, const LbState *s, LbV wi, const float nm[SP_NWL], int i) {
    float l = nm[lbs_dispersive(p) ? 0 : i];
    float loss = lbs_skin_ang_loss(p, skin_on, s, wi, l, i);
    float a = p->fluor_yield > 0.0f ? lbs_absorb(p, l) : 0.0f;
    return loss + a * (lbs_diffuse_cos(s, wi, i) - loss);
}

/* The cosine lobe after the skin angular factor (what fluorescence absorbs from). */
SP_FN float lbs_lobe_cos(const LbsParams *p, int skin_on, const LbState *s, LbV wi, float nm, int i) {
    return lbs_diffuse_cos(s, wi, i) - lbs_skin_ang_loss(p, skin_on, s, wi, nm, i);
}

/* value * |cos| per wavelength into out[3] (first term of the fluorescence formula) and the
 * sampling density. wo, wi in the outward-normal frame. */
SP_FN float lbs_eval(const LbsParams *p, LbV wo, LbV wi, const float nm[SP_NWL], float out[3]) {
    LbParams q;
    LbState s;
    lbs_lane_params(p, nm, &q);
    if (!lb_prepare(&q, wo, &s)) { out[0] = out[1] = out[2] = 0.0f; return 0.0f; }
    if (s.inside) wi.z = -wi.z;
    float pdf = lb_eval_terms_mode(&s, wi, out, 0, 1, 1);
    if (p->fluor_yield > 0.0f || p->skin.weight > 0.0f)
        for (int i = 0; i < 3; ++i) out[i] -= lbs_lobe_sub(p, 1, &s, wi, nm, i);
    return pdf;
}

/* As lb_sample; weight[i] belongs to nm[i] (all equal to nm[0]'s when dispersive). The
 * returned direction and density do not depend on fluorescence. */
SP_FN int lbs_sample(const LbsParams *p, LbV wo, float r0, float r1, float r2, float r3,
                     uint32_t seed, const float nm[SP_NWL], LbSample *out) {
    LbParams q;
    lbs_lane_params(p, nm, &q);
    if (!lb_sample_mode(&q, 1, wo, r0, r1, r2, r3, seed, out)) return 0;
    if ((p->fluor_yield > 0.0f || p->skin.weight > 0.0f) && !out->delta && !out->transmitted && out->pdf > 0.0f) {
        LbState s;
        lb_prepare(&q, wo, &s);
        LbV wl = out->wi;
        if (s.inside) wl.z = -wl.z;
        for (int i = 0; i < 3; ++i) out->weight[i] -= lbs_lobe_sub(p, 1, &s, wl, nm, i) / out->pdf;
    }
    return 1;
}

/* ---- wavelength-changing term ------------------------------------------- */

/* Emission density on the 1 nm cell containing nm; integrates to 1 over 380-780. */
SP_FN float lbs_fluor_emission(const LbsParams *p, float nm) {
    if (!(nm >= SP_LAMBDA_MIN && nm < SP_LAMBDA_MAX)) return 0.0f;
    float c = SP_LAMBDA_MIN + floorf(nm - SP_LAMBDA_MIN) + 0.5f;
    return sp_s8_eval(p->fluor_emission, c, 0.0f, 1e30f) * p->fluor_norm;
}

/* Kernel K(l_out, l_in) per unit incident radiance at l_in: yield E(l_out) a(l_in) times the
 * diffuse lobe value * cos at l_in. Integrates over l_out to yield * a(l_in) * diffuse. */
SP_FN float lbs_fluor_kernel(const LbsParams *p, LbV wo, LbV wi, float nm_in, float nm_out) {
    if (!(p->fluor_yield > 0.0f)) return 0.0f;
    const float n3[SP_NWL] = {nm_in, nm_in, nm_in};
    LbParams q;
    LbState s;
    lbs_lane_params(p, n3, &q);
    if (!lb_prepare(&q, wo, &s)) return 0.0f;
    if (s.inside) wi.z = -wi.z;
    return p->fluor_yield * lbs_fluor_emission(p, nm_out) * lbs_absorb(p, nm_in) *
           lbs_lobe_cos(p, 1, &s, wi, nm_in, 0);
}

/* Emission wavelength with density E: inverse CDF over the 1 nm cells, uniform inside a cell.
 * Returns the density (0 if there is no emission). */
SP_FN float lbs_fluor_pick(const LbsParams *p, float u, float *nm_out) {
    float acc = 0.0f;
    for (int j = 0; j < 400; ++j) {
        float e = lbs_fluor_emission(p, SP_LAMBDA_MIN + (float)j + 0.5f);
        if (u < acc + e || j == 399) {
            if (!(e > 0.0f)) return 0.0f;
            *nm_out = SP_LAMBDA_MIN + (float)j + fminf(0.999999f, (u - acc) / e);
            return e;
        }
        acc += e;
    }
    return 0.0f;
}

#endif /* MTLXRENDER_LIGHTBSDF_SPECTRAL_H_ */
