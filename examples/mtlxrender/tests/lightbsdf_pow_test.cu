/*
 * lb_pow of lightbsdf.h compiled for CUDA: the 600 vectors of lightbsdf_pow_vectors.inc (the Lean
 * model) must come out bit for bit, as on the CPU (lightbsdf_pow_test.c), plus a sweep that
 * compares the device against the host. Build:
 *   nvcc -O3 --fmad=false -Xcompiler -ffp-contract=off -I.. lightbsdf_pow_test.cu
 * (HIP builds the same source through hip_cuda_compat.h; it has not been run.)
 */
#define LB_FN static inline __host__ __device__
#include <stdint.h>
#include <stdio.h>
#include <cuda_runtime.h>
#include "../lightbsdf.h"

static const uint32_t vec_flat[] = {
#include "lightbsdf_pow_vectors.inc"
};

__global__ void run(const uint32_t *in, uint32_t *out, long n, int stride) {
    long i = blockIdx.x * (long)blockDim.x + threadIdx.x;
    if (i >= n) return;
    out[i] = lb_f2u(lb_pow(lb_u2f(in[i * stride]), lb_u2f(in[i * stride + 1])));
}

int main() {
    long n = sizeof vec_flat / sizeof vec_flat[0] / 3;
    uint32_t *din, *dout;
    cudaMalloc(&din, sizeof vec_flat);
    cudaMalloc(&dout, n * 4);
    cudaMemcpy(din, vec_flat, sizeof vec_flat, cudaMemcpyHostToDevice);
    run<<<(n + 127) / 128, 128>>>(din, dout, n, 3);
    uint32_t *out = (uint32_t *)malloc(n * 4);
    cudaMemcpy(out, dout, n * 4, cudaMemcpyDeviceToHost);
    int bad = 0;
    for (long i = 0; i < n; ++i) bad += out[i] != vec_flat[3 * i + 2];
    printf("CUDA vs Lean model: %ld vectors, %d mismatches\n", n, bad);

    long m = 20000000;
    uint32_t *hin = (uint32_t *)malloc(m * 8), *hout = (uint32_t *)malloc(m * 4);
    uint64_t s = 88172645463325252ull;
    for (long i = 0; i < m; ++i) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double a = (double)(s >> 11) * 0x1p-53;
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        double b = (double)(s >> 11) * 0x1p-53;
        hin[2 * i] = lb_f2u((float)exp2(-60.0 * a));
        hin[2 * i + 1] = lb_f2u((float)((b - 0.5) * 20.0));
    }
    uint32_t *d2, *d3;
    cudaMalloc(&d2, m * 8);
    cudaMalloc(&d3, m * 4);
    cudaMemcpy(d2, hin, m * 8, cudaMemcpyHostToDevice);
    run<<<(m + 255) / 256, 256>>>(d2, d3, m, 2);
    cudaMemcpy(hout, d3, m * 4, cudaMemcpyDeviceToHost);
    long diff = 0;
    for (long i = 0; i < m; ++i)
        diff += hout[i] != lb_f2u(lb_pow(lb_u2f(hin[2 * i]), lb_u2f(hin[2 * i + 1])));
    printf("CUDA vs CPU sweep: %ld of %ld results differ\n", diff, m);
    return bad || diff;
}
