/*
 * Exhaustive accuracy of the GLSL skin factors (vk/shaders/skin.glsl) on the Vulkan device, for Lean
 * LightBsdfSkinInputs (tau_rel_vk / v_rel_vk). The counterpart of examples/mtlxrender/tests/skin_exhaustive.c:
 * every float wavelength in [380, 780]: base, eumelanin, pheomelanin, dermal scattering (GLSL pow) and the
 * two haemoglobin interpolations (GLSL division in the index) against double references with the decimal
 * constants; every float packaging argument the code can form: lbs_skin_pack (GLSL exp, Taylor series below 0.5)
 * against (1 - e^-x) / x. Vulkan sets no tight bound on pow and exp, so this is a property of the device and
 * driver that ran it, printed with the device name. Exits non-zero above the bounds Lean assumes
 * (factors 4e-6, packaging 2e-6). Skips (exit 0) without a Vulkan device.
 */
#include "lightrt_c_vk.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SP_NO_TABLES
#include "skin.h"
#include "skin_glsl_exhaustive_vk.spv.h"

#define CHUNK (1u << 20)

static double rel(double a, double b) { return fabs(a / b - 1.0); }
static double tab(const float *T, double t) {
    if (t < 0) t = 0;
    if (t > 80) t = 80;
    int i = (int)t; if (i > 79) i = 79;
    double f = t - i;
    return T[i] * (1.0 - f) + T[i + 1] * f;
}
static uint32_t bits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static float flt(uint32_t u) { float x; memcpy(&x, &u, 4); return x; }

int main(void) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1; opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));

    static vk_pipeline pipe;
    const VkDescriptorType types[1] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    vk_buffer b;
    memset(&b, 0, sizeof b);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set;
    float *out = malloc((size_t)CHUNK * 8 * 4);
    if (!vk_pipeline_build(e, skin_glsl_exhaustive_vk_spv, sizeof skin_glsl_exhaustive_vk_spv, 1, types, 16, NULL, &pipe) ||
        !vk_buffer_create(e, (VkDeviceSize)CHUNK * 8 * 4, &b) || !vk_descriptors_bind(e, pipe.dsl, &b, 1, &pool, &set)) {
        puts("FAIL: pipeline"); return 1;
    }
    const float *c = LBS_SKIN_COEF;
    double ef[6] = {0}, tmin = 1e30, tmax = 0;
    uint32_t lo = bits(380.0f), hi = bits(780.0f);
    for (uint32_t s = lo; s <= hi; s += CHUNK) {
        uint32_t n = hi - s + 1 < CHUNK ? hi - s + 1 : CHUNK;
        const uint32_t push[4] = {0, n, s, 0};
        if (!vk_dispatch(e, &pipe, set, push, 16, (n + 63) / 64) || !vk_buffer_read(e, &b, out, (size_t)n * 8 * 4)) {
            puts("FAIL: dispatch"); return 1;
        }
        for (uint32_t i = 0; i < n; ++i) {
            double x = flt(s + i), t = (x - 380.0) / 5.0;
            double ref[6] = {7.84e8 * pow(x, -3.255), 6.6e11 * pow(x, -3.33),
                             6.6e11 / 3.0 * pow(500.0, -3.33) * pow(x / 500.0, -2.5), (double)c[6] * pow(x / 500.0, -1.3),
                             tab(LBS_SKIN_HBO2, t), tab(LBS_SKIN_HB, t)};
            for (int k = 0; k < 6; ++k) { double r = rel(out[(size_t)i * 8 + k], ref[k]); if (r > ef[k]) ef[k] = r; }
            tmin = fmin(tmin, fmin(ref[4], ref[5])); tmax = fmax(tmax, fmax(ref[4], ref[5]));
        }
    }
    double ep = 0;
    uint32_t p0 = bits((float)(tmin * c[7] * 0.99999)), p1 = bits((float)(tmax * c[7] * 1.00001));
    for (uint32_t s = p0; s <= p1; s += CHUNK * 8) {
        uint32_t n = p1 - s + 1 < CHUNK * 8 ? p1 - s + 1 : CHUNK * 8;
        const uint32_t push[4] = {1, n, s, 0};
        if (!vk_dispatch(e, &pipe, set, push, 16, (n + 63) / 64) || !vk_buffer_read(e, &b, out, (size_t)n * 4)) {
            puts("FAIL: dispatch"); return 1;
        }
        for (uint32_t i = 0; i < n; ++i) {
            double x = flt(s + i), r = rel(out[i], -expm1(-x) / x);
            if (r > ep) ep = r;
        }
    }
    const char *nmz[6] = {"base", "eumelanin", "pheomelanin", "musp", "hbo2", "hb"};
    printf("%u wavelengths in [380, 780]\n", hi - lo + 1);
    int bad = 0;
    for (int k = 0; k < 6; ++k) { printf("%-12s max relative error %.6e\n", nmz[k], ef[k]); bad |= ef[k] + 1e-12 > 4e-6; }
    printf("%u packaging arguments: max relative error %.6e\n", p1 - p0 + 1, ep);
    bad |= ep + 1e-12 > 2e-6;
    puts(bad ? "FAIL: above the Lean bounds (4e-6, packaging 2e-6)" : "within the Lean bounds (4e-6, packaging 2e-6)");
    lrt_vk_engine_destroy(e);
    return bad;
}
