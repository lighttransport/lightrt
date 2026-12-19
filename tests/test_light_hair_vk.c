/*
 * LightHairBSDF on the Vulkan device (vk/shaders/light_hair.glsl, float) against the C double reference
 * (examples/mtlxrender/light_hair.h): values at three wavelengths and the sampling pdf, at random
 * parameters, fiber directions, offsets and wavelengths. Prints the device; skips (exit 0) without one.
 * Error per value: |gpu - c| / max(|c|, 1e-3 * scale), scale = the case's largest value.
 */
#include "lightrt_c_vk.c"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../examples/mtlxrender/light_hair.h"
#include "light_hair_vk_test.spv.h"
#define N 65536
static uint64_t S = 12345;
static double U(void) { S = S * 6364136223846793005ULL + 1442695040888963407ULL; return ((S >> 11) + 0.5) / 9007199254740992.0; }
static void sphere(double v[3]) { double z = 2 * U() - 1, ph = 2 * LH_PI * U(), s = sqrt(1 - z * z); v[0] = s * cos(ph); v[1] = s * sin(ph); v[2] = z; }
int main(void) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1; opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));
    float *in = calloc((size_t)N * 40, 4), *out = calloc((size_t)N * 4, 4);
    LhParams *P = calloc(N, sizeof(LhParams));
    for (int i = 0; i < N; ++i) {
        LhParams *p = &P[i];
        lh_default(p);
        p->ior = 1.4 + 0.3 * U(); p->vR = 0.01 + 0.29 * U(); p->sR = 0.05 + 0.45 * U();
        p->vTT = 0.01 + 0.29 * U(); p->sTT = 0.05 + 0.45 * U(); p->vTRT = 0.01 + 0.29 * U(); p->sTRT = 0.05 + 0.45 * U();
        p->cuticle = 0.45 + 0.1 * U(); p->eumelanin = 4 * U() * U(); p->pheomelanin = 2 * U() * U();
        if (i % 4 == 0) for (int k = 0; k < 9; ++k) p->dye[k] = 1.5 * U();
        if (i % 2) { p->medulla = 0.5 * U(); p->medulla_scatter = 60 * U(); p->medulla_melanin = U(); }
        if (i % 3 == 0) p->voids = 5 * U();
        p->g = 0.8 * U();
        if (i % 5 == 1) p->aspect = 0.5 + 0.5 * U();
        if (i % 7 == 3) p->facet_shifts = 1;
        float *b = in + (size_t)i * 40;
        b[37] = (float)p->aspect; b[38] = (float)p->facet_shifts; p->aspect = b[37];
        double q[24] = {p->ior, p->vR, p->sR, p->vTT, p->sTT, p->vTRT, p->sTRT, p->cuticle, p->eumelanin, p->pheomelanin};
        for (int k = 0; k < 9; ++k) q[10 + k] = p->dye[k];
        q[19] = p->medulla; q[20] = p->medulla_scatter; q[21] = p->medulla_melanin; q[22] = p->voids; q[23] = p->g;
        for (int k = 0; k < 24; ++k) { b[k] = (float)q[k]; }
        /* the reference uses exactly the float inputs */
        p->ior = b[0]; p->vR = b[1]; p->sR = b[2]; p->vTT = b[3]; p->sTT = b[4]; p->vTRT = b[5]; p->sTRT = b[6];
        p->cuticle = b[7]; p->eumelanin = b[8]; p->pheomelanin = b[9];
        for (int k = 0; k < 9; ++k) p->dye[k] = b[10 + k];
        p->medulla = b[19]; p->medulla_scatter = b[20]; p->medulla_melanin = b[21]; p->voids = b[22]; p->g = b[23];
        double T[3], wo[3], wi[3];
        sphere(T); sphere(wo); sphere(wi);
        for (int k = 0; k < 3; ++k) { b[24 + k] = (float)T[k]; b[27 + k] = (float)wo[k]; b[30 + k] = (float)wi[k]; }
        b[33] = (float)(1.98 * U() - 0.99);
        for (int k = 0; k < 3; ++k) b[34 + k] = (float)(380 + 400 * U());
    }
    static vk_pipeline pipe;
    const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    vk_buffer bufs[2];
    memset(bufs, 0, sizeof bufs);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set;
    if (!vk_pipeline_build(e, light_hair_vk_test_spv, sizeof light_hair_vk_test_spv, 2, types, 16, NULL, &pipe) ||
        !vk_buffer_create(e, (VkDeviceSize)N * 40 * 4, &bufs[0]) || !vk_buffer_create(e, (VkDeviceSize)N * 4 * 4, &bufs[1]) ||
        !vk_buffer_write(e, &bufs[0], in, (size_t)N * 40 * 4) || !vk_descriptors_bind(e, pipe.dsl, bufs, 2, &pool, &set)) {
        puts("FAIL: pipeline"); return 1;
    }
    const uint32_t push[4] = {N, 0, 0, 0};
    if (!vk_dispatch(e, &pipe, set, push, 16, (N + 63) / 64) || !vk_buffer_read(e, &bufs[1], out, (size_t)N * 4 * 4)) {
        puts("FAIL: dispatch"); return 1;
    }
    if (getenv("LH_TT")) {   /* debug build writes TT: M, N, A at nm[0], x */
        int i = atoi(getenv("LH_TT"));
        const float *b = in + (size_t)i * 40;
        double T[3] = {b[24], b[25], b[26]}, wo[3] = {b[27], b[28], b[29]}, wi[3] = {b[30], b[31], b[32]};
        double lt = sqrt(lh_dot(T, T)), lo = sqrt(lh_dot(wo, wo));
        for (int k = 0; k < 3; ++k) { T[k] /= lt; wo[k] /= lo; }
        LhGeo G = lh_geometry(&P[i], T, wo, b[33]);
        double thetaI = asin(lh_dot(wi, T)), phi = atan2(lh_dot(wi, G.ey), lh_dot(wi, G.ex)), al = LH_PI * P[i].cuticle - LH_PI / 2;
        double m1 = lh_long(P[i].vTT, sin(thetaI + lh_shift(&P[i], 1, al, G.co)), cos(thetaI + lh_shift(&P[i], 1, al, G.co)), G.so, G.co);
        double Phi = 2 * G.gammaT - 2 * G.gammaO + LH_PI, x = lh_wrap(phi - Phi);
        double n1 = lh_logistic(x, P[i].sTT * sqrt(LH_PI / 8));
        double a[5];
        lh_lobes(&P[i], lh_sigma_a(&P[i], b[34]), G.f, G.f2, cos(G.gammaT), sin(G.gammaT), G.cosT, a);
        printf("gpu M %.7e N %.7e A %.7e x %.7f\ncpu M %.7e N %.7e A %.7e x %.7f\n", out[i*4], out[i*4+1], out[i*4+2], out[i*4+3], m1, n1, a[1], x);
        return 0;
    }
    if (getenv("LH_ANGLES")) {   /* debug build of the shader writes gammaO, gammaT, phi, thetaI */
        double e[4] = {0};
        for (int i = 0; i < N; ++i) {
            const float *b = in + (size_t)i * 40;
            double T[3] = {b[24], b[25], b[26]}, wo[3] = {b[27], b[28], b[29]}, wi[3] = {b[30], b[31], b[32]};
            double lt = sqrt(lh_dot(T, T)), lo = sqrt(lh_dot(wo, wo));
            for (int k = 0; k < 3; ++k) { T[k] /= lt; wo[k] /= lo; }
            if (fabs(lh_dot(wo, T)) > 0.999 || fabs(lh_dot(wi, T)) > 0.999) continue;
            LhGeo G = lh_geometry(&P[i], T, wo, b[33]);
            double ref[4] = {G.gammaO, G.gammaT, atan2(lh_dot(wi, G.ey), lh_dot(wi, G.ex)), asin(lh_dot(wi, T))};
            for (int k = 0; k < 4; ++k) { double d = fabs(out[i * 4 + k] - ref[k]); if (k == 2 && d > 6) d = fabs(d - 2 * LH_PI); if (d > e[k]) e[k] = d; }
        }
        printf("angle max abs error: gammaO %.3e gammaT %.3e phi %.3e thetaI %.3e\n", e[0], e[1], e[2], e[3]);
        return 0;
    }
    double ev = 0, ep = 0, evs[8] = {0};
    int n = 0, worst = -1;
    for (int i = 0; i < N; ++i) {
        const float *b = in + (size_t)i * 40;
        double T[3] = {b[24], b[25], b[26]}, wo[3] = {b[27], b[28], b[29]}, wi[3] = {b[30], b[31], b[32]};
        double lt = sqrt(T[0] * T[0] + T[1] * T[1] + T[2] * T[2]), lo = sqrt(wo[0] * wo[0] + wo[1] * wo[1] + wo[2] * wo[2]);
        for (int k = 0; k < 3; ++k) { T[k] /= lt; wo[k] /= lo; }
        LhGeo G = lh_geometry(&P[i], T, wo, b[33]);
        float c[3];
        double pc = lh_eval(&P[i], &G, wi, b + 34, 3, c);
        if (fabs(lh_dot(wo, T)) > 0.999 || fabs(lh_dot(wi, T)) > 0.999) continue;  /* near the fiber axis: ill-conditioned */
        double sc = fmax(fabs(c[0]), fmax(fabs(c[1]), fabs(c[2])));
        for (int k = 0; k < 3; ++k) {
            double r = fabs(out[i * 4 + k] - c[k]) / fmax(fabs(c[k]), 1e-3 * sc + 1e-12);
            if (r > ev) { ev = r; worst = i; }
        }
        double r = fabs(out[i * 4 + 3] - pc) / fmax(fabs(pc), 1e-6);
        if (r > ep) ep = r;
        ++n;
    }
    (void)evs;
    if (getenv("LH_DEBUG") && worst >= 0) {
        const float *b = in + (size_t)worst * 40;
        double T[3] = {b[24], b[25], b[26]}, wo[3] = {b[27], b[28], b[29]}, wi[3] = {b[30], b[31], b[32]};
        printf("so %.6f si %.6f h %.6f nm %.1f %.1f %.1f gpu %.6e %.6e %.6e pdf %.6e\n", lh_dot(wo, T) / sqrt(lh_dot(T, T) * lh_dot(wo, wo)),
               lh_dot(wi, T) / sqrt(lh_dot(T, T) * lh_dot(wi, wi)), b[33], b[34], b[35], b[36], out[worst * 4], out[worst * 4 + 1], out[worst * 4 + 2], out[worst * 4 + 3]);
        double lt = sqrt(lh_dot(T, T)), lo = sqrt(lh_dot(wo, wo));
        for (int k = 0; k < 3; ++k) { T[k] /= lt; wo[k] /= lo; }
        LhGeo G = lh_geometry(&P[worst], T, wo, b[33]);
        float c[3];
        double pc = lh_eval(&P[worst], &G, wi, b + 34, 3, c);
        printf("cpu %.6e %.6e %.6e pdf %.6e; params ior %.3f s %.3f %.3f %.3f cut %.3f eu %.3f ph %.3f med %.3f voids %.3f\n", c[0], c[1], c[2], pc,
               b[0], b[2], b[4], b[6], b[7], b[8], b[9], b[19], b[22]);
        int cnt = 0;
        for (int i = 0; i < N; ++i) { (void)i; }
        (void)cnt;
    }
    printf("%d cases: values max relative error %.3e, pdf %.3e\n", n, ev, ep);
    if (worst >= 0) {
        const float *b = in + (size_t)worst * 40;
        printf("worst index %d; worst case: vR %.4f vTT %.4f vTRT %.4f, h %.4f\n", worst, b[1], b[3], b[5], b[33]);
    }
    int bad = !(ev < 1e-3 && ep < 1e-3);
    puts(bad ? "FAIL: above 1e-3" : "within 1e-3");
    lrt_vk_engine_destroy(e);
    return bad;
}
