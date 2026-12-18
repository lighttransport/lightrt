/*
 * The vectors of lightbsdf_kernel_test.c on CUDA: the kernels of lightbsdf.h run
 * on the device and must match the Lean binary32 model bit for bit.
 * Build: nvcc -O2 --fmad=false lightbsdf_kernel_test.cu
 */
#include <stdint.h>
#include <stdio.h>
#define LB_FN static inline __host__ __device__
#define LB_HALF_LEAN /* these check the formula the Lean model replays and bounds */
#include "../lightbsdf.h"

#define ROW 22
#define OUT 11
static const uint32_t vec_flat[] = {
#include "lightbsdf_kernel_vectors.inc"
};

__global__ void run(const uint32_t *in, uint32_t *out, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const uint32_t *w = in + ROW * i;
    float a = lb_u2f(w[0]), eta = lb_u2f(w[6]);
    LbV v = lb_v(lb_u2f(w[1]), lb_u2f(w[2]), lb_u2f(w[3]));
    LbV h = lb_half(a, v, lb_u2f(w[4]), lb_u2f(w[5])), rf = lb_reflect(v, h), rr = lb_refract(eta, v, h);
    float r[OUT] = {h.x, h.y, h.z, rf.x, rf.y, rf.z, rr.x, rr.y, rr.z, lb_fresnel(eta, lb_u2f(w[7])),
                    lb_mask(a, v, lb_u2f(w[8]), lb_u2f(w[9]), lb_u2f(w[10]))};
    for (int k = 0; k < OUT; ++k) out[OUT * i + k] = lb_f2u(r[k]);
}

#define WALK_ROW 13
static const uint32_t walk_flat[] = {
#include "lightbsdf_walk_vectors.inc"
};

/* out: ok wi bounces crossings seed */
__global__ void run_walk(const uint32_t *in, uint32_t *out, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const uint32_t *w = in + WALK_ROW * i;
    uint32_t seed = w[5], *r = out + 7 * i;
    LbWalk o;
    int ok = lb_walk(lb_u2f(w[0]), lb_u2f(w[4]), lb_v(lb_u2f(w[1]), lb_u2f(w[2]), lb_u2f(w[3])), &seed, &o);
    r[0] = ok;
    r[1] = ok ? lb_f2u(o.wi.x) : 0;
    r[2] = ok ? lb_f2u(o.wi.y) : 0;
    r[3] = ok ? lb_f2u(o.wi.z) : 0;
    r[4] = o.bounces;
    r[5] = o.crossings;
    r[6] = seed;
}

static int check_walk(void) {
    int n = (int)(sizeof walk_flat / sizeof walk_flat[0] / WALK_ROW);
    uint32_t *din, *dout;
    static uint32_t out[7 * 4096];
    if (n > 4096 || cudaMalloc(&din, sizeof walk_flat) || cudaMalloc(&dout, 7 * n * sizeof *dout)) return 2;
    cudaMemcpy(din, walk_flat, sizeof walk_flat, cudaMemcpyHostToDevice);
    run_walk<<<(n + 63) / 64, 64>>>(din, dout, n);
    if (cudaDeviceSynchronize() || cudaMemcpy(out, dout, 7 * n * sizeof *out, cudaMemcpyDeviceToHost)) return 2;
    int bad = 0;
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 7; ++k)
            if (out[7 * i + k] != walk_flat[WALK_ROW * i + 6 + k]) ++bad;
    printf("walk vectors on CUDA: %d rows, %d of %d words differ\n", n, bad, 7 * n);
    return bad != 0;
}

int main(void) {
    int n = (int)(sizeof vec_flat / sizeof vec_flat[0] / ROW);
    uint32_t *din, *dout;
    static uint32_t out[OUT * 4096];
    if (n > 4096 || cudaMalloc(&din, sizeof vec_flat) || cudaMalloc(&dout, OUT * n * sizeof *dout)) return 2;
    cudaMemcpy(din, vec_flat, sizeof vec_flat, cudaMemcpyHostToDevice);
    run<<<(n + 63) / 64, 64>>>(din, dout, n);
    if (cudaDeviceSynchronize() || cudaMemcpy(out, dout, OUT * n * sizeof *out, cudaMemcpyDeviceToHost)) return 2;
    int bad = 0;
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < OUT; ++k)
            if (out[OUT * i + k] != vec_flat[ROW * i + 11 + k]) ++bad;
    printf("model vectors on CUDA: %d rows, %d of %d words differ\n", n, bad, OUT * n);
    return check_walk() || bad != 0;
}
