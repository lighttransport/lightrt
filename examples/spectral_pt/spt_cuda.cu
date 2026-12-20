/* spt_cuda.cu - spectral_pt fully on the GPU with CUDA.
 *
 * The shading kernels are spt_kernel.h, compiled for the device; traversal is
 * LightRT's resident-scene lrt_cuda_scene_{trace,occluded}_device. Path state,
 * rays, hits and accumulators stay in device memory for the whole render; only
 * the final accumulators are copied back. Build with --fmad=false so the
 * device arithmetic matches the host's (no contraction). */
#include <cuda_runtime.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "spt.h"
#include "lightrt_c_cuda.h"
}

namespace {

__global__ void k_raygen(SptKScene s, uint32_t pass, SptPath *P, SptRay *rays) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_raygen(&s, i, pass, P, rays);
}

__global__ void k_shade(SptKScene s, uint32_t pass, uint32_t depth, SptPath *P,
                        SptRay *rays, const SptHit *hits, SptRay *srays, SptShadow *S,
                        float *xyz, float *bands, int32_t *prim_mat) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h)
        spt_k_shade(&s, i, pass, depth, P, rays, hits, srays, S, xyz, bands, prim_mat);
}

__global__ void k_resolve(SptKScene s, const SptPath *P, const SptShadow *S,
                          const uint8_t *occ, float *xyz, float *bands) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_resolve(&s, i, P, S, occ[i], xyz, bands);
}

struct CudaRenderer {
    SptRenderer base;
    lrt_cuda_engine *e;
    lrt_cuda_scene *scene;
    char name[160];
};

bool ok_(cudaError_t r, const char *what) {
    if (r == cudaSuccess) return true;
    fprintf(stderr, "cuda: %s: %s\n", what, cudaGetErrorString(r));
    return false;
}

template <class T> bool upload(T **dst, const T *src, size_t n) {
    if (!ok_(cudaMalloc((void **)dst, (n ? n : 1) * sizeof(T)), "cudaMalloc")) return false;
    return n == 0 || ok_(cudaMemcpy(*dst, src, n * sizeof(T), cudaMemcpyHostToDevice), "upload");
}

int cuda_render(SptRenderer *rr, const SptKHost *kh, int spp, int depth, float *xyz,
                float *bands, int32_t *prim_mat) {
    CudaRenderer *c = (CudaRenderer *)rr;
    const uint32_t N = kh->k.w * kh->k.h;
    SptKScene d = kh->k; /* device copy: same scalars, device pointers */
    float *verts = 0, *uvs = 0, *tex = 0, *cdf = 0, *pmf = 0, *tril = 0, *cmf = 0;
    uint32_t *mat = 0, *ltris = 0;
    SptMatK *mats = 0;
    SptPath *P = 0;
    SptShadow *S = 0;
    float *dxyz = 0, *dbands = 0;
    int32_t *dpm = 0;
    lrt_cuda_dbuffer *b_rays = 0, *b_srays = 0, *b_hits = 0, *b_occ = 0;
    lrt_result err = LRT_RESULT_OK;
    size_t nl = kh->nlights ? kh->nlights : 1;
    bool ok = upload(&verts, kh->k.verts, kh->ntris * 9) &&
              upload(&uvs, kh->k.uvs, kh->ntris * 6) &&
              upload(&mat, kh->k.mat, kh->ntris) &&
              upload(&mats, kh->mats, kh->nmats) &&
              upload(&tex, kh->tex, kh->ntex) &&
              upload(&ltris, kh->k.light_tris, nl) &&
              upload(&cdf, kh->k.light_cdf, nl) &&
              upload(&pmf, kh->k.light_pmf, nl) &&
              upload(&tril, kh->k.tri_light, kh->ntris) &&
              upload(&cmf, kh->cmf, (size_t)SPT_NB * 3) &&
              ok_(cudaMalloc((void **)&P, N * sizeof(SptPath)), "paths") &&
              ok_(cudaMalloc((void **)&S, N * sizeof(SptShadow)), "shadows") &&
              ok_(cudaMalloc((void **)&dxyz, (size_t)N * 3 * sizeof(float)), "xyz") &&
              ok_(cudaMalloc((void **)&dbands, (size_t)N * SPT_NBANDS * sizeof(float)), "bands") &&
              ok_(cudaMalloc((void **)&dpm, N * sizeof(int32_t)), "prim_mat") &&
              ok_(cudaMemset(dxyz, 0, (size_t)N * 3 * sizeof(float)), "memset") &&
              ok_(cudaMemset(dbands, 0, (size_t)N * SPT_NBANDS * sizeof(float)), "memset") &&
              ok_(cudaMemset(dpm, 0xff, N * sizeof(int32_t)), "memset");
    if (ok) {
        b_rays = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptRay), &err);
        b_srays = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptRay), &err);
        b_hits = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptHit), &err);
        b_occ = lrt_cuda_dbuffer_alloc(c->e, N, &err);
        ok = b_rays && b_srays && b_hits && b_occ;
    }
    d.verts = verts; d.uvs = uvs; d.mat = mat; d.mats = mats; d.tex = tex;
    d.light_tris = ltris; d.light_cdf = cdf; d.light_pmf = pmf; d.tri_light = tril;
    d.cmf = cmf;
    SptRay *rays = ok ? (SptRay *)lrt_cuda_dbuffer_ptr(b_rays) : 0;
    SptRay *srays = ok ? (SptRay *)lrt_cuda_dbuffer_ptr(b_srays) : 0;
    SptHit *hits = ok ? (SptHit *)lrt_cuda_dbuffer_ptr(b_hits) : 0;
    uint8_t *occ = ok ? (uint8_t *)lrt_cuda_dbuffer_ptr(b_occ) : 0;
    const uint32_t B = 128, G = (N + B - 1) / B;

    for (int pass = 0; ok && pass < spp; pass++) {
        k_raygen<<<G, B>>>(d, (uint32_t)pass, P, rays);
        ok = ok_(cudaDeviceSynchronize(), "raygen");
        for (int dep = 0; ok && dep < depth; dep++) {
            ok = lrt_cuda_scene_trace_device(c->e, c->scene, b_rays, N, b_hits, &err) == 0 &&
                 ok_(cudaDeviceSynchronize(), "trace");
            if (!ok) break;
            k_shade<<<G, B>>>(d, (uint32_t)pass, (uint32_t)dep, P, rays, hits, srays, S,
                              dxyz, dbands, pass == 0 ? dpm : (int32_t *)0);
            ok = ok_(cudaDeviceSynchronize(), "shade") &&
                 lrt_cuda_scene_occluded_device(c->e, c->scene, b_srays, N, b_occ, &err) == 0 &&
                 ok_(cudaDeviceSynchronize(), "occluded");
            if (!ok) break;
            k_resolve<<<G, B>>>(d, P, S, occ, dxyz, dbands);
            ok = ok_(cudaDeviceSynchronize(), "resolve");
        }
    }
    if (!ok && err != LRT_RESULT_OK)
        fprintf(stderr, "cuda: %s\n", lrt_cuda_engine_last_error(c->e));
    ok = ok &&
         ok_(cudaMemcpy(xyz, dxyz, (size_t)N * 3 * sizeof(float), cudaMemcpyDeviceToHost), "download") &&
         ok_(cudaMemcpy(bands, dbands, (size_t)N * SPT_NBANDS * sizeof(float), cudaMemcpyDeviceToHost), "download") &&
         (!prim_mat || ok_(cudaMemcpy(prim_mat, dpm, N * sizeof(int32_t), cudaMemcpyDeviceToHost), "download"));

    if (b_rays) lrt_cuda_dbuffer_free(c->e, b_rays);
    if (b_srays) lrt_cuda_dbuffer_free(c->e, b_srays);
    if (b_hits) lrt_cuda_dbuffer_free(c->e, b_hits);
    if (b_occ) lrt_cuda_dbuffer_free(c->e, b_occ);
    void *ptrs[] = {verts, uvs, tex, cdf, pmf, tril, cmf, mat, ltris, mats, P, S, dxyz, dbands, dpm};
    for (void *p : ptrs) if (p) cudaFree(p);
    return ok ? 1 : 0;
}

void cuda_destroy(SptRenderer *rr) {
    CudaRenderer *c = (CudaRenderer *)rr;
    if (c->scene) lrt_cuda_scene_free(c->e, c->scene);
    if (c->e) lrt_cuda_engine_destroy(c->e);
    free(c);
}

} // namespace

extern "C" SptRenderer *spt_renderer_cuda(const SptScene *s) {
    lrt_result err = LRT_RESULT_OK;
    lrt_cuda_engine *e = lrt_cuda_engine_create(NULL, &err);
    if (!e) return NULL;
    lrt_cuda_scene *cs = lrt_cuda_scene_upload(e, s->bvh, &err);
    CudaRenderer *c = cs ? (CudaRenderer *)calloc(1, sizeof(CudaRenderer)) : NULL;
    if (!c) {
        if (cs) lrt_cuda_scene_free(e, cs);
        lrt_cuda_engine_destroy(e);
        return NULL;
    }
    c->base.render = cuda_render;
    c->base.destroy = cuda_destroy;
    snprintf(c->name, sizeof c->name, "%s, CUDA shading", lrt_cuda_engine_device_name(e));
    c->base.name = c->name;
    c->e = e;
    c->scene = cs;
    return &c->base;
}
