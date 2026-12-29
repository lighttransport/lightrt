/* EXT-006 experimental wrapper, C and CUDA (GLSL: vk/shaders/lightbsdf_wave.glsl). Unit directions, nm, randoms in [0,1).
 * Unsupported materials retain EXT-004. Call both functions with the same controls. */
#pragma once
#include "lightbsdf_spectral.h"
#include "wave_lobes.h"
#include <string.h>

typedef struct {
    float wave_weight, height_rms_nm, correlation_length_nm;
    float coat_wave_weight, coat_height_rms_nm, coat_correlation_length_nm;
    float all_orders;   /* 0: first-order lobe (default); else the mix of wave_lobes.h */
    /* brushed: the length along local y, the first length being along x; 0 = the same */
    float correlation_length_v_nm, coat_correlation_length_v_nm;
    /* metal with all_orders: a second, finer and independent height field on the first; 0 = none */
    float fine_height_rms_nm, fine_correlation_length_nm;
} LbsWave;

SP_FN float lbs_wave_mix(const LbsParams *p, LbsWave w, LbV v) {
    if (v.z <= 0 || p->transmission_weight > 0 || p->fluor_yield > 0) return 0;
    int c = p->base_metalness == 0 && p->coat_weight > 0;
    if (c ? (p->base_metalness != 0 || p->coat_weight <= 0)
          : (p->base_metalness != 1 || p->coat_weight > 0)) return 0;
    float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
    float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm;
    if (!(h >= 0 && h <= 1e6f && l > 0 && l <= 1e6f)) return 0;
    l = c ? w.coat_correlation_length_v_nm : w.correlation_length_v_nm;
    if (!(l >= 0 && l <= 1e6f)) return 0;
    return lb_clamp01(c ? w.coat_wave_weight : w.wave_weight);
}

SP_FN float lbs_wave_length_v(LbsWave w, int c) {
    float l = c ? w.coat_correlation_length_v_nm : w.correlation_length_v_nm;
    return l > 0 ? l : c ? w.coat_correlation_length_nm : w.correlation_length_nm;
}

SP_FN int lbs_wave_fine(LbsWave w, int c) {
    return !c && w.all_orders && w.fine_height_rms_nm > 0 && w.fine_height_rms_nm <= 1e6f
        && w.fine_correlation_length_nm > 0 && w.fine_correlation_length_nm <= 1e6f;
}
/* Two independent height fields multiply their characteristic functions, so with phase variances
 * g, gf the scattered part 1 - exp(-g-gf) is exp(-gf) (1 - exp(-g)) of the coarse lobes and
 * 1 - exp(-gf) of the fine ones (narrower coarse lobes than fine ones are not convolved).
 * This is the fine lobes' part of a direction's budget: any value in [0,1] keeps the energy
 * bound. It is the largest that partners up to the fine lobe's width from the mirror need. */
SP_FN float lbs_wave_fine_share(float mu, float k, float kf, float s) {
    float st = sqrtf(lbs_wl_max(0,1-mu*mu)), t = lbs_wl_max(0,st-1/s);
    float z = mu+sqrtf(1-t*t), g = k*z, f = kf*z;
    g *= g; f *= f;
    return g+f > 0 ? expm1f(-f)/expm1f(-g-f) : 0;
}

/* Probability of the wave proposal (mirror, then continuous, half each) for a mix t. A coat
 * leaves half of the samples to the EXT-004 sampler: the diffuse base below it has no wave part. */
SP_FN float lbs_wave_pick(const LbsParams *p, float t) {
    return p->base_metalness == 0 ? 0.5f*t : t;
}

SP_FN float lbs_wave_budget(const LbState *s, float mu, int i) {
    float u = lb_clamp01(s->p.coat_weight)*lb_albedo_upper(s->ac,s->f0c,mu);
    return lb_clamp01(fminf(u,1-lbs_coat_skin_through(s,mu,i)));
}

/* cache: per thread, zero-initialized; the all-order budgets of this vertex.
 * delta != NULL requests discrete mass only (pass the mirror as wi). */
SP_FN float lbs_wave_terms_prepared(const LbsParams *p, LbsWave w, LbV v, LbV wi,
                                   const float *nm, float *out, float *delta, float pdf,
                                   const LbParams *q_in, LbsWaveCache *cache) {
    float t = lbs_wave_mix(p,w,v);
    if (!t || wi.z <= 0) return pdf;
    LbParams q = *q_in;
    LbState s;
    if (!lb_prepare(&q,v,&s)) return 0;
    int c = p->base_metalness == 0 && p->coat_weight > 0;
    float cw = c ? lb_clamp01(q.coat_weight) : 1;
    float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
    float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm, lv = lbs_wave_length_v(w,c);
    LbV a = lb_v(s.v.x+wi.x,s.v.y+wi.y,s.v.z+wi.z);
    LbV halfv = lb_normalize(a);
    float vh = lb_clamp01(lb_dot(s.v,halfv));
    float old = c && vh > 0 ? cw*lb_schlick(s.f0c,vh)*lb_mask(s.ac,s.v,wi.x,wi.y,wi.z)
                           *lb_visible_d(s.ac,s.v,halfv)/(4*vh) : 0;
    float tp = lbs_wave_pick(p,t);
    if (!delta) pdf *= 1-tp;
    for (int i=0;i<3;i++) {
        float n = nm[lbs_dispersive(p)?0:i];
        float k = 2*LB_PI*h/n, r = l/n, rv = lv/n;
        float f = c ? s.f0c : lb_clamp01(q.base_color[i]);
        float b = c ? lbs_wave_budget(&s,s.v.z,i) : 1;
        int fine = lbs_wave_fine(w,c);
        float kf = fine ? 2*LB_PI*w.fine_height_rms_nm/n : 0, ks = fine ? sqrtf(k*k+kf*kf) : k;
        float z = 2*ks*s.v.z;
        float d = fminf(b,cw*lb_schlick(f,s.v.z)*expf(-z*z));
        if (delta) { delta[i]=t*d; continue; }
        float bi = c ? lbs_wave_budget(&s,wi.z,i) : 1;
        z = 2*ks*wi.z;
        float di = fminf(bi,cw*lb_schlick(f,wi.z)*expf(-z*z));
        z = ks*a.z;
        float raw = cw*lb_schlick(f,vh)*(-expm1f(-z*z));
        if (w.all_orders) {
            float share[LBS_WL_N], sum = 0, pl = 0, total = 0;
            float q2 = a.x*a.x+a.y*a.y;
            for (int m=0;m<=fine;m++) {      /* the coarse lobes, then the fine ones */
                float ko = m ? kf : k, sx = m ? w.fine_correlation_length_nm/n : r, sy = m ? sx : rv;
                float wo = 1, wn = 1, part = raw;
                if (fine) {
                    float sf = w.fine_correlation_length_nm/n, x = kf*a.z, y = k*a.z;
                    wo = lbs_wave_fine_share(s.v.z,k,kf,sf);
                    wn = lbs_wave_fine_share(wi.z,k,kf,sf);
                    if (!m) { wo = 1-wo; wn = 1-wn; }
                    part = cw*lb_schlick(f,vh)*(m ? -expm1f(-x*x) : expf(-x*x)*-expm1f(-y*y));
                }
                const LbsWlBudget *o = lbs_wl_cached2(&cache->out,s.v,ko,sx,sy);
                const float *bo = o->beta;
                const float *bn = lbs_wl_cached2(&cache->in,wi,ko,sx,sy)->beta;
                z = ko*a.z;
                lbs_wl_shares(z*z,share);
                total += wo*o->total;
                for (int j=0;j<LBS_WL_N;j++) {
                    if (!(bo[j] > 0)) continue;
                    float pj = (sx == sy ? lbs_wl_density(j,sx,q2) : lbs_wl_density2(j,sx,sy,a.x,a.y))*wi.z;
                    pl += wo*bo[j]*pj;
                    sum += pj*lbs_wl_min(part*share[j],lbs_wl_min((b-d)*(wo*bo[j]),(bi-di)*(wn*bn[j])));
                }
            }
            if (pl > 0) pdf += tp*pl/(6*total);
            out[i] = c ? fmaxf(0,out[i]-old)+(1-t)*old+t*sum : (1-t)*out[i]+t*sum;
            continue;
        }
        float den = 1+(l == lv ? r*r*(a.x*a.x+a.y*a.y) : r*r*a.x*a.x+rv*rv*a.y*a.y);
        float density = r*rv*wi.z/(LB_PI*den*den);
        pdf += tp*density/6;
        float wave = density*fminf(raw,fminf(b-d,bi-di));
        out[i] = c ? fmaxf(0,out[i]-old)+(1-t)*old+t*wave : (1-t)*out[i]+t*wave;
    }
    return pdf;
}

SP_FN float lbs_wave_terms(const LbsParams *p, LbsWave w, LbV v, LbV wi,
                                   const float *nm, float *out, float *delta, LbsWaveCache *cache) {
    LbsParams plain;
    if (p->film_weight > 0 && p->transmission_weight <= 0 &&
        (w.wave_weight > 0 || w.coat_wave_weight > 0)) {
        plain = *p;
        plain.film_weight = 0;
        p = &plain;
    }
    float pdf = delta ? 0 : lbs_eval(p,v,wi,nm,out);
    if (!lbs_wave_mix(p,w,v)) return pdf;
    LbParams q;
    lbs_lane_params(p,nm,&q);
    return lbs_wave_terms_prepared(p,w,v,wi,nm,out,delta,pdf,&q,cache);
}

SP_FN float lbs_wave_eval(const LbsParams *p,LbsWave w,LbV v,LbV wi,
                                  const float *nm,float *out) {
    LbsWaveCache cache;
    memset(&cache,0,sizeof cache);
    return lbs_wave_terms(p,w,v,wi,nm,out,NULL,&cache);
}

/* Incoming direction of the continuous proposal: a spectral lane, then its lobe.
 * Returns 0 below the horizon. v is normalized. */
SP_FN int lbs_wave_draw(const LbsParams *p, LbsWave w, LbV v, float x, float y, float z,
                                const float *nm, LbV *wi, LbsWaveCache *cache) {
    int c = p->base_metalness == 0, lane = (int)(3*z);
    if (lane > 2) lane = 2;
    float n = nm[lbs_dispersive(p) ? 0 : lane];
    float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm, lv = lbs_wave_length_v(w,c), r;
    if (w.all_orders) {
        float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
        const LbsWlBudget *b = lbs_wl_cached2(&cache->out,v,2*LB_PI*h/n,l/n,lv/n);
        float e = (3*z-lane)*b->total;
        if (lbs_wave_fine(w,c)) {
            float kf = 2*LB_PI*w.fine_height_rms_nm/n, sf = w.fine_correlation_length_nm/n;
            float wf = lbs_wave_fine_share(v.z,2*LB_PI*h/n,kf,sf);
            float coarse = (1-wf)*b->total;
            const LbsWlBudget *bf = lbs_wl_cached2(&cache->out,v,kf,sf,sf);
            e = (3*z-lane)*(coarse+wf*bf->total);
            if (e >= coarse && wf > 0) {
                e = (e-coarse)/wf;
                b = bf; l = lv = w.fine_correlation_length_nm;
            } else {
                e /= 1-wf;
                b = lbs_wl_cached2(&cache->out,v,2*LB_PI*h/n,l/n,lv/n);   /* bf may have replaced it */
            }
        }
        const float *beta = b->beta, *disc = b->disc;
        int j = 0, last = -1;
        for (;j<LBS_WL_N;j++) {
            if (!(beta[j] > 0)) continue;
            last = j;
            if (e < beta[j]*disc[j]) break;
            e -= beta[j]*disc[j];
        }
        if (last < 0) return 0;          /* smooth: no continuous part */
        r = lbs_wl_radius(last,l/n,disc[last],x);   /* along x; along y it is l/lv times that */
    } else r = n/l*sqrtf(x/(1-x));
    float wx = -v.x+r*cosf(2*LB_PI*y), wy = -v.y+r*sinf(2*LB_PI*y)*(l/lv);
    float zz = 1-wx*wx-wy*wy;
    if (!(zz>0)) return 0;
    *wi = lb_v(wx,wy,sqrtf(zz));
    return 1;
}

SP_FN int lbs_wave_sample(const LbsParams *p,LbsWave w,LbV v,float u,float x,float y,
                                  float z,uint32_t seed,const float *nm,LbSample *o) {
    LbsParams plain;
    if (p->film_weight > 0 && p->transmission_weight <= 0 &&
        (w.wave_weight > 0 || w.coat_wave_weight > 0)) {
        plain = *p;
        plain.film_weight = 0;
        p = &plain;
    }
    float t = lbs_wave_mix(p,w,v);
    if (!t) return lbs_sample(p,v,u,x,y,z,seed,nm,o);
    t = lbs_wave_pick(p,t);
    LbsWaveCache cache;
    memset(&cache,0,sizeof cache);
    if (u < 1-t) {
        if (!lbs_sample(p,v,u/(1-t),x,y,z,seed,nm,o)) return 0;
        o->pdf = lbs_wave_terms(p,w,v,o->wi,nm,o->weight,NULL,&cache);
        if (!(o->pdf > 0)) return 0;
        for (int i=0;i<3;i++) o->weight[i] /= o->pdf;
    } else {
        u = (u-(1-t))/(t > 0 ? t : 1);
        v = lb_normalize(v);
        o->transmitted = 0;
        o->wi = lb_v(-v.x,-v.y,v.z);
        if (u < .5f) {
            o->delta = 1;
            o->pdf = t*.5f;
            lbs_wave_terms(p,w,v,o->wi,nm,NULL,o->weight,&cache);
            for (int i=0;i<3;i++) o->weight[i] /= o->pdf;
            return 1;
        }
        o->delta = 0;
        if (!lbs_wave_draw(p,w,v,x,y,z,nm,&o->wi,&cache)) return 0;
    }
    o->pdf = lbs_wave_terms(p,w,v,o->wi,nm,o->weight,NULL,&cache);
    if (!(o->pdf>0)) return 0;
    for (int i=0;i<3;i++) o->weight[i] /= o->pdf;
    return 1;
}
