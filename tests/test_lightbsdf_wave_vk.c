/*
 * Wave diffraction (EXT-006) on the GPU: vk/shaders/lightbsdf_wave.glsl against
 * examples/mtlxrender/lightbsdf_wave.h, evaluation, sampling and pdf, first and all orders,
 * metal and coat. Skips (exit 0) without a Vulkan device.
 * Shader: glslangValidator -V --target-env vulkan1.1 --vn lightbsdf_wave_vk_test_spv
 *         -o tests/lightbsdf_wave_vk_test.spv.h tests/lightbsdf_wave_vk_test.comp
 */
#include "lightrt_c_vk.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define SP_NO_TABLES
#include "lightbsdf_wave.h"
#include "lightbsdf_wave_rows.h"
#include "lightbsdf_wave_vk_test.spv.h"

#define N 65536
_Static_assert(sizeof(WaveRow) == 102 * 4, "row layout of lightbsdf_wave_vk_test.comp");

int main(void) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));

    const size_t in_bytes = N * sizeof(WaveRow), out_bytes = (size_t)N * WAVE_RES * sizeof(float);
    WaveRow *rows = malloc(in_bytes);
    float *want = calloc(1, out_bytes), *out = calloc(1, out_bytes);
    if (!rows || !want || !out) return 1;
    for (int i = 0; i < N; ++i) {
        WaveRow *r = &rows[i];
        wave_row(i, r);
        float *w = want + (size_t)i * WAVE_RES;
        w[3] = lbs_wave_eval(&r->p, r->w, r->wo, r->wi, r->nm, w);
        LbSample s;
        if (!lbs_wave_sample(&r->p, r->w, r->wo, r->r[0], r->r[1], r->r[2], r->r[3], r->seed, r->nm, &s)) continue;
        const float v[10] = {1.0f, s.weight[0], s.weight[1], s.weight[2], s.pdf, s.wi.x, s.wi.y, s.wi.z,
                             (float)s.transmitted, (float)s.delta};
        memcpy(w + 4, v, sizeof v);
    }

    static vk_pipeline pipe;
    const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    vk_buffer b[2];
    memset(b, 0, sizeof b);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set;
    const uint32_t push[4] = {0, N, 0, 0};
    int ok = vk_pipeline_build(e, lightbsdf_wave_vk_test_spv, sizeof lightbsdf_wave_vk_test_spv, 2, types, 16, NULL, &pipe) &&
             vk_buffer_create(e, in_bytes, &b[0]) && vk_buffer_create(e, out_bytes, &b[1]) &&
             vk_buffer_write(e, &b[0], rows, in_bytes) && vk_descriptors_bind(e, pipe.dsl, b, 2, &pool, &set) &&
             vk_dispatch(e, &pipe, set, push, 16, (N + 63) / 64) && vk_buffer_read(e, &b[1], out, out_bytes);
    if (!ok) { puts("FAIL: GPU dispatch"); return 1; }
    WaveCmp c = wave_compare(want, out, N, 1e-3);
    printf("wave BSDF on GLSL: %d rows, %d differ beyond 1e-3, %d sample-branch flips, worst relative difference %.2g\n",
           N, c.bad, c.flips, c.worst);
    lrt_vk_engine_destroy(e);
    return c.bad > N / 2000 || c.flips > N / 2000;
}
