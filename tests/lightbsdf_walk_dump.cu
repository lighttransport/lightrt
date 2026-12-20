/* lb_walk of lightbsdf.h on CUDA for rows written by lightbsdf_walk_precision gen.
 * nvcc -O2 --fmad=false -I../examples/mtlxrender lightbsdf_walk_dump.cu -o walkdump_cuda
 * walkdump_cuda in.bin out.bin [blocks]: rows of (a, v.xyz, eta, seed) in, (ok, wi.xyz, bounces,
 * crossings) out. Launches at most `blocks` blocks of 64 threads at a time, to share the GPU. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LB_FN static inline __host__ __device__
#include "lightbsdf.h"

__global__ void run_walk(const uint32_t *in, uint32_t *out, long n, long base) {
    long i = base + (long)blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const uint32_t *w = in + 6 * i;
    uint32_t seed = w[5], *r = out + 6 * i;
    LbWalk o;
    int ok = lb_walk(lb_u2f(w[0]), lb_u2f(w[4]), lb_v(lb_u2f(w[1]), lb_u2f(w[2]), lb_u2f(w[3])), &seed, &o);
    r[0] = ok;
    r[1] = ok ? lb_f2u(o.wi.x) : 0;
    r[2] = ok ? lb_f2u(o.wi.y) : 0;
    r[3] = ok ? lb_f2u(o.wi.z) : 0;
    r[4] = ok ? o.bounces : 0;
    r[5] = ok ? o.crossings : 0;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    long blocks = argc > 3 ? atol(argv[3]) : 12;
    FILE *fi = fopen(argv[1], "rb");
    if (!fi) return 2;
    fseek(fi, 0, SEEK_END);
    long n = ftell(fi) / 24;
    fseek(fi, 0, SEEK_SET);
    uint32_t *h = (uint32_t *)malloc((size_t)n * 24), *d, *dout;
    if (fread(h, 24, (size_t)n, fi) != (size_t)n) return 2;
    fclose(fi);
    if (cudaMalloc(&d, (size_t)n * 24) || cudaMalloc(&dout, (size_t)n * 24)) return 2;
    cudaMemcpy(d, h, (size_t)n * 24, cudaMemcpyHostToDevice);
    for (long base = 0; base < n; base += blocks * 64) {
        run_walk<<<(unsigned)blocks, 64>>>(d, dout, n, base);
        if (cudaDeviceSynchronize()) return 2;
    }
    cudaMemcpy(h, dout, (size_t)n * 24, cudaMemcpyDeviceToHost);
    FILE *fo = fopen(argv[2], "wb");
    fwrite(h, 24, (size_t)n, fo);
    fclose(fo);
    printf("walked %ld rows\n", n);
    return 0;
}
