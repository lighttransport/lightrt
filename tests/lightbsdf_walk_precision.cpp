/* lb_walk in binary32 against the same walk in double (and quad) with the same random draws.
 * g++ -O2 -ffp-contract=off -fopenmp -I../examples/mtlxrender lightbsdf_walk_precision.cpp -lquadmath
 * The binary32 run of the template is checked bit for bit against lb_walk itself. */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <quadmath.h>
#include <vector>
#include "lightbsdf.h"

namespace ref {
template <class T> struct V3 { T x, y, z; };
static double s_(double x) { return std::sqrt(x); }
static __float128 s_(__float128 x) { return sqrtq(x); }
static double l2(double x) { return std::log2(x); }
static __float128 l2(__float128 x) { return log2q(x); }
static double e2(double x) { return std::exp2(x); }
static __float128 e2(__float128 x) { return powq(2, x); }
static void turn(double u, double *s, double *c) { double t = 2 * 3.14159265358979323846 * u; *s = std::sin(t); *c = std::cos(t); }
static void turn(__float128 u, __float128 *s, __float128 *c) { __float128 t = 2 * M_PIq * u; *s = sinq(t); *c = cosq(t); }
template <class T> T dot(V3<T> a, V3<T> b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
template <class T> V3<T> normalize(V3<T> a) {
    T l = s_(dot(a, a));
    return l > 0 ? V3<T>{a.x / l, a.y / l, a.z / l} : V3<T>{0, 0, 1};
}
template <class T> T pw(T x, T y) {
    T t = y * l2(x > (T)0x1p-126 ? x : (T)0x1p-126);
    return e2(t > 100 ? (T)100 : t < -100 ? (T)-100 : t);
}
template <class T> V3<T> half(T a, V3<T> v, T u, T w) {
    V3<T> s = normalize(V3<T>{a * v.x, a * v.y, v.z});
    T z = (1 - w) * (1 + s.z) - s.z, q = 1 - z * z, r = s_(q > 0 ? q : (T)0), sp, cp;
    turn(u, &sp, &cp);
    V3<T> h = {r * cp + s.x, r * sp + s.y, z + s.z};
    return normalize(V3<T>{a * h.x, a * h.y, h.z > 0 ? h.z : (T)0});
}
template <class T> T lambda(T a, V3<T> w) {
    T x = a * w.x / w.z, y = a * w.y / w.z, r = s_(1 + x * x + y * y);
    return ((w.z > 0 ? r : -r) - 1) / 2;
}
template <class T> T collide(T l, T u, T r) {
    T m = 1 - r > (T)0x1p-24f ? 1 - r : (T)0x1p-24f;
    T c = u * pw(m, -1 / l);
    return c < 1 ? c : (T)1;
}
template <class T> V3<T> reflect(V3<T> v, V3<T> h) {
    T c = 2 * dot(v, h);
    return {c * h.x - v.x, c * h.y - v.y, c * h.z - v.z};
}
template <class T> T snell(T eta, T c) { return 1 - eta * eta * (1 - c * c); }
template <class T> V3<T> refract(T eta, V3<T> v, V3<T> h) {
    T c = dot(v, h), k = snell(eta, c), s = eta * c - s_(k > 0 ? k : (T)0);
    return {s * h.x - eta * v.x, s * h.y - eta * v.y, s * h.z - eta * v.z};
}
template <class T> T fresnel(T eta, T c) {
    T k = snell(eta, c);
    if (k <= 0) return 1;
    T t = s_(k), a = (eta * c - t) / (eta * c + t), b = (c - eta * t) / (c + eta * t);
    return (a * a + b * b) / 2;
}
}

/* The binary32 kernels are the renderer's own. */
static LbV lv(ref::V3<float> v) { return lb_v(v.x, v.y, v.z); }
static ref::V3<float> vl(LbV v) { return {v.x, v.y, v.z}; }
namespace ref {
template <> V3<float> normalize<float>(V3<float> a) { return vl(lb_normalize(lv(a))); }
template <> float dot<float>(V3<float> a, V3<float> b) { return lb_dot(lv(a), lv(b)); }
template <> float pw<float>(float x, float y) { return lb_pow(x, y); }
template <> V3<float> half<float>(float a, V3<float> v, float u, float w) { return vl(lb_half(a, lv(v), u, w)); }
template <> float lambda<float>(float a, V3<float> w) { return lb_lambda(a, lv(w)); }
template <> float collide<float>(float l, float u, float r) { return lb_collide(l, u, r); }
template <> V3<float> reflect<float>(V3<float> v, V3<float> h) { return vl(lb_reflect(lv(v), lv(h))); }
template <> V3<float> refract<float>(float e, V3<float> v, V3<float> h) { return vl(lb_refract(e, lv(v), lv(h))); }
template <> float fresnel<float>(float e, float c) { return lb_fresnel(e, c); }
}

struct Trace { int ok, bounces, crossings, n; unsigned char ev[40]; double wi[3]; float wif[3]; };

/* ev: one byte per iteration, 'E' escape, 'R' reflect, 'T' refract, 'C' cut off at 32. */
template <class T> static Trace walk(float a0, float eta0, LbV v0, uint32_t seed) {
    using namespace ref;
    Trace t;
    std::memset(&t, 0, sizeof t);
    T a = a0, eta = eta0, u = 1;
    V3<T> w = {(T)-v0.x, (T)-v0.y, (T)-v0.z};
    int flipped = 0;
    for (;;) {
        if (w.z > (T)0.99999f) break;
        if (w.z < (T)-0.99999f) {
            u *= (T)lb_rng(&seed);
        } else if ((w.z < 0 ? -w.z : w.z) > (T)1e-5f) {
            T l = lambda<T>(a, w), r = lb_rng(&seed);
            if (w.z > 0 && r > 1 - pw<T>(u, l)) break;
            u = collide<T>(l, u, r);
        }
        if (t.bounces == LB_WALK_MAX) { t.ev[t.n++] = 'C'; return t; }
        ++t.bounces;
        V3<T> from = {-w.x, -w.y, -w.z};
        float r1 = lb_rng(&seed), r2 = lb_rng(&seed);
        V3<T> h = half<T>(a, from, r1, r2);
        if ((T)lb_rng(&seed) < fresnel<T>(eta, dot<T>(from, h))) {
            w = reflect<T>(from, h);
            t.ev[t.n++] = 'R';
        } else {
            V3<T> r = refract<T>(eta, from, h);
            w = {r.x, r.y, -r.z};
            u = 1 - u;
            eta = 1 / eta;
            flipped ^= 1;
            ++t.crossings;
            t.ev[t.n++] = 'T';
        }
        w = normalize<T>(w);
    }
    if (t.bounces == 0) return t;
    t.ok = 1;
    t.ev[t.n++] = 'E';
    T z = flipped ? -w.z : w.z;
    t.wi[0] = (double)w.x; t.wi[1] = (double)w.y; t.wi[2] = (double)z;
    t.wif[0] = (float)w.x; t.wif[1] = (float)w.y; t.wif[2] = (float)z;
    return t;
}

static bool same_path(const Trace &a, const Trace &b) {
    return a.ok == b.ok && a.n == b.n && !std::memcmp(a.ev, b.ev, (size_t)a.n);
}
static double dist(const Trace &a, const Trace &b) {
    double s = 0;
    for (int i = 0; i < 3; ++i) s += (a.wi[i] - b.wi[i]) * (a.wi[i] - b.wi[i]);
    return std::sqrt(s);
}
static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static void stats(const char *name, std::vector<float> &d) {
    if (d.empty()) { printf("  %-12s none\n", name); return; }
    std::sort(d.begin(), d.end());
    auto q = [&](double p) { return d[(size_t)(p * (double)(d.size() - 1))]; };
    printf("  %-12s %9zu  median %.2e  p99 %.2e  p99.9 %.2e  p99.999 %.2e  max %.2e\n", name, d.size(), q(.5), q(.99),
           q(.999), q(.99999), d.back());
}

int main(int argc, char **argv) {
    const long N = argc > 1 ? atol(argv[1]) : 1000000, NQ = argc > 2 ? atol(argv[2]) : 100000;
    const double roughness[] = {-1, 0.1, 0.5, 1.0}; /* -1: uniform in [0, 1] */
    for (double rough : roughness) {
        std::vector<float> same[4], all, other;
        long diff = 0, diffok = 0, mismatch = 0, exits = 0, bad_q = 0;
        double qmax = 0;
#pragma omp parallel
        {
            std::vector<float> s[4], al, ot;
#pragma omp for schedule(dynamic, 4096) reduction(+ : diff, diffok, mismatch, exits, bad_q) reduction(max : qmax)
            for (long i = 0; i < N; ++i) {
                uint64_t k = mix((uint64_t)i ^ (uint64_t)((rough + 2) * 1000) << 40);
                auto unit = [&]() { k = mix(k); return (float)(k >> 40) * 0x1p-24f; };
                float ur = unit(), a = lb_alpha(rough < 0 ? ur : (float)rough);
                float n = 1.05f + 1.95f * unit();
                float eta = unit() < 0.5f ? 1.0f / n : n;
                float z = LB_MU_MIN + (1.0f - LB_MU_MIN) * unit(), phi = 2 * LB_PI * unit();
                float r = sqrtf(fmaxf(0.0f, 1 - z * z));
                LbV v = lb_v(r * cosf(phi), r * sinf(phi), z);
                uint32_t seed = (uint32_t)mix(k);
                Trace f = walk<float>(a, eta, v, seed), d = walk<double>(a, eta, v, seed);
                uint32_t st = seed;
                LbWalk real;
                memset(&real, 0, sizeof real);
                int ok = lb_walk(a, eta, v, &st, &real);
                if (ok != f.ok || (ok && (real.bounces != f.bounces || real.crossings != f.crossings ||
                                          memcmp(&real.wi, f.wif, 12))))
                    ++mismatch;
                if (i < NQ) {
                    Trace q = walk<__float128>(a, eta, v, seed);
                    if (!same_path(q, d)) ++bad_q;
                    else if (q.ok && dist(q, d) > qmax) qmax = dist(q, d);
                }
                if (same_path(f, d)) {
                    if (f.ok) {
                        float e = (float)dist(f, d);
                        ++exits;
                        al.push_back(e);
                        s[f.bounces == 1 ? 0 : f.bounces == 2 ? 1 : f.bounces <= 4 ? 2 : 3].push_back(e);
                    }
                } else {
                    ++diff;
                    if (f.ok && d.ok) { ++diffok; ot.push_back((float)dist(f, d)); }
                }
            }
#pragma omp critical
            {
                for (int j = 0; j < 4; ++j) same[j].insert(same[j].end(), s[j].begin(), s[j].end());
                all.insert(all.end(), al.begin(), al.end());
                other.insert(other.end(), ot.begin(), ot.end());
            }
        }
        if (rough < 0) printf("roughness uniform"); else printf("roughness %.1f", rough);
        printf(": %ld walks, binary32 template differs from lb_walk on %ld\n", N, mismatch);
        printf("  different path %ld (%.2e of walks), of which both exit %ld; same path and exit %ld\n", diff,
               (double)diff / (double)N, diffok, exits);
        stats("all", all);
        const char *lab[4] = {"1 bounce", "2 bounces", "3-4 bounces", "5+ bounces"};
        for (int j = 0; j < 4; ++j) stats(lab[j], same[j]);
        stats("diff. path", other);
        printf("  double against quad, %ld walks: %ld different paths, largest distance %.1e\n", NQ < N ? NQ : N,
               bad_q, qmax);
    }
    return 0;
}
