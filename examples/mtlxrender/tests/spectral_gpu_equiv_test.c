/*
 * CPU reference vs Vulkan GPU equivalence of the spectral path tracer.
 *
 * The CPU tracer is pathtrace_spec.c render_spectral() on a unit sphere under a constant white
 * dome; the GPU tracer is lrt_vk_rtx_scene_render_materialx_path() in spectral mode
 * (trace_materialx_path.comp + lightbsdf_spectral.glsl). Both get the same sphere mesh, camera,
 * dome radiance, illuminant table, wavelength CDF and LightBSDF material. The GPU output is
 * display-referred (ACES-like tonemap + 2.2 gamma); it is inverted per pixel back to linear
 * radiance before comparing the disc means.
 *
 * Random streams differ (PCG32 vs the shader hash RNG), so the comparison is on the mean over a
 * central disc inside the sphere, where both estimators converge to the same integral.
 *
 * usage: spectral_gpu_equiv_test [<scratch dir>]
 * Skips (exit 0) when no Vulkan ray-query device is available.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "camera.h"
#include "env.h"
#include "framebuffer.h"
#include "material_bind.h"
#include "mtlx_doc.h"
#include "obj_load.h"
#include "pathtrace.h"
#include "spectral_color.h"
#include "texture.h"
#include "wavelength_sampler.h"

#include "lightrt_c_vk.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { RES = 48, SPH_NU = 48, SPH_NV = 24, SPH_NVX = (SPH_NU + 1) * (SPH_NV + 1),
       SPH_NTRI = SPH_NU * SPH_NV * 2 };
static const float FOV_Y = 30.0f * (3.14159265358979323846f / 180.0f);
static const float DISC_TAN = 0.2f; /* tangent-space radius of the compared disc (sphere is 0.258) */

static float sph_verts[SPH_NVX * 8]; /* pos3, nrm3, uv2 (the shader vertex layout) */
static float sph_pos[SPH_NVX * 3];
static uint32_t sph_idx[SPH_NTRI * 3];

static void build_sphere(void) {
    for (int j = 0; j <= SPH_NV; ++j)
        for (int i = 0; i <= SPH_NU; ++i) {
            double th = 3.14159265358979323846 * j / SPH_NV;
            double ph = 2.0 * 3.14159265358979323846 * i / SPH_NU;
            float x = (float)(sin(th) * cos(ph)), y = (float)cos(th), z = (float)(sin(th) * sin(ph));
            int v = j * (SPH_NU + 1) + i;
            float *p = sph_verts + v * 8;
            p[0] = p[3] = x; p[1] = p[4] = y; p[2] = p[5] = z;
            p[6] = (float)i / SPH_NU; p[7] = (float)j / SPH_NV;
            sph_pos[v * 3] = x; sph_pos[v * 3 + 1] = y; sph_pos[v * 3 + 2] = z;
        }
    uint32_t k = 0;
    for (int j = 0; j < SPH_NV; ++j)
        for (int i = 0; i < SPH_NU; ++i) {
            uint32_t a = (uint32_t)(j * (SPH_NU + 1) + i), b = a + 1,
                     c = a + (uint32_t)(SPH_NU + 1), d = c + 1;
            const uint32_t t[6] = {a, c, b, b, c, d};
            memcpy(sph_idx + k, t, sizeof t);
            k += 6;
        }
}

static void write_obj(const char *path) {
    FILE *f = fopen(path, "w");
    fprintf(f, "o ball\nusemtl m\n");
    for (int j = 0; j <= SPH_NV; ++j)
        for (int i = 0; i <= SPH_NU; ++i) {
            const float *p = sph_verts + (j * (SPH_NU + 1) + i) * 8;
            fprintf(f, "v %.9g %.9g %.9g\nvn %.9g %.9g %.9g\nvt %.9g %.9g\n",
                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
        }
    for (int j = 0; j < SPH_NV; ++j)
        for (int i = 0; i < SPH_NU; ++i) {
            int a = j * (SPH_NU + 1) + i + 1, b = a + 1, c = a + SPH_NU + 1, d = c + 1;
            fprintf(f, "f %d/%d/%d %d/%d/%d %d/%d/%d\nf %d/%d/%d %d/%d/%d %d/%d/%d\n",
                    a, a, a, c, c, c, b, b, b, b, b, b, c, c, c, d, d, d);
        }
    fclose(f);
}

typedef struct {
    const char *name;
    float base[3], base_weight, metal, spec_weight, rough, ior;
    float coat_weight, coat_color[3], coat_rough, coat_ior;
    float trans_weight, trans_color[3];
    int thin_walled;
    int light; /* SC_* illuminant id */
    /* Fluorescence case (authored as lightbsdf_spectral_surface with explicit cosine-8 spectra,
     * mirrored into the GPU spectra + fluor blocks): flat base reflectance and a dye. */
    int fluor;
    float fluor_yield;
    float base_s8[8], fluor_ex[8], fluor_em[8];
} MatCase;

static const MatCase cases[] = {
    /* name     base color        bw  metal sw   rough ior  cw  coat color       cr   cior  tw  trans color    thin light */
    {"grey-d65",   {0.5f, 0.5f, 0.5f},   1, 0, 0, 1.0f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    {"orange-d65", {0.8f, 0.3f, 0.1f},   1, 0, 0, 1.0f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    {"spec-d65",   {0.5f, 0.5f, 0.5f},   1, 0, 1, 0.5f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    {"coat-d65",   {0.5f, 0.5f, 0.5f},   1, 0, 1, 0.5f, 1.5f, 1, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    {"metal-d65",  {0.9f, 0.7f, 0.3f},   1, 1, 1, 0.3f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    {"grey-A",     {0.5f, 0.5f, 0.5f},   1, 0, 0, 1.0f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_A, 0, 0.0f, {0}, {0}, {0}},
    {"grey-d50",   {0.5f, 0.5f, 0.5f},   1, 0, 0, 1.0f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D50, 0, 0.0f, {0}, {0}, {0}},
    {"thin-d65",   {0.5f, 0.5f, 0.5f},   1, 0, 1, 0.2f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 1, {1, 1, 1}, 1, SC_D65, 0, 0.0f, {0}, {0}, {0}},
    /* yield 1, excitation a(l) = 0.5, emission 1 - 0.9 T1(l) (>= 0 on 380-780 nm): the absorbed
     * half of the diffuse lobe is re-emitted red-shifted. */
    {"fluor-d65",  {0.5f, 0.5f, 0.5f},   1, 0, 0, 1.0f, 1.5f, 0, {1, 1, 1}, 0.1f, 1.6f, 0, {1, 1, 1}, 0, SC_D65,
     1, 1.0f, {0.5f, 0, 0, 0, 0, 0, 0, 0}, {0.5f, 0, 0, 0, 0, 0, 0, 0}, {1.0f, -0.9f, 0, 0, 0, 0, 0, 0}},
};

static void write_s8(FILE *f, const char *name, const float c[8]) {
    fprintf(f, "<input name=\"%s\" type=\"spectrum8\" value=\"", name);
    for (int i = 0; i < 8; ++i) fprintf(f, "%s%.9g", i ? " " : "", c[i]);
    fprintf(f, "\"/>");
}

static void write_mtlx(const char *path, const MatCase *m) {
    FILE *f = fopen(path, "w");
    if (m->fluor) {
        fprintf(f, "<?xml version=\"1.0\"?><materialx version=\"1.39\">"
                   "<lightbsdf_spectral_surface name=\"s\" type=\"surfaceshader\">");
        write_s8(f, "base_color", m->base_s8);
        fprintf(f, "<input name=\"base_weight\" type=\"float\" value=\"1\"/>"
                   "<input name=\"specular_weight\" type=\"float\" value=\"%.9g\"/>"
                   "<input name=\"specular_roughness\" type=\"float\" value=\"%.9g\"/>"
                   "<input name=\"specular_ior\" type=\"float\" value=\"%.9g\"/>"
                   "<input name=\"fluorescence_yield\" type=\"float\" value=\"%.9g\"/>",
                m->spec_weight, m->rough, m->ior, m->fluor_yield);
        write_s8(f, "fluorescence_excitation", m->fluor_ex);
        write_s8(f, "fluorescence_emission", m->fluor_em);
        fprintf(f, "</lightbsdf_spectral_surface>"
                   "<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" "
                   "type=\"surfaceshader\" nodename=\"s\"/></surfacematerial></materialx>");
        fclose(f);
        return;
    }
    fprintf(f, "<?xml version=\"1.0\"?><materialx version=\"1.39\">"
               "<lightbsdf_surface name=\"s\" type=\"surfaceshader\">"
               "<input name=\"base_weight\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"base_color\" type=\"color3\" value=\"%.9g, %.9g, %.9g\"/>"
               "<input name=\"base_metalness\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"specular_weight\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"specular_roughness\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"specular_ior\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"transmission_weight\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"transmission_color\" type=\"color3\" value=\"%.9g, %.9g, %.9g\"/>"
               "<input name=\"coat_weight\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"coat_color\" type=\"color3\" value=\"%.9g, %.9g, %.9g\"/>"
               "<input name=\"coat_roughness\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"coat_ior\" type=\"float\" value=\"%.9g\"/>"
               "<input name=\"geometry_thin_walled\" type=\"float\" value=\"%.9g\"/>"
               "</lightbsdf_surface>"
               "<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" "
               "type=\"surfaceshader\" nodename=\"s\"/></surfacematerial>"
               "</materialx>",
            m->base_weight, m->base[0], m->base[1], m->base[2], m->metal, m->spec_weight,
            m->rough, m->ior, m->trans_weight, m->trans_color[0], m->trans_color[1],
            m->trans_color[2], m->coat_weight, m->coat_color[0], m->coat_color[1],
            m->coat_color[2], m->coat_rough, m->coat_ior, (double)m->thin_walled);
    fclose(f);
}

typedef struct {
    Scene scene;
    MtlxDoc *doc;
    MaterialBinding bind;
    TextureCache *tex;
    Camera cam;
    Env *env;
} World;

static int world_open(World *w, const char *obj, const char *mtlx) {
    memset(w, 0, sizeof *w);
    if (scene_load_obj(obj, &w->scene, 0)) return 1;
    w->doc = mtlx_load(mtlx);
    if (!w->doc) return 2;
    w->bind = material_bind(&w->scene, w->doc);
    w->tex = texcache_create(".");
    texcache_preload(w->tex, w->doc);
    w->cam = camera_lookat(v3_make(0, 0, 4), v3_make(0, 0, 0), v3_make(0, 1, 0), FOV_Y, 1.0f);
    w->env = env_constant(v3_splat(1.0f));
    return 0;
}

static void world_close(World *w) {
    env_free(w->env);
    texcache_free(w->tex);
    material_binding_free(&w->bind);
    mtlx_free(w->doc);
    scene_free(&w->scene);
}

/* CPU reference render: linear RGB per pixel (mean over spp). */
static void render_cpu(World *w, const MatCase *m, int spp, unsigned seed,
                       float out[RES * RES * 3]) {
    RenderConfig c;
    memset(&c, 0, sizeof c);
    c.width = c.height = RES;
    c.spp = spp;
    c.max_bounces = 4;
    c.nthreads = 2;
    c.seed = seed;
    c.hide_env_bg = 0;
    c.spectral.mode = 2;
    c.spectral.light = m->light;
    c.spectral.kelvin = 0.0f;
    Framebuffer fb;
    fb_init(&fb, RES, RES);
    render_spectral(&w->scene, w->doc, &w->bind, w->tex, w->env, &w->cam, &c, &fb);
    for (int i = 0; i < RES * RES; ++i) {
        out[3 * i] = fb.accum[i].x / (float)spp;
        out[3 * i + 1] = fb.accum[i].y / (float)spp;
        out[3 * i + 2] = fb.accum[i].z / (float)spp;
    }
    fb_free(&fb);
}

static float gpu_tonemap(float x) {
    float y = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    return powf(y < 0 ? 0 : (y > 1 ? 1 : y), 1.0f / 2.2f);
}

/* Inverse of the GPU's ACES-like tonemap + gamma (values below clipping). */
static float gpu_detonemap(float v) {
    float lo = 0.0f, hi = 16.0f;
    for (int i = 0; i < 60; ++i) {
        float mid = 0.5f * (lo + hi);
        if (gpu_tonemap(mid) < v) lo = mid; else hi = mid;
    }
    return 0.5f * (lo + hi);
}

/* The 400-cell illuminant table of sc_illum (white Y = 1), as pathtrace_spec.c build_table. */
static void build_table(float t[400], int id) {
    float s = sc_illum_scale(id, 0.0f);
    for (int i = 0; i < 400; ++i)
        t[i] = sc_illum(id, 0.0f, SP_LAMBDA_MIN + (float)i + 0.5f) * s;
}

/* GPU spectral render, inverted back to linear RGB per pixel. */
static int render_gpu(lrt_vk_engine *e, lrt_vk_rtx_scene *s, const MatCase *m, int spp,
                      float out[RES * RES * 3]) {
    float mat[80];
    memset(mat, 0, sizeof mat);
    mat[0] = m->base[0]; mat[1] = m->base[1]; mat[2] = m->base[2];
    mat[3] = m->base_weight;
    mat[4] = mat[5] = mat[6] = 1.0f; /* specular_color */
    mat[7] = m->spec_weight;
    mat[8] = m->trans_color[0]; mat[9] = m->trans_color[1]; mat[10] = m->trans_color[2];
    mat[11] = m->trans_weight;
    mat[16] = mat[17] = mat[18] = 0.8f; /* subsurface_color (weight 0) */
    mat[24] = m->coat_color[0]; mat[25] = m->coat_color[1]; mat[26] = m->coat_color[2];
    mat[27] = m->coat_weight;
    mat[39] = 1.0f; /* opacity */
    mat[40] = m->metal; mat[42] = m->rough; mat[43] = m->ior;
    mat[44] = m->coat_rough; mat[45] = m->coat_ior;
    mat[51] = (float)m->thin_walled;
    mat[71] = 1.0f; /* LightBSDF without energy compensation (CPU bsdf_energy_mode 0) */

    float dome[LRT_VK_MATERIAL_PATH_LIGHT_FLOATS];
    memset(dome, 0, sizeof dome);
    dome[3] = 6.0f;
    dome[8] = dome[9] = dome[10] = 1.0f;
    dome[15] = -1.0f;

    uint32_t *trimat = (uint32_t *)calloc(SPH_NTRI, sizeof(uint32_t));
    float *graphs = (float *)calloc((size_t)(50 + 64 * 21), sizeof(float));
    float *rgba = (float *)malloc((size_t)RES * RES * 4 * sizeof(float));
    if (!trimat || !graphs || !rgba) return -1;

    float illum[400];
    build_table(illum, m->light);
    WlSampler wl;
    wl_build(&wl, illum, 1);

    lrt_vk_material_path_desc d;
    memset(&d, 0, sizeof d);
    d.vertices = sph_verts; d.nverts = SPH_NVX;
    d.indices = sph_idx; d.ntris = SPH_NTRI;
    d.triangle_materials = trimat;
    d.materials = mat; d.nmaterials = 1; d.material_stride_floats = 80;
    d.graphs = graphs; d.graph_stride_floats = 50 + 64 * 21;
    const float t = tanf(0.5f * FOV_Y);
    /* Column-major inverse view-projection matching camera_lookat((0,0,4), (0,0,0), (0,1,0),
     * FOV_Y, 1): f = (t*ndc.x, -t*ndc.y, 3, 1), camera = (0, 0, 4), so
     * d = normalize(t*ndc.x, -t*ndc.y, -1) = camera_ray's direction. */
    d.inv_view_proj[0] = t;
    d.inv_view_proj[5] = -t;
    d.inv_view_proj[14] = 3.0f;
    d.inv_view_proj[15] = 1.0f;
    d.camera[0] = 0.0f; d.camera[1] = 0.0f; d.camera[2] = 4.0f;
    d.clear_color[0] = d.clear_color[1] = d.clear_color[2] = 1.0f;
    d.exposure = 0.0f;
    d.width = RES; d.height = RES;
    d.samples = (uint32_t)spp;
    d.max_depth = 4; d.rr_depth = 3; d.seed = 1;
    d.lights = dome; d.nlights = 1;
    d.spectral = 1;
    d.wl_cdf = wl.cdf; d.nwl_cdf = 401;
    d.illuminant = illum; d.nilluminant = 400;

    float sp[LRT_VK_MATERIAL_PATH_SPECTRA_FLOATS] = {0};
    float fl[LRT_VK_MATERIAL_PATH_FLUOR_FLOATS] = {0};
    if (m->fluor) {
        /* Binding 11 flags bit 1: explicit base spectrum8 replaces the RGB lift. */
        sp[0] = 1.0f;
        memcpy(sp + 1, m->base_s8, 4 * sizeof(float));
        memcpy(sp + 5, m->base_s8 + 4, 4 * sizeof(float));
        d.spectra = sp; d.nspectra = 1;
        /* Binding 10: yield, excitation lo/hi, emission lo/hi, reserved. */
        fl[0] = m->fluor_yield;
        memcpy(fl + 1, m->fluor_ex, 4 * sizeof(float));
        memcpy(fl + 5, m->fluor_ex + 4, 4 * sizeof(float));
        memcpy(fl + 9, m->fluor_em, 4 * sizeof(float));
        memcpy(fl + 13, m->fluor_em + 4, 4 * sizeof(float));
        d.fluor = fl; d.nfluor = 1;
    }

    lrt_result err = LRT_RESULT_OK;
    int rc = lrt_vk_rtx_scene_render_materialx_path(e, s, &d, rgba, &err);
    if (rc == 0) {
        for (int i = 0; i < RES * RES; ++i)
            for (int c = 0; c < 3; ++c) out[3 * i + c] = gpu_detonemap(rgba[4 * i + c]);
    }
    free(trimat); free(graphs); free(rgba);
    return rc;
}

static void disc_mean(const float img[RES * RES * 3], float mean[3]) {
    const float t = tanf(0.5f * FOV_Y);
    double s[3] = {0, 0, 0};
    int n = 0;
    for (int y = 0; y < RES; ++y)
        for (int x = 0; x < RES; ++x) {
            float u = (2.0f * (x + 0.5f) / RES - 1.0f) * t;
            float v = (2.0f * (y + 0.5f) / RES - 1.0f) * t;
            if (sqrtf(u * u + v * v) > DISC_TAN) continue;
            const float *p = img + 3 * (y * RES + x);
            for (int c = 0; c < 3; ++c) s[c] += p[c];
            ++n;
        }
    for (int c = 0; c < 3; ++c) mean[c] = (float)(s[c] / n);
}

static double rel_err(const float a[3], const float b[3]) {
    double num = 0.0, den = 0.0;
    for (int c = 0; c < 3; ++c) {
        double d = (double)a[c] - (double)b[c];
        num += d * d;
        den += (double)b[c] * (double)b[c];
    }
    return sqrt(num / (den > 0 ? den : 1e-12));
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char obj[600], mtlx[600];
    snprintf(obj, sizeof obj, "%s/equiv_sphere.obj", dir);
    build_sphere();
    write_obj(obj);

    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    opt.want_ray_tracing = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) { puts("no Vulkan device, skipped"); return 0; }
    printf("device: %s\n", lrt_vk_engine_device_name(e));

    lrt_vk_rtx_scene *s = lrt_vk_rtx_scene_build_indexed(e, sph_pos, SPH_NVX, sph_idx, SPH_NTRI, &err);
    if (!s) { ++fails; printf("FAIL scene: %s\n", lrt_vk_engine_last_error(e)); lrt_vk_engine_destroy(e); return 1; }

    enum { SPP = 128 };
    float *cpu = (float *)malloc((size_t)RES * RES * 3 * sizeof(float));
    float *gpu = (float *)malloc((size_t)RES * RES * 3 * sizeof(float));

    /* 1. Same scene, same resolution, same spp, different samplers: disc means must agree. */
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; ++k) {
        const MatCase *m = &cases[k];
        snprintf(mtlx, sizeof mtlx, "%s/equiv_%s.mtlx", dir, m->name);
        write_mtlx(mtlx, m);
        World w;
        if (world_open(&w, obj, mtlx)) { ++fails; printf("FAIL world %s\n", m->name); continue; }
        render_cpu(&w, m, SPP, 7u + (unsigned)k, cpu);
        world_close(&w);
        if (render_gpu(e, s, m, SPP, gpu) != 0) {
            ++fails; printf("FAIL gpu %s: %s\n", m->name, lrt_vk_engine_last_error(e)); continue;
        }
        float mc[3], mg[3];
        disc_mean(cpu, mc);
        disc_mean(gpu, mg);
        double re = rel_err(mg, mc);
        printf("%-11s CPU %.4f %.4f %.4f   GPU %.4f %.4f %.4f   rel %.4f\n",
               m->name, mc[0], mc[1], mc[2], mg[0], mg[1], mg[2], re);
        CHECK(re < 0.03, "%s: GPU vs CPU disc mean differs by %.4f", m->name, re);
    }

    free(cpu); free(gpu);
    lrt_vk_rtx_scene_free(e, s);
    lrt_vk_engine_destroy(e);
    printf("%d failures\n", fails);
    return fails != 0;
}
