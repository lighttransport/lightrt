/*
 * LightHairBSDF (light_hair.h, double) on CUDA against the same code on the host: lh_geometry, lh_eval
 * (three wavelengths and the pdf) and lh_sample (the direction for fixed random numbers) at random
 * parameters and geometry. Device and host libm round differently, so a small relative error is allowed.
 * Uses 8 blocks (a quarter of the SMs of a 46-SM GPU).
 * Build: nvcc -O2 --fmad=false light_hair_kernel_test.cu
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#define LH_FN static inline __host__ __device__
#include "../light_hair.h"

#define N 65536
struct Row { LhParams p; double T[3], wo[3], wi[3], h, u[4]; float nm[3]; };
struct Res { float v[3]; double pdf, wi[3]; int ok; };

__host__ __device__ static void run(const Row *r, Res *o) {
    LhGeo G = lh_geometry(&r->p, r->T, r->wo, r->h);
    o->pdf = lh_eval(&r->p, &G, r->wi, r->nm, 3, o->v);
    o->ok = lh_sample(&r->p, &G, r->u[0], r->u[1], r->u[2], r->u[3], o->wi);
}
__global__ void kern(const Row *rows, Res *res, int n) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += gridDim.x * blockDim.x) run(&rows[i], &res[i]);
}
static uint64_t S = 99;
static double U(void) { S = S * 6364136223846793005ULL + 1442695040888963407ULL; return ((S >> 11) + 0.5) / 9007199254740992.0; }
static void sph(double v[3]) { double z = 2 * U() - 1, ph = 2 * LH_PI * U(), s = sqrt(1 - z * z); v[0] = s * cos(ph); v[1] = s * sin(ph); v[2] = z; }
int main(void) {
    int dev = 0;
    if (cudaGetDeviceCount(&dev) != cudaSuccess || dev == 0) { puts("no CUDA device, skipped"); return 0; }
    static Row rows[N]; static Res hres[N], dres[N];
    for (int i = 0; i < N; ++i) {
        LhParams *p = &rows[i].p;
        lh_default(p);
        p->ior = 1.4 + 0.3 * U(); p->vR = 0.01 + 0.29 * U(); p->sR = 0.05 + 0.45 * U(); p->vTT = 0.01 + 0.29 * U();
        p->sTT = 0.05 + 0.45 * U(); p->vTRT = 0.01 + 0.29 * U(); p->sTRT = 0.05 + 0.45 * U(); p->cuticle = 0.45 + 0.1 * U();
        p->eumelanin = 4 * U() * U(); p->pheomelanin = 2 * U() * U();
        if (i % 4 == 0) for (int k = 0; k < 9; ++k) p->dye[k] = 1.5 * U();
        if (i % 2) { p->medulla = 0.5 * U(); p->medulla_scatter = 60 * U(); p->medulla_melanin = U(); }
        if (i % 3 == 0) p->voids = 5 * U();
        p->g = 0.8 * U();
        if (i % 5 == 1) p->aspect = 0.5 + 0.5 * U();
        if (i % 7 == 3) p->facet_shifts = 1;
        sph(rows[i].T); sph(rows[i].wo); sph(rows[i].wi);
        rows[i].h = 1.98 * U() - 0.99;
        for (int k = 0; k < 4; ++k) rows[i].u[k] = U();
        for (int k = 0; k < 3; ++k) rows[i].nm[k] = (float)(380 + 400 * U());
        run(&rows[i], &hres[i]);
    }
    Row *dr; Res *dd;
    cudaMalloc(&dr, sizeof rows); cudaMalloc(&dd, sizeof dres);
    cudaMemcpy(dr, rows, sizeof rows, cudaMemcpyHostToDevice);
    kern<<<8, 128>>>(dr, dd, N);
    if (cudaDeviceSynchronize() != cudaSuccess) { puts("FAIL: kernel"); return 1; }
    cudaMemcpy(dres, dd, sizeof dres, cudaMemcpyDeviceToHost);
    double ev = 0, ep = 0, ew = 0; int okd = 0;
    for (int i = 0; i < N; ++i) {
        const Res *a = &hres[i], *b = &dres[i];
        double sc = fmax(fabs(a->v[0]), fmax(fabs(a->v[1]), fabs(a->v[2])));
        for (int k = 0; k < 3; ++k) ev = fmax(ev, fabs(a->v[k] - b->v[k]) / fmax(fabs(a->v[k]), 1e-3 * sc + 1e-12));
        ep = fmax(ep, fabs(a->pdf - b->pdf) / fmax(fabs(a->pdf), 1e-9));
        okd += a->ok != b->ok;
        if (a->ok && b->ok) for (int k = 0; k < 3; ++k) ew = fmax(ew, fabs(a->wi[k] - b->wi[k]));
    }
    printf("%d rows: eval max relative %.3e, pdf %.3e, sampled direction max abs %.3e, ok mismatches %d\n", N, ev, ep, ew, okd);
    int bad = !(ev < 1e-6 && ep < 1e-9 && ew < 1e-9 && okd == 0);
    puts(bad ? "FAIL" : "ok (eval 1e-6 in float output, pdf and directions 1e-9)");
    return bad;
}
