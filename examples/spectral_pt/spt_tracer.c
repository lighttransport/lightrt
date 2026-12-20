/* spt_tracer.c - ray-query backends for spectral_pt.
 *
 * Shading stays on the host and is identical for every backend; only BVH
 * traversal moves to the GPU. With the same seed, images from different
 * backends differ only where fp32 traversal flips a hit (see README). */
#include "spt.h"

#include <stdlib.h>
#include <string.h>

/* ---- CPU ---------------------------------------------------------------- */
typedef struct {
    SptTracer base;
    const lrt_tri_scene *bvh;
} CpuTracer;

#define CPU_CHUNK 4096u

static void cpu_closest(SptTracer *t, const lrt_ray *r, lrt_hit *h, uint32_t n) {
    const lrt_tri_scene *bvh = ((CpuTracer *)t)->bvh;
    long nchunks = (long)((n + CPU_CHUNK - 1) / CPU_CHUNK);
#pragma omp parallel for schedule(dynamic, 1)
    for (long c = 0; c < nchunks; c++) {
        size_t o = (size_t)c * CPU_CHUNK;
        size_t k = n - o < CPU_CHUNK ? n - o : CPU_CHUNK;
        lrt_tri_intersect1N(bvh, r + o, h + o, k, LRT_TRI_BATCH_INCOHERENT);
    }
}

static void cpu_occluded(SptTracer *t, const lrt_ray *r, uint8_t *o, uint32_t n) {
    const lrt_tri_scene *bvh = ((CpuTracer *)t)->bvh;
    long nchunks = (long)((n + CPU_CHUNK - 1) / CPU_CHUNK);
#pragma omp parallel for schedule(dynamic, 1)
    for (long c = 0; c < nchunks; c++) {
        size_t off = (size_t)c * CPU_CHUNK;
        size_t k = n - off < CPU_CHUNK ? n - off : CPU_CHUNK;
        lrt_tri_occluded1N(bvh, r + off, o + off, k, LRT_TRI_BATCH_INCOHERENT);
    }
}

static void cpu_destroy(SptTracer *t) { free(t); }

SptTracer *spt_tracer_cpu(const SptScene *s) {
    CpuTracer *c = (CpuTracer *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->base.closest = cpu_closest;
    c->base.occluded = cpu_occluded;
    c->base.destroy = cpu_destroy;
    c->base.name = "cpu";
    c->bvh = s->bvh;
    return &c->base;
}

/* ---- CUDA: resident scene ----------------------------------------------- */
#ifdef SPT_HAVE_CUDA
#include "lightrt_c_cuda.h"

typedef struct {
    SptTracer base;
    lrt_cuda_engine *e;
    lrt_cuda_scene *s;
} CudaTracer;

static void cuda_closest(SptTracer *t, const lrt_ray *r, lrt_hit *h, uint32_t n) {
    CudaTracer *c = (CudaTracer *)t;
    lrt_result err = LRT_RESULT_OK;
    if (lrt_cuda_scene_trace(c->e, c->s, r, n, h, &err) < 0)
        for (uint32_t i = 0; i < n; i++) h[i].prim_id = LRT_TRI_NO_HIT;
}

static void cuda_occluded(SptTracer *t, const lrt_ray *r, uint8_t *o, uint32_t n) {
    CudaTracer *c = (CudaTracer *)t;
    lrt_result err = LRT_RESULT_OK;
    if (lrt_cuda_scene_occluded(c->e, c->s, r, n, o, &err) < 0) memset(o, 0, n);
}

static void cuda_destroy(SptTracer *t) {
    CudaTracer *c = (CudaTracer *)t;
    if (c->s) lrt_cuda_scene_free(c->e, c->s);
    if (c->e) lrt_cuda_engine_destroy(c->e);
    free(c);
}

SptTracer *spt_tracer_cuda(const SptScene *s) {
    lrt_result err = LRT_RESULT_OK;
    lrt_cuda_engine *e = lrt_cuda_engine_create(NULL, &err);
    if (!e) return NULL;
    lrt_cuda_scene *cs = lrt_cuda_scene_upload(e, s->bvh, &err);
    if (!cs) {
        lrt_cuda_engine_destroy(e);
        return NULL;
    }
    CudaTracer *c = (CudaTracer *)calloc(1, sizeof *c);
    if (!c) {
        lrt_cuda_scene_free(e, cs);
        lrt_cuda_engine_destroy(e);
        return NULL;
    }
    c->base.closest = cuda_closest;
    c->base.occluded = cuda_occluded;
    c->base.destroy = cuda_destroy;
    c->base.name = lrt_cuda_engine_device_name(e);
    c->e = e;
    c->s = cs;
    return &c->base;
}
#else
SptTracer *spt_tracer_cuda(const SptScene *s) { (void)s; return NULL; }
#endif

/* ---- Vulkan ------------------------------------------------------------- */
#ifdef SPT_HAVE_VK
#include "lightrt_c_vk.h"

typedef struct {
    SptTracer base;
    lrt_vk_engine *e;
    const lrt_tri_scene *bvh;
    lrt_hit *tmp;
    uint32_t cap;
} VkTracer;

static void vk_closest(SptTracer *t, const lrt_ray *r, lrt_hit *h, uint32_t n) {
    VkTracer *v = (VkTracer *)t;
    lrt_result err = LRT_RESULT_OK;
    if (lrt_vk_trace_scene(v->e, v->bvh, r, n, h, &err) < 0)
        for (uint32_t i = 0; i < n; i++) h[i].prim_id = LRT_TRI_NO_HIT;
}

/* lrt_vk has no any-hit entry point: closest hit within [tmin, tmax]. */
static void vk_occluded(SptTracer *t, const lrt_ray *r, uint8_t *o, uint32_t n) {
    VkTracer *v = (VkTracer *)t;
    if (n > v->cap) {
        free(v->tmp);
        v->tmp = (lrt_hit *)malloc((size_t)n * sizeof(lrt_hit));
        v->cap = v->tmp ? n : 0;
    }
    lrt_result err = LRT_RESULT_OK;
    if (!v->tmp || lrt_vk_trace_scene(v->e, v->bvh, r, n, v->tmp, &err) < 0) {
        memset(o, 0, n);
        return;
    }
    for (uint32_t i = 0; i < n; i++) o[i] = v->tmp[i].prim_id != LRT_TRI_NO_HIT;
}

static void vk_destroy(SptTracer *t) {
    VkTracer *v = (VkTracer *)t;
    free(v->tmp);
    if (v->e) lrt_vk_engine_destroy(v->e);
    free(v);
}

SptTracer *spt_tracer_vk(const SptScene *s) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) return NULL;
    VkTracer *v = (VkTracer *)calloc(1, sizeof *v);
    if (!v) {
        lrt_vk_engine_destroy(e);
        return NULL;
    }
    v->base.closest = vk_closest;
    v->base.occluded = vk_occluded;
    v->base.destroy = vk_destroy;
    v->base.name = lrt_vk_engine_device_name(e);
    v->e = e;
    v->bvh = s->bvh;
    return &v->base;
}
#else
SptTracer *spt_tracer_vk(const SptScene *s) { (void)s; return NULL; }
#endif
