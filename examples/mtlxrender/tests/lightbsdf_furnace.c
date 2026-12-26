/*
 * Sampled directional albedo of LightBSDF: must not exceed one. Also checks
 * that the sampler and lb_eval agree: a second estimator of the same albedo
 * from uniform directions.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "lightbsdf.h"

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static float range(void) { return -0.2f + 1.4f * rnd(); }

static void albedo(const LbParams *p, LbV wo, int n, double mean[3], double err[3]) {
    double s[3] = {0}, q[3] = {0};
    for (int k = 0; k < n; ++k) {
        LbSample b;
        float r0 = rnd(), r1 = rnd(), r2 = rnd(), r3 = rnd();
        if (!lb_sample(p, wo, r0, r1, r2, r3, (uint32_t)(rnd() * 16777216.0f), &b)) continue;
        for (int i = 0; i < 3; ++i) { s[i] += b.weight[i]; q[i] += (double)b.weight[i] * b.weight[i]; }
    }
    for (int i = 0; i < 3; ++i) {
        mean[i] = s[i] / n;
        err[i] = sqrt(fmax(0.0, q[i] / n - mean[i] * mean[i]) / n);
    }
}

static void uniform_albedo(const LbParams *p, LbV wo, int n, double mean[3], double err[3]) {
    double s[3] = {0}, q[3] = {0};
    for (int k = 0; k < n; ++k) {
        float z = 2.0f * rnd() - 1.0f, phi = 2.0f * LB_PI * rnd();
        float r = sqrtf(fmaxf(0.0f, 1.0f - z * z)), out[3];
        lb_eval(p, wo, lb_v(r * cosf(phi), r * sinf(phi), z), out);
        for (int i = 0; i < 3; ++i) {
            double x = 4.0 * 3.14159265358979323846 * out[i];
            s[i] += x; q[i] += x * x;
        }
    }
    for (int i = 0; i < 3; ++i) {
        mean[i] = s[i] / n;
        err[i] = sqrt(fmax(0.0, q[i] / n - mean[i] * mean[i]) / n);
    }
}

static void random_params(LbParams *p) {
    p->base_weight = range(); p->base_metalness = range(); p->specular_weight = range();
    p->specular_roughness = range(); p->specular_ior = 0.8f + 2.6f * rnd();
    p->transmission_weight = range(); p->transmission_depth = rnd() < 0.5f ? 0.0f : 1.0f;
    p->subsurface_weight = range(); p->coat_weight = range(); p->coat_roughness = range();
    p->coat_ior = 0.8f + 2.6f * rnd(); p->thin_walled = rnd() < 0.3f;
    p->compensate = 0;
    p->film.weight = p->film.ior = p->film.thickness = p->film.nm = 0.0f;
    for (int i = 0; i < 3; ++i) {
        p->base_color[i] = range(); p->transmission_color[i] = range();
        p->subsurface_color[i] = range(); p->coat_color[i] = range();
    }
}

int main(void) {
    int fail = 0;
    double largest = 0.0, loss = 0.0, worst = 0.0;
    int white_n = 0;
    for (int m = 0; m < 400; ++m) {
        LbParams p;
        random_params(&p);
        float mu = m % 4 == 0 ? 0.002f + 0.05f * rnd() : 0.002f + 0.998f * rnd();
        LbV wo = lb_v(sqrtf(1.0f - mu * mu), 0.0f, rnd() < 0.3f ? -mu : mu);
        double mean[3], err[3];
        albedo(&p, wo, 20000, mean, err);
        for (int i = 0; i < 3; ++i) {
            if (mean[i] > largest) largest = mean[i];
            if (!(mean[i] <= 1.0 + 4.0 * err[i] + 1e-5)) {
                ++fail;
                printf("FAIL energy material %d channel %d: %f +- %f\n", m, i, mean[i], err[i]);
            }
        }
        /* all colours white: any deficit is model loss */
        for (int i = 0; i < 3; ++i)
            p.base_color[i] = p.transmission_color[i] = p.subsurface_color[i] = p.coat_color[i] = 1.0f;
        p.base_weight = p.specular_weight = 1.0f;
        if (mu >= 0.1f) {
            albedo(&p, wo, 4000, mean, err);
            loss += 1.0 - mean[0]; ++white_n;
            if (1.0 - mean[0] > worst) worst = 1.0 - mean[0];
        }
    }
    printf("400 random materials: largest albedo %.4f; white loss mean %.3f worst %.3f (mu >= 0.1)\n",
           largest, loss / white_n, worst);

    /* sampler against evaluation, rough materials where uniform directions converge */
    for (int m = 0; m < 40; ++m) {
        LbParams p;
        random_params(&p);
        p.specular_roughness = 0.6f + 0.4f * rnd();
        p.coat_roughness = 0.6f + 0.4f * rnd();
        float mu = 0.2f + 0.8f * rnd();
        LbV wo = lb_v(sqrtf(1.0f - mu * mu), 0.0f, rnd() < 0.3f ? -mu : mu);
        double a[3], ea[3], b[3], eb[3];
        albedo(&p, wo, 200000, a, ea);
        uniform_albedo(&p, wo, 2000000, b, eb);
        for (int i = 0; i < 3; ++i)
            if (!(fabs(a[i] - b[i]) <= 5.0 * sqrt(ea[i] * ea[i] + eb[i] * eb[i]) + 2e-3)) {
                ++fail;
                printf("FAIL pdf material %d channel %d: sampled %f evaluated %f\n", m, i, a[i], b[i]);
            }
    }
    /* white thick glass with the walk: no gain, little loss, and its evaluated
     * single-scatter reflection is the sampled one */
    double plain_sum = 0.0, walk_sum = 0.0, top = 0.0, low = 1.0, refl_err = 0.0;
    for (int m = 0; m < 300; ++m) {
        LbParams p = {0};
        p.specular_weight = 1.0f; p.transmission_weight = 1.0f; p.transmission_depth = 1.0f;
        for (int i = 0; i < 3; ++i) p.transmission_color[i] = p.coat_color[i] = 1.0f;
        p.specular_ior = 1.05f + 1.95f * rnd();
        p.specular_roughness = m % 7 == 0 ? 1.0f : rnd();
        float mu = m % 5 == 0 ? 0.01f + 0.1f * rnd() : 0.05f + 0.95f * rnd();
        LbV wo = lb_v(sqrtf(1.0f - mu * mu), 0.0f, rnd() < 0.5f ? -mu : mu);
        double a[3], ea[3], b[3], eb[3];
        albedo(&p, wo, 100000, a, ea);
        p.compensate = 1;
        albedo(&p, wo, 100000, b, eb);
        plain_sum += a[0]; walk_sum += b[0];
        if (b[0] > top) top = b[0];
        if (b[0] < low) low = b[0];
        if (!(b[0] <= 1.0 + 1e-6) || !(b[0] >= a[0] - 5.0 * (ea[0] + eb[0]) - 1e-4)) {
            ++fail;
            printf("FAIL walk %d: %f without, %f with +- %f\n", m, a[0], b[0], eb[0]);
        }
        if (m < 30) {
            /* one-bounce reflection: frequency of the walk against lb_eval */
            p.specular_roughness = 0.6f + 0.4f * rnd();
            const int n = 1000000;
            double got = 0.0, want = 0.0;
            for (int k = 0; k < n; ++k) {
                float r0 = rnd(), r1 = rnd(), r2 = rnd(), r3 = rnd();
                LbSample q;
                if (lb_sample(&p, wo, r0, r1, r2, r3, (uint32_t)(rnd() * 16777216.0f), &q) &&
                    !q.delta)
                    got += q.weight[0];
                float z = rnd(), phi = 6.2831853f * rnd(), r = sqrtf(1.0f - z * z), out[3];
                lb_eval(&p, wo, lb_v(r * cosf(phi), r * sinf(phi), wo.z < 0.0f ? -z : z), out);
                want += out[0] * 6.2831853f;
            }
            double err = fabs(got - want) / n;
            if (err > refl_err) refl_err = err;
            if (!(err <= 3e-3)) {
                ++fail;
                printf("FAIL reflection %d: walk %f eval %f\n", m, got / n, want / n);
            }
        }
    }
    printf("300 thick glasses: mean albedo %.4f -> %.4f with the walk, range %.4f..%.4f, "
           "reflection error %.2g\n", plain_sum / 300, walk_sum / 300, low, top, refl_err);
    printf("%d failures\n", fail);
    return fail != 0;
}
