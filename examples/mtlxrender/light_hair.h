/* light_hair.h - LightHairBSDF (EXT-005) for the spectral path tracer: a C99 port of
 * common/light_hair_spectral.hh, parameterised by the fiber offset h instead of a shading normal (ribbon
 * geometry carries h in its v coordinate and the fiber direction in dP/du).
 *
 * Same model and constants as the C++ reference (light_hair_spectral_test); light_hair_c_test checks
 * the two agree. Values are BCSDF x |cos theta_i| (no extra cosine at the caller). Double precision.
 */
#ifndef MTLXRENDER_LIGHT_HAIR_H_
#define MTLXRENDER_LIGHT_HAIR_H_

#include <math.h>

#include "../../common/light_hair_tables.inc"

#define LH_PI 3.14159265358979323846
#ifndef LH_FN
#define LH_FN static inline   /* CUDA: static inline __host__ __device__ (tests/light_hair_kernel_test.cu) */
#endif

typedef struct {
    double ior, vR, sR, vTT, sTT, vTRT, sTRT, cuticle;  /* chiang_hair_bsdf fiber inputs */
    double eumelanin, pheomelanin, dye[9];
    double medulla, medulla_scatter, medulla_melanin, voids, g;
    double aspect;      /* cross-section aspect at equal area, (0, 1]; 1 = round */
    int facet_shifts;   /* 1: cuticle shifts calibrated to tilted facets */
} LhParams;

LH_FN void lh_default(LhParams *p) {
    LhParams d = {1.55, 0.1, 0.1, 0.05, 0.05, 0.2, 0.2, 0.5, 1.0, 0.2, {0}, 0.0, 20.0, 0.2, 0.0, 0.4, 1.0, 0};
    *p = d;
}

LH_FN double lh_sigma_a(const LhParams *p, double nm) {
    double d = fmin(400.0, fmax(0.0, nm - 380.0)) / 50.0;
    int i = (int)d; if (i > 7) i = 7;
    double f = d - i, dye = p->dye[i] * (1 - f) + p->dye[i + 1] * f;
    return fmax(0.0, p->eumelanin) * LH_EU_550 * pow(nm / 550.0, (double)LH_EU_EXP) +
           fmax(0.0, p->pheomelanin) * LH_PH_550 * pow(nm / 550.0, (double)LH_PH_EXP) + fmax(0.0, dye);
}

LH_FN double lh_pade(double x) { return 1.0 / (1.0 + x + 0.5 * x * x + x * x * x / 6.0); }

LH_FN double lh_seg(double mus, double mua, double len, double *T) {
    double mut = mus + mua;
    *T = exp(-mut * len);
    return mut > 0.0 ? mus / mut * (1.0 - *T) : 0.0;
}

/* internal Fresnel of an elliptical fiber; f when round (common/light_hair_spectral.hh internalFresnel) */
LH_FN double lh_internal_fresnel(const LhParams *p, double f, double so) {
    double b = fmin(1.0, fmax(0.3, p->aspect));
    if (b >= 1.0) return f;
    return fmin(1.0, f + LH_ECC_K * pow(1.0 - b, (double)LH_ECC_Q) * (1.0 + LH_ECC_R * so * so) * (1.0 - f));
}

/* lobe energies R, TT, TRT, TRRT+, S at one wavelength; f2 = internal Fresnel */
LH_FN void lh_lobes(const LhParams *p, double sa, double f, double f2, double cg, double sg, double cosT, double a[5]) {
    double m = fmin(0.9, fmax(0.0, p->medulla));
    double mus_m = fmax(0.0, p->medulla_scatter), mus_c = fmax(0.0, p->voids);
    double sa_m = fmax(0.0, p->medulla_melanin) * sa, g = fmin(0.95, fmax(0.0, p->g));
    double L = 2.0 * cg / cosT, Lm = 2.0 * sqrt(fmax(0.0, m * m - sg * sg)) / cosT, Lc = fmax(0.0, L - Lm);
    double T1, T2, T3;
    double s1 = lh_seg(mus_c, sa, Lc / 2, &T1), s2 = lh_seg(mus_m, sa_m, Lm, &T2), s3 = lh_seg(mus_c, sa, Lc / 2, &T3);
    double t = T1 * T2 * T3, sig_m = T1 * s2, sig_c = s1 + T1 * T2 * s3;
    double oneF = 1.0 - f, oneF2 = 1.0 - f2, d = 1.0 - f2 * t;
    a[0] = f;
    a[1] = oneF * oneF2 * t;
    a[2] = oneF * f2 * oneF2 * t * t;
    a[3] = d > 0.0 ? oneF * f2 * f2 * oneF2 * t * t * t / d : 0.0;
    double k = d > 0.0 ? oneF / d : 0.0;
    double vm = sa_m + mus_m > 0.0 ? sqrt(sa_m / (sa_m + mus_m * (1.0 - g))) : 1.0;
    double rho_m = lh_pade(LH_A1 * sa * (1.0 - m) + LH_A2 * sa) * (1.0 - vm) / (1.0 + LH_A3 * vm);
    double rho_c = lh_pade(LH_B1 * sa / sqrt(sa + LH_B2 * mus_c * (1.0 - g) + 1e-12));
    a[4] = rho_m * k * sig_m + rho_c * k * sig_c;
}

LH_FN double lh_bessel_i0(double z) {
    double a = z * z / 4.0, term = 1.0, acc = 1.0;
    for (int k = 1; k < 400; ++k) {
        term *= a / ((double)k * (double)k);
        acc += term;
        if (term < acc * 1e-17) break;
    }
    return acc;
}
LH_FN double lh_fresnel(double eta, double c) {
    double g2 = eta * eta + c * c - 1.0;
    if (g2 < 0.0) return 1.0;
    double g = sqrt(g2), r = (g - c) / (g + c), q = (c * (g + c) - 1.0) / (c * (g - c) + 1.0);
    return 0.5 * r * r * (1.0 + q * q);
}
LH_FN double lh_long(double v, double si, double ci, double so, double co) {
    return exp(-(si * so) / v) * lh_bessel_i0(ci * co / v) / (2.0 * v * sinh(1.0 / v));
}
LH_FN double lh_logistic(double x, double s) {
    double e = exp(-x / s);
    double span = 1.0 / (1.0 + exp(-LH_PI / s)) - 1.0 / (1.0 + exp(LH_PI / s));
    return e / (s * (1.0 + e) * (1.0 + e)) / span;
}
LH_FN double lh_wrap(double a) {
    a = fmod(a + LH_PI, 2.0 * LH_PI);
    if (a < 0.0) a += 2.0 * LH_PI;
    return a - LH_PI;
}
LH_FN double lh_shift(const LhParams *p, int k, double alpha, double co) {
    if (k == 3) return 0.0;
    double s = 1.0;
    if (p->facet_shifts) {
        double gc = 1.0 / fmax(co, 0.05) - 1.0;
        s = k == 0 ? LH_TILT_R : k == 1 ? LH_TILT_TT0 + LH_TILT_TT1 * gc : LH_TILT_TRT0 + LH_TILT_TRT1 * gc;
    }
    return (2.0 - 3.0 * k) * alpha * s;
}

/* frame and per-hit geometry: T fiber direction (unit), wo outgoing (unit), h in [-1, 1] */
typedef struct {
    int ok;
    double T[3], ex[3], ey[3];
    double so, co, gammaO, gammaT, f, f2, cosT;
    double w[5];  /* lobe sampling weights */
} LhGeo;

LH_FN double lh_dot(const double *a, const double *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

LH_FN LhGeo lh_geometry(const LhParams *p, const double T[3], const double wo[3], double h) {
    LhGeo G;
    G.ok = 0;
    for (int i = 0; i < 3; ++i) G.T[i] = T[i];
    G.so = lh_dot(wo, T);
    G.co = sqrt(fmax(0.0, 1.0 - G.so * G.so));
    if (G.co < 1e-9) return G;
    for (int i = 0; i < 3; ++i) G.ex[i] = (wo[i] - T[i] * G.so) / G.co;
    G.ey[0] = T[1] * G.ex[2] - T[2] * G.ex[1];
    G.ey[1] = T[2] * G.ex[0] - T[0] * G.ex[2];
    G.ey[2] = T[0] * G.ex[1] - T[1] * G.ex[0];
    h = fmax(-1.0, fmin(1.0, h));
    double eta = p->ior;
    G.gammaO = asin(h);
    double etaP = sqrt(fmax(0.0, eta * eta - G.so * G.so)) / G.co;
    G.gammaT = asin(fmax(-1.0, fmin(1.0, h / etaP)));
    double sinT = G.so / eta;
    G.cosT = sqrt(fmax(0.0, 1.0 - sinT * sinT));
    G.f = lh_fresnel(eta, G.co * cos(G.gammaO));
    G.f2 = lh_internal_fresnel(p, G.f, G.so);
    /* lobe sampling weights at 450 / 550 / 650 nm */
    double sum = 0.0;
    for (int k = 0; k < 5; ++k) G.w[k] = 0.0;
    for (int j = 0; j < 3; ++j) {
        double a[5];
        lh_lobes(p, lh_sigma_a(p, 450.0 + 100.0 * j), G.f, G.f2, cos(G.gammaT), sin(G.gammaT), G.cosT, a);
        for (int k = 0; k < 5; ++k) G.w[k] += a[k];
    }
    for (int k = 0; k < 5; ++k) sum += G.w[k];
    if (!(sum > 0.0)) return G;
    for (int k = 0; k < 5; ++k) G.w[k] /= sum;
    G.ok = 1;
    return G;
}

/* offset h from a shading normal N (the radial normal of a tube), as common/light_hair_spectral.hh */
LH_FN double lh_offset_from_normal(const double T[3], const double N[3], const double wo[3]) {
    double so = lh_dot(wo, T), co = sqrt(fmax(0.0, 1.0 - so * so));
    if (co < 1e-9) return 0.0;
    double ex[3], ey[3], n[3], nt = lh_dot(N, T);
    for (int i = 0; i < 3; ++i) { ex[i] = (wo[i] - T[i] * so) / co; n[i] = N[i] - T[i] * nt; }
    ey[0] = T[1] * ex[2] - T[2] * ex[1]; ey[1] = T[2] * ex[0] - T[0] * ex[2]; ey[2] = T[0] * ex[1] - T[1] * ex[0];
    double nl = sqrt(lh_dot(n, n));
    if (nl < 1e-12) return 0.0;
    if (lh_dot(n, ex) < 0.0) nl = -nl;
    return fmax(-1.0, fmin(1.0, -lh_dot(n, ey) / nl));
}

typedef struct { double thetaI, phi, m[4], nAz[3], nS, ci; } LhDir;

LH_FN int lh_direction(const LhParams *p, const LhGeo *G, const double wi[3], LhDir *D) {
    double si = lh_dot(wi, G->T);
    D->ci = sqrt(fmax(0.0, 1.0 - si * si));
    if (D->ci < 1e-12) return 0;
    D->thetaI = asin(fmax(-1.0, fmin(1.0, si)));
    D->phi = atan2(lh_dot(wi, G->ey), lh_dot(wi, G->ex));
    double alpha = LH_PI * p->cuticle - LH_PI / 2.0;
    double v[4] = {p->vR, p->vTT, p->vTRT, p->vTRT}, sc[3] = {p->sR, p->sTT, p->sTRT};
    double ti[4];
    for (int k = 0; k < 4; ++k) ti[k] = D->thetaI + lh_shift(p, k, alpha, G->co);
    for (int k = 0; k < 4; ++k) D->m[k] = lh_long(v[k], sin(ti[k]), cos(ti[k]), G->so, G->co);
    for (int k = 0; k < 3; ++k) {
        double Phi = 2.0 * k * G->gammaT - 2.0 * G->gammaO + k * LH_PI;
        D->nAz[k] = lh_logistic(lh_wrap(D->phi - Phi), sc[k] * sqrt(LH_PI / 8.0));
    }
    D->nS = (1.0 + LH_AZ_K * cos(D->phi)) / (2.0 * LH_PI);
    return 1;
}

LH_FN double lh_value(const LhParams *p, const LhGeo *G, const LhDir *D, double nm) {
    double a[5];
    lh_lobes(p, lh_sigma_a(p, nm), G->f, G->f2, cos(G->gammaT), sin(G->gammaT), G->cosT, a);
    double acc = a[3] * D->m[3] / (2.0 * LH_PI);
    for (int k = 0; k < 3; ++k) acc += a[k] * D->m[k] * D->nAz[k];
    return acc + a[4] * 0.5 * D->nS;
}

/* values at n wavelengths; returns the solid-angle pdf of lh_sample for wi */
LH_FN double lh_eval(const LhParams *p, const LhGeo *G, const double wi[3], const float *nm, int n, float *out) {
    LhDir D;
    for (int i = 0; i < n; ++i) out[i] = 0.0f;
    if (!G->ok || !lh_direction(p, G, wi, &D)) return 0.0;
    for (int i = 0; i < n; ++i) out[i] = (float)lh_value(p, G, &D, nm[i]);
    double alpha = LH_PI * p->cuticle - LH_PI / 2.0;
    double v[4] = {p->vR, p->vTT, p->vTRT, p->vTRT}, acc = 0.0;
    for (int k = 0; k < 4; ++k) {
        if (G->w[k] <= 0.0) continue;
        double tp = D.thetaI + lh_shift(p, k, alpha, G->co);
        if (fabs(tp) > LH_PI / 2.0) continue;
        double mm = lh_long(v[k], sin(tp), cos(tp), G->so, G->co);
        acc += G->w[k] * mm * cos(tp) * (k < 3 ? D.nAz[k] : 1.0 / (2.0 * LH_PI)) / D.ci;
    }
    return acc + G->w[4] * 0.5 * D.nS;
}

/* samples wi; returns 0 on failure */
LH_FN int lh_sample(const LhParams *p, const LhGeo *G, double u0, double u1, double u2, double u3, double wi[3]) {
    if (!G->ok) return 0;
    int k = 0;
    double acc = G->w[0];
    while (k < 4 && u0 >= acc) acc += G->w[++k];
    double thetaI, phi;
    if (k < 4) {
        double alpha = LH_PI * p->cuticle - LH_PI / 2.0;
        double vv[4] = {p->vR, p->vTT, p->vTRT, p->vTRT}, v = vv[k];
        double cosD = 1.0 + v * log(u1 + (1.0 - u1) * exp(-2.0 / v));
        double sinD = sqrt(fmax(0.0, 1.0 - cosD * cosD));
        double sinTp = -cosD * G->so + sinD * cos(2.0 * LH_PI * u2) * G->co;
        double tp = asin(fmax(-1.0, fmin(1.0, sinTp)));
        thetaI = tp - lh_shift(p, k, alpha, G->co);
        if (fabs(thetaI) >= LH_PI / 2.0) return 0;
        if (k < 3) {
            double sc[3] = {p->sR, p->sTT, p->sTRT}, s = sc[k] * sqrt(LH_PI / 8.0);
            double lo = 1.0 / (1.0 + exp(LH_PI / s)), span = 1.0 / (1.0 + exp(-LH_PI / s)) - lo;
            double x = -s * log(1.0 / (u3 * span + lo) - 1.0);
            x = fmax(-LH_PI, fmin(LH_PI, x));
            phi = lh_wrap(2.0 * k * G->gammaT - 2.0 * G->gammaO + k * LH_PI + x);
        } else {
            phi = 2.0 * LH_PI * u3 - LH_PI;
        }
    } else {
        thetaI = asin(fmax(-1.0, fmin(1.0, 2.0 * u1 - 1.0)));
        double target = 2.0 * LH_PI * u3 - LH_PI;
        phi = target;
        for (int it = 0; it < 30; ++it) {
            phi -= (phi + LH_AZ_K * sin(phi) - target) / (1.0 + LH_AZ_K * cos(phi));
            phi = fmax(-LH_PI, fmin(LH_PI, phi));
        }
    }
    double ct = cos(thetaI), st = sin(thetaI), cp = cos(phi), sp = sin(phi);
    for (int i = 0; i < 3; ++i) wi[i] = st * G->T[i] + ct * (cp * G->ex[i] + sp * G->ey[i]);
    return 1;
}

#endif
