/*
 * spectral_vk.c - Vulkan spectral path tracer (EXT-004) for mtlxrender.
 *
 * CPU counterpart: pathtrace_spec.c render_spectral(). The scene is packed for LightRT's
 * trace_materialx_path.comp in spectral mode (desc.spectral = 1):
 *   - every triangle becomes three interleaved pos3/nrm3/uv2 vertices;
 *   - each surface node bound to geometry is evaluated on the CPU once (constant bake) into
 *     the 80-float packed OpenPBR/LightBSDF block; lightbsdf_spectral_surface nodes also fill
 *     the 45-float explicit spectra block and the 18-float fluorescence block;
 *   - the constant environment becomes a type-6 dome light plus the miss radiance, the optional
 *     sun a type-5 distant light;
 *   - the scene illuminant table and the wavelength CDF are built from cfg->spectral as in
 *     render_spectral().
 * The GPU output is display-referred (ACES-like tonemap + 2.2 gamma); it is inverted per pixel
 * back to linear radiance (pre-exposed by 2^-10 so bright paths do not clip) and stored in fb.
 *
 * Not carried by the Vulkan spectral mode: per-hit MaterialX graphs and spectral textures
 * (materials are evaluated at one representative shade point), the skin model, wave/hair
 * surfaces, volumes, and non-constant environments (HDRI, sky gradient).
 */
#include "spectral_vk.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MTLX_HAVE_VK
int render_spectral_vk(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                       TextureCache *tex, const Env *env, const Camera *cam,
                       const RenderConfig *cfg, Framebuffer *fb) {
    (void)scene; (void)doc; (void)bind; (void)tex; (void)env; (void)cam; (void)cfg; (void)fb;
    fprintf(stderr, "backend vk (spectral): built without Vulkan (use VK=1); falling back to CPU\n");
    return 1;
}
#else

#include "bsdf.h"
#include "lightrt_c_vk.h"
#include "spectral.h"
#include "spectral_color.h"
#include "spectrum_fit.h"
#include "spectrum_parse.h"
#include "spectrum_var.h"
#include "wavelength_sampler.h"

#define MAT_FLOATS 80u
#define GRAPH_STRIDE (50u + 64u * 21u)
#define SPECTRA_FLOATS LRT_VK_MATERIAL_PATH_SPECTRA_FLOATS
#define FLUOR_FLOATS LRT_VK_MATERIAL_PATH_FLUOR_FLOATS

/* Pre-exposure of the GPU tonemap input: the shader's ACES-like curve clips above ~7.24, so
 * scale the linear mean by 2^-PRE to keep typical radiance in range; the inverse restores it. */
static const float GPU_PRE_EXPOSURE = -10.0f;
static const float GPU_PRE_SCALE = 1024.0f; /* exp2(-GPU_PRE_EXPOSURE) */

static const MtlxInput *find_input(const MtlxNode *n, const char *name) {
    for (int i = 0; i < n->ninput; ++i)
        if (!strcmp(n->inputs[i].name, name)) return &n->inputs[i];
    return NULL;
}

static void in_vector3(ShadeContext *ctx, const MtlxNode *n, const char *name, float out[3]) {
    out[0] = out[1] = out[2] = 0.0f;
    const MtlxInput *in = find_input(n, name);
    if (!in || (!in->has_value && !in->has_connection) || in->type == MV_SPECTRUM) return;
    mtlx_eval_begin(ctx);
    MtlxValue v = mtlx_eval_input(ctx, in);
    if (v.type == MV_VEC3 || v.type == MV_COLOR3 || v.type == MV_COLOR4 || v.type == MV_VEC4 ||
        v.type == MV_VEC2) {
        out[0] = v.v[0]; out[1] = v.v[1]; out[2] = v.v[2];
    } else if (v.type == MV_FLOAT || v.type == MV_INT || v.type == MV_BOOL) {
        out[0] = out[1] = out[2] = v.v[0];
    }
}

static float in_scalar(ShadeContext *ctx, const MtlxNode *n, const char *name, float def) {
    const MtlxInput *in = find_input(n, name);
    if (!in || (!in->has_value && !in->has_connection) || in->type == MV_SPECTRUM) return def;
    mtlx_eval_begin(ctx);
    MtlxValue v = mtlx_eval_input(ctx, in);
    if (v.type == MV_FLOAT || v.type == MV_INT || v.type == MV_BOOL || v.type == MV_COLOR3 ||
        v.type == MV_VEC3)
        return v.v[0];
    return def;
}

/* Does any input of the surface node have a connection (a MaterialX graph)? */
static int node_has_connection(const MtlxNode *n) {
    for (int i = 0; i < n->ninput; ++i)
        if (n->inputs[i].has_connection || n->inputs[i].src_node >= 0) return 1;
    return 0;
}

static int input_is_image(const MtlxDoc *doc, const MtlxInput *in) {
    if (!in || in->src_node < 0 || in->src_node >= doc->nnode) return 0;
    return !strcmp(doc->nodes[in->src_node].category, "image");
}

/* A spectrum input of a lightbsdf_spectral_surface node, reduced to cosine-8 coefficients:
 * a literal spectrum value, a connected spectrum8_constant / spectrum_curve /
 * spectrum8_from_color3 node, or the flat default. A knot curve is fitted back to cosine-8
 * (the GPU spectra block carries cosine-8 only) with the fit error reported. */
static int spectrum_input(const MtlxDoc *doc, ShadeContext *ctx, const MtlxNode *n,
                          const char *name, float def_flat, int refl, SpvBudget budget,
                          float out[8]) {
    const MtlxInput *in = find_input(n, name);
    const char *text = NULL;
    char flat[48];
    snprintf(flat, sizeof flat, "%.9g", (double)def_flat);
    if (in && in->has_value && in->type == MV_SPECTRUM && in->value.s) {
        text = in->value.s;
    } else if (in && in->src_node >= 0 && in->src_node < doc->nnode) {
        const MtlxNode *up = &doc->nodes[in->src_node];
        if (!strcmp(up->category, "spectrum_curve")) {
            const MtlxInput *k = find_input(up, "knots");
            if (k && k->has_value && k->value.s) text = k->value.s;
        } else if (!strcmp(up->category, "spectrum8_constant")) {
            const MtlxInput *v = find_input(up, "value");
            if (v) {
                mtlx_eval_begin(ctx);
                MtlxValue mv = mtlx_eval_input(ctx, v);
                snprintf(flat, sizeof flat, "%.9g", (double)mv.v[0]);
            }
            text = flat;
        } else if (!strcmp(up->category, "spectrum8_from_color3")) {
            const MtlxInput *rgb = find_input(up, "in");
            float c[3] = {def_flat, def_flat, def_flat};
            if (rgb) {
                mtlx_eval_begin(ctx);
                MtlxValue mv = mtlx_eval_input(ctx, rgb);
                c[0] = mv.v[0]; c[1] = mv.v[1]; c[2] = mv.v[2];
            }
            sp_s8_from_rgb(c, out);
            return 0;
        }
    }
    if (!text) text = flat;
    SpVar v;
    SpvReport rep;
    char err[160];
    if (spv_parse(text, refl, budget, &v, &rep, err, sizeof err)) {
        fprintf(stderr, "spectral vk: %s.%s: %s (using flat %.9g)\n", n->name, name, err,
                (double)def_flat);
        spv_parse(flat, refl, budget, &v, &rep, err, sizeof err);
    }
    if (v.kind == SPV_S8) {
        memcpy(out, v.s8, 8 * sizeof(float));
        return 0;
    }
    float t[400];
    const float hi = refl ? 1.0f : 1e30f;
    for (int i = 0; i < 400; ++i)
        t[i] = spv_eval(&v, SP_LAMBDA_MIN + (float)i + 0.5f, 0.0f, hi);
    spv_cosine_fit(t, 8, out);
    float worst = 0.0f;
    for (int i = 0; i < 400; ++i) {
        float w = SP_LAMBDA_MIN + (float)i + 0.5f;
        float d = fabsf(sp_s8_eval(out, w, 0.0f, hi) - t[i]);
        if (d > worst) worst = d;
    }
    if (worst > 1e-3f)
        fprintf(stderr, "spectral vk: %s.%s: knot curve fitted to cosine-8 (max abs error %.4f)\n",
                n->name, name, (double)worst);
    return 0;
}

/* The 400-cell illuminant table of sc_illum (white Y = 1), as pathtrace_spec.c build_table. */
static void build_table(float t[400], int id, float kelvin) {
    float s = sc_illum_scale(id, kelvin);
    for (int i = 0; i < 400; ++i)
        t[i] = sc_illum(id, kelvin, SP_LAMBDA_MIN + (float)i + 0.5f) * s;
}

/* ---- material packing ---------------------------------------------------- */
static void pack_openpbr(const OpenPBRParams *p, float mat[MAT_FLOATS]) {
    memset(mat, 0, MAT_FLOATS * sizeof(float));
    mat[0] = p->base_color.x; mat[1] = p->base_color.y; mat[2] = p->base_color.z;
    mat[3] = p->base_weight;
    mat[4] = p->specular_color.x; mat[5] = p->specular_color.y; mat[6] = p->specular_color.z;
    mat[7] = p->specular_weight;
    mat[8] = p->transmission_color.x; mat[9] = p->transmission_color.y; mat[10] = p->transmission_color.z;
    mat[11] = p->transmission;
    mat[12] = p->transmission_scatter.x; mat[13] = p->transmission_scatter.y; mat[14] = p->transmission_scatter.z;
    mat[15] = p->transmission_depth;
    mat[16] = p->subsurface_color.x; mat[17] = p->subsurface_color.y; mat[18] = p->subsurface_color.z;
    mat[19] = p->subsurface;
    mat[20] = p->subsurface_radius.x; mat[21] = p->subsurface_radius.y; mat[22] = p->subsurface_radius.z;
    mat[23] = p->subsurface_scale;
    mat[24] = p->coat_color.x; mat[25] = p->coat_color.y; mat[26] = p->coat_color.z;
    mat[27] = p->coat_weight;
    mat[28] = p->sheen_color.x; mat[29] = p->sheen_color.y; mat[30] = p->sheen_color.z;
    mat[31] = p->sheen_weight;
    mat[32] = p->emission_color.x; mat[33] = p->emission_color.y; mat[34] = p->emission_color.z;
    mat[35] = p->emission;
    mat[39] = p->opacity;
    mat[40] = p->metalness;
    mat[42] = p->specular_roughness;
    mat[43] = p->specular_ior;
    mat[44] = p->coat_roughness;
    mat[45] = p->coat_ior;
    mat[46] = p->sheen_roughness;
    mat[47] = p->transmission_scatter_anisotropy;
    mat[48] = p->thin_film_weight;
    mat[49] = p->thin_film_thickness; /* nm */
    mat[50] = p->thin_film_ior;
    mat[51] = p->thin_walled ? 1.0f : 0.0f;
    mat[54] = 2.0f; /* use slot 39 opacity (stochastic) */
    mat[61] = p->abbe;
    mat[71] = bsdf_energy_mode() >= 1 ? 2.0f : 1.0f; /* LightBSDF (+ compensation) */
}

/* Emission colour of a spectrum8 emission input as linear RGB (Y = 1, equal-energy observer). */
static void emission_rgb(const float e[8], float rgb[3]) {
    double X = 0.0, Y = 0.0, Z = 0.0;
    for (int i = 0; i < 400; ++i) {
        float w = SP_LAMBDA_MIN + (float)i + 0.5f, c[3];
        sp_cmf(w, c);
        float v = sp_s8_eval(e, w, 0.0f, 1e30f);
        X += c[0] * v; Y += c[1] * v; Z += c[2] * v;
    }
    if (!(Y > 1e-12)) { rgb[0] = rgb[1] = rgb[2] = 0.0f; return; }
    float xyz[3] = {(float)(X / Y), 1.0f, (float)(Z / Y)}, out[3];
    sp_xyz_to_rgb(xyz, out);
    for (int c = 0; c < 3; ++c) rgb[c] = out[c] > 0.0f ? out[c] : 0.0f;
}

/* Packs a lightbsdf_spectral_surface node into the packed material, explicit spectra and
 * fluorescence blocks. Returns 0 on success, -1 on an unsupported input. */
static int pack_spectral_surface(const MtlxDoc *doc, ShadeContext *ctx, const MtlxNode *n,
                                 SpvBudget budget, float mat[MAT_FLOATS],
                                 float spectra[SPECTRA_FLOATS], float fluor[FLUOR_FLOATS]) {
    memset(mat, 0, MAT_FLOATS * sizeof(float));
    memset(spectra, 0, SPECTRA_FLOATS * sizeof(float));
    memset(fluor, 0, FLUOR_FLOATS * sizeof(float));
    static const char *colour_names[4] = {"base_color", "transmission_color",
                                          "subsurface_color", "coat_color"};
    for (int k = 0; k < 4; ++k) {
        if (input_is_image(doc, find_input(n, colour_names[k]))) {
            fprintf(stderr, "spectral vk: %s.%s: spectral image textures are not supported in "
                            "Vulkan spectral mode\n", n->name, colour_names[k]);
            return -1;
        }
    }
    float skin = in_scalar(ctx, n, "skin_weight", 0.0f);
    if (skin > 0.0f) {
        fprintf(stderr, "spectral vk: %s: skin_weight is not supported in Vulkan spectral mode\n",
                n->name);
        return -1;
    }
    const float def_flat[4] = {0.8f, 1.0f, 0.8f, 1.0f};
    int flags = 1 | 2 | 4 | 8;
    for (int k = 0; k < 4; ++k) {
        float s8[8];
        spectrum_input(doc, ctx, n, colour_names[k], def_flat[k], 1, budget, s8);
        memcpy(spectra + 1 + k * 8, s8, 8 * sizeof(float));
    }
    float sb[3], sc[3], cb[3], cc[3];
    in_vector3(ctx, n, "specular_ior_sellmeier_b", sb);
    in_vector3(ctx, n, "specular_ior_sellmeier_c", sc);
    in_vector3(ctx, n, "coat_ior_sellmeier_b", cb);
    in_vector3(ctx, n, "coat_ior_sellmeier_c", cc);
    if (sb[0] != 0.0f || sb[1] != 0.0f || sb[2] != 0.0f || sc[0] != 0.0f || sc[1] != 0.0f || sc[2] != 0.0f) {
        flags |= 16;
        memcpy(spectra + 33, sb, 3 * sizeof(float));
        memcpy(spectra + 36, sc, 3 * sizeof(float));
    }
    if (cb[0] != 0.0f || cb[1] != 0.0f || cb[2] != 0.0f || cc[0] != 0.0f || cc[1] != 0.0f || cc[2] != 0.0f) {
        flags |= 32;
        memcpy(spectra + 39, cb, 3 * sizeof(float));
        memcpy(spectra + 42, cc, 3 * sizeof(float));
    }
    spectra[0] = (float)flags;

    float fluor_yield = in_scalar(ctx, n, "fluorescence_yield", 0.0f);
    if (fluor_yield > 0.0f) {
        float ex[8], em[8];
        spectrum_input(doc, ctx, n, "fluorescence_excitation", 0.0f, 1, budget, ex);
        spectrum_input(doc, ctx, n, "fluorescence_emission", 1.0f, 0, budget, em);
        fluor[0] = fluor_yield;
        memcpy(fluor + 1, ex, 8 * sizeof(float));
        memcpy(fluor + 9, em, 8 * sizeof(float));
    }

    mat[3] = in_scalar(ctx, n, "base_weight", 1.0f);
    mat[40] = in_scalar(ctx, n, "base_metalness", 0.0f);
    mat[7] = in_scalar(ctx, n, "specular_weight", 1.0f);
    mat[42] = in_scalar(ctx, n, "specular_roughness", 0.3f);
    mat[43] = in_scalar(ctx, n, "specular_ior", 1.5f);
    mat[11] = in_scalar(ctx, n, "transmission_weight", 0.0f);
    mat[15] = in_scalar(ctx, n, "transmission_depth", 0.0f);
    mat[19] = in_scalar(ctx, n, "subsurface_weight", 0.0f);
    mat[27] = in_scalar(ctx, n, "coat_weight", 0.0f);
    mat[44] = in_scalar(ctx, n, "coat_roughness", 0.0f);
    mat[45] = in_scalar(ctx, n, "coat_ior", 1.6f);
    mat[51] = in_scalar(ctx, n, "geometry_thin_walled", 0.0f) != 0.0f ? 1.0f : 0.0f;
    mat[39] = 1.0f;
    mat[54] = 2.0f;
    mat[71] = bsdf_energy_mode() >= 1 ? 2.0f : 1.0f;
    float emis_lum = in_scalar(ctx, n, "emission_luminance", 0.0f);
    mat[35] = emis_lum;
    if (emis_lum > 0.0f) {
        float em[8];
        spectrum_input(doc, ctx, n, "emission_color", 1.0f, 0, budget, em);
        float rgb[3];
        emission_rgb(em, rgb);
        mat[32] = rgb[0]; mat[33] = rgb[1]; mat[34] = rgb[2];
    }
    return 0;
}

/* Converts the loaded scene and renders it on the GPU. */
int render_spectral_vk(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                       TextureCache *tex, const Env *env, const Camera *cam,
                       const RenderConfig *cfg, Framebuffer *fb) {
    if (cfg->hide_env_bg) {
        fprintf(stderr, "spectral vk: --hide-env is not supported in Vulkan spectral mode\n");
        return -1;
    }
    if (cfg->sss_walk) {
        fprintf(stderr, "spectral vk: --sss-walk (skin diffusion) is not supported in Vulkan spectral mode\n");
        return -1;
    }
    if (cfg->pixel_filter_tent)
        fprintf(stderr, "spectral vk: tent pixel filter is not supported; using the box filter\n");
    v3 env_rgb;
    if (!env_constant_radiance(env, &env_rgb)) {
        fprintf(stderr, "spectral vk: only a constant environment is supported "
                        "(omit --env and --sky)\n");
        return -1;
    }
    if (!scene->ntri || !scene->verts) {
        fprintf(stderr, "spectral vk: the scene has no triangles\n");
        return -1;
    }
    for (int i = 0; i < doc->nnode; ++i) {
        const char *cat = doc->nodes[i].category;
        if (!strcmp(cat, "lightbsdf_wave_surface") || !strcmp(cat, "light_hair_bsdf")) {
            fprintf(stderr, "spectral vk: %s nodes are not supported in Vulkan spectral mode\n", cat);
            return -1;
        }
    }
    for (int i = 0; i < doc->nnode; ++i) {
        const char *cat = doc->nodes[i].category;
        if (!strcmp(cat, "lightbsdf_spectral_surface"))
            for (int k = 0; k < doc->nodes[i].ninput; ++k) {
                const MtlxInput *in = &doc->nodes[i].inputs[k];
                if (input_is_image(doc, in)) {
                    fprintf(stderr, "spectral vk: %s.%s: spectral image textures are not supported "
                                    "in Vulkan spectral mode\n", doc->nodes[i].name, in->name);
                    return -1;
                }
            }
    }

    const uint32_t ntri = (uint32_t)scene->ntri;
    const uint32_t nverts = ntri * 3u;
    float *vertices = (float *)malloc((size_t)nverts * 8u * sizeof(float));
    float *positions = (float *)malloc((size_t)nverts * 3u * sizeof(float));
    uint32_t *indices = (uint32_t *)malloc((size_t)ntri * 3u * sizeof(uint32_t));
    uint32_t *trimat = (uint32_t *)malloc((size_t)ntri * sizeof(uint32_t));
    int *mat_node = (int *)malloc((size_t)(doc->nnode + 1) * sizeof(int));
    int *key_to_mat = (int *)malloc((size_t)(doc->nnode + 1) * sizeof(int));
    if (!vertices || !positions || !indices || !trimat || !mat_node || !key_to_mat) {
        fprintf(stderr, "spectral vk: out of memory\n");
        free(vertices); free(positions); free(indices); free(trimat); free(mat_node); free(key_to_mat);
        return -1;
    }
    for (int i = 0; i <= doc->nnode; ++i) { mat_node[i] = -1; key_to_mat[i] = -1; }

    /* Triangles -> interleaved vertices (pos3, nrm3, uv2), sequential indices, material ids. */
    for (uint32_t t = 0; t < ntri; ++t) {
        const float *p0 = scene->verts + (size_t)t * 9u;
        const float *nrm = scene->tri_n ? scene->tri_n + (size_t)t * 9u : NULL;
        const float *uv = scene->tri_uv ? scene->tri_uv + (size_t)t * 6u : NULL;
        float face[9];
        if (!nrm) {
            float e1[3], e2[3], fn[3];
            for (int k = 0; k < 3; ++k) { e1[k] = p0[3 + k] - p0[k]; e2[k] = p0[6 + k] - p0[k]; }
            fn[0] = e1[1] * e2[2] - e1[2] * e2[1];
            fn[1] = e1[2] * e2[0] - e1[0] * e2[2];
            fn[2] = e1[0] * e2[1] - e1[1] * e2[0];
            float len = sqrtf(fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2]);
            if (len > 0.0f) { fn[0] /= len; fn[1] /= len; fn[2] /= len; } else fn[0] = fn[1] = fn[2] = 0.0f;
            for (int c = 0; c < 3; ++c) { face[3 * c] = fn[0]; face[3 * c + 1] = fn[1]; face[3 * c + 2] = fn[2]; }
            nrm = face;
        }
        for (int c = 0; c < 3; ++c) {
            float *v = vertices + ((size_t)t * 3u + (uint32_t)c) * 8u;
            v[0] = p0[3 * c]; v[1] = p0[3 * c + 1]; v[2] = p0[3 * c + 2];
            v[3] = nrm[3 * c]; v[4] = nrm[3 * c + 1]; v[5] = nrm[3 * c + 2];
            v[6] = uv ? uv[2 * c] : 0.0f;
            v[7] = uv ? uv[2 * c + 1] : 0.0f;
            float *pp = positions + ((size_t)t * 3u + (uint32_t)c) * 3u;
            pp[0] = v[0]; pp[1] = v[1]; pp[2] = v[2];
            indices[(size_t)t * 3u + (uint32_t)c] = t * 3u + (uint32_t)c;
        }
        int geom = scene->tri_geom ? scene->tri_geom[t] : -1;
        int sn = (geom >= 0 && geom < bind->ngeom) ? bind->geom_to_surface[geom] : -1;
        int key = sn + 1;
        if (key < 0 || key > doc->nnode) key = 0;
        mat_node[key] = sn; /* surface node id of this key, or -1 for the default material */
        trimat[t] = (uint32_t)key; /* temporarily holds the key; remapped below */
    }

    /* Compact material ids: only surface nodes actually referenced by a triangle. */
    int nm = 0;
    for (uint32_t t = 0; t < ntri; ++t) {
        int key = (int)trimat[t];
        if (key_to_mat[key] < 0) key_to_mat[key] = nm++;
        trimat[t] = (uint32_t)key_to_mat[key];
    }
    int *mat_src = (int *)malloc((size_t)(nm > 0 ? nm : 1) * sizeof(int));
    if (!mat_src) {
        fprintf(stderr, "spectral vk: out of memory\n");
        free(vertices); free(positions); free(indices); free(trimat); free(mat_node); free(key_to_mat);
        return -1;
    }
    for (int i = 0; i <= doc->nnode; ++i)
        if (key_to_mat[i] >= 0) mat_src[key_to_mat[i]] = mat_node[i];
    free(mat_node); free(key_to_mat);

    float *mats = (float *)calloc((size_t)nm * MAT_FLOATS, sizeof(float));
    float *graphs = (float *)calloc((size_t)nm * GRAPH_STRIDE, sizeof(float));
    float *spectra = (float *)calloc((size_t)nm * SPECTRA_FLOATS, sizeof(float));
    float *fluor = (float *)calloc((size_t)nm * FLUOR_FLOATS, sizeof(float));
    MtlxValue *memo = (MtlxValue *)calloc((size_t)(doc->nnode > 0 ? doc->nnode : 1), sizeof(MtlxValue));
    char *memo_done = (char *)calloc((size_t)(doc->nnode > 0 ? doc->nnode : 1), 1);
    if (!mats || !graphs || !spectra || !fluor || !memo || !memo_done) {
        fprintf(stderr, "spectral vk: out of memory\n");
        free(vertices); free(positions); free(indices); free(trimat); free(mat_src);
        free(mats); free(graphs); free(spectra); free(fluor); free(memo); free(memo_done);
        return -1;
    }

    SpvBudget spec_budget = spv_default_budget();
    if (cfg->spectral.budget_abs > 0.0f) spec_budget.max_abs = cfg->spectral.budget_abs;
    if (cfg->spectral.budget_de > 0.0f) spec_budget.max_de = cfg->spectral.budget_de;

    /* Representative shade point for each material: centroid, averaged normal and UV of the
     * first triangle using it; V points to the camera. Constant materials do not depend on it. */
    for (int m = 0; m < nm; ++m) {
        int sn = mat_src[m];
        uint32_t t = 0;
        while (t < ntri && (int)trimat[t] != m) ++t;
        ShadeContext ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.doc = doc; ctx.tex = tex; ctx.memo = memo; ctx.memo_done = memo_done;
        if (t < ntri) {
            const float *p = scene->verts + (size_t)t * 9u;
            const float *nrm = scene->tri_n ? scene->tri_n + (size_t)t * 9u : NULL;
            const float *uv = scene->tri_uv ? scene->tri_uv + (size_t)t * 6u : NULL;
            ctx.P = v3_make((p[0] + p[3] + p[6]) / 3.0f, (p[1] + p[4] + p[7]) / 3.0f,
                            (p[2] + p[5] + p[8]) / 3.0f);
            if (uv) { ctx.uv[0] = (uv[0] + uv[2] + uv[4]) / 3.0f; ctx.uv[1] = (uv[1] + uv[3] + uv[5]) / 3.0f; }
            else { ctx.uv[0] = ctx.uv[1] = 0.5f; }
            v3 n = v3_make(0, 0, 1);
            if (nrm) {
                n = v3_make(nrm[0] + nrm[3] + nrm[6], nrm[1] + nrm[4] + nrm[7], nrm[2] + nrm[5] + nrm[8]);
                if (v3_len(n) < 1e-6f) n = v3_make(0, 0, 1);
                n = v3_normalize(n);
            }
            ctx.Ns = ctx.Ng = n;
            v3 ref = fabsf(n.y) < 0.9f ? v3_make(0, 1, 0) : v3_make(1, 0, 0);
            ctx.dpdu = v3_normalize(v3_cross(ref, n));
            ctx.dpdv = v3_cross(n, ctx.dpdu);
            v3 vv = v3_sub(cam->origin, ctx.P);
            ctx.V = v3_len(vv) > 1e-6f ? v3_normalize(vv) : v3_make(0, 0, 1);
        } else {
            ctx.uv[0] = ctx.uv[1] = 0.5f;
            ctx.P = v3_make(0, 0, 0);
            ctx.Ns = ctx.Ng = v3_make(0, 0, 1);
            ctx.dpdu = v3_make(1, 0, 0); ctx.dpdv = v3_make(0, 1, 0);
            ctx.V = v3_make(0, 0, 1);
        }
        float *mat = mats + (size_t)m * MAT_FLOATS;
        if (sn >= 0 && !strcmp(doc->nodes[sn].category, "lightbsdf_spectral_surface")) {
            const MtlxNode *n = &doc->nodes[sn];
            if (node_has_connection(n))
                fprintf(stderr, "spectral vk: material '%s' has connected inputs; evaluated once at "
                                "a representative shade point\n", n->name);
            if (pack_spectral_surface(doc, &ctx, n, spec_budget, mat,
                                      spectra + (size_t)m * SPECTRA_FLOATS,
                                      fluor + (size_t)m * FLUOR_FLOATS) != 0) {
                free(vertices); free(positions); free(indices); free(trimat); free(mat_src);
                free(mats); free(graphs); free(spectra); free(fluor); free(memo); free(memo_done);
                return -1;
            }
        } else {
            OpenPBRParams p;
            if (mtlx_eval_surface(&ctx, sn, &p) != 0 && sn >= 0) {
                fprintf(stderr, "spectral vk: material '%s': MaterialX evaluation failed\n",
                        doc->nodes[sn].name);
                free(vertices); free(positions); free(indices); free(trimat); free(mat_src);
                free(mats); free(graphs); free(spectra); free(fluor); free(memo); free(memo_done);
                return -1;
            }
            if (sn >= 0 && node_has_connection(&doc->nodes[sn]))
                fprintf(stderr, "spectral vk: material '%s' has connected inputs; evaluated once at "
                                "a representative shade point\n", doc->nodes[sn].name);
            pack_openpbr(&p, mat);
        }
    }
    free(memo); free(memo_done); free(mat_src);

    /* Illuminant table and wavelength CDF (same construction as render_spectral). */
    float illum[400];
    build_table(illum, cfg->spectral.light, cfg->spectral.kelvin);
    WlSampler wl;
    wl_build(&wl, illum, cfg->spectral.mode >= 2);

    /* Lights: the constant environment as a dome record, plus the optional sun (type 5). */
    float lights[2 * LRT_VK_MATERIAL_PATH_LIGHT_FLOATS];
    memset(lights, 0, sizeof lights);
    lights[3] = 6.0f; /* dome */
    lights[8] = env_rgb.x; lights[9] = env_rgb.y; lights[10] = env_rgb.z;
    lights[15] = -1.0f;
    uint32_t nlights = 1;
    if (cfg->sun.enabled) {
        float *sl = lights + LRT_VK_MATERIAL_PATH_LIGHT_FLOATS;
        sl[3] = 5.0f; /* distant */
        sl[4] = -cfg->sun.dir.x; sl[5] = -cfg->sun.dir.y; sl[6] = -cfg->sun.dir.z;
        sl[8] = cfg->sun.radiance.x; sl[9] = cfg->sun.radiance.y; sl[10] = cfg->sun.radiance.z;
        sl[15] = -1.0f;
        nlights = 2;
    }

    /* Inverse view-projection: f - camera = forward + right*(ndc.x*aspect*t) - up*(ndc.y*t)
     * (matches camera_ray()); column-major as the shader expects. */
    const float th = cam->tan_half_fov;
    v3 A = v3_scale(cam->right, cam->aspect * th);
    v3 B = v3_scale(cam->up, -th);
    v3 F = cam->forward, O = cam->origin;
    float inv[16] = {0};
    inv[0] = A.x; inv[1] = A.y; inv[2] = A.z;
    inv[4] = B.x; inv[5] = B.y; inv[6] = B.z;
    inv[8] = F.x; inv[9] = F.y; inv[10] = F.z;
    inv[12] = O.x; inv[13] = O.y; inv[14] = O.z; inv[15] = 1.0f;

    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    opt.want_ray_tracing = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) {
        fprintf(stderr, "backend vk (spectral): no Vulkan ray-query device; falling back to CPU\n");
        free(vertices); free(positions); free(indices); free(trimat);
        free(mats); free(graphs); free(spectra); free(fluor);
        return 1;
    }
    lrt_vk_rtx_scene *s = lrt_vk_rtx_scene_build_indexed(e, positions, nverts, indices, ntri, &err);
    if (!s) {
        if (err == LRT_RESULT_NOT_BUILT)
            fprintf(stderr, "backend vk (spectral): no Vulkan ray-query device; falling back to CPU\n");
        else
            fprintf(stderr, "spectral vk: scene build failed: %s\n", lrt_vk_engine_last_error(e));
        lrt_vk_engine_destroy(e);
        free(vertices); free(positions); free(indices); free(trimat);
        free(mats); free(graphs); free(spectra); free(fluor);
        return err == LRT_RESULT_NOT_BUILT ? 1 : -1;
    }
    fprintf(stderr, "backend vk (spectral): GPU = %s\n", lrt_vk_engine_device_name(e));

    lrt_vk_material_path_desc d;
    memset(&d, 0, sizeof d);
    d.vertices = vertices; d.nverts = nverts;
    d.indices = indices; d.ntris = ntri;
    d.triangle_materials = trimat;
    d.materials = mats; d.nmaterials = (uint32_t)nm; d.material_stride_floats = MAT_FLOATS;
    d.graphs = graphs; d.graph_stride_floats = GRAPH_STRIDE;
    d.lights = lights; d.nlights = nlights;
    memcpy(d.inv_view_proj, inv, sizeof inv);
    d.camera[0] = O.x; d.camera[1] = O.y; d.camera[2] = O.z;
    d.clear_color[0] = env_rgb.x; d.clear_color[1] = env_rgb.y; d.clear_color[2] = env_rgb.z;
    d.exposure = GPU_PRE_EXPOSURE;
    d.width = (uint32_t)cfg->width; d.height = (uint32_t)cfg->height;
    d.samples = (uint32_t)(cfg->spp > 0 ? cfg->spp : 1);
    d.max_depth = (uint32_t)(cfg->max_bounces > 0 ? cfg->max_bounces : 1);
    d.rr_depth = 3; /* pathtrace_spec.c starts Russian roulette at depth 3 */
    d.seed = cfg->seed;
    d.spectral = 1;
    d.fluor = fluor; d.nfluor = (uint32_t)nm;
    d.spectra = spectra; d.nspectra = (uint32_t)nm;
    d.wl_cdf = wl.cdf; d.nwl_cdf = 401;
    d.illuminant = illum; d.nilluminant = 400;

    float *rgba = (float *)malloc((size_t)d.width * d.height * 4u * sizeof(float));
    int rc = -1;
    if (!rgba) {
        fprintf(stderr, "spectral vk: out of memory\n");
    } else if (lrt_vk_rtx_scene_render_materialx_path(e, s, &d, rgba, &err) != 0) {
        fprintf(stderr, "spectral vk: render failed: %s\n", lrt_vk_engine_last_error(e));
    } else {
        /* Invert the shader's tonemap (ACES-like + 2.2 gamma) back to linear radiance, undoing
         * the pre-exposure. */
        for (uint32_t i = 0; i < d.width * d.height; ++i) {
            float lin[3];
            for (int c = 0; c < 3; ++c) {
                float v = rgba[4u * i + (uint32_t)c];
                float lo = 0.0f, hi = 16.0f;
                for (int it = 0; it < 60; ++it) {
                    float mid = 0.5f * (lo + hi);
                    float y = (mid * (2.51f * mid + 0.03f)) / (mid * (2.43f * mid + 0.59f) + 0.14f);
                    y = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
                    float t = powf(y, 1.0f / 2.2f);
                    if (t < v) lo = mid; else hi = mid;
                }
                lin[c] = 0.5f * (lo + hi) * GPU_PRE_SCALE;
            }
            fb->accum[i] = v3_make(lin[0], lin[1], lin[2]);
            fb->nsamp[i] = 1;
        }
        rc = 0;
    }
    free(rgba);
    lrt_vk_rtx_scene_free(e, s);
    lrt_vk_engine_destroy(e);
    free(vertices); free(positions); free(indices); free(trimat);
    free(mats); free(graphs); free(spectra); free(fluor);
    return rc;
}
#endif /* MTLX_HAVE_VK */
