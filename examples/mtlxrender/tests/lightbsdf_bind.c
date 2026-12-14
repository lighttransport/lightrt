/*
 * MaterialX lightbsdf_surface inputs reach the model, and the renderer entry
 * points agree with each other and do not gain energy.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsdf.h"
#include "mtlx_doc.h"
#include "mtlx_eval.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { ++g_fail; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static const char *DOC =
    "<?xml version=\"1.0\"?><materialx version=\"1.39\">"
    "<lightbsdf_surface name=\"s\" type=\"surfaceshader\">"
    "<input name=\"base_weight\" type=\"float\" value=\"0.9\"/>"
    "<input name=\"base_color\" type=\"color3\" value=\"0.1, 0.2, 0.3\"/>"
    "<input name=\"base_metalness\" type=\"float\" value=\"0.25\"/>"
    "<input name=\"specular_roughness\" type=\"float\" value=\"0.4\"/>"
    "<input name=\"specular_ior\" type=\"float\" value=\"1.4\"/>"
    "<input name=\"transmission_weight\" type=\"float\" value=\"0.5\"/>"
    "<input name=\"transmission_color\" type=\"color3\" value=\"0.7, 0.8, 0.9\"/>"
    "<input name=\"coat_weight\" type=\"float\" value=\"0.6\"/>"
    "<input name=\"geometry_thin_walled\" type=\"boolean\" value=\"true\"/>"
    "</lightbsdf_surface></materialx>";

static float range(pcg32 *r) { return -0.2f + 1.4f * pcg32_f(r); }

int main(void) {
    MtlxDoc *d = mtlx_load_string(DOC);
    CHECK(d != NULL);
    if (!d) return 1;
    int nid = mtlx_find_node(d, -1, "s");
    CHECK(nid >= 0);
    ShadeContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.doc = d;
    ctx.Ns = ctx.Ng = v3_make(0, 0, 1);
    ctx.V = v3_make(0, 0, 1);
    ctx.memo = malloc(sizeof(MtlxValue) * (size_t)d->nnode);
    ctx.memo_done = malloc((size_t)d->nnode);
    static OpenPBRParams p;
    openpbr_defaults(&p);
    CHECK(mtlx_eval_surface(&ctx, nid, &p) == 0);
    CHECK(p.surface_model == MTLX_SURFACE_LIGHTBSDF);
    CHECK(p.thin_walled == 1);
    CHECK(p.base_weight == 0.9f && p.base_color.y == 0.2f && p.metalness == 0.25f);
    CHECK(p.specular_roughness == 0.4f && p.specular_ior == 1.4f);
    CHECK(p.transmission == 0.5f && p.transmission_color.z == 0.9f && p.coat_weight == 0.6f);
    CHECK(p.coat_ior == 1.6f);

    pcg32 rng;
    pcg32_seed(&rng, 1, 2);
    float largest = 0.0f;
    for (int m = 0; m < 200; ++m) {
        p.base_weight = range(&rng); p.metalness = range(&rng); p.specular_weight = range(&rng);
        p.specular_roughness = pcg32_f(&rng); p.specular_ior = 1.0f + 2.0f * pcg32_f(&rng);
        p.transmission = range(&rng); p.transmission_depth = pcg32_f(&rng) < 0.5f ? 0.0f : 1.0f;
        p.subsurface = range(&rng); p.coat_weight = range(&rng);
        p.coat_roughness = pcg32_f(&rng); p.thin_walled = pcg32_f(&rng) < 0.3f;
        p.base_color = v3_make(range(&rng), range(&rng), range(&rng));
        v3 N = v3_normalize(v3_make(range(&rng) - 0.5f, range(&rng) - 0.5f, range(&rng) - 0.5f));
        v3 wo = v3_normalize(v3_make(range(&rng) - 0.5f, range(&rng) - 0.5f, range(&rng) - 0.5f));
        int inside = v3_dot(N, wo) < 0.0f;
        double sum[3] = {0};
        const int n = 4000;
        for (int k = 0; k < n; ++k) {
            BsdfSample s;
            if (!bsdf_sample(&p, N, wo, &rng, &s)) continue;
            sum[0] += s.throughput.x; sum[1] += s.throughput.y; sum[2] += s.throughput.z;
            /* wi is on the side the sample says it is */
            CHECK((v3_dot(N, s.wi) < 0.0f) == (s.transmission ? !inside : inside) ||
                  fabsf(v3_dot(N, s.wi)) < 1e-3f);
            CHECK(s.crossed == (s.transmission && !p.thin_walled));
            if (k < 50 && fabsf(v3_dot(N, s.wi)) > 0.05f) {
                float pdf;
                v3 f = bsdf_eval(&p, N, wo, s.wi, &pdf);
                v3 w = v3_scale(f, fabsf(v3_dot(N, s.wi)) / pdf);
                /* sharp lobes: the round trip through world space costs digits */
                CHECK(fabsf(w.x - s.throughput.x) <= 0.05f * (1.0f + fabsf(s.throughput.x)));
                v3 dif, spec;
                v3 both = bsdf_eval_lobes(&p, N, wo, s.wi, &dif, &spec, &pdf);
                CHECK(fabsf(dif.x + spec.x - both.x) <= 1e-5f * (1.0f + fabsf(both.x)));
            }
        }
        for (int i = 0; i < 3; ++i) {
            float mean = (float)(sum[i] / n);
            if (mean > largest) largest = mean;
            CHECK(mean <= 1.02f);
        }
        VolumeMedium med = transmission_medium(&p);
        CHECK(!(p.thin_walled || p.transmission_depth <= 0.0f) || v3_maxc(med.sigma_t) == 0.0f);
    }
    printf("200 materials, largest mean %.4f, %d failures\n", largest, g_fail);
    free(ctx.memo); free(ctx.memo_done);
    mtlx_free(d);
    return g_fail != 0;
}
