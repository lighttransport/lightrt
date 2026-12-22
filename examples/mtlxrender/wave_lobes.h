/* EXT-006 all-order diffraction lobes (lightbsdf_wave.h, LbsWave.all_orders).
 *
 * The continuous part of the scattering, mass 1 - exp(-g), is a mix of fixed
 * lobes over the tangent offset q from the mirror, x = (s |q| / c)^2, s = L / lambda:
 *     p_j(q) = n s^2 / (pi c^2 (1 + x)^(n+1)),   unit mass on the whole plane.
 * Accepted offsets have |q| <= R = 1 + sin(theta_o), where lobe j has mass at most
 *     D_j = 1 - (1 + (s R / c)^2)^-n.
 * Each direction spreads its residual budget over the lobes: beta_j >= 0 with
 * sum_j beta_j D_j = 1. Lobe j then gets min(raw_j, r_o beta_j(o), r_i beta_j(i)),
 * which is symmetric and integrates to at most r_o whatever the table says; the
 * table only decides the accuracy. Proofs: Lean LightBsdfWaveLobes. */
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
SP_FN float lbs_wl_disc(int j, float s, float mu) {
    float r = s*(1+sqrtf(lbs_wl_max(0,1-mu*mu)))/lbs_wl_c[j], d = r*r/(1+r*r), y = 1-d;
    return lbs_wl_n[j] > 1 ? d*(2-d)*(1+y*y) : d;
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
 * mirror. disc gets D_j; the return value of beta D sums to 1. */
SP_FN void lbs_wl_budget(float mu, float k, float s, float beta[LBS_WL_N],
                         float disc[LBS_WL_N]) {
    float st = sqrtf(lbs_wl_max(0,1-mu*mu)), sum = 0, g = 2*k*mu, f, scale;
    int i = lbs_wl_need_row(g*g,&f,&scale);
    for (int j=0;j<LBS_WL_N;j++) beta[j] = lbs_wl_need_at(i,f,scale,j);
    for (int e=-1;e<=1;e+=2) for (int j=0;j<LBS_WL_N;j++) {
        float t = lbs_wl_min(1,fabsf(st+e*.5f*lbs_wl_c[j]/s));
        g = k*(mu+sqrtf(lbs_wl_max(0,1-t*t)));
        i = lbs_wl_need_row(g*g,&f,&scale);
        beta[j] = lbs_wl_max(beta[j],lbs_wl_need_at(i,f,scale,j));
    }
    for (int j=0;j<LBS_WL_N;j++) sum += beta[j]*(disc[j] = lbs_wl_disc(j,s,mu));
    for (int j=0;j<LBS_WL_N;j++) beta[j] = sum > 0 ? beta[j]/sum : 0;
}

/* Budgets of recent directions. They depend only on (mu, k, s), not on the
 * material, so the lanes of a collapsed hero set and repeated evaluations at a
 * path vertex share them. An entry with s = 0 is empty: zero-initialize. */
typedef struct {
    float mu, k, s, beta[LBS_WL_N], disc[LBS_WL_N];
} LbsWlBudget;
/* three lanes under two shading normals */
#ifndef LBS_WL_WAYS
#define LBS_WL_WAYS 6
#endif
typedef struct { LbsWlBudget e[LBS_WL_WAYS]; unsigned next; } LbsWlSet;
typedef struct { LbsWlSet out, in; } LbsWaveCache;   /* apart, so light samples keep out */

SP_FN const LbsWlBudget *lbs_wl_cached(LbsWlSet *c, float mu, float k, float s) {
    for (int i=0;i<LBS_WL_WAYS;i++)
        if (c->e[i].mu == mu && c->e[i].k == k && c->e[i].s == s) return &c->e[i];
    LbsWlBudget *b = &c->e[c->next];
    c->next = (c->next+1)%LBS_WL_WAYS;
    b->mu = mu; b->k = k; b->s = s;
    lbs_wl_budget(mu,k,s,b->beta,b->disc);
    return b;
}

SP_FN float lbs_wl_density(int j, float s, float q2) {
    float a = s/lbs_wl_c[j], x = 1+a*a*q2, n = lbs_wl_n[j], d = x*x;
    if (n > 1) d = d*d*x;             /* n is 1 or 4 */
    return n*a*a/(3.14159265358979f*d);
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
