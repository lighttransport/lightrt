/*
 * Error of lb_half (binary32) against the same construction in long double (exact normalizations,
 * square root and sin/cos). Measured behaviour, not a proof: for each roughness a, view direction
 * and random (u, w) it reports the largest distance between the two unit vectors, binned by
 * m = |(a h.x, a h.y, h.z)| (the length of the vector that the last lb_normalize divides by), and
 * the largest distance times m, which is what an absolute error of the input contributes.
 * It also checks the bound proved in LightBsdfHalfRel.lean (lb_half_error), with u = 2^-24:
 *   dist(lb_half, qstar / |qstar|) <= 5.1 u + 2 sqrt(3) (1/500 + 2.1 u) / m, m = |qstar|,
 * and reports the largest fraction of the bound reached.
 * Build: cc -O2 -ffp-contract=off -std=c11 lightbsdf_half_err.c -lm. Exit status 1 if the bound fails.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LB_HALF_LEAN /* these check the formula the Lean model replays and bounds */
#include "../lightbsdf.h"

typedef long double ld;

static void ref_half(ld a, ld vx, ld vy, ld vz, ld u, ld w, ld out[3], ld *m) {
    /* the proved bound (LightBsdfHalfRel.lean) is relative to the binary32-rounded stretched view */
    ld px = (float)(a * vx), py = (float)(a * vy), pz = vz, n = sqrtl(px * px + py * py + pz * pz);
    ld sx = px / n, sy = py / n, sz = pz / n;
    ld z = (1 - w) * (1 + sz) - sz;
    ld r = sqrtl(fmaxl(0, 1 - z * z));
    ld phi = 2 * 3.14159265358979323846264338327950288L * u;
    ld hx = r * cosl(phi) + sx, hy = r * sinl(phi) + sy, hz = z + sz;
    ld qx = a * hx, qy = a * hy, qz = fmaxl(hz, 0);
    ld l = sqrtl(qx * qx + qy * qy + qz * qz);
    *m = l;
    if (l > 0) { out[0] = qx / l; out[1] = qy / l; out[2] = qz / l; } else { out[0] = out[1] = 0; out[2] = 1; }
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 4000000;
    const double u24 = 0x1p-24;
    const double mb[] = {0, 1e-4, 1e-3, 1e-2, 1e-1, 0.5, 4};
    const int nb = 6;
    const double alphas[] = {0.05, 0.2, 0.5, 1.0};
    int fail = 0;
    double worst_frac = 0;
    uint64_t s = 88172645463325252ull;
#define RND(x) do { s ^= s << 13; s ^= s >> 7; s ^= s << 17; x = (double)(s >> 11) * 0x1p-53; } while (0)
    for (int ai = 0; ai < 4; ++ai) {
        double worst[6] = {0}, worst_m[6] = {0}; long cnt[6] = {0};
        for (long i = 0; i < n; ++i) {
            double c, t, uu, ww;
            RND(c); RND(t); RND(uu); RND(ww);
            double cz = i % 3 == 0 ? 1e-3 + c * (1 - 1e-3) : (i % 3 == 1 ? c * c : 1 - c * c * 0.999);
            if (cz < 1e-6) cz = 1e-6;
            double sx = sqrt(fmax(0, 1 - cz * cz)), ph = 2 * 3.14159265358979323846 * t;
            float vx = (float)(sx * cos(ph)), vy = (float)(sx * sin(ph)), vz = (float)cz;
            float uf = (float)uu, wf = (float)ww;
            LbV h = lb_half((float)alphas[ai], lb_v(vx, vy, vz), uf, wf);
            ld ref[3], m;
            ref_half((ld)(float)alphas[ai], vx, vy, vz, uf, wf, ref, &m);
            ld dx = h.x - ref[0], dy = h.y - ref[1], dz = h.z - ref[2];
            double e = (double)sqrtl(dx * dx + dy * dy + dz * dz);
            double bound = (double)(5.1L * u24 + 2.0L * sqrtl(3.0L) * (1.0L / 500 + 2.1L * u24) / m);
            if (m > 0 && e > bound) { if (fail < 5) printf("VIOLATION a=%g e=%.3g bound=%.3g m=%.3g\n", alphas[ai], e, bound, (double)m); fail = 1; }
            if (m > 0 && e / bound > worst_frac) worst_frac = e / bound;
            int bi = 0; while (bi < nb - 1 && m >= mb[bi + 1]) ++bi;
            ++cnt[bi];
            if (e > worst[bi]) worst[bi] = e;
            if (e * m > worst_m[bi]) worst_m[bi] = e * m;
        }
        printf("a=%.2f:", alphas[ai]);
        for (int b = 0; b < nb; ++b)
            if (cnt[b]) printf(" m[%g,%g) n=%ld err %.1fu err*m %.1fu |", mb[b], mb[b + 1], cnt[b], worst[b] / u24, worst_m[b] / u24);
        printf("\n");
    }
    printf("largest fraction of the proved bound: %.3g\n", worst_frac);
    return fail;
}
