/* lb_film_reflectance against the characteristic matrix of a lossless film
 * (Born and Wolf, section 1.6), and a film-covered surface's energy. */
#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "../lightbsdf.h"

/* Reflectance from the 2x2 matrix, both polarisations, in double. */
static double matrix(double n1, double nf, double n3, double c1, double d, double nm) {
    double s2 = 1.0 - c1 * c1;
    double complex c2 = csqrt(1.0 - n1 * n1 * s2 / (nf * nf));
    double k3 = 1.0 - n1 * n1 * s2 / (n3 * n3);
    if (k3 <= 0.0) return 1.0;
    double c3 = sqrt(k3), r = 0.0;
    double complex delta = 2.0 * 3.14159265358979323846 * nf * d * c2 / nm;
    for (int pol = 0; pol < 2; ++pol) {
        double complex p1 = pol ? n1 / c1 : n1 * c1, p2 = pol ? nf / c2 : nf * c2, p3 = pol ? n3 / c3 : n3 * c3;
        double complex m11 = ccos(delta), m12 = -I * csin(delta) / p2, m21 = -I * p2 * csin(delta), m22 = ccos(delta);
        double complex a = (m11 + m12 * p3) * p1, b = m21 + m22 * p3;
        double complex amp = (a - b) / (a + b);
        r += 0.5 * creal(amp * conj(amp));
    }
    return r;
}

int main(void) {
    const float eta[] = {1.0f, 1.0f / 1.5f, 1.5f, 1.0f / 2.4f, 2.4f}, nf[] = {1.0f, 1.2f, 1.4f, 2.0f};
    const float thickness[] = {10.0f, 100.0f, 320.0f, 500.0f, 1500.0f};
    int fail = 0, n = 0;
    double worst = 0.0;
    for (int e = 0; e < 5; ++e)
    for (int f = 0; f < 4; ++f)
    for (int t = 0; t < 5; ++t)
    for (float nm = 380.0f; nm <= 780.0f; nm += 25.0f)
    for (int k = 0; k <= 200; ++k) {
        float c = k == 0 ? 1e-4f : (float)k / 200.0f;
        double n1 = eta[e] > 1.0f ? eta[e] : 1.0, n3 = eta[e] > 1.0f ? 1.0 : 1.0 / eta[e];
        double s2 = 1.0 - (double)c * c;
        /* the matrix form divides by zero exactly on a critical angle */
        if (fabs(1.0 - n1 * n1 * s2 / (n3 * n3)) < 1e-3 || fabs(1.0 - n1 * n1 * s2 / ((double)nf[f] * nf[f])) < 1e-3)
            continue;
        double want = n1 * sqrt(s2) >= nf[f] ? 1.0 : matrix(n1, nf[f], n3, c, thickness[t], nm);
        double got = lb_film_reflectance(eta[e], c, nf[f], thickness[t], nm), err = fabs(got - want);
        if (err > worst) worst = err;
        if (!(got >= 0.0 && got <= 1.0)) ++fail;
        ++n;
    }
    printf("film reflectance: %d cases, worst absolute difference %.2g\n", n, worst);
    if (!(worst < 1e-4)) ++fail;
    /* no thickness: the bare interface */
    LbFilm none = {1.0f, 1.4f, 0.0f, 550.0f};
    for (int k = 1; k <= 100; ++k)
        if (lb_iface(none, 1.0f / 1.5f, k / 100.0f) != lb_fresnel(1.0f / 1.5f, k / 100.0f)) ++fail;
    printf(fail ? "FAIL %d\n" : "ok\n", fail);
    return fail != 0;
}
