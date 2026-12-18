/*
 * Spectral path tracer (pathtrace_spec.c) end to end on a sphere:
 *  1. furnace: grey sphere in a white D65 dome, spectral == RGB path (same LightBSDF), both
 *     wavelength samplings
 *  2. coloured sphere: spectral mean colour within a few percent of the RGB render
 *  3. illuminant A: grey card colour = the illuminant's own colour (sc_xyz) x the D65 result
 *  4. band-cut: a sphere whose base colour is a notch filter (curve) against cosine-8 of the same
 *     spectrum; the curve render matches the 1 nm ground truth, cosine-8 shows the ringing error
 *  5. importance vs uniform wavelength sampling variance under F11 and D65
 *  6. determinism
 * usage: spectral_render_test <scratch dir>
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsdf.h"
#include "bsdf_spec.h"
#include "camera.h"
#include "env.h"
#include "framebuffer.h"
#include "gltf_load.h"
#include "material_bind.h"
#include "mtlx_doc.h"
#include "obj_load.h"
#include "pathtrace.h"
#include "spectrum_fit.h"
#include "spectral_color.h"
#include "texture.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

#define RES 48

static void write_sphere(const char *path) {
    FILE *f = fopen(path, "w");
    fprintf(f, "o ball\nusemtl m\n");
    const int nu = 48, nv = 24;
    for (int j = 0; j <= nv; ++j)
        for (int i = 0; i <= nu; ++i) {
            double th = M_PI * j / nv, ph = 2.0 * M_PI * i / nu;
            double x = sin(th) * cos(ph), y = cos(th), z = sin(th) * sin(ph);
            fprintf(f, "v %f %f %f\nvn %f %f %f\nvt %f %f\n", x, y, z, x, y, z, (double)i / nu, (double)j / nv);
        }
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) {
            int a = j * (nu + 1) + i + 1, b = a + 1, c = a + nu + 1, d = c + 1;
            fprintf(f, "f %d/%d/%d %d/%d/%d %d/%d/%d\nf %d/%d/%d %d/%d/%d %d/%d/%d\n", a, a, a, c, c, c, b, b, b,
                    b, b, b, c, c, c, d, d, d);
        }
    fclose(f);
}

static void write_mtlx(const char *path, const char *base_color) {
    FILE *f = fopen(path, "w");
    fprintf(f, "<?xml version=\"1.0\"?><materialx version=\"1.39\">"
               "<lightbsdf_surface name=\"s\" type=\"surfaceshader\">"
               "<input name=\"base_weight\" type=\"float\" value=\"1\"/>"
               "<input name=\"base_color\" type=\"color3\" value=\"%s\"/>"
               "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
               "<input name=\"specular_roughness\" type=\"float\" value=\"1\"/>"
               "</lightbsdf_surface>"
               "<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"
               "</materialx>", base_color);
    fclose(f);
}

typedef struct {
    Scene scene; MtlxDoc *doc; MaterialBinding bind; TextureCache *tex; Camera cam; Env *env;
    char dir[512];
} World;

static int world_open(World *w, const char *dir, const char *color) {
    char obj[600], mtlx[600];
    snprintf(w->dir, sizeof w->dir, "%s", dir);
    snprintf(obj, sizeof obj, "%s/ball.obj", dir);
    snprintf(mtlx, sizeof mtlx, "%s/ball.mtlx", dir);
    write_sphere(obj);
    write_mtlx(mtlx, color);
    if (scene_load_obj(obj, &w->scene, 0)) return 1;
    w->doc = mtlx_load(mtlx);
    if (!w->doc) return 1;
    w->bind = material_bind(&w->scene, w->doc);
    w->tex = texcache_create(dir);
    texcache_preload(w->tex, w->doc);
    w->cam = camera_lookat(v3_make(0, 0, 4), v3_make(0, 0, 0), v3_make(0, 1, 0), 30.0f * (3.14159265f / 180.0f), 1.0f);
    w->env = env_constant(v3_splat(1.0f));
    return 0;
}
static void world_close(World *w) {
    env_free(w->env); texcache_free(w->tex); material_binding_free(&w->bind); mtlx_free(w->doc);
    scene_free(&w->scene);
}

static RenderConfig base_cfg(int spp, unsigned seed) {
    RenderConfig c;
    memset(&c, 0, sizeof c);
    c.width = c.height = RES; c.spp = spp; c.max_bounces = 4; c.nthreads = 2; c.seed = seed;
    c.hide_env_bg = 1;
    return c;
}

/* mean over the central disc */
static v3 centre_mean(const Framebuffer *fb, int spp) {
    v3 s = v3_splat(0.0f);
    int n = 0;
    for (int y = 0; y < RES; ++y)
        for (int x = 0; x < RES; ++x) {
            float dx = x + 0.5f - RES * 0.5f, dy = y + 0.5f - RES * 0.5f;
            if (dx * dx + dy * dy > 8.0f * 8.0f) continue;
            s = v3_add(s, v3_scale(fb->accum[y * RES + x], 1.0f / (float)spp));
            ++n;
        }
    return v3_scale(s, 1.0f / (float)n);
}

static v3 render_mean(World *w, int spectral, int mode, int light, float kelvin, int spp, unsigned seed,
                      void (*hook)(void *, int, const OpenPBRParams *, struct SpecSurface *), void *user,
                      Framebuffer *keep) {
    RenderConfig c = base_cfg(spp, seed);
    Framebuffer fb;
    fb_init(&fb, RES, RES);
    if (spectral) {
        c.spectral.mode = mode; c.spectral.light = light; c.spectral.kelvin = kelvin;
        c.spectral.surface_hook = hook; c.spectral.hook_user = user;
        render_spectral(&w->scene, w->doc, &w->bind, w->tex, w->env, &w->cam, &c, &fb);
    } else {
        render(&w->scene, w->doc, &w->bind, w->tex, w->env, &w->cam, &c, &fb);
    }
    v3 m = centre_mean(&fb, spp);
    if (keep) *keep = fb; else fb_free(&fb);
    return m;
}

/* ---- notch filter surface -------------------------------------------------------------- */
typedef struct { SpVar v; } Hook;
static void notch_hook(void *user, int node, const OpenPBRParams *p, struct SpecSurface *s) {
    (void)node; (void)p;
    spec_surface_set(s, SPEC_BASE, &((Hook *)user)->v);
}
static void notch_target(float t[400]) {
    for (int i = 0; i < 400; ++i) {
        float nm = SP_LAMBDA_MIN + (float)i + 0.5f;
        t[i] = (nm >= 570.0f && nm < 590.0f) ? 0.05f : 0.92f;
    }
}
static v3 rgb_of_refl(int light, float kelvin, const float *r) {
    float xyz[3], rgb[3];
    sc_xyz(light, kelvin, r, xyz);
    sp_xyz_to_rgb(xyz, rgb);
    return v3_make(rgb[0], rgb[1], rgb[2]);
}
static double rel(v3 a, v3 b) {
    return sqrt(((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)) /
                (b.x * b.x + b.y * b.y + b.z * b.z));
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    World w;
    if (world_open(&w, dir, "0.5, 0.5, 0.5")) { printf("cannot build the scene\n"); return 1; }

    /* 1. furnace */
    v3 rgb_grey = render_mean(&w, 0, 0, 0, 0, 64, 7, NULL, NULL, NULL);
    v3 imp = render_mean(&w, 1, 2, SC_D65, 0, 64, 7, NULL, NULL, NULL);
    v3 uni = render_mean(&w, 1, 1, SC_D65, 0, 64, 7, NULL, NULL, NULL);
    printf("grey 0.5 sphere, D65 dome: rgb (%.4f %.4f %.4f)  spectral importance (%.4f %.4f %.4f)  uniform (%.4f %.4f %.4f)\n",
           rgb_grey.x, rgb_grey.y, rgb_grey.z, imp.x, imp.y, imp.z, uni.x, uni.y, uni.z);
    CHECK(rel(imp, rgb_grey) < 0.03, "importance grey differs %.4f from RGB", rel(imp, rgb_grey));
    CHECK(rel(uni, rgb_grey) < 0.03, "uniform grey differs %.4f from RGB", rel(uni, rgb_grey));

    /* 3. illuminant A on the grey card: equals the illuminant colour times the grey response */
    {
        v3 a = render_mean(&w, 1, 2, SC_A, 0, 64, 7, NULL, NULL, NULL);
        float xyz[3], rgbA[3];
        sc_xyz(SC_A, 0, NULL, xyz);
        sp_xyz_to_rgb(xyz, rgbA);
        float k = imp.y / 1.0f; /* grey response (G of the D65 render, white = 1) */
        v3 want = v3_make(rgbA[0] * k, rgbA[1] * k, rgbA[2] * k);
        printf("illuminant A grey card: render (%.4f %.4f %.4f)  expected (%.4f %.4f %.4f)\n", a.x, a.y, a.z, want.x, want.y, want.z);
        CHECK(rel(a, want) < 0.04, "illuminant A colour off by %.4f", rel(a, want));
    }
    world_close(&w);

    /* 2. coloured sphere */
    if (world_open(&w, dir, "0.8, 0.3, 0.1")) return 1;
    {
        v3 r = render_mean(&w, 0, 0, 0, 0, 64, 9, NULL, NULL, NULL);
        v3 s = render_mean(&w, 1, 2, SC_D65, 0, 64, 9, NULL, NULL, NULL);
        printf("orange sphere: rgb (%.4f %.4f %.4f)  spectral (%.4f %.4f %.4f)  rel %.4f\n", r.x, r.y, r.z, s.x, s.y, s.z, rel(s, r));
        CHECK(rel(s, r) < 0.05, "orange sphere spectral vs RGB %.4f", rel(s, r));
    }
    world_close(&w);

    /* 4. band-cut (notch) filter, curve vs cosine-8 vs ground truth, under D65 and F11 */
    if (world_open(&w, dir, "1, 1, 1")) return 1;
    {
        float t[400];
        notch_target(t);
        Hook hc, h8;
        SpvReport rp;
        spv_fit_auto(t, 1, spv_default_budget(), SPV_MAXK, 0, 1, &hc.v, &rp);
        spv_fit_auto(t, 1, spv_default_budget(), SPV_MAXK, 1, 0, &h8.v, &rp);
        printf("notch 570-590: curve %d knots\n", hc.v.curve.n);
        static const int lights[2] = {SC_D65, SC_F11};
        for (int li = 0; li < 2; ++li) {
            int L = lights[li];
            /* white card sets the BSDF scale (0.983 at normal incidence) */
            v3 white = render_mean(&w, 1, 2, L, 0, 96, 3, NULL, NULL, NULL);
            v3 truth = rgb_of_refl(L, 0, t);
            v3 wref = rgb_of_refl(L, 0, NULL);
            v3 want = v3_make(truth.x * white.x / wref.x, truth.y * white.y / wref.y, truth.z * white.z / wref.z);
            v3 c = render_mean(&w, 1, 2, L, 0, 96, 3, notch_hook, &hc, NULL);
            v3 e = render_mean(&w, 1, 2, L, 0, 96, 3, notch_hook, &h8, NULL);
            printf("  %-4s truth (%.4f %.4f %.4f)  curve (%.4f %.4f %.4f) err %.4f  cosine-8 (%.4f %.4f %.4f) err %.4f\n",
                   sc_ill_name[L], want.x, want.y, want.z, c.x, c.y, c.z, rel(c, want), e.x, e.y, e.z, rel(e, want));
            CHECK(rel(c, want) < 0.02, "%s curve error %.4f", sc_ill_name[L], rel(c, want));
            CHECK(rel(e, want) > 2.0 * rel(c, want) || rel(e, want) > 0.02, "%s cosine-8 should be worse", sc_ill_name[L]);
        }
    }
    world_close(&w);

    /* 5. variance of importance vs uniform wavelength sampling (coloured sphere, 8 seeds) */
    if (world_open(&w, dir, "0.8, 0.3, 0.1")) return 1;
    {
        static const int lights[2] = {SC_D65, SC_F11};
        for (int li = 0; li < 2; ++li) {
            double var[2] = {0, 0};
            for (int mode = 1; mode <= 2; ++mode) {
                double mean[3] = {0, 0, 0}, m2[3] = {0, 0, 0};
                const int n = 8;
                for (int sd = 0; sd < n; ++sd) {
                    v3 m = render_mean(&w, 1, mode, lights[li], 0, 4, 100 + (unsigned)sd, NULL, NULL, NULL);
                    double v[3] = {m.x, m.y, m.z};
                    for (int k = 0; k < 3; ++k) { mean[k] += v[k]; m2[k] += v[k] * v[k]; }
                }
                double tot = 0;
                for (int k = 0; k < 3; ++k) { mean[k] /= n; tot += (m2[k] / n - mean[k] * mean[k]) / (mean[k] * mean[k]); }
                var[mode - 1] = tot / 3.0;
            }
            printf("  wavelength sampling under %-3s: relative variance of the 4 spp mean  uniform %.3e  importance %.3e\n",
                   sc_ill_name[lights[li]], var[0], var[1]);
        }
    }
    /* 6. determinism */
    {
        Framebuffer a, b;
        render_mean(&w, 1, 2, SC_D65, 0, 8, 5, NULL, NULL, &a);
        render_mean(&w, 1, 2, SC_D65, 0, 8, 5, NULL, NULL, &b);
        CHECK(!memcmp(a.accum, b.accum, sizeof(v3) * RES * RES), "same seed gave different images");
        fb_free(&a); fb_free(&b);
    }
    world_close(&w);
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
