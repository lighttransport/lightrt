/*
 * lbs_eval and lbs_sample of lightbsdf_spectral.h on CUDA against the same code on the host.
 * lightbsdf.h's own kernels are bit-exact on both sides; the spectrum8 decode uses cosf, which
 * the device and the host libm round differently, so the comparison allows a small relative
 * error; every fifth row has the skin subsurface albedo on (skin.h), half of those under a full
 * coat seen at a grazing-strip cosine. Uses 8 blocks (a quarter of the SMs of a 46-SM GPU).
 * Build: nvcc -O2 --fmad=false -DSP_NO_TABLES lightbsdf_spectral_kernel_test.cu
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LB_FN static inline __host__ __device__
#define SP_FN static inline __host__ __device__
#define SP_NO_TABLES
#include "../lightbsdf_spectral.h"

#define N 2048

struct Row {
    LbsParams p;
    LbV wo, wi;
    float nm[3], r[4];
    uint32_t seed;
};
struct Res {
    float eval[3], pdf;
    float w[3], spdf, wi[3];
    int ok, transmitted, delta;
};

__host__ __device__ static void run_row(const Row *row, Res *o) {
    o->pdf = lbs_eval(&row->p, row->wo, row->wi, row->nm, o->eval);
    LbSample s;
    o->ok = lbs_sample(&row->p, row->wo, row->r[0], row->r[1], row->r[2], row->r[3], row->seed, row->nm, &s);
    if (o->ok) {
        for (int i = 0; i < 3; ++i) o->w[i] = s.weight[i];
        o->spdf = s.pdf; o->wi[0] = s.wi.x; o->wi[1] = s.wi.y; o->wi[2] = s.wi.z;
        o->transmitted = s.transmitted; o->delta = s.delta;
    }
}

__global__ void kernel(const Row *in, Res *out) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < N; i += gridDim.x * blockDim.x) {
        memset(&out[i], 0, sizeof out[i]);
        run_row(&in[i], &out[i]);
    }
}

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static void colour(float c[8]) {
    c[0] = 0.2f + 0.6f * rnd();
    for (int k = 1; k < 8; ++k) c[k] = (rnd() - 0.5f) * 0.4f / (float)k;
}

int main(void) {
    static Row rows[N];
    static Res host[N], dev[N];
    const float B[3] = {1.03961212f, 0.231792344f, 1.01046945f}, C[3] = {0.00600069867f, 0.0200179144f, 103.560653f};
    for (int i = 0; i < N; ++i) {
        Row *r = &rows[i];
        memset(r, 0, sizeof *r);
        LbsParams *p = &r->p;
        p->base_weight = rnd(); p->base_metalness = rnd() < 0.3f ? rnd() : 0.0f;
        p->specular_weight = rnd(); p->specular_roughness = rnd(); p->specular_ior = 1.05f + 1.95f * rnd();
        p->transmission_weight = rnd() < 0.4f ? rnd() : 0.0f; p->transmission_depth = rnd() < 0.5f ? 0.0f : 1.0f;
        p->subsurface_weight = rnd() < 0.3f ? rnd() : 0.0f;
        p->coat_weight = rnd() < 0.4f ? rnd() : 0.0f; p->coat_roughness = rnd(); p->coat_ior = 1.05f + 1.95f * rnd();
        p->thin_walled = rnd() < 0.3f;
        colour(p->base_color); colour(p->transmission_color); colour(p->subsurface_color); colour(p->coat_color);
        if (i % 3 == 0) for (int k = 0; k < 3; ++k) { p->specular_b[k] = B[k]; p->specular_c[k] = C[k]; }
        if (i % 4 == 1) {
            p->fluor_yield = rnd(); colour(p->fluor_excitation); colour(p->fluor_emission);
            for (int k = 0; k < 8; ++k) { p->fluor_excitation[k] = fabsf(p->fluor_excitation[k]) * 0.5f; p->fluor_emission[k] = fabsf(p->fluor_emission[k]); }
        }
        if (i % 5 == 2) { /* skin subsurface: pow/sqrt and the __constant__ tables on the device */
            p->subsurface_weight = 0.3f + 0.7f * rnd();
            p->skin.weight = rnd() < 0.5f ? 1.0f : rnd(); p->skin.melanin = 0.002f + 0.4f * rnd() * rnd();
            p->skin.eumelanin = rnd(); p->skin.epidermis = 10.0f + 140.0f * rnd();
            p->skin.blood = 0.002f + 0.078f * rnd(); p->skin.oxygen = 0.5f + 0.5f * rnd();
        }
        /* half of the skin rows: full coat weight with the view on the grazing strip
         * [1/16384, 1/32], where the coat's own certified pass reaches the skin */
        if (i % 7 == 3) { /* a thin film on the glass */
            p->film_weight = rnd() < 0.5f ? 1.0f : rnd(); p->film_ior = 1.0f + rnd(); p->film_thickness = 50.0f + 1000.0f * rnd();
        }
        int coat_strip = i % 10 == 2;
        if (coat_strip) p->coat_weight = 1.0f;
        lbs_prepare(p);
        float mu = coat_strip ? 0.03125f * exp2f(-9.0f * rnd()) : 0.02f + 0.98f * rnd(), z = 2.0f * rnd() - 1.0f, phi = 6.2831853f * rnd(), q = sqrtf(fmaxf(0.0f, 1.0f - z * z));
        r->wo = lb_v(sqrtf(1.0f - mu * mu), 0.0f, rnd() < 0.3f ? -mu : mu);
        r->wi = lb_v(q * cosf(phi), q * sinf(phi), z);
        for (int k = 0; k < 3; ++k) r->nm[k] = 380.0f + 400.0f * rnd();
        for (int k = 0; k < 4; ++k) r->r[k] = rnd();
        r->seed = (uint32_t)(rnd() * 16777216.0f);
        memset(&host[i], 0, sizeof host[i]);
        run_row(r, &host[i]);
    }
    Row *din; Res *dout;
    if (cudaMalloc(&din, sizeof rows) || cudaMalloc(&dout, sizeof dev)) return 2;
    cudaMemcpy(din, rows, sizeof rows, cudaMemcpyHostToDevice);
    kernel<<<8, 256>>>(din, dout);
    if (cudaDeviceSynchronize() || cudaMemcpy(dev, dout, sizeof dev, cudaMemcpyDeviceToHost)) return 2;
    int flips = 0, bad = 0;
    double worst = 0.0;
    for (int i = 0; i < N; ++i) {
        const Res *h = &host[i], *d = &dev[i];
        float a[7] = {h->eval[0], h->eval[1], h->eval[2], h->pdf, 0, 0, 0}, b[7] = {d->eval[0], d->eval[1], d->eval[2], d->pdf, 0, 0, 0};
        int m = 4;
        if (h->ok != d->ok) { ++flips; continue; }
        if (h->ok) {
            if (h->transmitted != d->transmitted || h->delta != d->delta) { ++flips; continue; }
            for (int k = 0; k < 3; ++k) { a[m] = h->w[k]; b[m++] = d->w[k]; }
        }
        for (int k = 0; k < m; ++k) {
            double e = fabs((double)a[k] - b[k]) / (1e-3 + fabs((double)a[k]));
            if (e > worst) worst = e;
            if (!(e < 2e-4)) { ++bad; break; }
        }
    }
    printf("spectral BSDF on CUDA: %d rows, %d differ beyond 2e-4, %d sample-branch flips, worst relative difference %.2g\n",
           N, bad, flips, worst);
    return bad != 0 || flips > 2;
}
