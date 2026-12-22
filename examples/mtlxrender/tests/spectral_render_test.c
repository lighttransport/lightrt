/*
 * Spectral path tracer (pathtrace_spec.c) end to end on a sphere:
 *  1. furnace: grey sphere in a white D65 dome; both spectral wavelength samplings agree and
 *     stay below the albedo (spectral uses reciprocal reflection weights, while the RGB path
 *     retains the one-sided EXT-003 weights, so the two differ by about 3.5%)
 *  2. coloured sphere: spectral mean colour within a few percent of the RGB render
 *  3. illuminant A: grey card colour = the illuminant's own colour (sc_xyz) x the D65 result
 *  4. band-cut: a sphere whose base colour is a notch filter (curve) against cosine-8 of the same
 *     spectrum; the curve render matches the 1 nm ground truth, cosine-8 shows the ringing error
 *  4b. the same notch authored in the document (knots, fit samples, cosine-8 text)
 *  5. importance vs uniform wavelength sampling variance under F11 and D65
 *  6. determinism
 *  7. dispersion: BK7 Sellmeier glass collapses the lanes and keeps the energy
 *  8. the 24 measured ColorChecker patches, auto-encoded (cosine-8 or knot curve) and path traced under
 *     D65 and F11: CIEDE2000 against the 1 nm spectrum (needs the data dir)
 * usage: spectral_render_test <scratch dir> [<colorchecker_spectral dir>]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsdf.h"
#include "exr.h"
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

/* inputs: the surface's inputs, then optionally '|' and the nodes they connect to */
static void write_mtlx_spectral(const char *path, const char *inputs) {
    FILE *f = fopen(path, "w");
    const char *nodes = strchr(inputs, '|');
    int len = nodes ? (int)(nodes - inputs) : (int)strlen(inputs);
    const char *node = strstr(inputs, "wave_weight") ? "lightbsdf_wave_surface" : "lightbsdf_spectral_surface";
    fprintf(f, "<?xml version=\"1.0\"?><materialx version=\"1.39\">%s"
               "<%s name=\"s\" type=\"surfaceshader\">%.*s</%s>"
               "<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"
               "</materialx>", nodes ? nodes + 1 : "", node, len, inputs, node);
    fclose(f);
}

/* A sphere plus a large wall at z = 6 facing -z (behind the camera at z = 4). */
static void write_sphere_wall(const char *path) {
    FILE *f = fopen(path, "w");
    fprintf(f, "o ball\nusemtl mball\n");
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
    fprintf(f, "o wall\nusemtl mwall\n");
    const double h = 40.0, z = 6.0;
    const double p[4][3] = {{-h, -h, z}, {h, -h, z}, {h, h, z}, {-h, h, z}};
    for (int i = 0; i < 4; ++i)
        fprintf(f, "v %f %f %f\nvn 0 0 -1\nvt 0 0\n", p[i][0], p[i][1], p[i][2]);
    int a = (nu + 1) * (nv + 1) + 1;
    fprintf(f, "f %d/%d/%d %d/%d/%d %d/%d/%d\n", a, a, a, a + 2, a + 2, a + 2, a + 1, a + 1, a + 1);
    fprintf(f, "f %d/%d/%d %d/%d/%d %d/%d/%d\n", a, a, a, a + 3, a + 3, a + 3, a + 2, a + 2, a + 2);
    fclose(f);
}

static void write_mtlx_pair(const char *path, const char *ball_inputs, const char *wall_inputs) {
    FILE *f = fopen(path, "w");
    fprintf(f, "<?xml version=\"1.0\"?><materialx version=\"1.39\">"
               "<lightbsdf_spectral_surface name=\"ball_s\" type=\"surfaceshader\">%s</lightbsdf_spectral_surface>"
               "<surfacematerial name=\"ball\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"ball_s\"/></surfacematerial>"
               "<lightbsdf_spectral_surface name=\"wall_s\" type=\"surfaceshader\">%s</lightbsdf_spectral_surface>"
               "<surfacematerial name=\"wall\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"wall_s\"/></surfacematerial>"
               "<look name=\"l\"><materialassign geom=\"ball\" material=\"ball\"/><materialassign geom=\"wall\" material=\"wall\"/></look>"
               "</materialx>", ball_inputs, wall_inputs);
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

static int world_open_doc(World *w, const char *dir, const char *color, const char *spectral_inputs) {
    char obj[600], mtlx[600];
    snprintf(w->dir, sizeof w->dir, "%s", dir);
    snprintf(obj, sizeof obj, "%s/ball.obj", dir);
    snprintf(mtlx, sizeof mtlx, "%s/ball.mtlx", dir);
    write_sphere(obj);
    if (spectral_inputs) write_mtlx_spectral(mtlx, spectral_inputs); else write_mtlx(mtlx, color);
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
static int world_open_pair(World *w, const char *dir, const char *ball_inputs, const char *wall_inputs, v3 env_color) {
    char obj[600], mtlx[600];
    snprintf(w->dir, sizeof w->dir, "%s", dir);
    snprintf(obj, sizeof obj, "%s/pair.obj", dir);
    snprintf(mtlx, sizeof mtlx, "%s/pair.mtlx", dir);
    write_sphere_wall(obj);
    write_mtlx_pair(mtlx, ball_inputs, wall_inputs);
    if (scene_load_obj(obj, &w->scene, 0)) return 1;
    w->doc = mtlx_load(mtlx);
    if (!w->doc) return 1;
    w->bind = material_bind(&w->scene, w->doc);
    w->tex = texcache_create(dir);
    texcache_preload(w->tex, w->doc);
    w->cam = camera_lookat(v3_make(0, 0, 4), v3_make(0, 0, 0), v3_make(0, 1, 0), 30.0f * (3.14159265f / 180.0f), 1.0f);
    w->env = env_constant(env_color);
    return 0;
}
static int world_open(World *w, const char *dir, const char *color) { return world_open_doc(w, dir, color, NULL); }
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

static v3 render_mean_opts(World *w, int spectral, int mode, int light, float kelvin, int spp, unsigned seed,
                           void (*hook)(void *, int, const OpenPBRParams *, struct SpecSurface *), void *user,
                           int sss_walk, Framebuffer *keep) {
    RenderConfig c = base_cfg(spp, seed);
    c.sss_walk = sss_walk;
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
static v3 render_mean(World *w, int spectral, int mode, int light, float kelvin, int spp, unsigned seed,
                      void (*hook)(void *, int, const OpenPBRParams *, struct SpecSurface *), void *user,
                      Framebuffer *keep) {
    return render_mean_opts(w, spectral, mode, light, kelvin, spp, seed, hook, user, 0, keep);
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
    CHECK(rel(imp, uni) < 0.02, "spectral samplings differ by %.4f", rel(imp, uni));
    CHECK(imp.x <= 0.5f && imp.y <= 0.5f && imp.z <= 0.5f, "spectral furnace above albedo");
    CHECK(imp.x > 0.45f && imp.y > 0.45f && imp.z > 0.45f, "spectral furnace unexpectedly dark");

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

    /* 6b. inputs driven by a graph: the same image as the same literal values, bit for bit; a
     * varying roughness and a tilted normal change it */
    {
#define LIT(n, v) "<input name=\"" n "\" type=\"float\" value=\"" v "\"/>"
#define CON(n, g) "<input name=\"" n "\" type=\"float\" nodename=\"" g "\"/>"
#define RAMP(g, l, r) "<ramplr name=\"" g "\" type=\"float\"><input name=\"valuel\" type=\"float\" value=\"" l "\"/>" \
                      "<input name=\"valuer\" type=\"float\" value=\"" r "\"/></ramplr>"
#define CST(g, v) "<constant name=\"" g "\" type=\"float\"><input name=\"value\" type=\"float\" value=\"" v "\"/></constant>"
#define RGB "<input name=\"base_color\" type=\"spectrum8\" nodename=\"up\"/>"
#define UP "<spectrum8_from_color3 name=\"up\" type=\"spectrum8\"><input name=\"in\" type=\"color3\" value=\"0.8, 0.4, 0.2\"/></spectrum8_from_color3>"
        static const char *const doc[4] = {
            RGB LIT("base_metalness", "1") LIT("specular_roughness", "0.5") LIT("wave_weight", "1") LIT("height_rms_nm", "60") "|" UP,
            RGB CON("base_metalness", "m") CON("specular_roughness", "q") CON("wave_weight", "m") CON("height_rms_nm", "h")
                "|" UP CST("m", "1") CST("q", "0.5") CST("h", "60"),
            RGB CON("base_metalness", "m") CON("specular_roughness", "q") CON("wave_weight", "m") CON("height_rms_nm", "h")
                "|" UP CST("m", "1") CST("q", "0.5") RAMP("h", "20", "200"),
            RGB LIT("base_metalness", "1") LIT("specular_roughness", "0.5") LIT("wave_weight", "1") LIT("height_rms_nm", "60")
                "<input name=\"geometry_normal\" type=\"vector3\" nodename=\"nm\"/>|" UP
                "<normalmap name=\"nm\" type=\"vector3\"><input name=\"in\" type=\"vector3\" value=\"0.6, 0.5, 0.95\"/></normalmap>"};
        Framebuffer fb[4];
        for (int k = 0; k < 4; ++k) {
            World wg;
            if (world_open_doc(&wg, dir, NULL, doc[k])) return 1;
            render_mean(&wg, 1, 2, SC_D65, 0, 8, 5, NULL, NULL, &fb[k]);
            world_close(&wg);
        }
        CHECK(!memcmp(fb[0].accum, fb[1].accum, sizeof(v3) * RES * RES), "graph constants differ from literals");
        CHECK(memcmp(fb[0].accum, fb[2].accum, sizeof(v3) * RES * RES), "connected height ignored");
        CHECK(memcmp(fb[0].accum, fb[3].accum, sizeof(v3) * RES * RES), "geometry_normal ignored");
        for (int k = 0; k < 4; ++k) fb_free(&fb[k]);
        printf("graph-driven spectral inputs match literals\n");
    }

    /* 7. band-cut filter authored in the MaterialX document (spectrum_curve text, 'fit' samples) */
    {
        float t[400];
        notch_target(t);
        static const char *const forms[3] = {
            /* knots: held steps are exact filter edges */
            "<input name=\"base_color\" type=\"spectrum_curve\" value=\"380:0.92:l 570:0.92:h 570.01:0.05:h 590:0.05:h 590.01:0.92:l 780:0.92\"/>",
            /* dense samples: the encoder picks the form */
            NULL,
            /* cosine-8 of the same spectrum */
            NULL};
        char fitbuf[8192], c8buf[1024];
        int o = snprintf(fitbuf, sizeof fitbuf, "<input name=\"base_color\" type=\"spectrum_curve\" value=\"fit");
        for (int i = 0; i < 400; i += 5) o += snprintf(fitbuf + o, sizeof fitbuf - (size_t)o, " %g:%g", SP_LAMBDA_MIN + (float)i + 0.5f, t[i]);
        snprintf(fitbuf + o, sizeof fitbuf - (size_t)o, "\"/>");
        float c8[8];
        spv_cosine_fit(t, 8, c8);
        o = snprintf(c8buf, sizeof c8buf, "<input name=\"base_color\" type=\"spectrum8\" value=\"");
        for (int k = 0; k < 8; ++k) o += snprintf(c8buf + o, sizeof c8buf - (size_t)o, "%s%g", k ? ", " : "", c8[k]);
        snprintf(c8buf + o, sizeof c8buf - (size_t)o, "\"/>");
        const char *docs[3] = {forms[0], fitbuf, c8buf};
        const char *label[3] = {"knots in mtlx", "fit samples", "cosine-8 coefficients"};
        v3 white;
        { World ww; if (world_open_doc(&ww, dir, NULL, "<input name=\"base_color\" type=\"spectrum_curve\" value=\"1\"/><input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>")) return 1;
          white = render_mean(&ww, 1, 2, SC_F11, 0, 96, 3, NULL, NULL, NULL); world_close(&ww); }
        v3 truth = rgb_of_refl(SC_F11, 0, t), wref = rgb_of_refl(SC_F11, 0, NULL);
        v3 want = v3_make(truth.x * white.x / wref.x, truth.y * white.y / wref.y, truth.z * white.z / wref.z);
        for (int k = 0; k < 3; ++k) {
            char in[16000];
            snprintf(in, sizeof in, "%s<input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>", docs[k]);
            World ww;
            if (world_open_doc(&ww, dir, NULL, in)) return 1;
            v3 c = render_mean(&ww, 1, 2, SC_F11, 0, 96, 3, NULL, NULL, NULL);
            printf("  mtlx %-22s under F11: (%.4f %.4f %.4f) err %.4f\n", label[k], c.x, c.y, c.z, rel(c, want));
            if (k < 2) CHECK(rel(c, want) < 0.025, "%s error %.4f", label[k], rel(c, want));
            else CHECK(rel(c, want) > 0.03, "cosine-8 should show the ringing error (%.4f)", rel(c, want));
            world_close(&ww);
        }
    }

    /* 8. dispersion: BK7 glass sphere (Sellmeier) vs the same glass at a constant index */
    {
        static const char *const glass =
            "<input name=\"base_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_roughness\" type=\"float\" value=\"0\"/>"
            "<input name=\"transmission_weight\" type=\"float\" value=\"1\"/>";
        char fixed[2048], disp[2048];
        snprintf(fixed, sizeof fixed, "%s<input name=\"specular_ior\" type=\"float\" value=\"1.5168\"/>", glass);
        snprintf(disp, sizeof disp, "%s<input name=\"specular_ior\" type=\"float\" value=\"1.5168\"/>"
                 "<input name=\"specular_ior_sellmeier_b\" type=\"vector3\" value=\"1.03961212, 0.231792344, 1.01046945\"/>"
                 "<input name=\"specular_ior_sellmeier_c\" type=\"vector3\" value=\"0.00600069867, 0.0200179144, 103.560653\"/>", glass);
        World wf, wd;
        if (world_open_doc(&wf, dir, NULL, fixed) || world_open_doc(&wd, dir, NULL, disp)) return 1;
        RenderConfig c = base_cfg(32, 11);
        c.spectral.mode = 2; c.spectral.light = SC_D65;
        Framebuffer a, b;
        fb_init(&a, RES, RES); fb_init(&b, RES, RES);
        render_spectral(&wf.scene, wf.doc, &wf.bind, wf.tex, wf.env, &wf.cam, &c, &a);
        long cf = c.spectral.collapsed_paths;
        render_spectral(&wd.scene, wd.doc, &wd.bind, wd.tex, wd.env, &wd.cam, &c, &b);
        long cd = c.spectral.collapsed_paths;
        v3 mf = centre_mean(&a, 32), md = centre_mean(&b, 32);
        printf("glass sphere, constant n 1.5168: (%.4f %.4f %.4f) collapsed paths %ld;  BK7 Sellmeier: (%.4f %.4f %.4f) collapsed paths %ld\n",
               mf.x, mf.y, mf.z, cf, md.x, md.y, md.z, cd);
        CHECK(cf == 0, "constant index must not collapse the lanes");
        CHECK(cd > 0, "dispersive glass must collapse the lanes");
        double lf = luminance(mf), ld = luminance(md);
        CHECK(fabs(lf - ld) / lf < 0.04, "dispersion changed the mean luminance %.4f -> %.4f", lf, ld);
        CHECK(v3_is_finite(md) && md.x > 0.0f, "dispersive render must be finite");
        fb_free(&a); fb_free(&b);
        world_close(&wf); world_close(&wd);
    }

    /* 9. ColorChecker patches through the whole pipeline: samples -> encoder -> document -> path tracer */
    if (argc > 2) {
        static const char *names[24] = {"1.DS", "2.LS", "3.BS", "4.FA", "5.BF", "6.BG", "7.OR", "8.PB",
            "9.MR", "10.PP", "11.YG", "12.OY", "13.BL", "14.GR", "15.RD", "16.YL", "17.MG", "18.CY",
            "19.WH", "20.N8", "21.N6", "22.N5", "23.N3", "24.BK"};
        static const int lights[2] = {SC_D65, SC_F11};
        double sum[2] = {0, 0}, worst[2] = {0, 0};
        World ww;
        char mt[600];
        for (int li = 0; li < 2; ++li) {
            for (int pi = 0; pi < 24; ++pi) {
                char path[1024];
                snprintf(path, sizeof path, "%s/%s.exr", argv[2], names[pi]);
                exr_spectral_image img;
                memset(&img, 0, sizeof img);
                if (exr_spectral_load_from_file(path, NULL, &img) != EXR_SUCCESS || !img.stokes[0]) {
                    printf("cannot load %s\n", path); return 1;
                }
                float t[400];
                spv_resample(img.wavelengths, img.stokes[0], img.num_wavelengths, t);
                static char text[1 << 16];
                int o = snprintf(text, sizeof text, "<input name=\"base_color\" type=\"spectrum_curve\" value=\"fit");
                for (int k = 0; k < img.num_wavelengths; ++k)
                    o += snprintf(text + o, sizeof text - (size_t)o, " %g:%g", img.wavelengths[k], img.stokes[0][k]);
                exr_spectral_image_free(&img);
                snprintf(text + o, sizeof text - (size_t)o, "\"/><input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
                         "<input name=\"specular_roughness\" type=\"float\" value=\"1\"/>");
                snprintf(mt, sizeof mt, "%s", dir);
                if (world_open_doc(&ww, mt, NULL, text)) return 1;
                v3 c = render_mean(&ww, 1, 2, lights[li], 0, 64, 21, NULL, NULL, NULL);
                world_close(&ww);
                /* white card of the same light calibrates the BSDF scale k */
                static v3 wk[2];
                static int have[2];
                if (!have[li]) {
                    World w1;
                    if (world_open_doc(&w1, mt, NULL, "<input name=\"base_color\" type=\"spectrum_curve\" value=\"1\"/><input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>")) return 1;
                    wk[li] = render_mean(&w1, 1, 2, lights[li], 0, 96, 21, NULL, NULL, NULL);
                    world_close(&w1);
                    have[li] = 1;
                }
                /* render rgb -> XYZ (linear sRGB, D65 matrix), scale by 1 / k */
                float xr[3] = {c.x, c.y, c.z}, xyz[3], wx[3];
                double l1[3], l0[3];
                float wxyz[3], pxyz[3];
                static const float M[3][3] = {{0.4124564f, 0.3575761f, 0.1804375f}, {0.2126729f, 0.7151522f, 0.0721750f}, {0.0193339f, 0.1191920f, 0.9503041f}};
                for (int a = 0; a < 3; ++a) xyz[a] = M[a][0] * xr[0] + M[a][1] * xr[1] + M[a][2] * xr[2];
                float wr[3] = {wk[li].x, wk[li].y, wk[li].z};
                for (int a = 0; a < 3; ++a) wx[a] = M[a][0] * wr[0] + M[a][1] * wr[1] + M[a][2] * wr[2];
                float k = wx[1]; /* the white card is k times the illuminant white (Y = 1) */
                sc_xyz(lights[li], 0, NULL, wxyz);
                sc_xyz(lights[li], 0, t, pxyz);
                float rx[3] = {xyz[0] / k, xyz[1] / k, xyz[2] / k};
                sc_xyz_to_lab(rx, wxyz, l1);
                sc_xyz_to_lab(pxyz, wxyz, l0);
                double de = sc_de2000(l0, l1);
                sum[li] += de;
                if (de > worst[li]) worst[li] = de;
            }
            printf("  ColorChecker 24 patches, path traced %s: mean dE00 %.3f, worst %.3f\n", sc_ill_name[lights[li]], sum[li] / 24, worst[li]);
            CHECK(worst[li] < 1.0, "%s worst dE00 %.3f", sc_ill_name[lights[li]], worst[li]);
            CHECK(sum[li] / 24 < 0.6, "%s mean dE00 %.3f", sc_ill_name[lights[li]], sum[li] / 24);
        }
    }

    /* 10. fluorescence: under the flat illuminant E, flat excitation a and flat emission with
     * yield y return (1 - a + y a) of the plain reflectance (the absorbed energy is re-emitted) */
    {
        static const char *const base = "<input name=\"base_color\" type=\"spectrum_curve\" value=\"0.8\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>";
        char d0[2048], d1[2048], d2[2048], d3[2048];
        snprintf(d0, sizeof d0, "%s", base);
        snprintf(d1, sizeof d1, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"1\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum8\" value=\"0.5\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum8\" value=\"1\"/>", base);
        snprintf(d2, sizeof d2, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"0.5\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum8\" value=\"0.5\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum8\" value=\"1\"/>", base);
        /* blue-absorbing, red-emitting dye in D65: blue falls, red rises */
        snprintf(d3, sizeof d3, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"0.9\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum_curve\" value=\"380:0.9:l 480:0.9:l 520:0:l 780:0\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum_curve\" value=\"380:0:l 600:0:l 620:1:l 660:1:l 700:0:l 780:0\"/>", base);
        v3 m[4];
        const char *ds[4] = {d0, d1, d2, d3};
        for (int k = 0; k < 4; ++k) {
            World ww;
            if (world_open_doc(&ww, dir, NULL, ds[k])) return 1;
            m[k] = render_mean(&ww, 1, 2, k < 3 ? SC_E : SC_D65, 0, 128, 31, NULL, NULL, NULL);
            world_close(&ww);
        }
        printf("fluorescence under E: plain (%.4f %.4f %.4f)  y=1 a=0.5 (%.4f %.4f %.4f)  y=0.5 (%.4f %.4f %.4f)\n",
               m[0].x, m[0].y, m[0].z, m[1].x, m[1].y, m[1].z, m[2].x, m[2].y, m[2].z);
        CHECK(rel(m[1], m[0]) < 0.03, "energy-conserving fluorescence changed the colour by %.4f", rel(m[1], m[0]));
        v3 want2 = v3_scale(m[0], 0.75f);
        CHECK(rel(m[2], want2) < 0.03, "yield 0.5 expected 0.75 of plain, off by %.4f", rel(m[2], want2));
        World ww;
        if (world_open_doc(&ww, dir, NULL, d0)) return 1;
        v3 plainD = render_mean(&ww, 1, 2, SC_D65, 0, 128, 31, NULL, NULL, NULL);
        world_close(&ww);
        printf("blue-to-red dye under D65: plain (%.4f %.4f %.4f)  dye (%.4f %.4f %.4f)\n", plainD.x, plainD.y, plainD.z, m[3].x, m[3].y, m[3].z);
        CHECK(m[3].z < 0.9f * plainD.z && m[3].x > 1.05f * plainD.x, "the dye should lower blue and raise red");
    }

    /* 11. spectral texture: an `image` node of type spectrum8 reading a patch EXR (cosine-8 texels) */
    if (argc > 2) {
        char doc[4096], path[1100];
        snprintf(path, sizeof path, "%s/3.BS.exr", argv[2]);
        snprintf(doc, sizeof doc, "<input name=\"base_color\" type=\"spectrum8\" nodename=\"tex\"/>"
                 "<input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>"
                 "</lightbsdf_spectral_surface><image name=\"tex\" type=\"spectrum8\"><input name=\"file\" type=\"filename\" value=\"%s\"/></image><lightbsdf_spectral_surface name=\"unused\" type=\"surfaceshader\">", path);
        World ww;
        if (world_open_doc(&ww, dir, NULL, doc)) return 1;
        v3 c = render_mean(&ww, 1, 2, SC_D65, 0, 96, 3, NULL, NULL, NULL);
        world_close(&ww);
        exr_spectral_image img;
        memset(&img, 0, sizeof img);
        if (exr_spectral_load_from_file(path, NULL, &img) != EXR_SUCCESS) return 1;
        float tg[400];
        spv_resample(img.wavelengths, img.stokes[0], img.num_wavelengths, tg);
        exr_spectral_image_free(&img);
        World w1;
        if (world_open_doc(&w1, dir, NULL, "<input name=\"base_color\" type=\"spectrum_curve\" value=\"1\"/><input name=\"specular_weight\" type=\"float\" value=\"0\"/><input name=\"specular_roughness\" type=\"float\" value=\"1\"/>")) return 1;
        v3 white = render_mean(&w1, 1, 2, SC_D65, 0, 96, 3, NULL, NULL, NULL);
        world_close(&w1);
        v3 truth = rgb_of_refl(SC_D65, 0, tg), wref = rgb_of_refl(SC_D65, 0, NULL);
        v3 want = v3_make(truth.x * white.x / wref.x, truth.y * white.y / wref.y, truth.z * white.z / wref.z);
        printf("spectral texture 3.BS (image node): render (%.4f %.4f %.4f) truth (%.4f %.4f %.4f) err %.4f\n", c.x, c.y, c.z, want.x, want.y, want.z, rel(c, want));
        CHECK(rel(c, want) < 0.03, "texture colour off by %.4f", rel(c, want));
    }
    /* 12. indirect diffusion through a BSDF-sampled path: a pure-skin sphere is lit only by an
     * emissive wall behind the camera (environment black), so every contribution comes from
     * BSDF sampling. With subsurface_weight = skin_weight = 1 the non-skin share is zero, so
     * the relocation branch carries the whole image; its level matches the non-walk reference
     * within noise (the radial profile has unit mass). */
    {
        static const char *const skin =
            "<input name=\"base_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"subsurface_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"skin_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"skin_units_per_mm\" type=\"float\" value=\"0.1\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_roughness\" type=\"float\" value=\"0.3\"/>"
            "<input name=\"skin_melanin\" type=\"float\" value=\"0.03\"/>";
        static const char *const light =
            "<input name=\"base_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"emission_luminance\" type=\"float\" value=\"1\"/>"
            "<input name=\"emission_color\" type=\"spectrum8\" value=\"1\"/>";
        World ww;
        if (world_open_pair(&ww, dir, skin, light, v3_splat(0.0f))) return 1;
        v3 no = render_mean_opts(&ww, 1, 2, SC_E, 0, 128, 41, NULL, NULL, 0, NULL);
        v3 walk = render_mean_opts(&ww, 1, 2, SC_E, 0, 128, 41, NULL, NULL, 1, NULL);
        printf("indirect diffusion (mesh light, pure skin): no walk (%.4f %.4f %.4f)  walk (%.4f %.4f %.4f)  rel %.4f\n",
               no.x, no.y, no.z, walk.x, walk.y, walk.z, rel(walk, no));
        CHECK(v3_is_finite(walk) && luminance(walk) > 0.05f, "indirect diffusion skin render is dark");
        CHECK(rel(walk, no) < 0.04, "indirect diffusion changed energy by %.4f", rel(walk, no));
        world_close(&ww);
    }

    /* 13. indirect fluorescence and reflective wall: a white wall behind the camera blocks the
     * +z hemisphere of the environment, so direct fluorescence NEE loses those directions and
     * the wavelength-changing BSDF branch must reach the wall. Flat fluorescence must match the
     * plain reflectance (no double count or loss); the blue-to-red dye must lower blue and raise
     * red in the wall scene as well. */
    {
        static const char *const wall =
            "<input name=\"base_color\" type=\"spectrum8\" value=\"1\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_roughness\" type=\"float\" value=\"1\"/>";
        static const char *const base =
            "<input name=\"base_color\" type=\"spectrum8\" value=\"0.8\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_roughness\" type=\"float\" value=\"1\"/>";
        char flat[2048], dye[2048];
        snprintf(flat, sizeof flat, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"1\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum8\" value=\"0.5\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum8\" value=\"1\"/>", base);
        snprintf(dye, sizeof dye, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"0.9\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum_curve\" value=\"380:0.9:l 480:0.9:l 520:0:l 780:0\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum_curve\" value=\"380:0:l 600:0:l 620:1:l 660:1:l 700:0:l 780:0\"/>", base);
        World wp, wf, wd;
        if (world_open_pair(&wp, dir, base, wall, v3_splat(1.0f)) ||
            world_open_pair(&wf, dir, flat, wall, v3_splat(1.0f)) ||
            world_open_pair(&wd, dir, dye, wall, v3_splat(1.0f))) return 1;
        v3 plain = render_mean(&wp, 1, 2, SC_E, 0, 128, 43, NULL, NULL, NULL);
        v3 flu = render_mean(&wf, 1, 2, SC_E, 0, 128, 43, NULL, NULL, NULL);
        v3 plainD = render_mean(&wp, 1, 2, SC_D65, 0, 128, 43, NULL, NULL, NULL);
        v3 dyeD = render_mean(&wd, 1, 2, SC_D65, 0, 128, 43, NULL, NULL, NULL);
        printf("indirect fluorescence (white wall): plain (%.4f %.4f %.4f)  flat (%.4f %.4f %.4f)  rel %.4f\n",
               plain.x, plain.y, plain.z, flu.x, flu.y, flu.z, rel(flu, plain));
        printf("  dye through wall under D65: plain (%.4f %.4f %.4f)  dye (%.4f %.4f %.4f)\n",
               plainD.x, plainD.y, plainD.z, dyeD.x, dyeD.y, dyeD.z);
        CHECK(rel(flu, plain) < 0.05, "indirect fluorescence energy off by %.4f", rel(flu, plain));
        CHECK(dyeD.z < 0.9f * plainD.z && dyeD.x > 1.05f * plainD.x,
              "indirect dye should lower blue and raise red (%.4f %.4f)", dyeD.z / plainD.z, dyeD.x / plainD.x);
        world_close(&wp); world_close(&wf); world_close(&wd);
    }

    /* 14. indirect fluorescence from an emissive mesh: environment black, the wall emits only
     * blue, and the sphere is a blue-absorbing red-emitting dye. Direct light sampling is black,
     * so any red output must come from the wavelength-changing BSDF branch reaching the mesh. */
    {
        static const char *const plain =
            "<input name=\"base_color\" type=\"spectrum8\" value=\"0.8\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_roughness\" type=\"float\" value=\"1\"/>";
        char dye[2048];
        snprintf(dye, sizeof dye, "%s<input name=\"fluorescence_yield\" type=\"float\" value=\"0.9\"/>"
                 "<input name=\"fluorescence_excitation\" type=\"spectrum_curve\" value=\"380:0.9:l 480:0.9:l 520:0:l 780:0\"/>"
                 "<input name=\"fluorescence_emission\" type=\"spectrum_curve\" value=\"380:0:l 600:0:l 620:1:l 660:1:l 700:0:l 780:0\"/>", plain);
        static const char *const blue_light =
            "<input name=\"base_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"specular_weight\" type=\"float\" value=\"0\"/>"
            "<input name=\"emission_luminance\" type=\"float\" value=\"1\"/>"
            "<input name=\"emission_color\" type=\"spectrum_curve\" value=\"380:0.8:l 470:0.8:l 500:0.05:l 520:0.05:l 530:1:l 580:1:l 590:0:l 780:0\"/>";
        World wp, wd;
        if (world_open_pair(&wp, dir, plain, blue_light, v3_splat(0.0f)) ||
            world_open_pair(&wd, dir, dye, blue_light, v3_splat(0.0f))) return 1;
        v3 p0 = render_mean(&wp, 1, 2, SC_E, 0, 128, 47, NULL, NULL, NULL);
        v3 d0 = render_mean(&wd, 1, 2, SC_E, 0, 128, 47, NULL, NULL, NULL);
        printf("indirect fluorescence (blue mesh light): plain (%.4f %.4f %.4f)  red dye (%.4f %.4f %.4f)\n",
               p0.x, p0.y, p0.z, d0.x, d0.y, d0.z);
        CHECK(v3_is_finite(d0) && d0.x > 0.02f && d0.x > 2.5f * p0.x,
              "blue light should excite red fluorescence indirectly (%.4f vs plain %.4f)", d0.x, p0.x);
        CHECK(d0.z < p0.z, "blue absorption should lower blue (%.4f vs %.4f)", d0.z, p0.z);
        world_close(&wp); world_close(&wd);
    }

    {
        const char *base = "<input name=\"base_metalness\" type=\"float\" value=\"1\"/>"
                           "<input name=\"base_color\" type=\"spectrum8\" value=\"0.8\"/>"
                           "<input name=\"specular_roughness\" type=\"float\" value=\"0.6\"/>";
        char off[1024], on[1024];
        snprintf(off, sizeof off, "%s<input name=\"wave_weight\" type=\"float\" value=\"0\"/>", base);
        snprintf(on, sizeof on, "%s<input name=\"wave_weight\" type=\"float\" value=\"1\"/><input name=\"height_rms_nm\" type=\"float\" value=\"0\"/>", base);
        World legacy, disabled, enabled;
        if (world_open_doc(&legacy, dir, NULL, base) || world_open_doc(&disabled, dir, NULL, off) ||
            world_open_doc(&enabled, dir, NULL, on)) return 1;
        v3 a = render_mean(&legacy, 1, 2, SC_E, 0, 128, 53, NULL, NULL, NULL);
        v3 b = render_mean(&disabled, 1, 2, SC_E, 0, 128, 53, NULL, NULL, NULL);
        v3 c = render_mean(&enabled, 1, 2, SC_E, 0, 128, 53, NULL, NULL, NULL);
        printf("wave renderer legacy %.5f disabled %.5f smooth %.5f\n", luminance(a), luminance(b), luminance(c));
        CHECK(rel(a,b) < 1e-6, "zero wave weight differs from spectral node");
        CHECK(v3_is_finite(c) && luminance(c)>0.1f && rel(a,c)>0.02, "wave node was not exercised");
        /* rough surface: the all-order switch must reach the kernel and darken it */
        char o1[1200], o2[1300];
        snprintf(o1, sizeof o1, "%s<input name=\"wave_weight\" type=\"float\" value=\"1\"/><input name=\"height_rms_nm\" type=\"float\" value=\"280\"/>", base);
        snprintf(o2, sizeof o2, "%s<input name=\"wave_all_orders\" type=\"float\" value=\"1\"/>", o1);
        World first, all;
        if (world_open_doc(&first, dir, NULL, o1) || world_open_doc(&all, dir, NULL, o2)) return 1;
        v3 f1 = render_mean(&first, 1, 2, SC_E, 0, 128, 53, NULL, NULL, NULL);
        v3 f2 = render_mean(&all, 1, 2, SC_E, 0, 128, 53, NULL, NULL, NULL);
        printf("wave orders first %.5f all %.5f\n", luminance(f1), luminance(f2));
        CHECK(v3_is_finite(f2) && luminance(f2) > 0 && luminance(f2) < 0.8f*luminance(f1),
              "all-order wave scattering was not exercised");
        world_close(&first); world_close(&all);
        world_close(&legacy); world_close(&disabled); world_close(&enabled);
    }
    {
        const char *skin = "<input name=\"subsurface_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"skin_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"skin_units_per_mm\" type=\"float\" value=\"0.01\"/>"
            "<input name=\"coat_weight\" type=\"float\" value=\"1\"/>"
            "<input name=\"coat_roughness\" type=\"float\" value=\"0.3\"/>"
            "<input name=\"coat_wave_weight\" type=\"float\" value=\"1\"/>";
        World w;
        if (world_open_doc(&w, dir, NULL, skin)) return 1;
        v3 no = render_mean_opts(&w, 1, 2, SC_E, 0, 128, 59, NULL, NULL, 0, NULL);
        v3 walk = render_mean_opts(&w, 1, 2, SC_E, 0, 128, 59, NULL, NULL, 1, NULL);
        printf("wave skin diffusion no walk %.5f walk %.5f rel %.5f\n", luminance(no), luminance(walk), rel(no,walk));
        CHECK(v3_is_finite(walk) && luminance(walk)>0.02f && rel(no,walk)<0.10,
              "wave coated skin diffusion disagrees with local response");
        world_close(&w);
    }
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
