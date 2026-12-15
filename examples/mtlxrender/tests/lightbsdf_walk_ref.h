/*
 * Per-sample functions of the walk direction test, shared by the CPU and GPU
 * builds. A sample is a function of (case, index) only.
 *
 * Build variants: WALK_BECKMANN runs the walk with Beckmann slopes (to compare
 * with a Gaussian height field); WALK_BROKEN keeps the height unchanged across
 * a refraction (a control that must fail).
 */
#ifndef LIGHTBSDF_WALK_REF_H_
#define LIGHTBSDF_WALK_REF_H_

#include <math.h>
#include <stdint.h>

#if defined(__CUDACC__) || defined(__HIPCC__)
#define LB_FN static __host__ __device__ inline
#endif

#ifdef WALK_BECKMANN
struct LbVTag;
#define LB_WALK_LAMBDA(a, w) wr_beckmann_lambda(a, (w).x, (w).y, (w).z)
#define LB_WALK_HALF(a, v, seed) wr_beckmann_half(a, v, seed)
#endif
#ifdef WALK_BROKEN
#define LB_WALK_CROSS(u) (u)
#endif

#ifndef LB_FN
#define LB_FN static inline
#endif

#ifdef WALK_BECKMANN
#define WR_PI 3.14159265358979323846f
LB_FN float wr_beckmann_lambda(float a, float x, float y, float z) {
    float t = sqrtf(x * x + y * y);
    float l = 0.0f;
    if (t > 0.0f) {
        float c = fabsf(z) / (a * t);
        l = (erff(c) - 1.0f) / 2.0f + expf(-c * c) / (2.0f * c * sqrtf(WR_PI));
    }
    return z > 0.0f ? l : -1.0f - l;
}
/* lightbsdf.h needs the hooks before it defines its types. */
#include <stdint.h>
typedef struct { float x, y, z; } WrV;
LB_FN float wr_rng32(uint32_t *state) {
    *state = *state * 747796405u + 2891336453u;
    uint32_t r = ((*state >> ((*state >> 28) + 4u)) ^ *state) * 277803737u;
    return (float)(((r >> 22) ^ r) >> 8) * 0x1p-24f;
}
/* Visible Beckmann normal by rejection in slope space. The normal is along
 * (-sx, -sy, 1); slopes have standard deviation a/sqrt 2 and visibility weight
 * max(0, vz - vx sx - vy sy). */
LB_FN WrV wr_beckmann_slope(float a, float vx, float vy, float vz, uint32_t *seed) {
    float vp = sqrtf(vx * vx + vy * vy);
    float cx = vp > 0.0f ? vx / vp : 1.0f, cy = vp > 0.0f ? vy / vp : 0.0f;
    float bound = fmaxf(vz, 0.0f) + 4.0f * a * vp;
    float s = 0.0f, t = 0.0f;
    for (int k = 0; k < 100000; ++k) {
        float r = a * sqrtf(-logf(fmaxf(wr_rng32(seed), 0x1p-24f)));
        float phi = 2.0f * WR_PI * wr_rng32(seed);
        s = r * cosf(phi);
        t = r * sinf(phi);
        if (wr_rng32(seed) * bound < vz - vp * s) break;
    }
    float x = -(cx * s - cy * t), y = -(cy * s + cx * t);
    float n = sqrtf(x * x + y * y + 1.0f);
    WrV h = {x / n, y / n, 1.0f / n};
    return h;
}
#define wr_beckmann_half(a, v, seed) wr_to_lbv(wr_beckmann_slope(a, (v).x, (v).y, (v).z, seed))
#define wr_to_lbv(e) __extension__({ WrV wr_h = (e); lb_v(wr_h.x, wr_h.y, wr_h.z); })
#endif

#include "lightbsdf.h"

#define WR_CT 8
#define WR_PHI 16
#define WR_BINS (2 * WR_CT * WR_PHI + 1) /* last bin: lost */
#define WR_LOST (WR_BINS - 1)

typedef struct {
    float alpha, ior;
    int inside;    /* eta = ior instead of 1/ior */
    float ct, st;  /* view direction (st, 0, ct) */
    uint32_t seed;
} WrCase;

LB_FN uint64_t wr_mix(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* z > 0: the side the view is on. */
LB_FN int wr_bin(double x, double y, double z) {
    int side = z < 0.0;
    int c = (int)(fabs(z) * WR_CT);
    if (c >= WR_CT) c = WR_CT - 1;
    double f = atan2(y, x) / 6.28318530717958647692;
    if (f < 0.0) f += 1.0;
    int p = (int)(f * WR_PHI);
    if (p >= WR_PHI) p = WR_PHI - 1;
    return (side * WR_CT + c) * WR_PHI + p;
}

LB_FN int wr_walk_dir(const WrCase *c, float ct, float st, uint64_t key, float out[3]) {
    uint32_t seed = (uint32_t)wr_mix(key);
    float eta = c->inside ? c->ior : 1.0f / c->ior;
    LbWalk k;
    if (!lb_walk(c->alpha, eta, lb_v(st, 0.0f, ct), &seed, &k)) return 0;
    LbV l = lb_normalize(k.wi);
    out[0] = l.x; out[1] = l.y; out[2] = l.z;
    return 1;
}

LB_FN int wr_walk_sample(const WrCase *c, uint64_t i) {
    float d[3];
    if (!wr_walk_dir(c, c->ct, c->st, wr_mix(c->seed) + i, d)) return WR_LOST;
    return wr_bin(d[0], d[1], d[2]);
}

/* ---- reference: the same Smith model, written separately in binary64 ------ */

typedef struct { double x, y, z; } WrD;

LB_FN double wr_rnd(uint64_t *s) {
    *s += 0x9e3779b97f4a7c15ULL;
    return (double)(wr_mix(*s) >> 11) * 0x1p-53;
}
LB_FN WrD wr_d(double x, double y, double z) { WrD v = {x, y, z}; return v; }
LB_FN double wr_dot(WrD a, WrD b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
LB_FN WrD wr_unit(WrD a) {
    double l = sqrt(wr_dot(a, a));
    return wr_d(a.x / l, a.y / l, a.z / l);
}

/* GGX visible normal: the first hit of a uniformly placed parallel ray on the
 * upper half of the ellipsoid x^2 + y^2 + z^2/a^2 = 1, whose normals have the
 * GGX distribution. No stretched-cap mapping. */
LB_FN WrD wr_visible_normal(double a, WrD v, uint64_t *s) {
    WrD t = wr_unit(fabs(v.z) < 0.9 ? wr_d(-v.y, v.x, 0.0) : wr_d(0.0, -v.z, v.y));
    WrD b = wr_d(v.y * t.z - v.z * t.y, v.z * t.x - v.x * t.z, v.x * t.y - v.y * t.x);
    double ia = 1.0 / (a * a);
    for (int k = 0; k < 1000000; ++k) {
        double r = sqrt(wr_rnd(s)), phi = 6.28318530717958647692 * wr_rnd(s);
        double p = r * cos(phi), q = r * sin(phi);
        WrD o = wr_d(p * t.x + q * b.x, p * t.y + q * b.y, p * t.z + q * b.z);
        /* points o + l v; the visible hit is the largest root */
        double A = v.x * v.x + v.y * v.y + ia * v.z * v.z;
        double B = o.x * v.x + o.y * v.y + ia * o.z * v.z;
        double C = o.x * o.x + o.y * o.y + ia * o.z * o.z - 1.0;
        double disc = B * B - A * C;
        if (disc <= 0.0) continue;
        double l = (-B + sqrt(disc)) / A;
        WrD h = wr_d(o.x + l * v.x, o.y + l * v.y, o.z + l * v.z);
        if (h.z < 0.0) continue;
        return wr_unit(wr_d(h.x, h.y, ia * h.z));
    }
    return wr_d(0.0, 0.0, 1.0);
}

LB_FN double wr_fresnel(double eta, double c) {
    double k = 1.0 - eta * eta * (1.0 - c * c);
    if (k <= 0.0) return 1.0;
    double t = sqrt(k);
    double s = (eta * c - t) / (eta * c + t), p = (c - eta * t) / (c + eta * t);
    return 0.5 * (s * s + p * p);
}

/* h is the logarithm of the fraction of surface height below the ray, in the
 * frame of the current side; collisions are exponential in it. */
LB_FN int wr_ref_sample(const WrCase *c, uint64_t i) {
    uint64_t s = wr_mix(wr_mix(c->seed + 0x5eedULL) + i);
    double a = c->alpha, eta = c->inside ? c->ior : 1.0 / (double)c->ior;
    WrD d = wr_unit(wr_d(-(double)c->st, 0.0, -(double)c->ct));
    double h = 0.0;
    int flipped = 0;
    for (int n = 0;; ++n) {
        double tan2 = a * a * (d.x * d.x + d.y * d.y) / (d.z * d.z);
        double lam = 0.5 * (sqrt(1.0 + tan2) - 1.0);
        double e = -log(1.0 - wr_rnd(&s));
        if (d.z > 0.0) {
            h += e / lam; /* lam = 0: straight up, always escapes */
            if (!(h < 0.0)) {
                if (n == 0) return WR_LOST;
                return wr_bin(d.x, d.y, flipped ? -d.z : d.z);
            }
        } else {
            h -= e / (1.0 + lam);
        }
        if (n == LB_WALK_MAX) return WR_LOST;
        WrD v = wr_d(-d.x, -d.y, -d.z);
        WrD m = wr_visible_normal(a, v, &s);
        double cv = wr_dot(v, m);
        if (wr_rnd(&s) < wr_fresnel(eta, cv)) {
            d = wr_d(2.0 * cv * m.x - v.x, 2.0 * cv * m.y - v.y, 2.0 * cv * m.z - v.z);
        } else {
            double f = eta * cv - sqrt(fmax(0.0, 1.0 - eta * eta * (1.0 - cv * cv)));
            d = wr_d(f * m.x - eta * v.x, f * m.y - eta * v.y, -(f * m.z - eta * v.z));
            double below = -expm1(h); /* 1 - exp(h) */
            h = below > 1e-300 ? log(below) : -690.0;
            eta = 1.0 / eta;
            flipped ^= 1;
        }
        d = wr_unit(d);
    }
}

/* ---- reference: rays against a generated height field -------------------- */

/* Periodic N x N grid of heights with unit cell size; each cell is two
 * triangles. z is scaled so the face slopes have variance alpha^2/2 per axis. */
typedef struct {
    const float *z;
    int n;
    double slope_scale; /* height factor for alpha = 1 */
    double zmin, zmax;
} WrField;

LB_FN double wr_height(const WrField *f, long i, long j, double scale) {
    int m = f->n - 1; /* n is a power of two */
    return scale * f->z[(size_t)(j & m) * f->n + (size_t)(i & m)];
}

/* Plane z = z0 + gx (x - i) + gy (y - j) over one half of cell (i, j). Returns
 * the ray parameter of the hit, or -1. */
LB_FN double wr_hit_tri(const WrField *f, long i, long j, int upper, double scale, WrD o, WrD d,
                        double *gx, double *gy) {
    double z00 = wr_height(f, i, j, scale), z11 = wr_height(f, i + 1, j + 1, scale);
    double z0 = z00;
    if (!upper) { /* (0,0) (1,0) (1,1) */
        double z10 = wr_height(f, i + 1, j, scale);
        *gx = z10 - z00; *gy = z11 - z10;
    } else {      /* (0,0) (1,1) (0,1) */
        double z01 = wr_height(f, i, j + 1, scale);
        *gx = z11 - z01; *gy = z01 - z00;
    }
    double den = d.z - *gx * d.x - *gy * d.y;
    if (den == 0.0) return -1.0;
    double t = (z0 + *gx * (o.x - i) + *gy * (o.y - j) - o.z) / den;
    double u = o.x + t * d.x - i, v = o.y + t * d.y - j;
    const double eps = 1e-9;
    if (u < -eps || v < -eps || u > 1.0 + eps || v > 1.0 + eps) return -1.0;
    if (upper ? u > v + eps : v > u + eps) return -1.0;
    return t;
}

LB_FN int wr_field_sample(const WrCase *c, const WrField *f, uint64_t i) {
    uint64_t s = wr_mix(wr_mix(c->seed + 0xf1e1dULL) + i);
    double scale = f->slope_scale * c->alpha;
    double top = f->zmax * scale, bot = f->zmin * scale;
    double eta0 = c->inside ? c->ior : 1.0 / (double)c->ior;
    WrD d = wr_unit(wr_d(-(double)c->st, 0.0, -(double)c->ct));
    WrD o = wr_d(wr_rnd(&s) * f->n, wr_rnd(&s) * f->n, top + 1e-3);
    int below = 0, last = -1, n = 0;
    long cx = (long)floor(o.x), cy = (long)floor(o.y), lx = 0, ly = 0;
    for (long step = 0; step < 2000000; ++step) {
        double best = 1e300, bgx = 0.0, bgy = 0.0;
        int which = -1;
        for (int k = 0; k < 2; ++k) {
            if (cx == lx && cy == ly && k == last) continue;
            double gx, gy, t = wr_hit_tri(f, cx, cy, k, scale, o, d, &gx, &gy);
            if (t > 1e-9 && t < best) { best = t; bgx = gx; bgy = gy; which = k; }
        }
        if (which >= 0) {
            if (n == LB_WALK_MAX) return WR_LOST;
            ++n;
            o = wr_d(o.x + best * d.x, o.y + best * d.y, o.z + best * d.z);
            WrD m = wr_unit(wr_d(-bgx, -bgy, 1.0));
            WrD v = wr_d(-d.x, -d.y, -d.z);
            double cv = wr_dot(v, m);
            if (cv < 0.0) { m = wr_d(-m.x, -m.y, -m.z); cv = -cv; }
            double eta = below ? 1.0 / eta0 : eta0;
            if (wr_rnd(&s) < wr_fresnel(eta, cv)) {
                d = wr_d(2.0 * cv * m.x - v.x, 2.0 * cv * m.y - v.y, 2.0 * cv * m.z - v.z);
            } else {
                double g = eta * cv - sqrt(fmax(0.0, 1.0 - eta * eta * (1.0 - cv * cv)));
                d = wr_d(g * m.x - eta * v.x, g * m.y - eta * v.y, g * m.z - eta * v.z);
                below ^= 1;
            }
            d = wr_unit(d);
            last = which; lx = cx; ly = cy;
            continue;
        }
        /* next cell along the ray */
        double tx = d.x > 0.0 ? (cx + 1 - o.x) / d.x : d.x < 0.0 ? (cx - o.x) / d.x : 1e300;
        double ty = d.y > 0.0 ? (cy + 1 - o.y) / d.y : d.y < 0.0 ? (cy - o.y) / d.y : 1e300;
        double t = tx < ty ? tx : ty;
        double z = o.z + t * d.z;
        if (d.z >= 0.0 && z > top) break;
        if (d.z <= 0.0 && z < bot) break;
        if (tx < ty) cx += d.x > 0.0 ? 1 : -1;
        else cy += d.y > 0.0 ? 1 : -1;
    }
    /* left the slab: the side must agree with the direction */
    if (n == 0 || below != (d.z < 0.0)) return WR_LOST;
    return wr_bin(d.x, d.y, d.z);
}

#endif
