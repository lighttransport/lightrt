/*
 * Wave diffraction (EXT-006, lightbsdf_wave.h) on CUDA against the same code on the host:
 * evaluation, sampling and pdf, first and all orders, metal and coat. 8 blocks, a quarter
 * of the SMs of a 46-SM GPU.
 * Build: nvcc -O2 --fmad=false -DSP_NO_TABLES lightbsdf_wave_kernel_test.cu
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LB_FN static inline __host__ __device__
#define SP_FN static inline __host__ __device__
#define SP_NO_TABLES
#include "../lightbsdf_wave.h"
#include "lightbsdf_wave_rows.h"

#define N 65536

__host__ __device__ static void run_row(const WaveRow *r, float *o) {
    for (int k = 0; k < WAVE_RES; ++k) o[k] = 0.0f;
    o[3] = lbs_wave_eval(&r->p, r->w, r->wo, r->wi, r->nm, o);
    LbSample s;
    if (!lbs_wave_sample(&r->p, r->w, r->wo, r->r[0], r->r[1], r->r[2], r->r[3], r->seed, r->nm, &s)) return;
    o[4] = 1.0f;
    for (int k = 0; k < 3; ++k) o[5 + k] = s.weight[k];
    o[8] = s.pdf; o[9] = s.wi.x; o[10] = s.wi.y; o[11] = s.wi.z;
    o[12] = (float)s.transmitted; o[13] = (float)s.delta;
}
__global__ void kernel(const WaveRow *in, float *out) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < N; i += gridDim.x * blockDim.x)
        run_row(&in[i], out + (size_t)i * WAVE_RES);
}

int main(void) {
    WaveRow *rows = (WaveRow *)malloc(N * sizeof *rows), *din;
    size_t bytes = (size_t)N * WAVE_RES * sizeof(float);
    float *host = (float *)malloc(bytes), *dev = (float *)malloc(bytes), *dout;
    for (int i = 0; i < N; ++i) { wave_row(i, &rows[i]); run_row(&rows[i], host + (size_t)i * WAVE_RES); }
    if (cudaMalloc(&din, N * sizeof *rows) || cudaMalloc(&dout, bytes)) return 2;
    cudaMemcpy(din, rows, N * sizeof *rows, cudaMemcpyHostToDevice);
    kernel<<<8, 256>>>(din, dout);
    if (cudaDeviceSynchronize() || cudaMemcpy(dev, dout, bytes, cudaMemcpyDeviceToHost)) return 2;
    WaveCmp c = wave_compare(host, dev, N, 1e-3);
    printf("wave BSDF on CUDA: %d rows, %d differ beyond 1e-3, %d sample-branch flips, worst relative difference %.2g\n",
           N, c.bad, c.flips, c.worst);
    return c.bad > N / 2000 || c.flips > N / 2000;
}
