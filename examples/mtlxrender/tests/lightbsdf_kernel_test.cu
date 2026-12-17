/*
 * The vectors of lightbsdf_kernel_test.c on CUDA: the kernels of lightbsdf.h run
 * on the device and must match the Lean binary32 model bit for bit.
 * Build: nvcc -O2 --fmad=false lightbsdf_kernel_test.cu
 */
#include <stdint.h>
#include <stdio.h>
#define LB_FN static inline __host__ __device__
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
    return bad != 0;
}
