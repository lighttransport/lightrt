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
#include <math.h>
#include "wave_lobes.inc"

/* Table row below g and the fraction to the next: shares are linear in log g. */
static inline int lbs_wl_row(float g, float *f) {
    float x = g > 0 ? (logf(g)-(LBS_WL_LOG_GMIN))/LBS_WL_LOG_STEP : 0;
    x = fminf(fmaxf(x,0),LBS_WL_NG-1);
    int i = (int)x;
    if (i > LBS_WL_NG-2) i = LBS_WL_NG-2;
    *f = x-i;
    return i;
}
/* Share j of 1 - exp(-g); each row sums to 1. */
static inline float lbs_wl_share(int i, float f, int j) {
    return ((1-f)*lbs_wl_tab[i][j]+f*lbs_wl_tab[i+1][j])*(1.0f/65536);
}
static inline void lbs_wl_shares(float g, float w[LBS_WL_N]) {
    float f;
    int i = lbs_wl_row(g,&f);
    for (int j=0;j<LBS_WL_N;j++) w[j] = lbs_wl_share(i,f,j);
}

static inline float lbs_wl_disc(int j, float s, float mu) {
    float r = s*(1+sqrtf(fmaxf(0,1-mu*mu)))/lbs_wl_c[j];
    return -expm1f(-lbs_wl_n[j]*log1pf(r*r));
}

/* 1 - exp(-g); exactly 1 in binary32 from g = 18 on. */
static inline float lbs_wl_mass(float g) { return g > 18 ? 1 : -expm1f(-g); }

/* beta_j for the direction with cosine mu; k = 2 pi sigma / lambda. The shares
 * are the largest that lobe j needs for partners up to half its width from the
 * mirror. disc gets D_j; the return value of beta D sums to 1. */
static inline void lbs_wl_budget(float mu, float k, float s, float beta[LBS_WL_N],
                                 float disc[LBS_WL_N]) {
    float st = sqrtf(fmaxf(0,1-mu*mu)), sum = 0, w[LBS_WL_N];
    float g = 2*k*mu;
    lbs_wl_shares(g*g,w);
    float m = lbs_wl_mass(g*g);
    for (int j=0;j<LBS_WL_N;j++) beta[j] = m*w[j];
    for (int e=-1;e<=1;e+=2) {
        float last = -1, f = 0;       /* wide lobes all end at grazing, t = 1 */
        int i = 0;
        for (int j=0;j<LBS_WL_N;j++) {
            float t = fminf(1,fabsf(st+e*.5f*lbs_wl_c[j]/s)), share;
            if (t != last) {
                g = k*(mu+sqrtf(fmaxf(0,1-t*t)));
                i = lbs_wl_row(g*g,&f);
                m = lbs_wl_mass(g*g);
                last = t;
            }
            if ((share = lbs_wl_share(i,f,j)) > 0) beta[j] = fmaxf(beta[j],m*share);
        }
    }
    for (int j=0;j<LBS_WL_N;j++)
        sum += beta[j]*(disc[j] = beta[j] > 0 ? lbs_wl_disc(j,s,mu) : 0);
    for (int j=0;j<LBS_WL_N;j++) beta[j] = sum > 0 ? beta[j]/sum : 0;
}

/* Budgets of recent directions. They depend only on (mu, k, s), not on the
 * material, so the lanes of a collapsed hero set and repeated evaluations at a
 * path vertex share them. An entry with s = 0 is empty: zero-initialize. */
typedef struct {
    float mu, k, s, beta[LBS_WL_N], disc[LBS_WL_N];
} LbsWlBudget;
enum { LBS_WL_WAYS = 6 };   /* three lanes under two shading normals */
typedef struct { LbsWlBudget e[LBS_WL_WAYS]; unsigned next; } LbsWlSet;
typedef struct { LbsWlSet out, in; } LbsWaveCache;   /* apart, so light samples keep out */

static inline const LbsWlBudget *lbs_wl_cached(LbsWlSet *c, float mu, float k, float s) {
    for (int i=0;i<LBS_WL_WAYS;i++)
        if (c->e[i].mu == mu && c->e[i].k == k && c->e[i].s == s) return &c->e[i];
    LbsWlBudget *b = &c->e[c->next];
    c->next = (c->next+1)%LBS_WL_WAYS;
    b->mu = mu; b->k = k; b->s = s;
    lbs_wl_budget(mu,k,s,b->beta,b->disc);
    return b;
}

static inline float lbs_wl_density(int j, float s, float q2) {
    float a = s/lbs_wl_c[j], x = 1+a*a*q2, n = lbs_wl_n[j], d = x*x;
    if (n > 1) d = d*d*x;             /* n is 1 or 4 */
    return n*a*a/(3.14159265358979f*d);
}

/* Inverse radial CDF of lobe j restricted to |q| <= R. */
static inline float lbs_wl_radius(int j, float s, float disc, float u) {
    return lbs_wl_c[j]/s*sqrtf(expm1f(-log1pf(-u*disc)/lbs_wl_n[j]));
}
