/* lb_film_reflectance against the characteristic matrix of a lossless film
 * (Born and Wolf, section 1.6), and a film-covered surface's energy. */
#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "../lightbsdf.h"

/* Reflectance from the 2x2 matrix, both polarisations, in double. */
static double matrix(double n1, double nf, double complex n3, double c1, double d, double nm) {
    double s2 = 1.0 - c1 * c1;
    double complex c2 = csqrt((nf - n1) * (nf + n1) + n1 * n1 * c1 * c1) / nf;
    if (cimag(n3) == 0 && creal(n3) * creal(n3) <= n1 * n1 * s2) return 1.0;
    double complex c3 = csqrt((n3 - n1) * (n3 + n1) + n1 * n1 * c1 * c1) / n3;
    double r = 0.0;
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

static float uniform(void) {
    static uint32_t seed = 17;
    seed = 1664525u * seed + 1013904223u;
    return (seed >> 8) * 0x1p-24f;
}

static LbV direction(void) {
    float z = 0.01f + 0.99f * uniform();
    float phi = 6.2831853f * uniform(), t = sqrtf(1 - z * z);
    return lb_v(t * cosf(phi), t * sinf(phi), z);
}

static int opaque(void) {
    double power = 0, recovery = 0, cap = 0, reciprocal = 0;
    for (int i = 0; i < 300000; ++i) {
        float r = i % 10 ? uniform() : (i % 20 ? 1 : 0);
        float c = i % 200 ? uniform() : 1e-4f;
        float nf = i % 23 ? 1 + 2 * uniform() : 1;
        float d = 2000 * uniform();
        float nm = 380 + 400 * uniform();
        float n, k;
        lb_metal_index(r, &n, &k);
        double complex index = n + I * (double)k;
        double f0 = pow(cabs((index - 1) / (index + 1)), 2);
        double got = lb_film_metal(n, k, c, nf, d, nm);
        double ref = matrix(1, nf, index, c, d, nm);
        double thick = lb_film_metal(n, k, c, nf, 100000, nm);
        if (!(got >= 0 && got <= 1 && thick >= 0 && thick <= 1 && isfinite(ref) && isfinite(f0))) return 1;
        power = fmax(power, fabs(got - ref));
        recovery = fmax(recovery, fabs(f0 - fmin(r, .999)));

        LbParams p = {0};
        p.base_weight = 1;
        p.specular_weight = uniform();
        p.specular_ior = 1 + 2 * uniform();
        p.specular_roughness = uniform();
        p.base_metalness = i % 3 ? uniform() : 0;
        p.coat_weight = uniform();
        p.coat_ior = 1.5f;
        p.film.weight = uniform();
        p.film.ior = nf;
        p.film.thickness = d;
        for (int j = 0; j < 3; ++j) {
            p.base_color[j] = r;
            p.coat_color[j] = 1;
            p.film_nm[j] = nm;
        }
        float bound = lb_schlick(lb_spec_f0(&p), c), fs = bound, fm = lb_schlick(r, c);
        lb_film_opaque_f(&p, 0, c, &fs, &fm);
        if (!(fs >= 0 && fs <= 1 && fm >= 0 && fm <= 1 && isfinite(bound))) return 1;
        cap = fmax(cap, fs - bound);

        LbV v = direction();
        LbV x = direction();
        float a[3], b[3];
        LbState state;
        lb_prepare(&p, v, &state);
        lb_eval_terms_mode(&state, x, a, NULL, 1, 1);
        lb_prepare(&p, x, &state);
        lb_eval_terms_mode(&state, v, b, NULL, 1, 1);
        double err = fabs(a[0] * v.z - b[0] * x.z) / (a[0] * v.z + 1e-3);
        if (!isfinite(err)) return 1;
        reciprocal = fmax(reciprocal, err);
    }
    printf("opaque film: matrix %.3g, F0 %.3g, cap excess %.3g, reciprocity %.3g\n",
           power, recovery, cap, reciprocal);
    return power > 2.5e-3 || recovery > 1e-5 || cap > 1e-6 || reciprocal > 1e-4;
}

static int measured(void) {
    LbParams p = {0};
    p.base_metalness = 1;
    p.metal_n[0] = 0.43f;
    p.metal_k[0] = 2.455f;
    p.film_nm[0] = 548.6f;
    p.film = (LbFilm){0.35f, 2.2f, 250, 548.6f, {{0},{0}}, 0, 0, 0};
    double complex index = 0.43 + I * 2.455;
    for (int i = 1; i <= 100; ++i) {
        float c = i / 100.0f, fs = 0;
        float fm = lb_film_metal(p.metal_n[0], p.metal_k[0], c, 1, 0, 550);
        double bare = matrix(1, 1, index, c, 0, 548.6);
        if (!(fabs(fm - bare) < 1e-5)) return 1;
        lb_film_opaque_f(&p, 0, c, &fs, &fm);
        double coated = matrix(1, 2.2, index, c, 250, 548.6);
        if (!(fabs(fm - (0.65 * bare + 0.35 * coated)) < 1e-5)) return 1;
    }
    return 0;
}

static int nested(void) {
    const float media[] = {1.33f, 1.5f, 1.72f}, layers[] = {1.0f, 1.25f, 1.6f, 2.2f};
    double worst = 0;
    for (int a = 0; a < 3; ++a)
    for (int b = 0; b < 3; ++b)
    for (int j = 0; j < 4; ++j)
    for (int i = 1; i <= 128; ++i)
    for (int l = 380; l <= 780; l += 25) {
        LbParams p = {0};
        p.outer_ior = media[a];
        p.specular_ior = media[b];
        p.film = (LbFilm){1, layers[j], 430, (float)l, {{0},{0}}, 0, 0, 0};
        float c = i/128.0f, eta = media[a]/media[b];
        double r = lb_iface(lb_glass_film(&p, 0), eta, c);
        double want = matrix(media[a], layers[j], media[b], c, 430, l);
        if (!(r >= 0 && r <= 1 && isfinite(want))) return 1;
        worst = fmax(worst, fabs(r-want));
        p.film.thickness = 0;
        if (lb_iface(lb_glass_film(&p, 0), eta, c) != lb_fresnel(eta, c)) return 1;
    }
    printf("nested film: matrix %.4g\n", worst);
    return worst > 0.001;
}

/* Compare the old cap and the actual film against the same optical matrix.
 * Keep a high-index control, where the old reserve should still suffice. */
static int grazing(void) {
    const float ns[] = {1.05f, 1.1f, 1.2f, 1.3f, 1.4f, 1.5f, 1.6f, 2, 3};
    const float films[] = {1, 1.05f, 1.1f, 1.2f, 1.33f, 1.4f, 1.5f, 1.8f, 2, 2.2f, 2.5f, 3};
    const float ds[] = {50,100,250,430,800,1200}, wavelengths[] = {380,450,550,650,780};
    double old = 0, now = 0, old2 = 0, now2 = 0;
    int count = 0;
    for (int a = 0; a < 9; ++a)
    for (int b = 0; b < 12; ++b)
    for (int i = 1; i <= 50; ++i)
    for (int j = 0; j < 6; ++j)
    for (int k = 0; k < 5; ++k) {
        float n = ns[a], nf = films[b], c = i/100.0f;
        double ref = matrix(1,nf,n,c,ds[j],wavelengths[k]);
        double e = fmax(lb_f0(n), pow((nf*nf-n)/(nf*nf+n),2));
        double prev = fmax(0, ref-lb_schlick((float)(e+0.02*(1-e)),c));
        LbParams p = {0};
        p.specular_ior = n; p.specular_weight = 1;
        p.film = (LbFilm){1, nf, ds[j], wavelengths[k], {{0},{0}}, 0, 0, 0};
        p.film_nm[0] = wavelengths[k];
        float fs = 0, fm = 0;
        lb_film_opaque_f(&p, 0, c, &fs, &fm);
        if (!(fs >= 0 && fs <= 1 && isfinite(ref))) return 1;
        double err = fabs(fs-ref);
        old = fmax(old,prev); now = fmax(now,err);
        old2 += prev*prev; now2 += err*err; ++count;
    }
    printf("grazing %d: peak %.5g -> %.5g, RMS %.5g -> %.5g\n",
           count,old,now,sqrt(old2/count),sqrt(now2/count));
    return !(old > 0.13 && now < 0.025 && now2 < old2/100);
}

static int film_furnace(void) {
    const float iors[] = {1.05f,1.33f,1.5f}, mu[] = {0.03f,0.2f,0.8f};
    double peak = 0, loss = 0;
    for (int n = 0; n < 3; ++n)
    for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
    for (int k = 0; k < 2; ++k) {
        LbParams p = {0};
        p.base_weight = p.specular_weight = 1;
        p.specular_ior = iors[n];
        p.specular_roughness = 0.5f*j;
        p.film = (LbFilm){1, k ? 2.2f : 1.25f, k ? 430.0f : 80.0f, 550, {{0},{0}}, 0, 0, 0};
        for (int l = 0; l < 3; ++l) {
            p.base_color[l] = 1;
            p.film_nm[l] = 450 + 100*l;
        }
        LbV wo = lb_v(sqrtf(1-mu[i]*mu[i]),0,mu[i]);
        double sum[3] = {0};
        for (int t = 0; t < 16384; ++t) {
            LbSample q;
            float u = uniform(), x = uniform(), y = uniform(), z = uniform();
            if (lb_sample_mode(&p,1,wo,u,x,y,z,1234,&q))
                for (int l = 0; l < 3; ++l) sum[l] += q.weight[l];
        }
        for (int l = 0; l < 3; ++l) {
            if (!(sum[l] >= 0 && isfinite(sum[l]))) return 1;
            peak = fmax(peak,sum[l]/16384);
        }
        float r = lb_f0(p.specular_ior), nf = p.film.ior;
        float e = fmaxf(r,powf((nf*nf-p.specular_ior)/(nf*nf+p.specular_ior),2));
        float old = lb_albedo_upper(lb_alpha(p.specular_roughness),e+0.02f*(1-e),mu[i]);
        loss = fmax(loss,1-old-lb_weights(&p,mu[i]).spec_through);
    }
    printf("film furnace: peak %.5g, largest throughput reduction %.5g\n",peak,loss);
    return peak > 1.01 || peak < 0.5 || loss > 0.17;
}

static int stacks(void) {
    LbStack s = {{1.38f,2.2f,1.45f,1.9f},{92,57,126,53}};
    LbStack empty = {{0},{0}}, one = {{1.38f},{92}};
    double peak = 0;
    for (int i = 1; i <= 100; ++i)
    for (int nm = 380; nm <= 780; nm += 5) {
        float c = i/100.f, c3 = sqrtf(1-(1-c*c)/2.25f);
        float f = lb_stack_power(s,0,1,1.5f,0,c,nm);
        float b = lb_stack_power(s,1,1.5f,1,0,c3,nm);
        if (!(f >= 0 && f <= 1 && b >= 0 && b <= 1)) return 1;
        peak = fmax(peak,fabs(f-b));
        if (!(fabs(lb_stack_power(empty,0,1,1.5f,0,c,nm)-lb_fresnel(1/1.5f,c)) < 1e-5)) return 1;
        if (!(fabs(lb_stack_power(one,0,1,1.5f,0,c,nm)-matrix(1,1.38,1.5,c,92,nm)) < 1e-5)) return 1;
        if (!(fabs(lb_stack_power(one,0,1,.43f,2.455f,c,nm)-matrix(1,1.38,.43+I*2.455,c,92,nm)) < 1e-5)) return 1;
    }
    printf("stack: forward/reverse %.5g\n",peak);
    return peak > 0.0002;
}

int main(void) {
    const float eta[] = {1.0f, 1.0f / 1.5f, 1.5f, 1.0f / 2.4f, 2.4f}, nf[] = {1.0f, 1.2f, 1.4f, 2.0f};
    const float thickness[] = {10.0f, 100.0f, 320.0f, 500.0f, 1500.0f};
    int fail = opaque() + measured() + nested() + grazing() + film_furnace() + stacks(), n = 0;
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
    LbFilm none = {1.0f, 1.4f, 0.0f, 550.0f, {{0},{0}}, 0, 0, 0};
    for (int k = 1; k <= 100; ++k)
        if (lb_iface(none, 1.0f / 1.5f, k / 100.0f) != lb_fresnel(1.0f / 1.5f, k / 100.0f)) ++fail;
    printf(fail ? "FAIL %d\n" : "ok\n", fail);
    return fail != 0;
}
