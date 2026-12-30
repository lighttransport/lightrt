/*
 * pathtrace_spec.c - spectral CPU path tracer (EXT-004).
 *
 * Each camera sample carries a hero set of three wavelengths (one per lane of lightbsdf.h),
 * drawn from the importance density of wavelength_sampler.h. Throughput is per lane. The RGB
 * environment and sun are lifted to spectra as L(l) = light(l) * uplift(rgb)(l), with
 * light(l) the chosen illuminant (D65 reproduces the RGB renderer). A dispersive surface
 * collapses the set to its hero wavelength (lane 0 x 3, the others 0), which keeps the
 * estimator unbiased. Each sample is converted to XYZ and then linear sRGB.
 *
 * Wavelength-changing fluorescence has a direct 5 nm quadrature estimator for environment and
 * sun light and an indirect cosine-wavelength BSDF branch that suppresses immediate environment
 * hits (already covered by the direct estimator). Skin diffusion relocates the subsurface share
 * to the exit point for both direct NEE and BSDF-sampled elastic paths. The subsurface random walk
 * uses the lane-0 albedo, interior medium absorption is per lane, and scattering is treated as grey.
 */
#include "roulette_grid.h"
#include "pathtrace.h"
#include "pathtrace_internal.h"

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "bsdf.h"
#include "bsdf_spec.h"
#include "light_hair.h"
#include "mtlx_eval.h"
#include "spectral_color.h"
#include "spectral_texture.h"
#include "spectrum_parse.h"
#include "volume_path.h"
#include "wavelength_sampler.h"

#define TILE 16

/* A connected input of a spectral surface, evaluated at every hit. */
typedef struct {
    const MtlxInput *in;
    size_t at;            /* offset of its first float in SpecSurface */
    int n;                /* floats, or 0 for a colour given as color3 */
} SpecDyn;
#define SPEC_MAXDYN 40

/* A lightbsdf_spectral_surface node resolved at render start. */
typedef struct {
    int is_spec;
    SpecSurface surf;
    float emis_lum;
    float emis_tab[400];  /* emission shape, luminance 1 */
    SpecTex *tex[4];      /* spectral textures of the four colours, or NULL */
    int has_tex;
    const MtlxInput *tex_uv[4]; /* connected texcoord of a spectral texture, or NULL */
    SpecDyn dyn[SPEC_MAXDYN];
    int ndyn;
    const MtlxInput *dyn_normal, *dyn_emis;
    float skin_upm;       /* scene units per millimetre, for the skin exit radius */
    int is_hair;          /* light_hair_bsdf (EXT-005), directly or as a surface node's bsdf */
    LhParams hair;
} SpecNode;

typedef struct {
    WlSampler wl;
    SpecNode *nodes;     /* per document node */
    float env_tab[400];  /* illuminant of env and sun, white Y = 1 */
    float d65_tab[400];  /* D65, for emissive materials (their RGB is sRGB) */
} SpecShared;

int spectral_parse_light(const char *name, int *id, float *kelvin) {
    if (!strncmp(name, "blackbody:", 10)) {
        float k = (float)atof(name + 10);
        if (!(k >= 1000.0f && k <= 40000.0f)) return 1;
        *id = SC_BB; *kelvin = k;
        return 0;
    }
    for (int i = 0; i < SC_NILL; ++i)
        if (!strcmp(name, sc_ill_name[i])) { *id = i; *kelvin = 0.0f; return 0; }
    return 1;
}

static void build_table(float t[400], int id, float kelvin) {
    float s = sc_illum_scale(id, kelvin);
    for (int i = 0; i < 400; ++i) t[i] = sc_illum(id, kelvin, SP_LAMBDA_MIN + (float)i + 0.5f) * s;
}

static float tab_at(const float *t, float nm) {
    int c = (int)(nm - SP_LAMBDA_MIN);
    return t[c < 0 ? 0 : (c > 399 ? 399 : c)];
}

/* Radiance of the RGB colour under the table's illuminant at the three wavelengths. */
static void lift(const float *tab, v3 rgb, const float nm[3], float out[3]) {
    float m = fmaxf(rgb.x, fmaxf(rgb.y, rgb.z));
    if (!(m > 0.0f)) { out[0] = out[1] = out[2] = 0.0f; return; }
    float in[3] = {fmaxf(rgb.x, 0.0f) / m, fmaxf(rgb.y, 0.0f) / m, fmaxf(rgb.z, 0.0f) / m}, c[8];
    sp_s8_from_rgb(in, c);
    for (int i = 0; i < 3; ++i) out[i] = m * tab_at(tab, nm[i]) * sp_s8_eval(c, nm[i], 0.0f, 1.0f);
}

static v3 sample_rgb(const float nm[3], const float pdf[3], const float L[3]) {
    float xyz[3] = {0, 0, 0}, rgb[3];
    for (int i = 0; i < 3; ++i) {
        float c[3];
        sp_cmf(nm[i], c);
        float k = L[i] / (pdf[i] * SP_YBAR_INTEGRAL * 3.0f);
        for (int j = 0; j < 3; ++j) xyz[j] += c[j] * k;
    }
    sp_xyz_to_rgb(xyz, rgb);
    return v3_make(rgb[0], rgb[1], rgb[2]);
}


/* ---- lightbsdf_spectral_surface nodes ------------------------------------------------- */
static const MtlxInput *find_input(const MtlxNode *n, const char *name) {
    for (int i = 0; i < n->ninput; ++i) if (!strcmp(n->inputs[i].name, name)) return &n->inputs[i];
    return NULL;
}
static float in_float(const MtlxNode *n, const char *name, float def) {
    const MtlxInput *in = find_input(n, name);
    return in && in->has_value ? in->value.v[0] : def;
}
static void in_vec3(const MtlxNode *n, const char *name, float out[3]) {
    const MtlxInput *in = find_input(n, name);
    for (int i = 0; i < 3; ++i) out[i] = in && in->has_value ? in->value.v[i] : 0.0f;
}
/* Spectrum input: a literal, a connected spectrum_curve / spectrum8_constant node, or the default. */
static int in_spectrum(const MtlxDoc *doc, const MtlxNode *n, const char *name, float def_flat, int refl,
                       SpvBudget budget, SpVar *out, SpvReport *rep, const char **form_text) {
    char err[160];
    const MtlxInput *in = find_input(n, name);
    const char *text = NULL;
    char flat[48];
    if (in && in->has_value && in->type == MV_SPECTRUM && in->value.s) text = in->value.s;
    else if (in && in->src_node >= 0 && in->src_node < doc->nnode) {
        const MtlxNode *up = &doc->nodes[in->src_node];
        if (!strcmp(up->category, "spectrum_curve")) {
            const MtlxInput *k = find_input(up, "knots");
            if (k && k->has_value && k->value.s) text = k->value.s;
        } else if (!strcmp(up->category, "spectrum8_constant")) {
            snprintf(flat, sizeof flat, "%g", in_float(up, "value", 0.0f));
            text = flat;
        }
    }
    if (!text) { snprintf(flat, sizeof flat, "%g", def_flat); text = flat; }
    *form_text = in ? name : name;
    if (spv_parse(text, refl, budget, out, rep, err, sizeof err)) {
        fprintf(stderr, "spectral: %s.%s: %s\n", n->name, name, err);
        snprintf(flat, sizeof flat, "%g", def_flat);
        spv_parse(flat, refl, budget, out, rep, err, sizeof err);
        return 1;
    }
    return 0;
}

/* The float inputs a graph may drive. */
static const struct { const char *name; size_t at; int n; } spec_inputs[] = {
#define LP(f) offsetof(SpecSurface, lp.f)
#define WV(i) (offsetof(SpecSurface, wave) + (i) * sizeof(float))
    {"base_weight", LP(base_weight), 1}, {"base_metalness", LP(base_metalness), 1},
    {"specular_weight", LP(specular_weight), 1}, {"specular_roughness", LP(specular_roughness), 1},
    {"specular_ior", LP(specular_ior), 1}, {"specular_ior_sellmeier_b", LP(specular_b), 3},
    {"specular_ior_sellmeier_c", LP(specular_c), 3}, {"transmission_weight", LP(transmission_weight), 1},
    {"transmission_depth", LP(transmission_depth), 1}, {"subsurface_weight", LP(subsurface_weight), 1},
    {"skin_weight", LP(skin.weight), 1}, {"skin_melanin", LP(skin.melanin), 1},
    {"skin_eumelanin_share", LP(skin.eumelanin), 1}, {"skin_epidermis_thickness", LP(skin.epidermis), 1},
    {"skin_blood_fraction", LP(skin.blood), 1}, {"skin_oxygenation", LP(skin.oxygen), 1},
    {"coat_weight", LP(coat_weight), 1}, {"coat_roughness", LP(coat_roughness), 1},
    {"coat_ior", LP(coat_ior), 1}, {"coat_ior_sellmeier_b", LP(coat_b), 3},
    {"coat_ior_sellmeier_c", LP(coat_c), 3}, {"fluorescence_yield", LP(fluor_yield), 1},
    {"wave_weight", WV(0), 1}, {"height_rms_nm", WV(1), 1}, {"correlation_length_nm", WV(2), 1},
    {"coat_wave_weight", WV(3), 1}, {"coat_height_rms_nm", WV(4), 1},
    {"coat_correlation_length_nm", WV(5), 1}, {"correlation_length_v_nm", WV(7), 1},
    {"coat_correlation_length_v_nm", WV(8), 1}, {"wave_rotation", WV(9), 1},
    {"fine_height_rms_nm", WV(10), 1}, {"fine_correlation_length_nm", WV(11), 1}};
#undef LP
#undef WV

static const MtlxInput *connected(const MtlxNode *n, const char *name) {
    const MtlxInput *in = find_input(n, name);
    return in && in->src_node >= 0 ? in : NULL;
}
/* Collects the connected inputs of a spectral surface node. */
static void spec_find_dyn(const MtlxNode *n, int wave_node, SpecNode *sn) {
    for (size_t k = 0; k < sizeof spec_inputs / sizeof spec_inputs[0]; ++k) {
        if (spec_inputs[k].at >= offsetof(SpecSurface, wave) && !wave_node) continue;
        const MtlxInput *in = connected(n, spec_inputs[k].name);
        if (in) sn->dyn[sn->ndyn++] = (SpecDyn){in, spec_inputs[k].at, spec_inputs[k].n};
    }
    sn->dyn_normal = connected(n, "geometry_normal");
    sn->dyn_emis = connected(n, "emission_luminance");
}
static float *colour_coef(SpecSurface *s, int slot) {
    return slot == SPEC_BASE ? s->lp.base_color : slot == SPEC_TRANSMISSION ? s->lp.transmission_color
         : slot == SPEC_SUBSURFACE ? s->lp.subsurface_color : s->lp.coat_color;
}
/* The connected inputs at the shade point of ctx, into the per-hit copy s. */
static void spec_eval_dyn(ShadeContext *ctx, const SpecNode *sn, SpecSurface *s) {
    for (int k = 0; k < sn->ndyn; ++k) {
        const SpecDyn *d = &sn->dyn[k];
        MtlxValue v = mtlx_eval_input(ctx, d->in);
        if (d->n) memcpy((char *)s + d->at, v.v, (size_t)d->n * sizeof(float));
        else { /* color3, lifted like spec_surface_from_rgb */
            float c[3];
            for (int i = 0; i < 3; ++i) c[i] = clampf(v.v[i], 0.0f, 1.0f);
            sp_s8_from_rgb(c, colour_coef(s, (int)d->at));
            s->use_var[d->at] = 0;
        }
    }
}

/* light_hair_bsdf inputs (materialx/lighttransport/1.0/light_hair_bsdf.mtlx) */
static void hair_params(const MtlxNode *n, LhParams *p) {
    lh_default(p);
    p->eumelanin = in_float(n, "eumelanin", 1.0f);
    p->pheomelanin = in_float(n, "pheomelanin", 0.2f);
    p->medulla = in_float(n, "medulla", 0.0f);
    p->medulla_scatter = in_float(n, "medulla_scatter", 20.0f);
    p->medulla_melanin = in_float(n, "medulla_melanin", 0.2f);
    p->voids = in_float(n, "voids", 0.0f);
    p->g = in_float(n, "scatter_anisotropy", 0.4f);
    p->aspect = in_float(n, "aspect", 1.0f);
    p->facet_shifts = in_float(n, "facet_shifts", 0.0f) != 0.0f;
    p->ior = in_float(n, "ior", 1.55f);
    p->cuticle = in_float(n, "cuticle_angle", 0.5f);
    const MtlxInput *in;
    if ((in = find_input(n, "roughness_R")) && in->has_value) { p->vR = in->value.v[0]; p->sR = in->value.v[1]; }
    if ((in = find_input(n, "roughness_TT")) && in->has_value) { p->vTT = in->value.v[0]; p->sTT = in->value.v[1]; }
    if ((in = find_input(n, "roughness_TRT")) && in->has_value) { p->vTRT = in->value.v[0]; p->sTRT = in->value.v[1]; }
    if ((in = find_input(n, "dye")) && in->has_value && in->value.s) {
        const char *s = in->value.s;
        for (int i = 0; i < 9 && *s; ++i) {
            char *end;
            double v = strtod(s, &end);
            if (end == s) break;
            p->dye[i] = v;
            s = end;
            while (*s == ',' || *s == ' ') ++s;
        }
    }
}

static void build_spec_nodes(SpecShared *sh, const MtlxDoc *doc, const SpectralConfig *sc) {
    sh->nodes = (SpecNode *)calloc((size_t)(doc->nnode > 0 ? doc->nnode : 1), sizeof(SpecNode));
    for (int id = 0; id < doc->nnode; ++id) { /* LightHairBSDF: the node itself or a surface wrapping it */
        const MtlxNode *n = &doc->nodes[id];
        const MtlxNode *h = NULL;
        if (!strcmp(n->category, "light_hair_bsdf")) h = n;
        else if (!strcmp(n->category, "surface")) {
            const MtlxInput *b = find_input(n, "bsdf");
            if (b && b->src_node >= 0 && b->src_node < doc->nnode && !strcmp(doc->nodes[b->src_node].category, "light_hair_bsdf"))
                h = &doc->nodes[b->src_node];
        }
        if (!h) continue;
        hair_params(h, &sh->nodes[id].hair);
        sh->nodes[id].is_hair = 1;
    }
    SpvBudget budget = spv_default_budget();
    if (sc->budget_abs > 0.0f) budget.max_abs = sc->budget_abs;
    if (sc->budget_de > 0.0f) budget.max_de = sc->budget_de;
    static const struct { const char *name; int slot; float def; } colours[4] = {
        {"base_color", SPEC_BASE, 0.8f}, {"transmission_color", SPEC_TRANSMISSION, 1.0f},
        {"subsurface_color", SPEC_SUBSURFACE, 0.8f}, {"coat_color", SPEC_COAT, 1.0f}};
    for (int id = 0; id < doc->nnode; ++id) {
        const MtlxNode *n = &doc->nodes[id];
        int wave_node = !strcmp(n->category, "lightbsdf_wave_surface");
        if (!wave_node && strcmp(n->category, "lightbsdf_spectral_surface")) continue;
        SpecNode *sn = &sh->nodes[id];
        SpecSurface *s = &sn->surf;
        memset(s, 0, sizeof *s);
        if (wave_node) {
            s->wave[0] = in_float(n, "wave_weight", 0.0f);
            s->wave[1] = in_float(n, "height_rms_nm", 27.0f);
            s->wave[2] = in_float(n, "correlation_length_nm", 1000.0f);
            s->wave[3] = in_float(n, "coat_wave_weight", 0.0f);
            s->wave[4] = in_float(n, "coat_height_rms_nm", 20.0f);
            s->wave[5] = in_float(n, "coat_correlation_length_nm", 1000.0f);
            s->wave[6] = in_float(n, "wave_all_orders", 0.0f);
            s->wave[7] = in_float(n, "correlation_length_v_nm", 0.0f);
            s->wave[8] = in_float(n, "coat_correlation_length_v_nm", 0.0f);
            s->wave[9] = in_float(n, "wave_rotation", 0.0f);
            s->wave[10] = in_float(n, "fine_height_rms_nm", 0.0f);
            s->wave[11] = in_float(n, "fine_correlation_length_nm", 0.0f);
        }
        LbsParams *l = &s->lp;
        l->base_weight = in_float(n, "base_weight", 1.0f);
        l->base_metalness = in_float(n, "base_metalness", 0.0f);
        l->specular_weight = in_float(n, "specular_weight", 1.0f);
        l->specular_roughness = in_float(n, "specular_roughness", 0.3f);
        l->specular_ior = in_float(n, "specular_ior", 1.5f);
        in_vec3(n, "specular_ior_sellmeier_b", l->specular_b);
        in_vec3(n, "specular_ior_sellmeier_c", l->specular_c);
        l->transmission_weight = in_float(n, "transmission_weight", 0.0f);
        l->transmission_depth = in_float(n, "transmission_depth", 0.0f);
        l->subsurface_weight = in_float(n, "subsurface_weight", 0.0f);
        lbs_skin_defaults(&l->skin);
        l->skin.weight = in_float(n, "skin_weight", 0.0f);
        l->skin.melanin = in_float(n, "skin_melanin", l->skin.melanin);
        l->skin.eumelanin = in_float(n, "skin_eumelanin_share", l->skin.eumelanin);
        l->skin.epidermis = in_float(n, "skin_epidermis_thickness", l->skin.epidermis);
        l->skin.blood = in_float(n, "skin_blood_fraction", l->skin.blood);
        l->skin.oxygen = in_float(n, "skin_oxygenation", l->skin.oxygen);
        sn->skin_upm = in_float(n, "skin_units_per_mm", 0.001f);
        l->coat_weight = in_float(n, "coat_weight", 0.0f);
        l->coat_roughness = in_float(n, "coat_roughness", 0.0f);
        l->coat_ior = in_float(n, "coat_ior", 1.6f);
        in_vec3(n, "coat_ior_sellmeier_b", l->coat_b);
        in_vec3(n, "coat_ior_sellmeier_c", l->coat_c);
        l->thin_walled = in_float(n, "geometry_thin_walled", 0.0f) != 0.0f;
        l->compensate = bsdf_energy_mode() >= 1;
        s->medium_thin = l->thin_walled;
        l->fluor_yield = in_float(n, "fluorescence_yield", 0.0f);
        if (l->fluor_yield > 0.0f) { /* excitation and emission are cosine-8 (a curve is projected) */
            static const struct { const char *name; float def; int refl; } fl[2] = {
                {"fluorescence_excitation", 0.0f, 1}, {"fluorescence_emission", 1.0f, 0}};
            for (int k = 0; k < 2; ++k) {
                SpVar v;
                SpvReport rep;
                const char *nm;
                in_spectrum(doc, n, fl[k].name, fl[k].def, fl[k].refl, budget, &v, &rep, &nm);
                float *dst = k == 0 ? l->fluor_excitation : l->fluor_emission;
                if (v.kind == SPV_S8) memcpy(dst, v.s8, sizeof v.s8);
                else {
                    float t[400];
                    for (int i = 0; i < 400; ++i) t[i] = spv_eval(&v, SP_LAMBDA_MIN + (float)i + 0.5f, 0.0f, fl[k].refl ? 1.0f : 1e30f);
                    spv_cosine_fit(t, 8, dst);
                }
            }
        }
        for (int k = 0; k < 4; ++k) {
            SpVar v;
            SpvReport rep;
            const char *nm;
            const MtlxInput *ci = find_input(n, colours[k].name);
            if (ci && ci->src_node >= 0 && !strcmp(doc->nodes[ci->src_node].category, "spectrum8_from_color3")) {
                const MtlxInput *rgb = find_input(&doc->nodes[ci->src_node], "in");
                if (rgb) sn->dyn[sn->ndyn++] = (SpecDyn){rgb, (size_t)colours[k].slot, 0};
            }
            if (ci && ci->src_node >= 0 && ci->src_node < doc->nnode && !strcmp(doc->nodes[ci->src_node].category, "image")) {
                const MtlxInput *fi = find_input(&doc->nodes[ci->src_node], "file");
                char path[1100];
                if (fi && fi->has_value && fi->value.s) {
                    if (fi->value.s[0] == '/' || !sc->base_dir) snprintf(path, sizeof path, "%s", fi->value.s);
                    else snprintf(path, sizeof path, "%s/%s", sc->base_dir, fi->value.s);
                    sn->tex[colours[k].slot] = spectex_load(path);
                    if (sn->tex[colours[k].slot]) {
                        sn->has_tex = 1;
                        sn->tex_uv[colours[k].slot] = connected(&doc->nodes[ci->src_node], "texcoord");
                        if (sc->stats) fprintf(stderr, "spectral: %-24s %-18s texture %dx%d cosine-8\n", n->name, colours[k].name,
                                               sn->tex[colours[k].slot]->w, sn->tex[colours[k].slot]->h);
                    }
                }
            }
            in_spectrum(doc, n, colours[k].name, colours[k].def, 1, budget, &v, &rep, &nm);
            spec_surface_set(s, colours[k].slot, &v);
            if (sc->stats)
                fprintf(stderr, "spectral: %-24s %-18s %s", n->name, colours[k].name, v.kind == SPV_S8 ? "cosine-8" : "curve");
            if (sc->stats) {
                if (v.kind == SPV_CURVE) fprintf(stderr, ", %d knots", v.curve.n);
                if (rep.max_abs > 0.0f || rep.max_de > 0.0f) fprintf(stderr, ", abs %.4f dE %.3f", rep.max_abs, rep.max_de);
                fprintf(stderr, "\n");
            }
        }
        lbs_prepare(l);
        spec_find_dyn(n, wave_node, sn);
        sn->emis_lum = in_float(n, "emission_luminance", 0.0f);
        if (sn->emis_lum > 0.0f || sn->dyn_emis) {
            SpVar e;
            SpvReport rep;
            const char *nm;
            in_spectrum(doc, n, "emission_color", 1.0f, 0, budget, &e, &rep, &nm);
            double y = 0.0;
            for (int i = 0; i < 400; ++i) {
                float w = SP_LAMBDA_MIN + (float)i + 0.5f, c[3];
                sn->emis_tab[i] = spv_eval(&e, w, 0.0f, 1e30f);
                sp_cmf(w, c);
                y += (double)c[1] * sn->emis_tab[i];
            }
            float k = y > 0.0 ? (float)(SP_YBAR_INTEGRAL / y) : 0.0f;
            for (int i = 0; i < 400; ++i) sn->emis_tab[i] *= k;
        }
        sn->is_spec = 1;
    }
}

typedef struct {
    const Scene *s; const MtlxDoc *doc; const MaterialBinding *bind;
    TextureCache *tex; const Env *env; const Camera *cam;
    const RenderConfig *cfg; Framebuffer *fb; const SpecShared *sh;
    int tiles_x, tiles_y, ntiles;
    atomic_int next_tile, done_tiles;
    atomic_long collapsed;
} Job;


/* Wavelength-changing term at a fluorescent hit for one light direction: the absorbed incident
 * energy Phi = sum over l_in of yield a(l_in) diffuse*cos(l_in) L(l_in) (5 nm steps), then lane i
 * emits E(nm_i) Phi. `L` returns the incident radiance of the light at three wavelengths. */
typedef void (*LightSpecFn)(const void *ctx, const float nm[3], float out[3]);
static float fluor_phi(const SpecSurface *sf, v3 Ns, v3 wo, v3 wi, LightSpecFn light, const void *lctx) {
    const LbsParams *p = &sf->lp;
    v3 N = v3_normalize(Ns), t, b;
    onb(N, &t, &b);
    LbV lo = lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N)), lw = lb_v(v3_dot(wi, t), v3_dot(wi, b), v3_dot(wi, N));
    double phi = 0.0;
    for (int j = 0; j < 80; j += 3) {
        float nm[3], L[3];
        for (int k = 0; k < 3; ++k) nm[k] = SP_LAMBDA_MIN + 5.0f * (float)(j + k < 80 ? j + k : 79) + 2.5f;
        light(lctx, nm, L);
        for (int k = 0; k < 3; ++k) {
            if (j + k >= 80) break;
            float n3[3] = {nm[k], nm[k], nm[k]};
            LbParams q;
            LbState st;
            spec_lane_params(sf, n3, &q);
            if (!lb_prepare(&q, lo, &st)) continue;
            LbV l = lw;
            if (st.inside) l.z = -l.z;
            phi += 5.0 * (double)(p->fluor_yield * lbs_absorb(p, nm[k]) *
                                  lbs_lobe_cos(p, !sf->use_var[SPEC_SUBSURFACE], &st, l, nm[k], 0)) * L[k];
        }
    }
    return (float)phi;
}
typedef struct { const float *tab; v3 rgb; } RgbLight;
static void rgb_light(const void *c, const float nm[3], float out[3]) {
    const RgbLight *r = (const RgbLight *)c;
    lift(r->tab, r->rgb, nm, out);
}

/* Probability of the wavelength-changing fluorescence branch at a vertex.  The branch is
 * only needed for indirect excitation; direct environment and sun light are handled by the
 * deterministic 5 nm quadrature in fluor_phi.  Depending on the average excitation keeps the
 * branch small for weakly absorbing dyes and at most 1/2 when elastic and fluorescent paths
 * are comparable. */
static float fluor_branch_prob(const LbsParams *p) {
    if (!(p->fluor_yield > 0.0f)) return 0.0f;
    double sum = 0.0;
    for (int j = 0; j < 80; ++j)
        sum += sp_s8_eval(p->fluor_excitation, SP_LAMBDA_MIN + 5.0f * (float)j + 2.5f, 0.0f, 1.0f);
    float a = (float)(sum / 80.0);
    if (!(a > 0.0f)) return 0.0f;
    float y = p->fluor_yield;
    float q = y * a / (y * a + (1.0f - a) + 1e-6f);
    return clampf(q, 0.02f, 0.5f);
}

/* a(l) * diffuse/subsurface lobe * cos at incident wavelength l (fluor_phi minus yield). */
static float fluor_exc_cos(const SpecSurface *sf, v3 Ns, v3 wo, v3 wi, float nm) {
    const LbsParams *p = &sf->lp;
    v3 N = v3_normalize(Ns), t, b;
    onb(N, &t, &b);
    LbV lo = lb_v(v3_dot(wo, t), v3_dot(wo, b), v3_dot(wo, N));
    LbV lw = lb_v(v3_dot(wi, t), v3_dot(wi, b), v3_dot(wi, N));
    float n3[3] = {nm, nm, nm};
    LbParams q;
    LbState st;
    spec_lane_params(sf, n3, &q);
    if (!lb_prepare(&q, lo, &st)) return 0.0f;
    if (st.inside) lw.z = -lw.z;
    return lbs_absorb(p, nm) * lbs_lobe_cos(p, !sf->use_var[SPEC_SUBSURFACE], &st, lw, nm, 0);
}

/* Sample the indirect fluorescence kernel K = yield * E(l_out) * a(l_in) * lobe_cos(l_in, wi).
 * wi is cosine distributed on the view side; l_in is drawn from 5 nm cells weighted by
 * a(l) * lobe_cos(l).  Returns the shared scalar part of the path weight per outgoing lane
 * (before E(l_out)); the caller multiplies by emission density at each lane. */
static int fluor_sample(const SpecSurface *sf, v3 Ns, v3 wo, pcg32 *rng, v3 *wi_out,
                        float *nm_in_out, float *weight_out) {
    const LbsParams *p = &sf->lp;
    v3 N = v3_normalize(Ns);
    if (v3_dot(wo, N) < 0.0f) N = v3_neg(N);
    v3 t, b;
    onb(N, &t, &b);
    v3 wi = v3_normalize(to_world(sample_cosine_hemisphere(pcg32_f(rng), pcg32_f(rng)), t, b, N));
    float pdf_wi = fmaxf(0.0f, v3_dot(wi, N)) / MTLX_PI;
    if (!(pdf_wi > 0.0f)) return 0;
    double w[80], total = 0.0;
    for (int j = 0; j < 80; ++j) {
        float nm = SP_LAMBDA_MIN + 5.0f * (float)j + 2.5f;
        w[j] = 5.0 * (double)fluor_exc_cos(sf, Ns, wo, wi, nm);
        total += w[j];
    }
    if (!(total > 0.0)) return 0;
    double r = (double)pcg32_f(rng) * total, acc = 0.0;
    int j = 79;
    for (int k = 0; k < 80; ++k) {
        acc += w[k];
        if (r < acc) { j = k; break; }
    }
    if (!(w[j] > 0.0)) return 0;
    float l_in = SP_LAMBDA_MIN + 5.0f * (float)j + 5.0f * pcg32_f(rng);
    double pdf_l = w[j] / (5.0 * total); /* per nm */
    float exc = fluor_exc_cos(sf, Ns, wo, wi, l_in);
    if (!(exc > 0.0f) || !(pdf_l > 0.0)) return 0;
    *wi_out = wi;
    *nm_in_out = l_in;
    *weight_out = p->fluor_yield * exc / (float)(pdf_wi * pdf_l);
    return 1;
}

/* ---- skin diffusion (--sss-walk) ----
 * The light the skin returns leaves at a distance from where it entered: the mean exit radius at each
 * wavelength comes from the model (lbs_skin_radius_mm). With --sss-walk, the subsurface share of a
 * skin hit P is gathered at an entry point P' near P: r from the radial profile p_s(r) = exp(-r/s)/s
 * (mean s = the model radius), one lane's s chosen uniformly and the lanes weighted by the balance
 * heuristic p_i(r) / mean_j p_j(r) (one-sample MIS over the lanes; each p_i integrates to 1, so on a
 * flat surface no energy is gained or lost), angle uniform, P' found by a probe along -N on the same
 * material. Both direct NEE (environment and sun) and the elastic BSDF-sampled share relocate the
 * subsurface part to P' (the latter by a one-sample split between rest and skin, with the radial
 * weight and only when the ray leaves the exit point on its exterior side). The rest of the BSDF
 * (specular, coat, base diffuse, fluorescence) and the fluorescence branch stay at P. */
typedef struct { v3 P, Ng, Ns; float w[3]; } SkinEntry;

static int skin_entry(const Job *j, const HitInfo *hi, const SpecNode *sn, const SpecSurface *sf,
                      const float nm[3], int lanes, pcg32 *rng, SkinEntry *e) {
    if (!(sf->lp.skin.weight > 0.0f) || !(sf->lp.subsurface_weight > 0.0f) || !(sn->skin_upm > 0.0f)) return 0;
    float s[3];
    for (int i = 0; i < lanes; ++i) s[i] = sn->skin_upm * lbs_skin_radius_rough_mm(&sf->lp.skin, nm[i], sf->lp.specular_roughness);
    int k = lanes > 1 ? (int)(pcg32_f(rng) * (float)lanes) : 0;
    if (k >= lanes) k = lanes - 1;
    float r = -s[k] * logf(fmaxf(1e-12f, 1.0f - pcg32_f(rng)));
    float phi = 6.2831853f * pcg32_f(rng);
    float pr[3], mean = 0.0f;
    for (int i = 0; i < lanes; ++i) { pr[i] = expf(-r / s[i]) / s[i]; mean += pr[i] / (float)lanes; }
    if (!(mean > 0.0f)) return 0;
    v3 N = v3_normalize(hi->Ng), t, b;
    if (v3_dot(N, hi->Ns) < 0.0f) N = v3_neg(N); /* geometric normal on the shading-normal side */
    onb(N, &t, &b);
    v3 Pd = v3_add(hi->P, v3_add(v3_scale(t, r * cosf(phi)), v3_scale(b, r * sinf(phi))));
    lrt_ray pr_ray;
    v3 o = v3_add(Pd, v3_scale(N, r + 1e-4f));
    pr_ray.org[0] = o.x; pr_ray.org[1] = o.y; pr_ray.org[2] = o.z;
    pr_ray.dir[0] = -N.x; pr_ray.dir[1] = -N.y; pr_ray.dir[2] = -N.z;
    pr_ray.tmin = 0.0f; pr_ray.tmax = 2.0f * r + 2e-4f;
    lrt_hit h;
    if (!pt_intersect(j->s, &pr_ray, &h)) return 0;
    HitInfo hp;
    pt_fill_hit(j->s, j->bind, &pr_ray, &h, &hp);
    if (hp.surface_node != hi->surface_node) return 0;
    e->P = hp.P;
    e->Ng = v3_dot(hp.Ng, N) < 0.0f ? v3_neg(hp.Ng) : hp.Ng;
    e->Ns = v3_dot(hp.Ns, N) < 0.0f ? v3_neg(hp.Ns) : hp.Ns;
    for (int i = 0; i < 3; ++i) e->w[i] = i < lanes ? pr[i] / mean : 0.0f;
    return 1;
}

/* The subsurface share of the BSDF value: f(sf) minus f with the subsurface colour (and skin) zeroed. */
static void skin_split(const SpecSurface *sf, SpecSurface *noss) {
    *noss = *sf;
    noss->lp.skin.weight = 0.0f;
    memset(noss->lp.subsurface_color, 0, sizeof noss->lp.subsurface_color);
    noss->use_var[SPEC_SUBSURFACE] = 0;
    noss->any_var = noss->use_var[0] || noss->use_var[1] || noss->use_var[2] || noss->use_var[3];
}

/* Ray leaving a hair hit. Ribbons: the usual offset. Tubes of radius r: start where the direction leaves the
 * fiber (chord of the circle through the hit point, radial normal Ns), so a fiber scatters once per visit. */
static lrt_ray hair_ray(v3 P, v3 Ns, v3 Ng, v3 T, v3 d, float r, float tmax) {
    if (r <= 0.0f) return pt_make_ray(P, d, Ng, tmax);
    v3 dp = v3_sub(d, v3_scale(T, v3_dot(d, T)));
    v3 n = v3_sub(Ns, v3_scale(T, v3_dot(Ns, T)));
    float nl = sqrtf(v3_dot(n, n)), dd = v3_dot(dp, dp);
    float t = 0.0f;
    if (nl > 1e-6f && dd > 1e-8f) t = fmaxf(0.0f, -2.0f * r * v3_dot(v3_scale(n, 1.0f / nl), dp) / dd);
    return pt_make_ray(v3_add(P, v3_scale(d, t * 1.02f)), d, Ng, tmax);
}

typedef struct { const Job *j; const float *nm; pcg32 *rng; VolumePath *vol; } LightCtx;
static void volume_light(void *c, v3 P, v3 d, const LvVolume *phase, int mis, float out[3]) {
    const LightCtx *k = (const LightCtx *)c;
    const Job *j = k->j;
    v3 wi; float pdf, x[3];
    v3 L = env_sample(j->env, pcg32_f(k->rng), pcg32_f(k->rng), &wi, &pdf);
    if (pdf > 0.0f && luminance(L) > 0.0f) {
        const lrt_ray r = {{P.x, P.y, P.z}, 0.0f, {wi.x, wi.y, wi.z}, 1e30f};
        if (!pt_occluded(j->s, &r)) {
            const float f = lv_phase(phase, v3_dot(d, wi)), w = f * (mis ? pt_mis_power(pdf, f) : 1.0f) / pdf;
            lift(j->sh->env_tab, L, k->nm, x);
            volume_shadow(k->vol, &r, x);
            for (int i = 0; i < 3; i++) out[i] += w * x[i];
        }
    }
    if (j->cfg->sun.enabled) {
        wi = j->cfg->sun.dir;
        const lrt_ray r = {{P.x, P.y, P.z}, 0.0f, {wi.x, wi.y, wi.z}, 1e30f};
        if (!pt_occluded(j->s, &r)) {
            const float f = lv_phase(phase, v3_dot(d, wi));
            lift(j->sh->env_tab, j->cfg->sun.radiance, k->nm, x);
            volume_shadow(k->vol, &r, x);
            for (int i = 0; i < 3; i++) out[i] += f * x[i];
        }
    }
    if (mis && volume_flames(k->vol)) {
        lrt_ray r;
        float e[3], pl;
        if (volume_flame(k->vol, P, &r, e, &pl) && !pt_occluded(j->s, &r)) {
            const float f = lv_phase(phase, d.x * r.dir[0] + d.y * r.dir[1] + d.z * r.dir[2]), w = f * pt_mis_power(pl, f) / pl;
            volume_shadow(k->vol, &r, e);
            for (int i = 0; i < 3; i++) out[i] += w * e[i];
        }
    }
}
/* For excitation light, whose wavelengths the path does not carry: the mean over the path's own
 * wavelengths, exact in a grey volume. */
static float volume_shadow_mean(VolumePath *p, const lrt_ray *r) {
    float T[3] = {1.0f, 1.0f, 1.0f};
    volume_shadow(p, r, T);
    return (T[0] + T[1] + T[2]) * (1.0f / 3.0f);
}

static v3 trace_spec(const Job *j, lrt_ray ray, const float nm[3], const float pdfw[3], pcg32 *rng,
                     MtlxValue *memo, char *memo_done, int *collapsed_out) {
    const RenderConfig *cfg = j->cfg;
    const Scene *s = j->s;
    const SpecShared *sh = j->sh;
    float radiance[3] = {0, 0, 0}, thr[3] = {1, 1, 1};
    float path_nm[3] = {nm[0], nm[1], nm[2]}; /* current transport wavelengths */
    int path_common = 0;                      /* 1 after a fluorescence wavelength change */
    int suppress_env = 0;                     /* fluorescence BSDF direct-env is in NEE */
    int specular_bounce = 1, collapsed = 0, in_medium = 0;
    float prev_pdf = 0.0f, flame_pdf = 0.0f /* volume_step */, med_sigma[3] = {0, 0, 0};

    ShadeContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.doc = j->doc; ctx.tex = j->tex; ctx.memo = memo; ctx.memo_done = memo_done;

    VolumePath vol;
    volume_begin(&vol, cfg, path_nm, rng);
    LightCtx lctx = {j, path_nm, rng, &vol};

    for (int depth = 0; depth < cfg->max_bounces; depth++) {
        lrt_hit hit;
        v3 dir = v3_make(ray.dir[0], ray.dir[1], ray.dir[2]);
        const int any = pt_intersect(s, &ray, &hit);
        if (vol.v && !in_medium) {
            float pdf;
            if (vol.nm[0] != path_nm[0]) { /* fluorescence changed the wavelengths */
                vdb_lanes(vol.v, path_nm, vol.L);
                for (int i = 0; i < 3; i++) vol.nm[i] = path_nm[i];
            }
            const int e = volume_step(&vol, &ray, any ? hit.t : 1e30f, flame_pdf, thr, radiance, &pdf, volume_light, &lctx);
            if (e == LV_END) break;
            if (e == LV_SCATTER) { specular_bounce = 0; prev_pdf = pdf; flame_pdf = volume_flames(&vol) ? pdf : 0.0f; suppress_env = 0; continue; }
        }
        if (!any) {
            if (!suppress_env && !(depth == 0 && cfg->hide_env_bg)) {
                float L[3], w = 1.0f;
                lift(sh->env_tab, env_eval(j->env, dir), path_nm, L);
                if (!specular_bounce) w = pt_mis_power(prev_pdf, env_pdf(j->env, dir));
                for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * L[i] * w;
            }
            break;
        }
        suppress_env = 0;
        flame_pdf = 0.0f;
        if (in_medium)
            for (int i = 0; i < 3; ++i) thr[i] *= expf(-med_sigma[i] * hit.t);

        HitInfo hi;
        pt_fill_hit(s, j->bind, &ray, &hit, &hi);
        v3 wo = v3_neg(dir);

        if (hi.surface_node >= 0 && sh->nodes[hi.surface_node].is_hair) {
            /* LightHairBSDF on ribbon geometry: fiber along dP/du, offset h = 2 v - 1 across the ribbon */
            const LhParams *hp = &sh->nodes[hi.surface_node].hair;
            v3 Tv = v3_normalize(hi.dpdu);
            double T3[3] = {Tv.x, Tv.y, Tv.z}, o3[3] = {wo.x, wo.y, wo.z};
            const float tube_r = cfg->hair_tube_radius;
            double hN[3] = {hi.Ns.x, hi.Ns.y, hi.Ns.z};
            LhGeo G = lh_geometry(hp, T3, o3, tube_r > 0.0f ? lh_offset_from_normal(T3, hN, o3) : 2.0 * hi.uv[1] - 1.0);
            if (!G.ok) break;
            /* a ray leaving the fiber: from a tube, start past the fiber's own chord */
#define HAIR_RAY(dirv, tmax_) hair_ray(hi.P, hi.Ns, hi.Ng, Tv, (dirv), tube_r, (tmax_))
            { /* NEE: environment */
                v3 wi_l; float pdf_l;
                v3 Lrgb = env_sample(j->env, pcg32_f(rng), pcg32_f(rng), &wi_l, &pdf_l);
                if (pdf_l > 0.0f && luminance(Lrgb) > 0.0f) {
                    double i3[3] = {wi_l.x, wi_l.y, wi_l.z};
                    float f[3];
                    float pdf_b = (float)lh_eval(hp, &G, i3, path_nm, 3, f);
                    if (pdf_b > 0.0f && f[0] + f[1] + f[2] > 0.0f) {
                        lrt_ray sr = HAIR_RAY(wi_l, 1e30f);
                        if (!pt_occluded(s, &sr)) {
                            float L[3], w = pt_mis_power(pdf_l, pdf_b);
                            lift(sh->env_tab, Lrgb, path_nm, L);
                            volume_shadow(&vol, &sr, L);
                            for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * f[i] * L[i] * w / pdf_l;
                        }
                    }
                }
            }
            if (cfg->sun.enabled) { /* NEE: sun */
                v3 wi_s = cfg->sun.dir;
                double i3[3] = {wi_s.x, wi_s.y, wi_s.z};
                float f[3];
                lh_eval(hp, &G, i3, path_nm, 3, f);
                if (f[0] + f[1] + f[2] > 0.0f) {
                    lrt_ray sr = HAIR_RAY(wi_s, 1e30f);
                    if (!pt_occluded(s, &sr)) {
                        float L[3];
                        lift(sh->env_tab, cfg->sun.radiance, path_nm, L);
                        volume_shadow(&vol, &sr, L);
                        for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * f[i] * L[i];
                    }
                }
            }
            double wi3[3];
            if (!lh_sample(hp, &G, pcg32_f(rng), pcg32_f(rng), pcg32_f(rng), pcg32_f(rng), wi3)) break;
            float f[3];
            float pdf = (float)lh_eval(hp, &G, wi3, path_nm, 3, f);
            if (!(pdf > 0.0f)) break;
            for (int i = 0; i < 3; ++i) thr[i] *= f[i] / pdf;
            specular_bounce = 0;
            prev_pdf = pdf;
            for (int i = 0; i < 3; ++i) if (!isfinite(thr[i])) goto done;
            if (depth >= 3) {
                float q = clampf(fmaxf(thr[0], fmaxf(thr[1], thr[2])), 0.02f, 0.95f);
                if (pcg32_f(rng) >= q) break;
                q = rr_grid_probability(q);
                for (int i = 0; i < 3; ++i) thr[i] /= q;
            }
            v3 wi = v3_make((float)wi3[0], (float)wi3[1], (float)wi3[2]);
            ray = HAIR_RAY(wi, 1e30f);
#undef HAIR_RAY
            continue;
        }
        ctx.V = wo;
        ctx.uv[0] = hi.uv[0]; ctx.uv[1] = hi.uv[1];
        ctx.P = hi.P;
        ctx.Ns = hi.Ns; ctx.Ng = hi.Ng; ctx.dpdu = hi.dpdu; ctx.dpdv = v3_cross(hi.Ns, hi.dpdu);
        OpenPBRParams params;
        SpecSurface rgb_surf, tex_surf;
        const SpecNode *sn = (hi.surface_node >= 0 && sh->nodes[hi.surface_node].is_spec) ? &sh->nodes[hi.surface_node] : NULL;
        const SpecSurface *sp_ptr;
        float emis_lum = 0.0f;
        if (sn) { /* lightbsdf_spectral_surface: spectra authored in the document */
            memset(&params, 0, sizeof params);
            params.normal = hi.Ns;
            params.transmission_depth = sn->surf.lp.transmission_depth;
            sp_ptr = &sn->surf;
            emis_lum = sn->emis_lum;
            if (sn->ndyn || sn->has_tex || sn->dyn_normal || sn->dyn_emis) mtlx_eval_begin(&ctx);
            if (sn->dyn_normal) {
                MtlxValue nv = mtlx_eval_input(&ctx, sn->dyn_normal);
                v3 wn = v3_make(nv.v[0], nv.v[1], nv.v[2]);
                if (v3_is_finite(wn) && v3_len(wn) > 0.1f) params.normal = v3_normalize(wn);
            }
            if (sn->dyn_emis) emis_lum = mtlx_eval_input(&ctx, sn->dyn_emis).v[0];
            if (sn->ndyn || sn->has_tex || sn->surf.wave[7] > 0.0f || sn->surf.wave[8] > 0.0f) { /* sample the textures and graphs into a per-hit copy */
                tex_surf = sn->surf;
                spec_eval_dyn(&ctx, sn, &tex_surf);
                tex_surf.du[0] = hi.dpdu.x; tex_surf.du[1] = hi.dpdu.y; tex_surf.du[2] = hi.dpdu.z;
                params.transmission_depth = tex_surf.lp.transmission_depth;
                for (int sl = 0; sl < 4; ++sl) {
                    if (!sn->tex[sl]) continue;
                    float uv[2] = {hi.uv[0], hi.uv[1]};
                    if (sn->tex_uv[sl]) {
                        MtlxValue tc = mtlx_eval_input(&ctx, sn->tex_uv[sl]);
                        uv[0] = tc.v[0]; uv[1] = tc.v[1];
                    }
                    spectex_sample(sn->tex[sl], uv[0], uv[1], colour_coef(&tex_surf, sl));
                    tex_surf.use_var[sl] = 0;
                }
                tex_surf.any_var = tex_surf.use_var[0] || tex_surf.use_var[1] || tex_surf.use_var[2] || tex_surf.use_var[3];
                sp_ptr = &tex_surf;
            }
        } else {
            if (mtlx_eval_surface(&ctx, hi.surface_node, &params) != 0 && hi.surface_node >= 0) break;
            spec_surface_from_rgb(&rgb_surf, &params);
            if (cfg->spectral.surface_hook)
                cfg->spectral.surface_hook(cfg->spectral.hook_user, hi.surface_node, &params, &rgb_surf);
            sp_ptr = &rgb_surf;
        }
        const SpecSurface *sf = sp_ptr;

        if (!collapsed && !path_common && lbs_dispersive(&sf->lp)) { /* hero lane only, x3 */
            collapsed = 1;
            thr[0] *= 3.0f; thr[1] = thr[2] = 0.0f;
            /* radiance gathered so far keeps its three lanes: it was complete before the collapse */
        }

        if (sn && emis_lum > 0.0f) {
            for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * emis_lum * tab_at(sn->emis_tab, path_nm[i]);
        } else if (params.emission > 0.0f) {
            float E[3];
            lift(sh->d65_tab, v3_scale(params.emission_color, params.emission), path_nm, E);
            for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * E[i];
        }
        v3 Nsh = params.normal;

        /* skin diffusion: exit point of the subsurface share (direct NEE and elastic BSDF sampling) */
        SkinEntry se = {0};
        SpecSurface noss;
        int skin_d = cfg->sss_walk && sn &&
                     skin_entry(j, &hi, sn, sf, path_nm, collapsed ? 1 : 3, rng, &se);
        if (skin_d) skin_split(sf, &noss);

        /* Indirect fluorescence branch: the elastic BSDF path is then taken with probability
         * p_el, and the MIS weights against light sampling use p_el * pdf_bsdf.  Direct
         * fluorescence is still estimated deterministically by light sampling below. */
        float p_f = fluor_branch_prob(&sf->lp), p_el = 1.0f - p_f;

        /* ---- NEE against the environment ---- */
        {
            v3 wi_l; float pdf_l;
            v3 Lrgb = env_sample(j->env, pcg32_f(rng), pcg32_f(rng), &wi_l, &pdf_l);
            if (pdf_l > 0.0f && luminance(Lrgb) > 0.0f) {
                float f[3];
                float pdf_b = spec_eval(sf, Nsh, wo, wi_l, path_nm, f);
                float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_l));
                if (pdf_b > 0.0f && (f[0] + f[1] + f[2]) > 0.0f) {
                    float L[3], w = pt_mis_power(pdf_l, p_el * pdf_b);
                    lift(sh->env_tab, Lrgb, path_nm, L);
                    float fp[3] = {f[0], f[1], f[2]};
                    if (skin_d) { /* the subsurface share is gathered at the entry point */
                        float f0[3], fe[3], fe0[3];
                        int exit_ok = v3_dot(wi_l, se.Ng) > 0.0f && v3_dot(wi_l, se.Ns) > 0.0f;
                        if (exit_ok) {
                            spec_eval(&noss, Nsh, wo, wi_l, path_nm, f0);
                            spec_eval(sf, se.Ns, wo, wi_l, path_nm, fe);
                            spec_eval(&noss, se.Ns, wo, wi_l, path_nm, fe0);
                            float ndle = fabsf(v3_dot(v3_normalize(se.Ns), wi_l));
                            lrt_ray er = pt_make_ray(se.P, wi_l, se.Ng, 1e30f);
                            if (!pt_occluded(s, &er)) {
                                float Le[3] = {L[0], L[1], L[2]};
                                volume_shadow(&vol, &er, Le);
                                for (int i = 0; i < 3; ++i)
                                    radiance[i] += thr[i] * se.w[i] * fmaxf(0.0f, fe[i] - fe0[i]) * Le[i] * ndle * w / pdf_l;
                            }
                            for (int i = 0; i < 3; ++i) fp[i] = f0[i];
                        }
                    }
                    lrt_ray sr = pt_make_ray(hi.P, wi_l, hi.Ng, 1e30f);
                    if (!pt_occluded(s, &sr)) {
                        volume_shadow(&vol, &sr, L);
                        for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * fp[i] * L[i] * ndl * w / pdf_l;
                    }
                }
            }
        }
        /* ---- fluorescence: wavelength-changing term from the same light samples ---- */
        if (sf->lp.fluor_yield > 0.0f) {
            v3 wi_f; float pdf_f;
            v3 Lf = env_sample(j->env, pcg32_f(rng), pcg32_f(rng), &wi_f, &pdf_f);
            if (pdf_f > 0.0f && luminance(Lf) > 0.0f) {
                lrt_ray sr = pt_make_ray(hi.P, wi_f, hi.Ng, 1e30f);
                if (!pt_occluded(s, &sr)) {
                    RgbLight rl = {sh->env_tab, Lf};
                    float phi = fluor_phi(sf, Nsh, wo, wi_f, rgb_light, &rl) / pdf_f;
                    phi *= volume_shadow_mean(&vol, &sr);
                    for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * lbs_fluor_emission(&sf->lp, path_nm[i]) * phi;
                }
            }
            if (cfg->sun.enabled) {
                lrt_ray sr = pt_make_ray(hi.P, cfg->sun.dir, hi.Ng, 1e30f);
                if (!pt_occluded(s, &sr)) {
                    RgbLight rl = {sh->env_tab, cfg->sun.radiance};
                    float phi = fluor_phi(sf, Nsh, wo, cfg->sun.dir, rgb_light, &rl);
                    phi *= volume_shadow_mean(&vol, &sr);
                    for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * lbs_fluor_emission(&sf->lp, path_nm[i]) * phi;
                }
            }
        }

        /* ---- NEE for the sun ---- */
        if (cfg->sun.enabled) {
            v3 wi_s = cfg->sun.dir;
            float f[3];
            spec_eval(sf, Nsh, wo, wi_s, path_nm, f);
            float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_s));
            float fp[3] = {f[0], f[1], f[2]};
            if (skin_d) { /* the subsurface share is gathered at the entry point */
                float f0[3], fe[3], fe0[3];
                int exit_ok = v3_dot(wi_s, se.Ng) > 0.0f && v3_dot(wi_s, se.Ns) > 0.0f;
                if (exit_ok) {
                    spec_eval(&noss, Nsh, wo, wi_s, path_nm, f0);
                    spec_eval(sf, se.Ns, wo, wi_s, path_nm, fe);
                    spec_eval(&noss, se.Ns, wo, wi_s, path_nm, fe0);
                    float ndle = fabsf(v3_dot(v3_normalize(se.Ns), wi_s));
                    lrt_ray er = pt_make_ray(se.P, wi_s, se.Ng, 1e30f);
                    if (!pt_occluded(s, &er)) {
                        float L[3];
                        lift(sh->env_tab, cfg->sun.radiance, path_nm, L);
                        volume_shadow(&vol, &er, L);
                        for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * se.w[i] * fmaxf(0.0f, fe[i] - fe0[i]) * L[i] * ndle;
                    }
                    for (int i = 0; i < 3; ++i) fp[i] = f0[i];
                }
            }
            if ((fp[0] + fp[1] + fp[2]) > 0.0f && ndl > 0.0f) {
                lrt_ray sr = pt_make_ray(hi.P, wi_s, hi.Ng, 1e30f);
                if (!pt_occluded(s, &sr)) {
                    float L[3];
                    lift(sh->env_tab, cfg->sun.radiance, path_nm, L);
                    volume_shadow(&vol, &sr, L);
                    for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * fp[i] * L[i] * ndl;
                }
            }
        }

        /* ---- NEE for the flames of the volumes, on the viewer's side ---- */
        const int flames = volume_flames(&vol) && !in_medium && !skin_d;
        const float side = v3_dot(wo, hi.Ng);
        if (flames) {
            lrt_ray fr;
            float e[3], pl, f[3] = {0, 0, 0}, pdf_b = 0.0f;
            if (volume_flame(&vol, hi.P, &fr, e, &pl)) {
                const v3 wi_l = v3_make(fr.dir[0], fr.dir[1], fr.dir[2]);
                if (v3_dot(wi_l, hi.Ng) * side > 0.0f) pdf_b = spec_eval(sf, Nsh, wo, wi_l, path_nm, f);
                if (f[0] + f[1] + f[2] > 0.0f) {
                    const lrt_ray sr = pt_make_ray(hi.P, wi_l, hi.Ng, fr.tmax);
                    if (!pt_occluded(s, &sr)) {
                        const float w = fabsf(v3_dot(v3_normalize(Nsh), wi_l)) * pt_mis_power(pl, p_el * pdf_b) / pl;
                        volume_shadow(&vol, &sr, e);
                        for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * f[i] * e[i] * w;
                    }
                }
            }
        }

        /* ---- BSDF sampling and indirect fluorescence ---- */
        if (p_f > 0.0f && pcg32_f(rng) < p_f) {
            v3 wi_f;
            float nm_in = 0.0f, wf = 0.0f;
            if (!fluor_sample(sf, Nsh, wo, rng, &wi_f, &nm_in, &wf)) break;
            for (int i = 0; i < 3; ++i)
                thr[i] *= wf * lbs_fluor_emission(&sf->lp, path_nm[i]) / p_f;
            path_nm[0] = path_nm[1] = path_nm[2] = nm_in;
            path_common = 1;
            suppress_env = 1; /* direct env fluorescence was already added by NEE */
            specular_bounce = 0;
            prev_pdf = 0.0f;
            for (int i = 0; i < 3; ++i) if (!isfinite(thr[i])) goto done;
            if (depth >= 3) {
                float q = clampf(fmaxf(thr[0], fmaxf(thr[1], thr[2])), 0.02f, 0.95f);
                if (pcg32_f(rng) >= q) break;
                q = rr_grid_probability(q);
                for (int i = 0; i < 3; ++i) thr[i] /= q;
            }
            ray = pt_make_ray(hi.P, wi_f, hi.Ng, 1e30f);
            continue;
        }

        SpecSample bs;
        if (!spec_sample(sf, Nsh, wo, rng, path_nm, &bs) || !(bs.pdf > 0.0f)) break;
        v3 ray_P = hi.P, ray_Ng = hi.Ng;
        if (skin_d && !bs.delta && !bs.transmitted) {
            /* Split the elastic sample into the skin subsurface share at its exit point and
             * the rest at the hit point, choosing a component in proportion to the sampled
             * directional value (unbiased one-sample model over the two components). The
             * radial MIS weight se.w carries each lane's exit profile; the relocated share is
             * only used when wi leaves the exit point on its exterior side. */
            float cosP = fabsf(v3_dot(v3_normalize(Nsh), bs.wi));
            float cosE = 0.0f;
            float f0[3], fe[3], fe0[3], rest_c[3], skin_c[3], fsf[3];
            spec_eval(&noss, Nsh, wo, bs.wi, path_nm, f0);
            spec_eval(sf, Nsh, wo, bs.wi, path_nm, fsf);
            int exit_ok = v3_dot(bs.wi, se.Ng) > 0.0f && v3_dot(bs.wi, se.Ns) > 0.0f;
            if (exit_ok) {
                cosE = fabsf(v3_dot(v3_normalize(se.Ns), bs.wi));
                spec_eval(sf, se.Ns, wo, bs.wi, path_nm, fe);
                spec_eval(&noss, se.Ns, wo, bs.wi, path_nm, fe0);
            }
            double sum_r = 0.0, sum_s = 0.0;
            for (int i = 0; i < 3; ++i) {
                if (exit_ok) {
                    rest_c[i] = fmaxf(0.0f, fabsf(f0[i]) * cosP);
                    skin_c[i] = fmaxf(0.0f, se.w[i] * (fe[i] - fe0[i]) * cosE);
                } else { /* horizon: keep the unrelocated elastic value at the hit */
                    rest_c[i] = fmaxf(0.0f, fabsf(fsf[i]) * cosP);
                    skin_c[i] = 0.0f;
                }
                sum_r += rest_c[i];
                sum_s += skin_c[i];
            }
            double total = sum_r + sum_s;
            if (!(total > 0.0)) break;
            float qs = clampf((float)(sum_s / total), 0.0f, 1.0f);
            int use_skin = qs >= 1.0f || (qs > 0.0f && pcg32_f(rng) < qs);
            float qsel = use_skin ? qs : (float)(sum_r / total);
            if (!(qsel > 0.0f)) break;
            const float *cc = use_skin ? skin_c : rest_c;
            for (int i = 0; i < 3; ++i) bs.weight[i] = cc[i] / (bs.pdf * qsel * p_el);
            if (use_skin) { ray_P = se.P; ray_Ng = se.Ng; }
        } else {
            for (int i = 0; i < 3; ++i) bs.weight[i] /= p_el;
        }
        for (int i = 0; i < 3; ++i) thr[i] *= bs.weight[i];
        specular_bounce = bs.delta;
        prev_pdf = p_el * bs.pdf;
        flame_pdf = flames && !bs.delta && v3_dot(bs.wi, hi.Ng) * side > 0.0f ? prev_pdf : 0.0f;
        for (int i = 0; i < 3; ++i) if (!isfinite(thr[i])) goto done;

        if (depth >= 3) { /* Russian roulette on the brightest lane */
            float q = clampf(fmaxf(thr[0], fmaxf(thr[1], thr[2])), 0.02f, 0.95f);
            if (pcg32_f(rng) >= q) break;
            q = rr_grid_probability(q);
            for (int i = 0; i < 3; ++i) thr[i] /= q;
        }

        if (bs.crossed) {
            if (!in_medium) {
                in_medium = 1;
                float depth_t = params.transmission_depth;
                for (int i = 0; i < 3; ++i) {
                    float T = collapsed || lbs_dispersive(&sf->lp) ? spec_colour(sf, SPEC_TRANSMISSION, path_nm[0])
                                                                    : spec_colour(sf, SPEC_TRANSMISSION, path_nm[i]);
                    med_sigma[i] = depth_t > 0.0f ? -logf(clampf(T, 1e-3f, 1.0f)) / depth_t : 0.0f;
                    /* reduced extinction: scattering (grey, from the RGB parameter) redistributes light */
                    float ss = (params.transmission_scatter.x + params.transmission_scatter.y +
                                params.transmission_scatter.z) * (1.0f / 3.0f) / (depth_t > 0.0f ? depth_t : 1.0f);
                    med_sigma[i] = fmaxf(med_sigma[i] - fminf(ss, med_sigma[i]), 0.0f);
                }
                if (sf->medium_thin) in_medium = 0;
            } else in_medium = 0;
        }
        ray = pt_make_ray(ray_P, bs.wi, ray_Ng, 1e30f);
    }
done:
    *collapsed_out = collapsed;
    return sample_rgb(nm, pdfw, radiance);
}

static void *worker(void *arg) {
    Job *j = (Job *)arg;
    int W = j->cfg->width, H = j->cfg->height, nnode = j->doc->nnode;
    MtlxValue *memo = (MtlxValue *)malloc(sizeof(MtlxValue) * (size_t)(nnode > 0 ? nnode : 1));
    char *memo_done = (char *)malloc((size_t)(nnode > 0 ? nnode : 1));
    for (;;) {
        int tile = atomic_fetch_add(&j->next_tile, 1);
        if (tile >= j->ntiles) break;
        int tx = (tile % j->tiles_x) * TILE, ty = (tile / j->tiles_x) * TILE;
        int x1 = tx + TILE < W ? tx + TILE : W, y1 = ty + TILE < H ? ty + TILE : H;
        for (int y = ty; y < y1; y++) {
            for (int x = tx; x < x1; x++) {
                pcg32 rng;
                pcg32_seed(&rng, ((uint64_t)j->cfg->seed << 32) ^ ((uint64_t)y * W + x), 0x9e3779b9u);
                v3 sum = v3_splat(0.0f);
                long nc = 0;
                for (int sp = 0; sp < j->cfg->spp; sp++) {
                    float px = (x + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / W;
                    float py = (y + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / H;
                    lrt_ray r = camera_ray(j->cam, px, py);
                    float nm[3], pdfw[3];
                    wl_hero(&j->sh->wl, ((float)sp + pcg32_f(&rng)) / (float)j->cfg->spp, nm, pdfw);
                    int col = 0;
                    v3 L = trace_spec(j, r, nm, pdfw, &rng, memo, memo_done, &col);
                    nc += col;
                    if (v3_is_finite(L)) sum = v3_add(sum, L);
                }
                int i = y * W + x;
                j->fb->accum[i] = sum;
                j->fb->nsamp[i] = j->cfg->spp;
                if (nc) atomic_fetch_add(&j->collapsed, nc);
            }
        }
        int d = atomic_fetch_add(&j->done_tiles, 1) + 1;
        if ((d % 16) == 0 || d == j->ntiles) fprintf(stderr, "\rrendering (spectral): %d/%d tiles", d, j->ntiles);
    }
    free(memo); free(memo_done);
    return NULL;
}

void render_spectral(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                     TextureCache *tex, const Env *env, const Camera *cam,
                     RenderConfig *cfg, Framebuffer *fb) {
    SpecShared *sh = (SpecShared *)calloc(1, sizeof *sh);
    int id = cfg->spectral.light;
    build_table(sh->env_tab, id, cfg->spectral.kelvin);
    build_table(sh->d65_tab, SC_D65, 0.0f);
    wl_build(&sh->wl, sh->env_tab, cfg->spectral.mode >= 2);
    build_spec_nodes(sh, doc, &cfg->spectral);
    Job j;
    memset(&j, 0, sizeof j);
    j.s = scene; j.doc = doc; j.bind = bind; j.tex = tex; j.env = env; j.cam = cam;
    j.cfg = cfg; j.fb = fb; j.sh = sh;
    j.tiles_x = (cfg->width + TILE - 1) / TILE;
    j.tiles_y = (cfg->height + TILE - 1) / TILE;
    j.ntiles = j.tiles_x * j.tiles_y;
    atomic_init(&j.next_tile, 0); atomic_init(&j.done_tiles, 0); atomic_init(&j.collapsed, 0);
    int nt = cfg->nthreads > 0 ? cfg->nthreads : 1;
    pthread_t *threads = (pthread_t *)malloc(sizeof(pthread_t) * nt);
    for (int t = 0; t < nt; t++) pthread_create(&threads[t], NULL, worker, &j);
    for (int t = 0; t < nt; t++) pthread_join(threads[t], NULL);
    free(threads);
    fprintf(stderr, "\n");
    cfg->spectral.collapsed_paths = atomic_load(&j.collapsed);
    for (int i = 0; i < doc->nnode; ++i) for (int k = 0; k < 4; ++k) spectex_free(sh->nodes[i].tex[k]);
    free(sh->nodes);
    free(sh);
}
