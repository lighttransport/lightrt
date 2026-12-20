/* EXT-006 experimental CPU wrapper. Unit directions, nm, randoms in [0,1).
 * Unsupported materials retain EXT-004. Call both functions with the same controls. */
#pragma once
#include "lightbsdf_spectral.h"

typedef struct {
    float wave_weight, height_rms_nm, correlation_length_nm;
    float coat_wave_weight, coat_height_rms_nm, coat_correlation_length_nm;
} LbsWave;

static inline float lbs_wave_mix(const LbsParams *p, LbsWave w, LbV v) {
    if (v.z <= 0 || p->transmission_weight > 0 || p->fluor_yield > 0) return 0;
    int c = p->base_metalness == 0 && p->coat_weight > 0;
    if (c ? (p->base_metalness != 0 || p->coat_weight <= 0)
          : (p->base_metalness != 1 || p->coat_weight > 0)) return 0;
    float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
    float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm;
    if (!(h >= 0 && h <= 1e6f && l > 0 && l <= 1e6f)) return 0;
    return lb_clamp01(c ? w.coat_wave_weight : w.wave_weight);
}

static inline float lbs_wave_budget(const LbState *s, float mu, int i) {
    float u = lb_clamp01(s->p.coat_weight)*lb_albedo_upper(s->ac,s->f0c,mu);
    return lb_clamp01(fminf(u,1-lbs_coat_skin_through(s,mu,i)));
}

/* delta != NULL requests discrete mass only (pass the mirror as wi). */
static inline float lbs_wave_terms_prepared(const LbsParams *p, LbsWave w, LbV v, LbV wi,
                                   const float *nm, float *out, float *delta, float pdf,
                                   const LbParams *q_in) {
    float t = lbs_wave_mix(p,w,v);
    if (!t || wi.z <= 0) return pdf;
    LbParams q = *q_in;
    LbState s;
    if (!lb_prepare(&q,v,&s)) return 0;
    int c = p->base_metalness == 0 && p->coat_weight > 0;
    float cw = c ? lb_clamp01(q.coat_weight) : 1;
    float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
    float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm;
    LbV a = lb_v(s.v.x+wi.x,s.v.y+wi.y,s.v.z+wi.z);
    LbV halfv = lb_normalize(a);
    float vh = lb_clamp01(lb_dot(s.v,halfv));
    float old = c && vh > 0 ? cw*lb_schlick(s.f0c,vh)*lb_mask(s.ac,s.v,wi.x,wi.y,wi.z)
                           *lb_visible_d(s.ac,s.v,halfv)/(4*vh) : 0;
    if (!delta) pdf *= 1-t;
    for (int i=0;i<3;i++) {
        float n = nm[lbs_dispersive(p)?0:i];
        float k = 2*LB_PI*h/n, r = l/n;
        float f = c ? s.f0c : lb_clamp01(q.base_color[i]);
        float b = c ? lbs_wave_budget(&s,s.v.z,i) : 1;
        float z = 2*k*s.v.z;
        float d = fminf(b,cw*lb_schlick(f,s.v.z)*expf(-z*z));
        if (delta) { delta[i]=t*d; continue; }
        float bi = c ? lbs_wave_budget(&s,wi.z,i) : 1;
        z = 2*k*wi.z;
        float di = fminf(bi,cw*lb_schlick(f,wi.z)*expf(-z*z));
        z = k*a.z;
        float raw = cw*lb_schlick(f,vh)*(-expm1f(-z*z));
        float den = 1+r*r*(a.x*a.x+a.y*a.y);
        float density = r*r*wi.z/(LB_PI*den*den);
        pdf += t*density/6;
        float wave = density*fminf(raw,fminf(b-d,bi-di));
        out[i] = c ? fmaxf(0,out[i]-old)+(1-t)*old+t*wave : (1-t)*out[i]+t*wave;
    }
    return pdf;
}

static inline float lbs_wave_terms(const LbsParams *p, LbsWave w, LbV v, LbV wi,
                                   const float *nm, float *out, float *delta) {
    float pdf = delta ? 0 : lbs_eval(p,v,wi,nm,out);
    if (!lbs_wave_mix(p,w,v)) return pdf;
    LbParams q;
    lbs_lane_params(p,nm,&q);
    return lbs_wave_terms_prepared(p,w,v,wi,nm,out,delta,pdf,&q);
}

static inline float lbs_wave_eval(const LbsParams *p,LbsWave w,LbV v,LbV wi,
                                  const float *nm,float *out) {
    return lbs_wave_terms(p,w,v,wi,nm,out,NULL);
}

static inline int lbs_wave_sample(const LbsParams *p,LbsWave w,LbV v,float u,float x,float y,
                                  float z,uint32_t seed,const float *nm,LbSample *o) {
    float t = lbs_wave_mix(p,w,v);
    if (!t) return lbs_sample(p,v,u,x,y,z,seed,nm,o);
    if (u < 1-t) {
        if (!lbs_sample(p,v,u/(1-t),x,y,z,seed,nm,o)) return 0;
        o->pdf = lbs_wave_eval(p,w,v,o->wi,nm,o->weight);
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
            lbs_wave_terms(p,w,v,o->wi,nm,NULL,o->weight);
            for (int i=0;i<3;i++) o->weight[i] /= o->pdf;
            return 1;
        }
        o->delta = 0;
        float l = p->base_metalness == 0 ? w.coat_correlation_length_nm : w.correlation_length_nm;
        float r = nm[lbs_dispersive(p)?0:(int)(3*z)]/l*sqrtf(x/(1-x));
        o->wi.x += r*cosf(2*LB_PI*y);
        o->wi.y += r*sinf(2*LB_PI*y);
        float zz = 1-o->wi.x*o->wi.x-o->wi.y*o->wi.y;
        if (!(zz>0)) return 0;
        o->wi.z = sqrtf(zz);
    }
    o->pdf = lbs_wave_eval(p,w,v,o->wi,nm,o->weight);
    if (!(o->pdf>0)) return 0;
    for (int i=0;i<3;i++) o->weight[i] /= o->pdf;
    return 1;
}
