/*
 * LightBSDF on the GPU: the GLSL port against examples/mtlxrender/lightbsdf.h
 * and the Lean response rows, sampled albedo, and a white furnace through
 * trace_materialx_path.comp. Skips (exit 0) without a ray-query Vulkan device.
 * Includes the backend source to reach its dispatch helpers.
 */
#include "lightrt_c_vk.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "lightbsdf.h"
#include "lightbsdf_vk_test.spv.h"
#include "wavelength_sampler.h"
#include "spectral_color.h"

static const uint32_t pow_vec[] = {
#include "lightbsdf_pow_vectors.inc"
};
static const uint32_t kernel_vec[] = {
#include "lightbsdf_kernel_vectors.inc"
};
static const uint32_t walk_vec[] = {
#include "lightbsdf_walk_vectors.inc"
};
static const uint32_t sincos_vec[] = {
#include "lightbsdf_sincos_vectors.inc"
};

#define STRIDE 32
static int g_fail = 0;

static void pack(float *d, const LbParams *p, LbV wo, const float x[4]) {
    const float v[STRIDE] = {
        p->base_weight, p->base_color[0], p->base_color[1], p->base_color[2], p->base_metalness,
        p->specular_weight, p->specular_roughness, p->specular_ior, p->transmission_weight,
        p->transmission_color[0], p->transmission_color[1], p->transmission_color[2],
        p->transmission_depth, p->subsurface_weight, p->subsurface_color[0],
        p->subsurface_color[1], p->subsurface_color[2], p->coat_weight, p->coat_color[0],
        p->coat_color[1], p->coat_color[2], p->coat_roughness, p->coat_ior, (float)p->thin_walled,
        wo.x, wo.y, wo.z, (float)p->compensate, x[0], x[1], x[2], x[3]};
    memcpy(d, v, sizeof v);
}

static int run(lrt_vk_engine *e, uint32_t mode, const float *in, float *out, uint32_t n,
               uint32_t samples) {
    static vk_pipeline pipe;
    const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    if (!pipe.valid && !vk_pipeline_build(e, lightbsdf_vk_test_spv, sizeof lightbsdf_vk_test_spv,
                                          2, types, 16, NULL, &pipe))
        return 0;
    vk_buffer b[2];
    memset(b, 0, sizeof b);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set;
    const uint32_t push[4] = {mode, n, samples, 12345u};
    int ok = vk_buffer_create(e, (VkDeviceSize)n * STRIDE * 4, &b[0]) &&
             vk_buffer_create(e, (VkDeviceSize)n * 16, &b[1]) &&
             vk_buffer_write(e, &b[0], in, (size_t)n * STRIDE * 4) &&
             vk_descriptors_bind(e, pipe.dsl, b, 2, &pool, &set) &&
             vk_dispatch(e, &pipe, set, push, 16, (n + 63) / 64) &&
             vk_buffer_read(e, &b[1], out, (size_t)n * 16);
    if (pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(e->device, pool, NULL);
    vk_buffer_destroy(e, &b[0]);
    vk_buffer_destroy(e, &b[1]);
    return ok;
}

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static float range(void) { return -0.2f + 1.4f * rnd(); }
static void random_params(LbParams *p) {
    memset(p, 0, sizeof *p);
    p->base_weight = range(); p->base_metalness = range(); p->specular_weight = range();
    p->specular_roughness = range(); p->specular_ior = 0.8f + 2.6f * rnd();
    p->transmission_weight = range(); p->transmission_depth = rnd() < 0.5f ? 0.0f : 1.0f;
    p->subsurface_weight = range(); p->coat_weight = range(); p->coat_roughness = range();
    p->coat_ior = 0.8f + 2.6f * rnd(); p->thin_walled = rnd() < 0.3f;
    for (int i = 0; i < 3; ++i) {
        p->base_color[i] = range(); p->transmission_color[i] = range();
        p->subsurface_color[i] = range(); p->coat_color[i] = range();
    }
}
static LbV direction(float z) {
    float phi = 6.2831853f * rnd(), r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
    return lb_v(r * cosf(phi), r * sinf(phi), z);
}

/* ---- Lean response rows ------------------------------------------------- */
typedef struct { float in[STRIDE]; double want[3]; } Row;
static Row g_rows[64];
static int g_nrows = 0;

static void eval_row(LbParams p, const double *x) {
    const float wi[4] = {(float)x[3], (float)x[4], (float)x[5], 0};
    pack(g_rows[g_nrows].in, &p, lb_v((float)x[0], (float)x[1], (float)x[2]), wi);
    memcpy(g_rows[g_nrows].want, x + 6, 3 * sizeof(double));
    ++g_nrows;
}

static void load_rows(void) {
#define F(x) ((float)(x))
#define MTLX_LIGHTBSDF_BOUND(...)
#define MTLX_LIGHTBSDF_WEIGHTS(...)
#define MTLX_LIGHTBSDF_REFL(...)
#define MTLX_LIGHTBSDF_GLASS(...)
#define MTLX_LIGHTBSDF_EVAL(id, bw, bc0, bc1, bc2, m, sw, sr, ior, tw, t0, t1, t2, ssw, s0, s1, s2, cw, c0, c1, c2, cr, ci, thin, inside, ...) \
    { LbParams p = {F(bw), {F(bc0), F(bc1), F(bc2)}, F(m), F(sw), F(sr), F(ior), F(tw), {F(t0), F(t1), F(t2)}, 1.0f, \
                    F(ssw), {F(s0), F(s1), F(s2)}, F(cw), {F(c0), F(c1), F(c2)}, F(cr), F(ci), thin, 0}; \
      const double x[9] = {__VA_ARGS__}; eval_row(p, x); }
#include "generated/lightbsdf.inc"
}

static void check_eval(lrt_vk_engine *e) {
    load_rows();
    static float in[64 * STRIDE], out[64 * 4];
    for (int i = 0; i < g_nrows; ++i) memcpy(in + i * STRIDE, g_rows[i].in, sizeof g_rows[i].in);
    if (g_nrows != 19 || !run(e, 0, in, out, (uint32_t)g_nrows, 0)) { ++g_fail; puts("FAIL rows"); return; }
    double worst = 0.0;
    for (int i = 0; i < g_nrows; ++i)
        for (int c = 0; c < 3; ++c) {
            double w = g_rows[i].want[c], err = fabs(out[i * 4 + c] - w) / fmax(1.0, fabs(w));
            if (err > worst) worst = err;
        }
    printf("%d Lean eval rows: worst error %.2g\n", g_nrows, worst);
    if (!(worst <= 2e-5)) { ++g_fail; puts("FAIL Lean rows"); }

    enum { N = 65536 };
    float *gin = malloc(sizeof(float) * N * STRIDE), *gout = malloc(sizeof(float) * N * 4);
    float *cpu = malloc(sizeof(float) * N * 4);
    for (int i = 0; i < N; ++i) {
        LbParams p;
        random_params(&p);
        /* away from grazing and from mirror-like lobes, where rounding of the
         * direction dominates the comparison */
        p.specular_roughness = 0.3f + 0.7f * rnd();
        p.coat_roughness = 0.3f + 0.7f * rnd();
        LbV wo = direction((rnd() < 0.3f ? -1.0f : 1.0f) * (0.1f + 0.9f * rnd()));
        LbV wi = direction((rnd() < 0.5f ? -1.0f : 1.0f) * (0.1f + 0.9f * rnd()));
        const float x[4] = {wi.x, wi.y, wi.z, 0};
        pack(gin + (size_t)i * STRIDE, &p, wo, x);
        cpu[i * 4 + 3] = lb_eval(&p, wo, wi, cpu + i * 4);
    }
    if (!run(e, 0, gin, gout, N, 0)) { ++g_fail; puts("FAIL dispatch"); return; }
    int bad = 0;
    worst = 0.0;
    for (int i = 0; i < N * 4; ++i) {
        double err = fabs((double)gout[i] - cpu[i]) / fmax(1.0, fabs((double)cpu[i]));
        if (err > worst) worst = err;
        if (!(err <= 1e-3)) ++bad;
    }
    printf("%d random evaluations, GPU against C: worst %.2g, %d over 1e-3\n", N, worst, bad);
    if (bad > N / 10000) { ++g_fail; puts("FAIL GPU/C agreement"); }
    free(gin); free(gout); free(cpu);
}

static void check_albedo(lrt_vk_engine *e) {
    enum { N = 1024 };
    float *in = malloc(sizeof(float) * N * STRIDE), *out = malloc(sizeof(float) * N * 4);
    for (int i = 0; i < N; ++i) {
        LbParams p;
        random_params(&p);
        float mu = i % 4 == 0 ? 0.002f + 0.05f * rnd() : 0.002f + 0.998f * rnd();
        const float zero[4] = {0, 0, 0, 0};
        pack(in + (size_t)i * STRIDE, &p, direction(rnd() < 0.3f ? -mu : mu), zero);
    }
    if (!run(e, 1, in, out, N, 20000)) { ++g_fail; puts("FAIL dispatch"); return; }
    double largest = 0.0;
    int bad = 0;
    for (int i = 0; i < N; ++i)
        for (int c = 0; c < 3; ++c) {
            if (out[i * 4 + c] > largest) largest = out[i * 4 + c];
            if (!(out[i * 4 + c] <= 1.0f + 5.0f * out[i * 4 + 3] + 1e-4f)) ++bad;
        }
    printf("%d random materials on the GPU: largest albedo %.4f, %d above one\n", N, largest, bad);
    if (bad) { ++g_fail; puts("FAIL energy"); }
    free(in); free(out);
}

/* lb_pow and lb_sincos_turn in GLSL against the Lean model vectors, bit for bit. */
static void check_math(lrt_vk_engine *e) {
    const uint32_t np = sizeof pow_vec / sizeof pow_vec[0] / 3, ns = sizeof sincos_vec / sizeof sincos_vec[0] / 3;
    uint32_t n = np > ns ? np : ns;
    float *in = calloc((size_t)n * STRIDE, 4), *out = calloc((size_t)n * 4, 4);
    int badp = 0, bads = 0;
    for (uint32_t i = 0; i < np; ++i) {
        memcpy(&in[(size_t)i * STRIDE], &pow_vec[3 * i], 4);
        memcpy(&in[(size_t)i * STRIDE + 1], &pow_vec[3 * i + 1], 4);
    }
    if (!run(e, 2, in, out, np, 0)) { ++g_fail; puts("FAIL dispatch"); free(in); free(out); return; }
    for (uint32_t i = 0; i < np; ++i) {
        uint32_t g; memcpy(&g, &out[(size_t)i * 4], 4);
        if (g != pow_vec[3 * i + 2] && badp < 6)
            printf("  lb_pow differs: x=%08x y=%08x GPU %08x model %08x\n", pow_vec[3 * i], pow_vec[3 * i + 1], g, pow_vec[3 * i + 2]);
        badp += g != pow_vec[3 * i + 2];
    }
    for (uint32_t i = 0; i < ns; ++i) memcpy(&in[(size_t)i * STRIDE], &sincos_vec[3 * i], 4);
    if (!run(e, 3, in, out, ns, 0)) { ++g_fail; puts("FAIL dispatch"); free(in); free(out); return; }
    for (uint32_t i = 0; i < ns; ++i) {
        uint32_t s, c; memcpy(&s, &out[(size_t)i * 4], 4); memcpy(&c, &out[(size_t)i * 4 + 1], 4);
        bads += s != sincos_vec[3 * i + 1] || c != sincos_vec[3 * i + 2];
    }
    printf("GLSL against the Lean model: lb_pow %u vectors, %d differ; lb_sincos_turn %u vectors, %d differ\n",
           np, badp, ns, bads);
    if (badp || bads) { ++g_fail; puts("FAIL math"); }
    free(in); free(out);
}

/* The walk kernels in GLSL against the Lean binary32 model vectors. Vulkan does not
 * require correctly rounded division or square root, so differences are reported,
 * not counted as failures. */
static void check_kernels(lrt_vk_engine *e) {
    enum { ROW = 22 };
    const uint32_t n = sizeof kernel_vec / sizeof kernel_vec[0] / ROW;
    /* for each mode, the column of the row that each of the four results matches */
    static const int col[3][4] = {{11, 12, 13, 20}, {14, 15, 16, 21}, {17, 18, 19, -1}};
    static const char *name[5] = {"half", "reflect", "refract", "fresnel", "mask"};
    float *in = calloc((size_t)n * STRIDE, 4), *out = calloc((size_t)n * 4, 4);
    int bad[5] = {0};
    for (uint32_t i = 0; i < n; ++i) memcpy(&in[(size_t)i * STRIDE], &kernel_vec[(size_t)ROW * i], 11 * 4);
    for (int m = 0; m < 3; ++m) {
        if (!run(e, 4u + (uint32_t)m, in, out, n, 0)) { ++g_fail; puts("FAIL dispatch"); break; }
        for (uint32_t i = 0; i < n; ++i)
            for (int k = 0; k < 4; ++k) {
                if (col[m][k] < 0) continue;
                uint32_t g; memcpy(&g, &out[(size_t)i * 4 + (size_t)k], 4);
                int which = k == 3 ? (m == 0 ? 3 : 4) : m == 0 ? 0 : m == 1 ? 1 : 2;
                bad[which] += g != kernel_vec[(size_t)ROW * i + (size_t)col[m][k]];
            }
    }
    printf("GLSL against the Lean model, %u rows, words that differ:", n);
    for (int k = 0; k < 5; ++k) printf(" %s %d", name[k], bad[k]);
    putchar('\n');
    free(in); free(out);
}

/* lb_walk in GLSL against the Lean model: rows are a v eta seed | ok wi bounces crossings seed. */
static void check_walk_kernel(lrt_vk_engine *e) {
    enum { ROW = 13 };
    const uint32_t n = sizeof walk_vec / sizeof walk_vec[0] / ROW;
    float *in = calloc((size_t)n * STRIDE, 4), *out = calloc((size_t)n * 4, 4), *cnt = calloc((size_t)n * 4, 4);
    for (uint32_t i = 0; i < n; ++i) memcpy(&in[(size_t)i * STRIDE], &walk_vec[(size_t)ROW * i], 6 * 4);
    if (!run(e, 7, in, out, n, 0) || !run(e, 8, in, cnt, n, 0)) { ++g_fail; puts("FAIL dispatch"); }
    else {
        int rows = 0, paths = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t *w = &walk_vec[(size_t)ROW * i];
            int path = (out[i * 4] != 0.0f) != (w[6] != 0) || (uint32_t)cnt[i * 4] != w[10] ||
                       (uint32_t)cnt[i * 4 + 1] != w[11];
            int word = 0;
            for (int k = 0; k < 3; ++k) {
                uint32_t g; memcpy(&g, &out[(size_t)i * 4 + 1 + (size_t)k], 4);
                word |= w[6] && g != w[7 + k];
            }
            paths += path;
            rows += path || word;
        }
        printf("GLSL lb_walk against the Lean model, %u rows: %d differ, %d take another path\n", n, rows, paths);
    }
    free(in); free(out); free(cnt);
}

/* The shipped lb_half in the GLSL walk against the C header's lb_walk on the same rows. Not a Lean replay. */
static void check_walk_shipped(lrt_vk_engine *e) {
    enum { ROW = 13 };
    const uint32_t n = sizeof walk_vec / sizeof walk_vec[0] / ROW;
    float *in = calloc((size_t)n * STRIDE, 4), *out = calloc((size_t)n * 4, 4), *cnt = calloc((size_t)n * 4, 4);
    for (uint32_t i = 0; i < n; ++i) memcpy(&in[(size_t)i * STRIDE], &walk_vec[(size_t)ROW * i], 6 * 4);
    if (!run(e, 9, in, out, n, 0) || !run(e, 10, in, cnt, n, 0)) { ++g_fail; puts("FAIL dispatch"); }
    else {
        int rows = 0, paths = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t *w = &walk_vec[(size_t)ROW * i];
            float f[6];
            memcpy(f, w, 24);
            uint32_t seed = w[5];
            LbWalk c;
            memset(&c, 0, sizeof c);
            int ok = lb_walk(f[0], f[4], lb_v(f[1], f[2], f[3]), &seed, &c);
            int path = (out[i * 4] != 0.0f) != (ok != 0) || (ok && ((uint32_t)cnt[i * 4] != (uint32_t)c.bounces ||
                                                                      (uint32_t)cnt[i * 4 + 1] != (uint32_t)c.crossings));
            int word = 0;
            const float *cw = &c.wi.x;
            for (int k = 0; k < 3; ++k) word |= ok && memcmp(&out[(size_t)i * 4 + 1 + (size_t)k], &cw[k], 4) != 0;
            paths += path;
            rows += path || word;
        }
        printf("GLSL lb_walk with the shipped lb_half against the C header, %u rows: %d differ, %d take another path\n", n, rows, paths);
    }
    free(in); free(out); free(cnt);
}

/* The walk on the GPU against the C header, both estimates of the same
 * albedo, with coloured surface tint so the value is not trivially one. */
static void check_walk(lrt_vk_engine *e) {
    enum { N = 512 };
    float *in = malloc(sizeof(float) * N * STRIDE), *out = malloc(sizeof(float) * N * 4);
    static LbParams ps[N];
    static LbV wos[N];
    for (int i = 0; i < N; ++i) {
        LbParams *p = &ps[i];
        memset(p, 0, sizeof *p);
        p->specular_weight = p->transmission_weight = 1.0f;
        p->transmission_color[0] = 1.0f; p->transmission_color[1] = 0.7f;
        p->transmission_color[2] = 0.2f;
        p->specular_ior = 1.05f + 1.95f * rnd();
        p->specular_roughness = rnd();
        p->compensate = 1;
        float mu = 0.05f + 0.95f * rnd();
        wos[i] = direction(rnd() < 0.5f ? -mu : mu);
        const float zero[4] = {0, 0, 0, 0};
        pack(in + (size_t)i * STRIDE, p, wos[i], zero);
    }
    if (!run(e, 1, in, out, N, 20000)) { ++g_fail; puts("FAIL dispatch"); return; }
    double gpu[3] = {0}, cpu[3] = {0}, white = 1.0;
    for (int i = 0; i < N; ++i) {
        double sum[3] = {0};
        for (int k = 0; k < 20000; ++k) {
            float r0 = rnd(), r1 = rnd(), r2 = rnd(), r3 = rnd();
            LbSample s;
            if (lb_sample(&ps[i], wos[i], r0, r1, r2, r3, (uint32_t)(rnd() * 16777216.0f), &s))
                for (int c = 0; c < 3; ++c) sum[c] += s.weight[c];
        }
        for (int c = 0; c < 3; ++c) { cpu[c] += sum[c] / 20000 / N; gpu[c] += (double)out[i * 4 + c] / N; }
        if (out[i * 4] < white) white = out[i * 4];
    }
    printf("walk, mean albedo GPU %.4f %.4f %.4f, C %.4f %.4f %.4f, least white channel %.4f\n",
           gpu[0], gpu[1], gpu[2], cpu[0], cpu[1], cpu[2], white);
    for (int c = 0; c < 3; ++c)
        if (!(fabs(gpu[c] - cpu[c]) <= 2e-3) || !(gpu[c] <= 1.0 + 1e-4)) { ++g_fail; puts("FAIL walk"); }
    free(in); free(out);
}

/* ---- furnace through the path tracer ------------------------------------ */
static float tonemap(float x) {
    float y = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    return powf(y < 0 ? 0 : (y > 1 ? 1 : y), 1.0f / 2.2f);
}

/* The furnace scene: a unit sphere, camera at z = 4 looking down -z. Shared by the RGB and the
 * spectral furnace checks. */
enum { FUR_NT = 48, FUR_NP = 96, FUR_W = 128, FUR_H = 128, FUR_NV = (FUR_NT + 1) * FUR_NP };
static float fur_verts[FUR_NV * 8], fur_pos[FUR_NV * 3], fur_rgba[FUR_W * FUR_H * 4];
static uint32_t fur_idx[FUR_NT * FUR_NP * 6], fur_trimat[FUR_NT * FUR_NP * 2];
static float fur_graphs[50 + 64 * 21];

static lrt_vk_rtx_scene *fur_scene(lrt_vk_engine *e) {
    for (int i = 0; i <= FUR_NT; ++i)
        for (int j = 0; j < FUR_NP; ++j) {
            float t = 3.14159265f * i / FUR_NT, p = 6.2831853f * j / FUR_NP, *v = fur_verts + (i * FUR_NP + j) * 8;
            v[0] = v[3] = sinf(t) * cosf(p); v[1] = v[4] = cosf(t); v[2] = v[5] = sinf(t) * sinf(p);
        }
    uint32_t k = 0;
    for (uint32_t i = 0; i < FUR_NT; ++i)
        for (uint32_t j = 0; j < FUR_NP; ++j) {
            uint32_t a = i * FUR_NP + j, b = i * FUR_NP + (j + 1) % FUR_NP, c = a + FUR_NP, d = b + FUR_NP;
            const uint32_t q[6] = {a, b, d, a, d, c};
            memcpy(fur_idx + k, q, sizeof q);
            k += 6;
        }
    for (int i = 0; i < FUR_NV; ++i) memcpy(fur_pos + 3 * i, fur_verts + 8 * i, 3 * sizeof(float));
    lrt_result err = LRT_RESULT_OK;
    return lrt_vk_rtx_scene_build_indexed(e, fur_pos, FUR_NV, fur_idx, FUR_NT * FUR_NP * 2, &err);
}

/* One 80-float material on the furnace sphere. */
static void fur_desc(lrt_vk_material_path_desc *d, const float *mat, const float *lights,
                     uint32_t nlights, uint32_t samples, uint32_t spectral) {
    memset(d, 0, sizeof *d);
    d->vertices = fur_verts; d->nverts = FUR_NV; d->indices = fur_idx; d->ntris = FUR_NT * FUR_NP * 2;
    d->triangle_materials = fur_trimat; d->materials = mat; d->nmaterials = 1;
    d->material_stride_floats = 80; d->graphs = fur_graphs; d->graph_stride_floats = 50 + 64 * 21;
    d->inv_view_proj[0] = d->inv_view_proj[5] = 0.3f;
    d->inv_view_proj[14] = 3.0f; d->inv_view_proj[15] = 1.0f;
    d->camera[2] = 4.0f;
    d->clear_color[0] = d->clear_color[1] = d->clear_color[2] = 0.5f;
    d->width = FUR_W; d->height = FUR_H; d->samples = samples; d->max_depth = 16; d->rr_depth = 8;
    d->seed = 1;
    d->lights = lights; d->nlights = nlights; d->spectral = spectral;
}

/* Mean RGB over the pixels inside the sphere's disc, and the green maximum. */
static void fur_mean(const float *rgba, float mean[3], float *hi) {
    double sum[3] = {0.0, 0.0, 0.0};
    float h = 0.0f;
    int n = 0;
    for (int y = 0; y < FUR_H; ++y)
        for (int x = 0; x < FUR_W; ++x) {
            float u = (2.0f * (x + 0.5f) / FUR_W - 1.0f) * 0.3f, v = (2.0f * (y + 0.5f) / FUR_H - 1.0f) * 0.3f;
            if (sqrtf(u * u + v * v) > 0.2f) continue; /* inside the sphere's disc */
            const float *c = rgba + (y * FUR_W + x) * 4;
            sum[0] += c[0]; sum[1] += c[1]; sum[2] += c[2];
            if (c[1] > h) h = c[1];
            ++n;
        }
    for (int i = 0; i < 3; ++i) mean[i] = (float)(sum[i] / n);
    *hi = h;
}

/* A white dome light, so next-event estimation and MIS run too. */
static const float *fur_dome(void) {
    static float dome[LRT_VK_MATERIAL_PATH_LIGHT_FLOATS] = {0};
    dome[3] = 6.0f; dome[8] = dome[9] = dome[10] = 0.5f; dome[15] = -1.0f;
    return dome;
}

static const struct { const char *name; float metal, rough, trans, coat, thin, sss; } fur_mats[] = {
    {"diffuse", 0, 0.4f, 0, 0, 0, 0}, {"metal", 1, 0.6f, 0, 0, 0, 0},
    {"glass", 0, 0.3f, 1, 0, 0, 0},   {"thin", 0, 0.5f, 1, 0, 1, 0},
    {"coated", 0, 0.5f, 0, 1, 0, 0},  {"subsurface", 0, 0.5f, 0, 0, 0, 1},
    {"rough", 0, 0.8f, 1, 0, 0, 0},   {"rough walk", 0, 0.8f, 1, 0, 0, 0}};

/* The 80-float OpenPBR/LightBSDF material of fur_mats[c]. */
static void fur_material(int c, float mat[80]) {
    memset(mat, 0, 80 * sizeof(float));
    mat[0] = mat[1] = mat[2] = mat[3] = 1; mat[7] = 1;
    mat[8] = mat[9] = mat[10] = 1; mat[11] = fur_mats[c].trans;
    mat[16] = mat[17] = mat[18] = 1; mat[19] = fur_mats[c].sss;
    mat[24] = mat[25] = mat[26] = 1; mat[27] = fur_mats[c].coat;
    mat[39] = 1; mat[40] = fur_mats[c].metal; mat[42] = fur_mats[c].rough; mat[43] = 1.5f;
    mat[44] = 0.1f; mat[45] = 1.6f; mat[51] = fur_mats[c].thin; mat[71] = c == 7 ? 2 : 1;
}

static void check_furnace(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    float plain[8] = {0};
    for (int k2 = 0; k2 < 16; ++k2) {
        const int c = k2 % 8, lit = k2 >= 8;
        float mat[80];
        fur_material(c, mat);
        lrt_vk_material_path_desc d;
        fur_desc(&d, mat, dome, (uint32_t)lit, 256, 0);
        if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
            ++g_fail;
            printf("FAIL render %s: %s\n", fur_mats[c].name, lrt_vk_engine_last_error(e));
            continue;
        }
        float mean3[3], hi = 0.0f;
        fur_mean(fur_rgba, mean3, &hi);
        float env = tonemap(0.5f), mean = mean3[1];
        printf("furnace %-10s %s mean %.3f max %.3f, environment %.3f\n", fur_mats[c].name,
               lit ? "dome light" : "background", mean, hi, env);
        if (lit && !(fabsf(mean - plain[c]) <= 0.006f)) { ++g_fail; puts("FAIL light sampling"); }
        plain[c] = mean;
        if (!(mean <= env + 0.005f) || !(mean > 0.5f * env)) { ++g_fail; puts("FAIL furnace"); }
    }
    lrt_vk_rtx_scene_free(e, s);
}

/* The same furnace in spectral mode: a hero set of three wavelengths per sample, every surface
 * through lightbsdf_spectral.glsl, lights lifted to D65, output through the CIE observer. A white
 * surface under the grey dome stays neutral; every material stays below the environment and above
 * half of it; a coloured base keeps its channel ordering. */
static void check_spectral_furnace(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL spectral scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    float plain[8] = {0};
    for (int k2 = 0; k2 < 16; ++k2) {
        const int c = k2 % 8, lit = k2 >= 8;
        float mat[80];
        fur_material(c, mat);
        lrt_vk_material_path_desc d;
        fur_desc(&d, mat, dome, (uint32_t)lit, 128, 1);
        if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
            ++g_fail;
            printf("FAIL spectral render %s: %s\n", fur_mats[c].name, lrt_vk_engine_last_error(e));
            continue;
        }
        float mean3[3], hi = 0.0f;
        fur_mean(fur_rgba, mean3, &hi);
        float env = tonemap(0.5f), mean = mean3[1];
        printf("spectral furnace %-10s %s mean %.3f %.3f %.3f max %.3f, environment %.3f\n",
               fur_mats[c].name, lit ? "dome light" : "background", mean3[0], mean3[1], mean3[2], hi, env);
        if (c == 0 && (fabsf(mean3[0] - mean3[1]) > 0.004f || fabsf(mean3[1] - mean3[2]) > 0.004f)) {
            ++g_fail; puts("FAIL spectral neutrality");
        }
        if (lit && !(fabsf(mean - plain[c]) <= 0.006f)) { ++g_fail; puts("FAIL spectral light sampling"); }
        plain[c] = mean;
        if (!(mean <= env + 0.005f) || !(mean > 0.5f * env)) { ++g_fail; puts("FAIL spectral furnace"); }
    }
    /* Orange diffuse: the three lanes must keep the base's channel ordering. */
    float mat[80];
    fur_material(0, mat);
    mat[0] = 0.8f; mat[1] = 0.3f; mat[2] = 0.1f;
    lrt_vk_material_path_desc d;
    fur_desc(&d, mat, dome, 1, 128, 1);
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL spectral orange: %s\n", lrt_vk_engine_last_error(e));
    } else {
        float mean3[3], hi = 0.0f;
        fur_mean(fur_rgba, mean3, &hi);
        printf("spectral orange mean %.3f %.3f %.3f\n", mean3[0], mean3[1], mean3[2]);
        if (!(mean3[0] > mean3[1] && mean3[1] > mean3[2] && mean3[0] - mean3[2] > 0.1f)) {
            ++g_fail; puts("FAIL spectral orange");
        }
    }
    lrt_vk_rtx_scene_free(e, s);
}

/* Fluorescence in the spectral mode: a dye on a white diffuse base whose excitation is flat
 * (a(l) = ex_c0) and whose emission spectrum peaks at the red end (c0 = 1, c1 = -0.9: positive
 * on 380-780 nm). With a = 1 everything incident is absorbed and re-emitted, so the furnace
 * stays in the bounds and turns red; the background-only run (indirect fluorescence branch)
 * and the dome-light run (5 nm quadrature NEE) are two estimates of the same illumination and
 * must agree. With a = 0.5 the elastic and fluorescent shares add, so the shift is smaller. */
static void check_spectral_fluorescence(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL fluorescence scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    static const struct { const char *name; float ex; } dyes[] = {{"dye a=1", 1.0f}, {"dye a=0.5", 0.5f}};
    for (int k = 0; k < 2; ++k) {
        float mat[80], fl[LRT_VK_MATERIAL_PATH_FLUOR_FLOATS] = {0};
        fur_material(0, mat);
        fl[0] = 1.0f;                /* yield */
        fl[1] = dyes[k].ex;          /* excitation c0: a(l) = ex */
        fl[9] = 1.0f; fl[10] = -0.9f; /* emission c0 + c1 T1: red-peaked, >= 0 on 380-780 */
        float mean3[2][3] = {{0}}, hi = 0.0f;
        int got[2] = {0};
        for (int lit = 0; lit < 2; ++lit) {
            lrt_vk_material_path_desc d;
            fur_desc(&d, mat, dome, (uint32_t)lit, 128, 1);
            d.fluor = fl; d.nfluor = 1;
            if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
                ++g_fail; printf("FAIL fluorescence render %s: %s\n", dyes[k].name, lrt_vk_engine_last_error(e));
                continue;
            }
            fur_mean(fur_rgba, mean3[lit], &hi);
            got[lit] = 1;
            printf("spectral %s %s mean %.3f %.3f %.3f\n", dyes[k].name,
                   lit ? "dome light" : "background", mean3[lit][0], mean3[lit][1], mean3[lit][2]);
        }
        if (!got[0] || !got[1]) continue;
        float env = tonemap(0.5f);
        for (int lit = 0; lit < 2; ++lit) {
            if (!(mean3[lit][0] > mean3[lit][2] + (k == 0 ? 0.2f : 0.05f))) { ++g_fail; puts("FAIL fluorescence shift"); }
            if (!(mean3[lit][1] <= env + 0.005f) || !(mean3[lit][1] > 0.5f * env)) { ++g_fail; puts("FAIL fluorescence furnace"); }
        }
        if (!(fabsf(mean3[0][0] - mean3[1][0]) <= 0.006f) || !(fabsf(mean3[0][1] - mean3[1][1]) <= 0.006f) ||
            !(fabsf(mean3[0][2] - mean3[1][2]) <= 0.006f)) { ++g_fail; puts("FAIL fluorescence light sampling"); }
    }
    lrt_vk_rtx_scene_free(e, s);
}

/* The 400-cell illuminant table of sc_illum(id), white Y = 1 (pathtrace_spec.c build_table). */
static void fur_illum(int id, float t[400]) {
    float s = sc_illum_scale(id, 0.0f);
    for (int i = 0; i < 400; ++i) t[i] = sc_illum(id, 0.0f, SP_LAMBDA_MIN + (float)i + 0.5f) * s;
}

/* Wavelength importance sampling: the host CDF from wl_build (p = 0.8 q + 0.2/400, q the light
 * spectrum times xbar + ybar + zbar) samples the hero set and the estimator divides by the
 * per-lane density, so the furnace stays unbiased. A light concentrated on 650-780 nm is the
 * sharp case: without the 1/p weight the samples would be red and the mean would shift red. */
static void check_spectral_wavelengths(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL wavelength scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    float mat[80], d65[400], red[400], meanU[3], meanD[3], meanR[3], hi;
    fur_material(0, mat);
    fur_illum(SC_D65, d65);
    for (int i = 0; i < 400; ++i) red[i] = i >= 270 ? 1.0f : 0.0f;
    WlSampler wd, wr;
    wl_build(&wd, d65, 1);
    wl_build(&wr, red, 1);
    lrt_vk_material_path_desc d;
    fur_desc(&d, mat, dome, 1, 128, 1);
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL wavelength uniform: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanU, &hi);
    fur_desc(&d, mat, dome, 1, 128, 1); d.wl_cdf = wd.cdf; d.nwl_cdf = 401;
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL wavelength D65: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanD, &hi);
    fur_desc(&d, mat, dome, 1, 128, 1); d.wl_cdf = wr.cdf; d.nwl_cdf = 401;
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL wavelength red: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanR, &hi);
    printf("spectral wavelengths: uniform %.3f %.3f %.3f  D65 density %.3f %.3f %.3f  650-780 density %.3f %.3f %.3f\n",
           meanU[0], meanU[1], meanU[2], meanD[0], meanD[1], meanD[2], meanR[0], meanR[1], meanR[2]);
    for (int c = 0; c < 3; ++c) {
        if (!(fabsf(meanD[c] - meanU[c]) <= 0.008f)) { ++g_fail; puts("FAIL wavelength D65 density"); break; }
        if (!(fabsf(meanR[c] - meanU[c]) <= 0.02f)) { ++g_fail; puts("FAIL wavelength red density"); break; }
    }
    lrt_vk_rtx_scene_free(e, s);
}

/* Inverse of the ACES-like tonemap + 2.2 gamma used by the renderer; for the linear ratios. */
static float fur_detonemap(float v) {
    float lo = 0.0f, hi = 16.0f;
    for (int i = 0; i < 60; ++i) {
        float m = 0.5f * (lo + hi);
        if (tonemap(m) < v) lo = m; else hi = m;
    }
    return 0.5f * (lo + hi);
}

/* Illuminant A: with the CIE illuminant A table on the 400 cells (white Y = 1) the white
 * furnace turns the illuminant's own colour. Linear per channel, the A render equals the D65
 * render times the linear RGB of the illuminant white (D65 gives (1, 1, 1)). */
static void check_spectral_illuminant(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL illuminant scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    float mat[80], illA[400], meanD[3], meanA[3], hi;
    fur_material(0, mat);
    fur_illum(SC_A, illA);
    lrt_vk_material_path_desc d;
    fur_desc(&d, mat, dome, 1, 128, 1);
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL illuminant D65: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanD, &hi);
    fur_desc(&d, mat, dome, 1, 128, 1); d.illuminant = illA; d.nilluminant = 400;
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL illuminant A: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanA, &hi);
    float xyz[3], rgbA[3];
    sc_xyz(SC_A, 0.0f, NULL, xyz);
    sp_xyz_to_rgb(xyz, rgbA);
    printf("spectral illuminant A: %.3f %.3f %.3f  D65 %.3f %.3f %.3f  illuminant rgb %.3f %.3f %.3f\n",
           meanA[0], meanA[1], meanA[2], meanD[0], meanD[1], meanD[2], rgbA[0], rgbA[1], rgbA[2]);
    for (int c = 0; c < 3; ++c) {
        float ld = fur_detonemap(meanD[c]), la = fur_detonemap(meanA[c]);
        float ratio = ld > 1e-6f ? la / ld : 0.0f;
        if (!(fabsf(ratio - rgbA[c]) <= 0.05f * rgbA[c])) { ++g_fail; puts("FAIL illuminant A colour"); break; }
    }
    lrt_vk_rtx_scene_free(e, s);
}

/* Explicit spectral inputs: a cosine-8 base spectrum from the spectra block replaces the RGB
 * lift. The same RGB colour encoded as spectrum8 reproduces the lifted render; a blue spectrum
 * on a red RGB base renders blue. */
static void check_spectral_inputs(lrt_vk_engine *e) {
    lrt_vk_rtx_scene *s = fur_scene(e);
    if (!s) { ++g_fail; printf("FAIL inputs scene: %s\n", lrt_vk_engine_last_error(e)); return; }
    const float *dome = fur_dome();
    lrt_result err = LRT_RESULT_OK;
    float mat[80], meanLift[3], meanSame[3], meanBlue[3], hi;
    fur_material(0, mat);
    mat[0] = 0.8f; mat[1] = 0.3f; mat[2] = 0.1f;
    lrt_vk_material_path_desc d;
    fur_desc(&d, mat, dome, 1, 128, 1);
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL inputs lift: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanLift, &hi);
    float sp[LRT_VK_MATERIAL_PATH_SPECTRA_FLOATS] = {0}, org[3] = {0.8f, 0.3f, 0.1f}, blu[3] = {0.2f, 0.2f, 1.0f};
    sp[0] = 1.0f; /* flags: base_color explicit */
    sp_s8_from_rgb(org, sp + 1);
    fur_desc(&d, mat, dome, 1, 128, 1); d.spectra = sp; d.nspectra = 1;
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL inputs same: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanSame, &hi);
    sp_s8_from_rgb(blu, sp + 1);
    fur_desc(&d, mat, dome, 1, 128, 1); d.spectra = sp; d.nspectra = 1;
    if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, fur_rgba, &err) != 0) {
        ++g_fail; printf("FAIL inputs blue: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_rtx_scene_free(e, s); return;
    }
    fur_mean(fur_rgba, meanBlue, &hi);
    printf("spectral inputs: lift %.3f %.3f %.3f  spectrum8 same %.3f %.3f %.3f  spectrum8 blue %.3f %.3f %.3f\n",
           meanLift[0], meanLift[1], meanLift[2], meanSame[0], meanSame[1], meanSame[2],
           meanBlue[0], meanBlue[1], meanBlue[2]);
    for (int c = 0; c < 3; ++c)
        if (!(fabsf(meanSame[c] - meanLift[c]) <= 0.008f)) { ++g_fail; puts("FAIL inputs spectrum8 lift"); break; }
    if (!(meanBlue[2] > meanBlue[0] + 0.1f && meanBlue[2] > meanBlue[1])) { ++g_fail; puts("FAIL inputs spectrum8 override"); }
    lrt_vk_rtx_scene_free(e, s);
}


/* walkdump in.bin out.bin: lb_walk on the GPU for rows of (a, v.xyz, eta, seed) written by
 * lightbsdf_walk_precision gen; writes (ok, wi.xyz, bounces, crossings) per row. */
static int walk_dump(lrt_vk_engine *e, const char *inp, const char *outp) {
    FILE *fi = fopen(inp, "rb"), *fo = fopen(outp, "wb");
    if (!fi || !fo) return 2;
    enum { CH = 1 << 18 };
    float *in = calloc((size_t)CH * STRIDE, 4), *o7 = calloc((size_t)CH * 4, 4), *o8 = calloc((size_t)CH * 4, 4);
    uint32_t row[6];
    uint32_t n = 0;
    long total = 0;
    for (;;) {
        int got = fread(row, 24, 1, fi) == 1;
        if (got) { memcpy(&in[(size_t)n * STRIDE], row, 24); ++n; }
        if (n == CH || (!got && n)) {
            if (!run(e, 9, in, o7, n, 0) || !run(e, 10, in, o8, n, 0)) return 2;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t w[6] = {o7[i * 4] != 0.0f};
                memcpy(w + 1, &o7[i * 4 + 1], 12);
                w[4] = (uint32_t)o8[i * 4];
                w[5] = (uint32_t)o8[i * 4 + 1];
                fwrite(w, 24, 1, fo);
            }
            total += n;
            n = 0;
        }
        if (!got) break;
    }
    fclose(fi); fclose(fo);
    printf("walked %ld rows\n", total);
    return 0;
}

int main(int argc, char **argv) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    opt.want_ray_tracing = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));
    if (argc == 4 && !strcmp(argv[1], "walkdump")) { int rc = walk_dump(e, argv[2], argv[3]); lrt_vk_engine_destroy(e); return rc; }
    check_eval(e);
    check_albedo(e);
    check_math(e);
    check_kernels(e);
    check_walk_kernel(e);
    check_walk_shipped(e);
    check_walk(e);
    check_furnace(e);
    check_spectral_furnace(e);
    check_spectral_fluorescence(e);
    check_spectral_wavelengths(e);
    check_spectral_illuminant(e);
    check_spectral_inputs(e);
    lrt_vk_engine_destroy(e);
    printf("%d failures\n", g_fail);
    return g_fail != 0;
}
