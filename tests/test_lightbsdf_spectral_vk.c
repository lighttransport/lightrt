/*
 * Spectral LightBSDF on the GPU: lbs_eval / lbs_sample of vk/shaders/lightbsdf_spectral.glsl
 * against examples/mtlxrender/lightbsdf_spectral.h on random spectral materials (dispersive and
 * fluorescent included). Skips (exit 0) without a Vulkan device.
 */
#include "lightrt_c_vk.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define SP_NO_TABLES
#include "lightbsdf_spectral.h"
#include "lightbsdf_spectral_vk_test.spv.h"

#define ROW 100
#define RES 16
#define N 16384

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}
static void colour(float c[8]) {
    c[0] = 0.2f + 0.6f * rnd();
    for (int k = 1; k < 8; ++k) c[k] = (rnd() - 0.5f) * 0.4f / (float)k;
}
static LbV direction(float z) {
    float phi = 6.2831853f * rnd(), r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
    return lb_v(r * cosf(phi), r * sinf(phi), z);
}

int main(void) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));

    const float B[3] = {1.03961212f, 0.231792344f, 1.01046945f}, C[3] = {0.00600069867f, 0.0200179144f, 103.560653f};
    float *in = calloc((size_t)N * ROW, sizeof(float)), *out = calloc((size_t)N * RES, sizeof(float));
    float *want = calloc((size_t)N * RES, sizeof(float));
    for (int i = 0; i < N; ++i) {
        LbsParams p;
        memset(&p, 0, sizeof p);
        p.base_weight = rnd(); p.base_metalness = rnd() < 0.3f ? rnd() : 0.0f;
        p.specular_weight = rnd(); p.specular_roughness = 0.3f + 0.7f * rnd(); p.specular_ior = 1.05f + 1.95f * rnd();
        p.transmission_weight = rnd() < 0.4f ? rnd() : 0.0f; p.transmission_depth = rnd() < 0.5f ? 0.0f : 1.0f;
        p.subsurface_weight = rnd() < 0.3f ? rnd() : 0.0f;
        p.coat_weight = rnd() < 0.4f ? rnd() : 0.0f; p.coat_roughness = 0.3f + 0.7f * rnd(); p.coat_ior = 1.05f + 1.95f * rnd();
        p.thin_walled = rnd() < 0.3f;
        colour(p.base_color); colour(p.transmission_color); colour(p.subsurface_color); colour(p.coat_color);
        if (i % 3 == 0) for (int k = 0; k < 3; ++k) { p.specular_b[k] = B[k]; p.specular_c[k] = C[k]; }
        if (i % 4 == 1) {
            p.fluor_yield = rnd(); colour(p.fluor_excitation); colour(p.fluor_emission);
            for (int k = 0; k < 8; ++k) { p.fluor_excitation[k] = fabsf(p.fluor_excitation[k]) * 0.5f; p.fluor_emission[k] = fabsf(p.fluor_emission[k]); }
        }
        if (i % 5 == 2) { /* skin subsurface albedo (skin.h / skin.glsl) */
            p.subsurface_weight = 0.3f + 0.7f * rnd();
            p.skin.weight = rnd() < 0.5f ? 1.0f : rnd(); p.skin.melanin = 0.002f + 0.4f * rnd() * rnd();
            p.skin.eumelanin = rnd(); p.skin.epidermis = 10.0f + 140.0f * rnd();
            p.skin.blood = 0.002f + 0.078f * rnd(); p.skin.oxygen = 0.5f + 0.5f * rnd();
        }
        /* half of the skin rows: full coat weight, view (and for some, light) on the grazing strip
         * [1/16384, 1/32], where the coat's own certified pass reaches the skin */
        if (i % 7 == 3) { /* a thin film on the glass */
            p.film_weight = rnd() < 0.5f ? 1.0f : rnd(); p.film_ior = 1.0f + rnd(); p.film_thickness = 50.0f + 1000.0f * rnd();
        }
        int coat_strip = i % 10 == 2;
        if (coat_strip) p.coat_weight = 1.0f;
        lbs_prepare(&p);
        LbV wo = direction(coat_strip ? 0.03125f * exp2f(-9.0f * rnd())
                                      : (rnd() < 0.3f ? -1.0f : 1.0f) * (0.1f + 0.9f * rnd()));
        LbV wi = direction(coat_strip && i % 20 == 2 ? 0.03125f * exp2f(-9.0f * rnd())
                                                     : (rnd() < 0.5f ? -1.0f : 1.0f) * (0.1f + 0.9f * rnd()));
        float nm[3], r[4];
        for (int k = 0; k < 3; ++k) nm[k] = 380.0f + 400.0f * rnd();
        for (int k = 0; k < 4; ++k) r[k] = rnd();
        uint32_t seed = (uint32_t)(rnd() * 16777216.0f);
        float *row = in + (size_t)i * ROW;
        memcpy(row, &p, sizeof p);
        const float tail[13] = {wo.x, wo.y, wo.z, wi.x, wi.y, wi.z, nm[0], nm[1], nm[2], r[0], r[1], r[2], r[3]};
        _Static_assert(sizeof(LbsParams) == 84 * 4, "row layout: LbsParams is 84 words");
        memcpy(row + 84, tail, sizeof tail);
        memcpy(row + 97, &seed, 4);
        float *w = want + (size_t)i * RES;
        w[3] = lbs_eval(&p, wo, wi, nm, w);
        LbSample s;
        w[4] = (float)lbs_sample(&p, wo, r[0], r[1], r[2], r[3], seed, nm, &s);
        if (w[4] != 0.0f) {
            w[5] = s.weight[0]; w[6] = s.weight[1]; w[7] = s.weight[2]; w[8] = s.pdf;
            w[9] = s.wi.x; w[10] = s.wi.y; w[11] = s.wi.z; w[12] = (float)s.transmitted; w[13] = (float)s.delta;
        }
    }

    static vk_pipeline pipe;
    const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    vk_buffer b[2];
    memset(b, 0, sizeof b);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set;
    const uint32_t push[4] = {0, N, 0, 0};
    int ok = vk_pipeline_build(e, lightbsdf_spectral_vk_test_spv, sizeof lightbsdf_spectral_vk_test_spv, 2, types, 16, NULL, &pipe) &&
             vk_buffer_create(e, (VkDeviceSize)N * ROW * 4, &b[0]) && vk_buffer_create(e, (VkDeviceSize)N * RES * 4, &b[1]) &&
             vk_buffer_write(e, &b[0], in, (size_t)N * ROW * 4) && vk_descriptors_bind(e, pipe.dsl, b, 2, &pool, &set) &&
             vk_dispatch(e, &pipe, set, push, 16, (N + 63) / 64) && vk_buffer_read(e, &b[1], out, (size_t)N * RES * 4);
    if (!ok) { puts("FAIL: GPU dispatch"); return 1; }

    int bad = 0, flips = 0, compared = 0;
    double worst = 0.0;
    for (int i = 0; i < N; ++i) {
        const float *g = out + (size_t)i * RES, *c = want + (size_t)i * RES;
        int n = 4;
        if ((g[4] != 0.0f) != (c[4] != 0.0f)) { ++flips; n = 4; }
        else if (c[4] != 0.0f) {
            if (g[12] != c[12] || g[13] != c[13]) { ++flips; }
            else n = 9;
        }
        for (int k = 0; k < n + (n == 9 ? 0 : 0); ++k) {
            if (k == 4) continue; /* ok flag */
            double ref = c[k < 4 ? k : k], e1 = fabs((double)g[k] - ref) / fmax(1e-2, fabs(ref));
            if (n == 4 && k >= 4) break;
            if (e1 > worst) worst = e1;
            if (!(e1 < 1e-3)) { ++bad; break; }
        }
        ++compared;
    }
    printf("spectral BSDF on GLSL: %d rows, %d differ beyond 1e-3, %d sample-branch flips, worst relative difference %.2g\n",
           compared, bad, flips, worst);
    lrt_vk_engine_destroy(e);
    return (bad > N / 500 || flips > N / 500) ? 1 : 0;
}
