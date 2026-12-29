/* EXT-006 all-order diffraction lobes (lightbsdf_wave.h, LbsWave.all_orders).
 *
 * The continuous part of the scattering, mass 1 - exp(-g), is a mix of fixed
 * lobes over the tangent offset q from the mirror, x = (s |q| / c)^2, s = L / lambda:
 *     p_j(q) = n s^2 / (pi c^2 (1 + x)^(n+1)),   unit mass on the whole plane.
 * Directions above the horizon are the offsets in the unit disc at distance sin(theta_o)
 * from the mirror, where lobe j has mass M_j (lbs_wl_circle).
 * Each direction spreads its residual budget over the lobes: beta_j >= 0 with
 * sum_j beta_j M_j <= 1 for the exact masses. Lobe j then gets min(raw_j, r_o beta_j(o), r_i beta_j(i)),
 * which is symmetric and integrates to at most r_o whatever the table says; the
 * table only decides the accuracy. Sampling draws offsets with |q| <= R = 1 + sin(theta_o),
 * where lobe j has mass D_j = 1 - (1 + (s R / c)^2)^-n, and drops those below the horizon. Proofs: Lean LightBsdfWaveLobes.
 *
 * A brushed surface has a length per axis, s = (sx, sy) and x = |(sx qx, sy qy)|^2 / c^2: the
 * same lobes over the offsets stretched by s, where the unit disc is an ellipse. M_j then
 * is an upper bound (lbs_wl_visible2), which keeps the energy bound. Proofs: Lean LightBsdfWaveBrushed. */
#pragma once
#include "lightbsdf_spectral.h"
#ifdef __CUDACC__        /* a __constant__ and a host copy of each table */
#define lbs_wl_n lbs_wl_n_d
#define lbs_wl_c lbs_wl_c_d
#define lbs_wl_tab lbs_wl_tab_d
#define lbs_wl_need lbs_wl_need_d
#define LBS_WL_TABLE static __constant__ const
#include "wave_lobes.inc"
#undef lbs_wl_n
#undef lbs_wl_c
#undef lbs_wl_tab
#undef lbs_wl_need
#undef LBS_WL_TABLE
#endif
#include "wave_lobes.inc"
#ifdef __CUDA_ARCH__
#define lbs_wl_n lbs_wl_n_d
#define lbs_wl_c lbs_wl_c_d
#define lbs_wl_tab lbs_wl_tab_d
#define lbs_wl_need lbs_wl_need_d
#endif

/* Ternaries compile to one instruction; fminf and fmaxf are library calls here. */
SP_FN float lbs_wl_min(float a, float b) { return a < b ? a : b; }
SP_FN float lbs_wl_max(float a, float b) { return a > b ? a : b; }

/* Table row below g and the fraction to the next: shares are linear in log g. */
SP_FN int lbs_wl_row(float g, float *f) {
    float x = g > 0 ? (logf(g)-(LBS_WL_LOG_GMIN))/LBS_WL_LOG_STEP : 0;
    x = lbs_wl_min(lbs_wl_max(x,0),LBS_WL_NG-1);
    int i = (int)x;
    if (i > LBS_WL_NG-2) i = LBS_WL_NG-2;
    *f = x-i;
    return i;
}
/* Share j of 1 - exp(-g); each row sums to 1. */
SP_FN float lbs_wl_share(int i, float f, int j) {
    return ((1-f)*lbs_wl_tab[i][j]+f*lbs_wl_tab[i+1][j])*(1.0f/65536);
}
SP_FN void lbs_wl_shares(float g, float w[LBS_WL_N]) {
    float f;
    int i = lbs_wl_row(g,&f);
    for (int j=0;j<LBS_WL_N;j++) w[j] = lbs_wl_share(i,f,j);
}

/* D_j, written without powers: 1 - (1-d)^4 = d (2-d) (1 + (1-d)^2), d = x/(1+x). */
SP_FN float lbs_wl_within(int j, float r) {
    float d = r*r/(1+r*r), y = 1-d;
    return lbs_wl_n[j] > 1 ? d*(2-d)*(1+y*y) : d;
}
SP_FN float lbs_wl_disc(int j, float s, float mu) {
    return lbs_wl_within(j,s*(1+sqrtf(lbs_wl_max(0,1-mu*mu)))/lbs_wl_c[j]);
}

/* M_j, the mass of lobe j above the horizon of the direction with cosine mu. With
 * A = (c/s)^2, S^2 = (A - mu^2)^2 + 4A, x = (A - mu^2)/S, y = (A + mu^2)/S, w = 1 - x^2
 * it is (1 - x)/2 for n = 1 and follows from M_(n+1) = M_n - (A/n) dM_n/dA for n = 4.
 * m is an upper bound on 1 - |projected tangent|^2. Rounding it up moves the
 * disc towards the lobe centre. The final allowance scales down for wide lobes.
 * See EXT-006 LightBsdfWaveMass and check-wave-mass-rounding.py. */
SP_FN float lbs_wl_m(float x, float y, float pad) {
    return lb_clamp01(1 - (x*x + y*y) + pad);
}
SP_FN float lbs_wl_circle(int j, float s, float m) {
    if (!(s >= 0x1p-16f && s <= 4096)) return 1;
    float r = s/lbs_wl_c[j], a = lbs_wl_c[j]/s;
    a *= a;
    float b = a-m, si = 1/sqrtf(b*b+4*a), x = b*si, y = (a+m)*si, w = 4*a*si*si;
    float h = .5f*(x > 0 ? w/(1+x) : 1-x);
    float mass = lbs_wl_n[j] > 1 ? h+w*(.5f*y+.25f*x-w*(.0625f*y+(1-m)*(.375f*x+.125f*y-.15625f*w*y))) : h;
    return lbs_wl_min(1, mass + 0x1p-14f*lbs_wl_min(1,4*r*r));
}

/* Mass of a lobe with c = 1 between two parallel lines at distances a, b >= 0 on either side
 * of its centre. A line's worth of the lobe is a power of 1 + x^2: elementary in x/sqrt(1+x^2). */
SP_FN float lbs_wl_half(int j, float x) {
    float u = x/sqrtf(1+x*x), w = u*u;
    return lbs_wl_n[j] > 1 ? 1.09375f*u*(1+w*(-1+w*(.6f-w*(1/7.0f)))) : .5f*u;
}
/* Enlarge both half widths before evaluating the increasing strip primitive.
 * The offset can exceed one slightly on rounded unit directions. */
SP_FN float lbs_wl_strip(int j, float s, float o) {
    float k = s/lbs_wl_c[j], u = k*(1+0x1p-16f);
    float near_x = u*lbs_wl_max(0,1-o+0x1p-19f), far_x = u*(1+o+0x1p-19f);
    return lbs_wl_half(j,near_x)+lbs_wl_half(j,far_x)+0x1p-14f*lbs_wl_min(1,k);
}
/* Upper bound from the circumscribed circle and three pairs of tangents. */
SP_FN float lbs_wl_visible2(int j, float sx, float sy, LbV v, float st, float se) {
    float s = lbs_wl_max(sx,sy);
    if (!(lbs_wl_min(sx,sy) >= 0x1p-16f && s <= 4096)) return 1;
    float m = lbs_wl_m(sx/s*v.x, sy/s*v.y, 0x1p-18f);
    float mass = lbs_wl_circle(j,s,m);
    mass = lbs_wl_min(mass,lbs_wl_strip(j,sx,fabsf(v.x)));
    mass = lbs_wl_min(mass,lbs_wl_strip(j,sy,fabsf(v.y)));
    return st > 0x1p-20f ? lbs_wl_min(mass,lbs_wl_strip(j,se,st)) : mass;
}

/* Row of the budget table lbs_wl_need below g = 2^-7 ... 2^12, the fraction to the
 * next row, and the factor below the table, where the need is proportional to g.
 * Four rows per octave: the row number is the float's exponent and top two mantissa
 * bits, so this and the interpolation are exact up to rounding on every device. */
SP_FN int lbs_wl_need_row(float g, float *f, float *scale) {
    *scale = g < 0x1p-7f ? g*0x1p7f : 1;
    uint32_t b = lb_f2u(lbs_wl_min(lbs_wl_max(g,0x1p-7f),0x1p12f))-0x3C000000u;
    int i = (int)(b>>21);
    if (i > LBS_WL_NEED-2) i = LBS_WL_NEED-2;
    *f = (float)(int)(b-((uint32_t)i<<21))*0x1p-21f;
    return i;
}
SP_FN float lbs_wl_need_at(int i, float f, float scale, int j) {
    return scale*(lbs_wl_need[i][j]+f*(lbs_wl_need[i+1][j]-lbs_wl_need[i][j]));
}

/* beta_j for the direction with cosine mu; k = 2 pi sigma / lambda. The shares
 * are the largest that lobe j needs for partners up to half its width from the
 * mirror. disc gets D_j; beta M sums to 1 for positive total need in real arithmetic. Returns the sum of beta D: the
 * sampler picks lobe j with probability beta_j D_j over it. */
SP_FN float lbs_wl_budget(LbV v, float k, float s, float beta[LBS_WL_N],
                         float disc[LBS_WL_N]) {
    float mu = v.z, m = lbs_wl_m(v.x,v.y,0x1p-20f);
    float st = sqrtf(lbs_wl_max(0,1-mu*mu)), sum = 0, g = 2*k*mu, f, scale;
    int i = lbs_wl_need_row(g*g,&f,&scale);
    for (int j=0;j<LBS_WL_N;j++) beta[j] = lbs_wl_need_at(i,f,scale,j);
    for (int e=-1;e<=1;e+=2) for (int j=0;j<LBS_WL_N;j++) {
        float t = lbs_wl_min(1,fabsf(st+e*.5f*lbs_wl_c[j]/s));
        g = k*(mu+sqrtf(lbs_wl_max(0,1-t*t)));
        i = lbs_wl_need_row(g*g,&f,&scale);
        beta[j] = lbs_wl_max(beta[j],lbs_wl_need_at(i,f,scale,j));
    }
    for (int j=0;j<LBS_WL_N;j++) sum += beta[j]*lbs_wl_circle(j,s,m);
    f = 0;
    for (int j=0;j<LBS_WL_N;j++) {
        beta[j] = sum > 0 ? beta[j]/sum : 0;
        f += beta[j]*(disc[j] = lbs_wl_disc(j,s,mu));
    }
    return f;
}

/* The same for a brushed surface; v is the unit direction. The need also looks at a
 * quarter of and twice the partner distance: a lobe can be wide next to the disc. */
SP_FN float lbs_wl_budget2(LbV v, float k, float sx, float sy, float beta[LBS_WL_N],
                          float disc[LBS_WL_N]) {
    float mu = v.z, st = sqrtf(v.x*v.x+v.y*v.y), sum = 0, f, scale;
    float ex = st > 0 ? v.x/st : 1, ey = st > 0 ? v.y/st : 0;
    float wx = ex/sx, wy = ey/sy, se = 1/sqrtf(wx*wx+wy*wy);
    wx = sx*(1+fabsf(v.x)); wy = sy*(1+fabsf(v.y));
    float reach = lbs_wl_min(lbs_wl_max(sx,sy)*(1+st),sqrtf(wx*wx+wy*wy));
    for (int j=0;j<LBS_WL_N;j++) {
        float h = .5f*lbs_wl_c[j]/se, b = 0;
        for (int e=0;e<5;e++) {
            float t = e == 0 ? st : e == 1 ? st+h : st-(e == 2 ? .25f : e == 3 ? 1 : 2)*h;
            t = lbs_wl_min(1,lbs_wl_max(0,t));
            float g = k*(mu+(e ? sqrtf(1-t*t) : mu));
            int i = lbs_wl_need_row(g*g,&f,&scale);
            b = lbs_wl_max(b,lbs_wl_need_at(i,f,scale,j));
        }
        beta[j] = b;
        sum += b*lbs_wl_visible2(j,sx,sy,v,st,se);
    }
    f = 0;
    for (int j=0;j<LBS_WL_N;j++) {
        beta[j] = sum > 0 ? beta[j]/sum : 0;
        f += beta[j]*(disc[j] = lbs_wl_within(j,reach/lbs_wl_c[j]));
    }
    return f;
}

/* Budgets of recent directions. Both round and brushed entries depend on the full view and scales, not on the
 * material, so the lanes of a collapsed hero set and repeated evaluations at a
 * path vertex share them. An entry with s = 0 is empty: zero-initialize. */
typedef struct {
    float mu, k, s, vx, vy, sy, total, beta[LBS_WL_N], disc[LBS_WL_N];
} LbsWlBudget;
/* three lanes under two shading normals */
#ifndef LBS_WL_WAYS
#define LBS_WL_WAYS 6
#endif
typedef struct { LbsWlBudget e[LBS_WL_WAYS]; unsigned next; } LbsWlSet;
typedef struct { LbsWlSet out, in; } LbsWaveCache;   /* apart, so light samples keep out */

SP_FN float lbs_wl_density(int j, float s, float q2) {
    float a = s/lbs_wl_c[j], x = 1+a*a*q2, n = lbs_wl_n[j], d = x*x;
    if (n > 1) d = d*d*x;             /* n is 1 or 4 */
    return n*a*a/(3.14159265358979f*d);
}

SP_FN const LbsWlBudget *lbs_wl_cached2(LbsWlSet *c, LbV v, float k, float s, float sy) {
    for (int i=0;i<LBS_WL_WAYS;i++) {
        const LbsWlBudget *b = &c->e[i];
        if (b->mu == v.z && b->k == k && b->s == s && b->sy == sy && b->vx == v.x && b->vy == v.y) return b;
    }
    LbsWlBudget *b = &c->e[c->next];
    c->next = (c->next+1)%LBS_WL_WAYS;
    b->mu = v.z; b->k = k; b->s = s; b->sy = sy; b->vx = v.x; b->vy = v.y;
    b->total = s == sy ? lbs_wl_budget(v,k,s,b->beta,b->disc) : lbs_wl_budget2(v,k,s,sy,b->beta,b->disc);
    return b;
}
SP_FN float lbs_wl_density2(int j, float sx, float sy, float qx, float qy) {
    float a = 1/lbs_wl_c[j], x = sx*a*qx, y = sy*a*qy, n = lbs_wl_n[j], d;
    x = 1+x*x+y*y; d = x*x;
    if (n > 1) d = d*d*x;
    return n*sx*a*(sy*a)/(3.14159265358979f*d);
}

/* Inverse radial CDF of lobe j restricted to |q| <= R. */
SP_FN float lbs_wl_radius(int j, float s, float disc, float u) {
    float x = u*disc, y = 1-x;
    if (lbs_wl_n[j] > 1) {            /* y^(-1/4) - 1 without cancellation */
        float a = sqrtf(y), b = sqrtf(a);
        x /= (1+a)*(1+b);
        y = b;
    }
    return lbs_wl_c[j]/s*sqrtf(x/y);
}
