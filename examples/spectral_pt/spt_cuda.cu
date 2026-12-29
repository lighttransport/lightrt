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
void *lrt_cuda_engine_stream_(const lrt_cuda_engine *e);
}

namespace {

__global__ void k_raygen(SptKScene s, SptPath *P, SptRay *rays) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_raygen(&s, i, P, rays);
}

template <int LB> __global__ void k_shade(SptKScene s, SptPath *P, SptRay *rays, const SptHit *hits,
                        SptRay *srays, SptShadow *S, float *xyz, float *bands,
                        int32_t *prim_mat) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h && hits[i].prim_id != SPT_VOL_HIT) spt_k_shade_mode(&s, i, P, rays, hits, srays, S, xyz, bands, prim_mat, LB);
}

/* the graph pass, for n pixels */
__global__ void k_emit(SptKScene s, uint32_t n, const SptPath *P, const SptRay *srays, SptShadow *S) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) spt_k_emit(&s, i, P, srays, S);
}
__global__ void k_graph(SptKScene s, uint32_t n, const SptPath *P, const SptRay *rays, const SptHit *hits) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n && hits[i].prim_id != SPT_VOL_HIT) spt_k_graph(&s, i, P, rays, hits);
}

/* count: pixels with a path still to trace */
__global__ void k_resolve(SptKScene s, SptPath *P, SptRay *rays, const SptShadow *S,
                          const uint8_t *occ, float *xyz, float *bands, unsigned int *count) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h && spt_k_resolve(&s, i, P, rays, S, occ[i], xyz, bands) && count)
        atomicAdd(count, 1u);
}

/* spt_light.h */
__global__ void k_light_start(SptKScene s, SptPath *P, SptRay *rays, SptShadow *S) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_light_start(&s, i, P, rays, S);
}
__global__ void k_aim_build(SptKScene s) { spt_k_aim_build(&s); }
__global__ void k_view_start(SptKScene s, SptPath *P, SptRay *rays, SptShadow *S) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_view_start(&s, i, P, rays, S);
}
__global__ void k_volume(SptKScene s, SptPath *P, SptRay *rays, SptHit *hits, SptRay *srays, SptShadow *S, float *xyz,
                         float *bands) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_volume(&s, i, P, rays, hits, srays, S, xyz, bands);
}
__global__ void k_scatter(SptKScene s, SptPath *P, SptRay *rays, SptHit *hits, SptRay *srays, SptShadow *S) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_scatter(&s, i, P, rays, hits, srays, S);
}
__global__ void k_volume_shadow(SptKScene s, const SptPath *P, const SptRay *srays, SptShadow *S, const uint8_t *occ) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_volume_shadow(&s, i, P, srays, S, occ[i]);
}
__global__ void k_view_insert(SptKScene s) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_view_insert(&s, i);
}
__global__ void k_light_shade(SptKScene s, SptPath *P, SptRay *rays, const SptHit *hits, SptRay *srays, SptShadow *S) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_light_shade(&s, i, P, rays, hits, srays, S);
}
__global__ void k_view_flush(SptKScene s, float *xyz, float *bands) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h) spt_k_view_flush(&s, i, xyz, bands);
}
__global__ void k_light_resolve(SptKScene s, SptPath *P, SptRay *rays, SptShadow *S, const uint8_t *occ,
                                float *xyz, float *bands, unsigned int *count) {
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < s.w * s.h && spt_k_light_resolve(&s, i, P, rays, S, occ[i], xyz, bands) && count) atomicAdd(count, 1u);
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

/* The volumes' grids and their description, for the device. */
struct VolumeCopy {
    VdbVolumes *dev = 0;
    void *arrays[21 * LV_MAX + 1];
    int n = 0;
    template <class T> bool add(const T **p, size_t count) {
        T *d = 0;
        if (!count || !*p) { *p = 0; return true; }
        const bool ok = upload(&d, *p, count);
        if (d) arrays[n++] = d;
        *p = d;
        return ok;
    }
    bool make(const VdbVolumes *v) {
        VdbVolumes h = *v;
        for (int i = 0; i < v->nfield; i++) {
            const auto &q = v->field[i];
            LvField *f = (LvField *)((char *)&h + ((const char *)q.f - (const char *)v)); /* q.f points into *v */
            const size_t value = q.f->g.bits / 8u;
            const unsigned char *data = (const unsigned char *)f->g.data;
            if (!add(&f->g.top, q.tops) || !add(&f->g.top_max, q.tops) || !add(&f->g.child, q.nodes * 4096) ||
                !add(&f->g.child_max, q.nodes * 4096) || !add(&data, q.bricks * TVDB_BRICKS_VALUES * value) ||
                (value < 4 && !add(&f->g.range, q.bricks * 2)) || !add(&f->dens, q.cells)) return false;
            f->g.data = data;
        }
        h.lv.bb = 0;
        if (!add(&h.lv.flame, h.lv.nflame)) return false;
        return upload(&dev, &h, 1);
    }
    ~VolumeCopy() {
        for (int i = 0; i < n; i++) cudaFree(arrays[i]);
        if (dev) cudaFree(dev);
    }
};

int cuda_render(SptRenderer *rr, const SptKHost *kh, int spp, int depth, float *xyz,
                float *bands, int32_t *prim_mat) {
    CudaRenderer *c = (CudaRenderer *)rr;
    cudaStream_t st = (cudaStream_t)lrt_cuda_engine_stream_(c->e);
    const uint32_t N = kh->k.w * kh->k.h;
    SptKScene d = kh->k; /* device copy: same scalars, device pointers */
    float *nrm = 0, *env_cdf = 0;
    const float zero_cdf = 0.0f;
    uint32_t *prog = 0, *texels = 0;
    float *rec = 0;
    float *verts = 0, *uvs = 0, *tex = 0, *cdf = 0, *pmf = 0, *tril = 0, *cmf = 0;
    uint32_t *mat = 0, *ltris = 0;
    SptMatK *mats = 0;
    SptPath *P = 0;
    SptShadow *S = 0;
    float *dxyz = 0, *dbands = 0;
    int32_t *dpm = 0;
    unsigned int *dalive = 0;
    lrt_cuda_dbuffer *b_rays = 0, *b_srays = 0, *b_hits = 0, *b_occ = 0;
    lrt_result err = LRT_RESULT_OK;
    size_t nl = kh->nlights ? kh->nlights : 1, nc = kh->k.ncast ? kh->nlights + kh->k.ncast : nl;
    const size_t ncdf = nc + (kh->k.has_sun ? kh->k.ncast : 0u); /* the sun's casters */
    bool ok = st != 0 &&
              upload(&verts, kh->k.verts, kh->ntris * 9) &&
              upload(&uvs, kh->k.uvs, kh->ntris * 6) &&
              upload(&nrm, kh->k.nrm, kh->ntris * 9) &&
              upload(&mat, kh->k.mat, kh->ntris) &&
              upload(&mats, kh->mats, kh->nmats) &&
              upload(&tex, kh->tex, kh->ntex) &&
              upload(&ltris, kh->k.light_tris, nc) &&
              upload(&cdf, kh->k.light_cdf, ncdf) &&
              upload(&pmf, kh->k.light_pmf, nl) &&
              upload(&tril, kh->k.tri_light, kh->ntris) &&
              upload(&cmf, kh->cmf, (size_t)SPT_NB * 3) &&
              upload(&env_cdf, kh->k.env_cdf ? kh->k.env_cdf : &zero_cdf,
                     kh->k.env_n ? (size_t)kh->k.env_n + 1 : 1) &&
              (!kh->nprog ||
               (upload(&prog, kh->prog, kh->nprog) && upload(&texels, kh->k.texels, kh->ntexels) &&
                ok_(cudaMalloc((void **)&rec, (size_t)N * (SPT_GR_N + SPT_MED_N) * sizeof(float)), "graph records"))) &&
              (!d.caustics || ok_(cudaMalloc((void **)&d.aim, 6u * SPT_AIM_MAX * SPT_AIM_MAX * sizeof(float)), "aim")) &&
              (!(d.gather > 0.0f) || !d.caustics ||
               (ok_(cudaMalloc((void **)&d.views, (size_t)N * sizeof(SptView)), "views") &&
                ok_(cudaMalloc((void **)&d.grid, ((size_t)d.gridn + 1u) * sizeof(uint32_t)), "grid"))) &&
              ok_(cudaMalloc((void **)&P, N * sizeof(SptPath)), "paths") &&
              ok_(cudaMalloc((void **)&S, N * sizeof(SptShadow)), "shadows") &&
              ok_(cudaMalloc((void **)&dxyz, (size_t)N * 3 * sizeof(float)), "xyz") &&
              ok_(cudaMalloc((void **)&dbands, (size_t)N * SPT_NBANDS * sizeof(float)), "bands") &&
              ok_(cudaMalloc((void **)&dpm, N * sizeof(int32_t)), "prim_mat") &&
              ok_(cudaMalloc((void **)&dalive, sizeof(unsigned int)), "alive") &&
              ok_(cudaMemset(dxyz, 0, (size_t)N * 3 * sizeof(float)), "memset") &&
              ok_(cudaMemset(dbands, 0, (size_t)N * SPT_NBANDS * sizeof(float)), "memset") &&
              ok_(cudaMemset(dpm, 0xff, N * sizeof(int32_t)), "memset") &&
              (!rec || ok_(cudaMemset(rec, 0, (size_t)N * (SPT_GR_N + SPT_MED_N) * sizeof(float)), "memset"));
    VolumeCopy volume;
    ok = ok && (!d.vol || volume.make(d.vol));
    d.vol = volume.dev;
    const VdbVolumes *vol = volume.dev;
    if (ok) {
        b_rays = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptRay), &err);
        b_srays = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptRay), &err);
        b_hits = lrt_cuda_dbuffer_alloc(c->e, N * sizeof(SptHit), &err);
        b_occ = lrt_cuda_dbuffer_alloc(c->e, N, &err);
        ok = b_rays && b_srays && b_hits && b_occ;
    }
    d.verts = verts; d.uvs = uvs; d.nrm = nrm; d.mat = mat; d.mats = mats; d.tex = tex;
    d.light_tris = ltris; d.light_cdf = cdf; d.light_pmf = pmf; d.tri_light = tril;
    d.cmf = cmf;
    d.env_cdf = env_cdf;
    d.prog = prog; d.texels = texels; d.rec = rec;
    SptRay *rays = ok ? (SptRay *)lrt_cuda_dbuffer_ptr(b_rays) : 0;
    SptRay *srays = ok ? (SptRay *)lrt_cuda_dbuffer_ptr(b_srays) : 0;
    SptHit *hits = ok ? (SptHit *)lrt_cuda_dbuffer_ptr(b_hits) : 0;
    uint8_t *occ = ok ? (uint8_t *)lrt_cuda_dbuffer_ptr(b_occ) : 0;
    const uint32_t B = 128, G = (N + B - 1) / B;

    d.spp = (uint32_t)spp;
    d.max_depth = (uint32_t)depth;
    k_raygen<<<G, B, 0, st>>>(d, P, rays);
    ok = ok && ok_(cudaGetLastError(), "raygen");
    /* Iterate until every pixel has traced all its samples (path regeneration).
     * Kernels and LightRT's async device traces run in order on the engine
     * stream; every 32nd resolve counts the pixels still tracing, and only
     * then does the host wait and read the count. The particles of spt_light.h
     * follow in the same way. */
    bool light = false;
    uint32_t step = 0, every = 32; /* of the particles: view paths at even steps, particles at odd ones */
    for (uint64_t it = 0; ok; it++) {
        const bool count = it % every == every - 1u;
        ok = lrt_cuda_scene_trace_device_async(c->e, c->scene, b_rays, N, b_hits, &err) == 0;
        if (!ok) break;
        if (vol) k_volume<<<G, B, 0, st>>>(d, P, rays, hits, srays, S, dxyz, dbands);
        if (d.scatter) k_scatter<<<G, B, 0, st>>>(d, P, rays, hits, srays, S);
        if (prog) k_graph<<<G, B, 0, st>>>(d, N, P, rays, hits);
        if (light) k_light_shade<<<G, B, 0, st>>>(d, P, rays, hits, srays, S);
        else if (d.glass) k_shade<2><<<G, B, 0, st>>>(d, P, rays, hits, srays, S, dxyz, dbands, dpm);
        else if (d.lb) k_shade<1><<<G, B, 0, st>>>(d, P, rays, hits, srays, S, dxyz, dbands, dpm);
        else k_shade<0><<<G, B, 0, st>>>(d, P, rays, hits, srays, S, dxyz, dbands, dpm);
        if (d.emit && !light) k_emit<<<G, B, 0, st>>>(d, N, P, srays, S);
        ok = lrt_cuda_scene_occluded_device_async(c->e, c->scene, b_srays, N, b_occ, &err) == 0 &&
             (!count || ok_(cudaMemsetAsync(dalive, 0, sizeof(unsigned int), st), "count"));
        if (!ok) break;
        if (vol) k_volume_shadow<<<G, B, 0, st>>>(d, P, srays, S, occ);
        if (light) k_light_resolve<<<G, B, 0, st>>>(d, P, rays, S, occ, dxyz, dbands, count ? dalive : (unsigned int *)0);
        else k_resolve<<<G, B, 0, st>>>(d, P, rays, S, occ, dxyz, dbands, count ? dalive : (unsigned int *)0);
        if (!count) continue;
        unsigned int n_alive = 0;
        ok = ok_(cudaMemcpyAsync(&n_alive, dalive, sizeof n_alive, cudaMemcpyDeviceToHost, st), "count") &&
             ok_(cudaStreamSynchronize(st), "count") &&
             ok_(cudaGetLastError(), "kernels");
        if (n_alive) continue;
        if (!d.caustics) break;
        if (!light) {
            light = true;
            d.cone_px = 0.0f; /* a particle has no footprint */
            step = d.gather > 0.0f ? 0u : 1u;
            if (!step) every = 4;
        } else {
            if (!(step & 1u)) k_view_insert<<<G, B, 0, st>>>(d);
            else if (d.gather > 0.0f) k_view_flush<<<G, B, 0, st>>>(d, dxyz, dbands);
            step += d.gather > 0.0f ? 1u : 2u; /* no view paths */
            if (step >= 2u * d.iters) break;
        }
        spt_light_iteration(&d, step / 2u);
        if (step & 1u) k_aim_build<<<1, 1, 0, st>>>(d);
        if (step & 1u) k_light_start<<<G, B, 0, st>>>(d, P, rays, S);
        else k_view_start<<<G, B, 0, st>>>(d, P, rays, S);
    }
    ok = ok && ok_(cudaDeviceSynchronize(), "render");
    if (!ok && err != LRT_RESULT_OK)
        fprintf(stderr, "cuda: %s\n", lrt_cuda_engine_last_error(c->e));
    ok = ok &&
         ok_(cudaMemcpy(xyz, dxyz, (size_t)N * 3 * sizeof(float), cudaMemcpyDeviceToHost), "download") &&
         ok_(cudaMemcpy(bands, dbands, (size_t)N * SPT_NBANDS * sizeof(float), cudaMemcpyDeviceToHost), "download") &&
         (!prim_mat || ok_(cudaMemcpy(prim_mat, dpm, N * sizeof(int32_t), cudaMemcpyDeviceToHost), "download"));
    if (ok && rec && d.glass) {
        float *med = (float *)malloc((size_t)N * SPT_MED_N * sizeof(float));
        if (med && ok_(cudaMemcpy(med, rec + (size_t)N * SPT_GR_N, (size_t)N * SPT_MED_N * sizeof(float),
                                  cudaMemcpyDeviceToHost), "download"))
            spt_med_notes(med, N, rr->notes);
        free(med);
    }

    if (b_rays) lrt_cuda_dbuffer_free(c->e, b_rays);
    if (b_srays) lrt_cuda_dbuffer_free(c->e, b_srays);
    if (b_hits) lrt_cuda_dbuffer_free(c->e, b_hits);
    if (b_occ) lrt_cuda_dbuffer_free(c->e, b_occ);
    void *ptrs[] = {nrm, env_cdf, verts, uvs, tex, cdf, pmf, tril, cmf, mat, ltris, mats, P, S,
                    dxyz, dbands, dpm, dalive, prog, texels, rec, d.views, d.grid, d.aim};
    for (void *p : ptrs) if (p) cudaFree(p);
    return ok ? 1 : 0;
}

int cuda_graph(SptRenderer *rr, const SptKHost *kh, uint32_t n, const SptPath *P, const SptRay *rays,
               const SptHit *hits, float *rec) {
    (void)rr;
    SptKScene d = kh->k;
    float *verts = 0, *uvs = 0, *nrm = 0, *tex = 0, *drec = 0;
    uint32_t *mat = 0, *prog = 0, *texels = 0;
    SptMatK *mats = 0;
    SptPath *dP = 0;
    SptRay *dr = 0;
    SptHit *dh = 0;
    const uint32_t B = 128;
    bool ok = upload(&verts, kh->k.verts, kh->ntris * 9) && upload(&uvs, kh->k.uvs, kh->ntris * 6) &&
              upload(&nrm, kh->k.nrm, kh->ntris * 9) && upload(&mat, kh->k.mat, kh->ntris) &&
              upload(&mats, kh->mats, kh->nmats) && upload(&tex, kh->tex, kh->ntex) &&
              upload(&prog, kh->prog, kh->nprog) && upload(&texels, kh->k.texels, kh->ntexels) &&
              upload(&dP, P, n) && upload(&dr, rays, n) && upload(&dh, hits, n) &&
              upload(&drec, rec, (size_t)n * SPT_GR_N);
    if (ok) {
        d.verts = verts; d.uvs = uvs; d.nrm = nrm; d.mat = mat; d.mats = mats; d.tex = tex;
        d.prog = prog; d.texels = texels; d.rec = drec;
        k_graph<<<(n + B - 1) / B, B>>>(d, n, dP, dr, dh);
        ok = ok_(cudaGetLastError(), "graph") &&
             ok_(cudaMemcpy(rec, drec, (size_t)n * SPT_GR_N * sizeof(float), cudaMemcpyDeviceToHost), "graph");
    }
    void *ptrs[] = {verts, uvs, nrm, mat, mats, tex, prog, texels, dP, dr, dh, drec};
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
    c->base.graph = cuda_graph;
    snprintf(c->name, sizeof c->name, "%s, CUDA shading", lrt_cuda_engine_device_name(e));
    c->base.name = c->name;
    c->e = e;
    c->scene = cs;
    return &c->base;
}

#include "spt_media_check.h"

__global__ void k_media(const SptMedSeq *seq, int nseq, const SptMedEv *ev, int *bad) {
    int i = (int)(blockIdx.x * blockDim.x + threadIdx.x);
    if (i < nseq) atomicAdd(bad, spt_med_replay(&seq[i], ev));
}

__global__ void k_phase(const SptPhase *ev, int nev, int *bad) {
    int i = (int)(blockIdx.x * blockDim.x + threadIdx.x);
    if (i < nev) atomicAdd(bad, spt_phase_bad(&ev[i]));
}

/* Film phase against the host references. */
extern "C" int spt_cuda_check_phase(const SptPhase *ev, int nev) {
    SptPhase *dev = NULL;
    int *dbad = NULL, bad = -1, zero = 0;
    if (cudaMalloc(&dev, nev * sizeof *ev) == cudaSuccess && cudaMalloc(&dbad, sizeof *dbad) == cudaSuccess &&
        cudaMemcpy(dev, ev, nev * sizeof *ev, cudaMemcpyHostToDevice) == cudaSuccess &&
        cudaMemcpy(dbad, &zero, sizeof zero, cudaMemcpyHostToDevice) == cudaSuccess) {
        k_phase<<<(nev + 127) / 128, 128>>>(dev, nev, dbad);
        if (cudaGetLastError() != cudaSuccess ||
            cudaMemcpy(&bad, dbad, sizeof bad, cudaMemcpyDeviceToHost) != cudaSuccess)
            bad = -1;
    }
    cudaFree(dev);
    cudaFree(dbad);
    return bad;
}

__global__ void k_absorb(const SptAbsorbEv *ev, int nev, int *bad) {
    int i = (int)(blockIdx.x * blockDim.x + threadIdx.x);
    if (i < nev) atomicAdd(bad, spt_absorb_replay(&ev[i]));
}

/* The same for the stretches of MediaAbsorb.lean. */
extern "C" int spt_cuda_check_absorb(const SptAbsorbEv *ev, int nev) {
    SptAbsorbEv *dev = NULL;
    int *dbad = NULL, bad = -1, zero = 0;
    if (cudaMalloc(&dev, nev * sizeof *ev) == cudaSuccess && cudaMalloc(&dbad, sizeof *dbad) == cudaSuccess &&
        cudaMemcpy(dev, ev, nev * sizeof *ev, cudaMemcpyHostToDevice) == cudaSuccess &&
        cudaMemcpy(dbad, &zero, sizeof zero, cudaMemcpyHostToDevice) == cudaSuccess) {
        k_absorb<<<(nev + 127) / 128, 128>>>(dev, nev, dbad);
        if (cudaGetLastError() != cudaSuccess ||
            cudaMemcpy(&bad, dbad, sizeof bad, cudaMemcpyDeviceToHost) != cudaSuccess)
            bad = -1;
    }
    cudaFree(dev);
    cudaFree(dbad);
    return bad;
}

/* The number of events on which the kernel on the device and the Lean model differ; -1 on error. */
extern "C" int spt_cuda_check_media(const SptMedSeq *seq, int nseq, const SptMedEv *ev, int nev) {
    SptMedSeq *dseq = NULL;
    SptMedEv *dev = NULL;
    int *dbad = NULL, bad = -1, zero = 0;
    if (cudaMalloc(&dseq, nseq * sizeof *seq) == cudaSuccess && cudaMalloc(&dev, nev * sizeof *ev) == cudaSuccess &&
        cudaMalloc(&dbad, sizeof *dbad) == cudaSuccess &&
        cudaMemcpy(dseq, seq, nseq * sizeof *seq, cudaMemcpyHostToDevice) == cudaSuccess &&
        cudaMemcpy(dev, ev, nev * sizeof *ev, cudaMemcpyHostToDevice) == cudaSuccess &&
        cudaMemcpy(dbad, &zero, sizeof zero, cudaMemcpyHostToDevice) == cudaSuccess) {
        k_media<<<(nseq + 127) / 128, 128>>>(dseq, nseq, dev, dbad);
        if (cudaGetLastError() != cudaSuccess ||
            cudaMemcpy(&bad, dbad, sizeof bad, cudaMemcpyDeviceToHost) != cudaSuccess)
            bad = -1;
    }
    cudaFree(dseq);
    cudaFree(dev);
    cudaFree(dbad);
    return bad;
}
