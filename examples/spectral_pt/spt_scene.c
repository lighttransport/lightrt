/* spt_scene.c - OBJ/MTL (tinyobjloader + tobj_spectral) and spectral EXR
 * (tinyexr) loading for spectral_pt. */
#include "spt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"
#include "spt_graph_build.h"
#include "tiny_obj_c.h"
#include "tobj_spectral.h"

static float bin_nm(int b) { return SPT_LAMBDA0 + SPT_DLAMBDA * (float)b; }

/* Linear interpolation of (wl[i], v[i*stride]) at nm; 0 outside. */
static float interp(const float *wl, const float *v, size_t stride, int n,
                    float nm) {
    if (n <= 0 || nm < wl[0] || nm > wl[n - 1]) return 0.0f;
    int lo = 0, hi = n - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (wl[mid] <= nm) lo = mid; else hi = mid;
    }
    if (hi == lo) return v[(size_t)lo * stride];
    float t = (nm - wl[lo]) / (wl[hi] - wl[lo]);
    return v[(size_t)lo * stride] * (1.0f - t) + v[(size_t)hi * stride] * t;
}

float spt_tex_eval(const SptTexture *t, float u, float v, float nm) {
    if (!t->data) return 0.0f;
    int x = 0, y = 0;
    if (t->w > 1 || t->h > 1) {
        u -= floorf(u);
        v -= floorf(v);
        x = (int)(u * (float)t->w);
        y = (int)((1.0f - v) * (float)t->h); /* image row 0 is the top */
        if (x >= t->w) x = t->w - 1;
        if (y >= t->h) y = t->h - 1;
    }
    const float *s = t->data + ((size_t)y * (size_t)t->w + (size_t)x) * SPT_NB;
    float f = (nm - SPT_LAMBDA0) / SPT_DLAMBDA;
    if (f < 0.0f || f > (float)(SPT_NB - 1)) return 0.0f;
    int i = (int)f;
    if (i >= SPT_NB - 1) return s[SPT_NB - 1];
    float a = f - (float)i;
    return s[i] * (1.0f - a) + s[i + 1] * a;
}

static int tex_const(SptTexture *t, const tobj_spectrum *s, double scale) {
    t->w = t->h = 1;
    t->data = (float *)malloc(SPT_NB * sizeof(float));
    if (!t->data) return 0;
    for (int b = 0; b < SPT_NB; b++)
        t->data[b] = (float)(scale * tobj_spectrum_eval(s, bin_nm(b)));
    return 1;
}

static int tex_flat(SptTexture *t, const float rgb[3]) {
    /* Classic-key fallback: a flat spectrum at the mean of the RGB values. */
    t->w = t->h = 1;
    t->data = (float *)malloc(SPT_NB * sizeof(float));
    if (!t->data) return 0;
    float m = (rgb[0] + rgb[1] + rgb[2]) / 3.0f;
    for (int b = 0; b < SPT_NB; b++) t->data[b] = m;
    return 1;
}

static int tex_exr(SptTexture *t, const char *dir, const char *file, double scale,
                   char *err, size_t errlen) {
    char path[4096];
    if (file[0] == '/') snprintf(path, sizeof path, "%s", file);
    else snprintf(path, sizeof path, "%s%s", dir, file);
    exr_spectral_image img;
    memset(&img, 0, sizeof img);
    exr_result r = exr_spectral_load_from_file(path, NULL, &img);
    if (r != EXR_SUCCESS) {
        snprintf(err, errlen, "%s: not a readable spectral EXR (code %d)", path,
                 (int)r);
        return 0;
    }
    size_t npix = (size_t)img.width * (size_t)img.height;
    t->w = img.width;
    t->h = img.height;
    t->data = (float *)malloc(npix * SPT_NB * sizeof(float));
    if (!t->data) {
        exr_spectral_image_free(&img);
        return 0;
    }
    /* stokes[0] is [wavelength][pixel]: stride npix along wavelength */
    for (size_t p = 0; p < npix; p++)
        for (int b = 0; b < SPT_NB; b++)
            t->data[p * SPT_NB + (size_t)b] =
                (float)scale * interp(img.wavelengths, img.stokes[0] + p, npix,
                                      img.num_wavelengths, bin_nm(b));
    exr_spectral_image_free(&img);
    return 1;
}

static float tex_mean(const SptTexture *t) {
    if (!t->data) return 0.0f;
    double acc = 0.0;
    size_t n = (size_t)t->w * (size_t)t->h * SPT_NB;
    for (size_t i = 0; i < n; i++) acc += t->data[i];
    return (float)(acc / (double)n);
}

/* Thick glass needs closed meshes wound outwards. */
static void check_glass(const SptScene *s) {
    for (size_t k = 0; k < s->nmats; k++) {
        const SptMaterial *m = &s->mats[k];
        if ((m->g_flags & (SPT_GF_GLASS | SPT_GF_THIN)) != SPT_GF_GLASS) continue;
        double vol = 0.0, sum[3] = {0, 0, 0}, area = 0.0;
        const float *o = NULL;
        for (size_t t = 0; t < s->ntris; t++) {
            if (s->mat[t] != k) continue;
            const float *p = s->verts + 9 * t;
            if (!o) o = p;
            double a[3], b[3], q[3], n[3];
            for (int c = 0; c < 3; c++) { a[c] = p[3 + c] - p[c]; b[c] = p[6 + c] - p[c]; q[c] = p[c] - o[c]; }
            for (int c = 0; c < 3; c++) n[c] = a[(c + 1) % 3] * b[(c + 2) % 3] - a[(c + 2) % 3] * b[(c + 1) % 3];
            for (int c = 0; c < 3; c++) { sum[c] += n[c]; vol += n[c] * q[c]; }
            area += sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        }
        if (sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]) > 1e-3 * area)
            fprintf(stderr, "warning: material %s: thick glass on an open mesh; close it or use thin walls\n", m->name);
        else if (vol < 0.0)
            fprintf(stderr, "warning: material %s: glass mesh is wound inside out\n", m->name);
    }
}

int spt_scene_finish(SptScene *out, char *err, size_t errlen) {
    const size_t ntris = out->ntris;
    /* emission from a graph: about 4 million evaluations at most */
    size_t nemit = 0;
    for (size_t i = 0; i < ntris; i++) nemit += (out->mats[out->mat[i]].g_flags & SPT_GF_EMIT) != 0;
    float *estr = nemit ? (float *)calloc(ntris, sizeof(float)) : NULL;
    if (estr) {
        const int n = nemit > 1000000 ? 4 : nemit > 15625 ? (int)(4000000 / nemit) : 256;
#pragma omp parallel for schedule(dynamic, 256)
        for (long i = 0; i < (long)ntris; i++)
            if (out->mats[out->mat[i]].g_flags & SPT_GF_EMIT) estr[i] = spt_emit_mean(out, (size_t)i, n);
    }
#define LIT(i) (out->mats[out->mat[i]].emissive || (estr && estr[i] > 0.0f))
    check_glass(out);
    /* emitters, sampled by area * mean radiance */
    out->tri_light_index = (float *)malloc(ntris * sizeof(float));
    size_t nl = 0;
    for (size_t i = 0; i < ntris; i++) nl += LIT(i);
    out->nlights = nl;
    out->light_tris = (uint32_t *)malloc((nl ? nl : 1) * sizeof(uint32_t));
    out->light_cdf = (float *)malloc((nl ? nl : 1) * sizeof(float));
    out->light_pmf = (float *)malloc((nl ? nl : 1) * sizeof(float));
    double total = 0.0;
    size_t l = 0;
    for (size_t i = 0; i < ntris; i++) {
        out->tri_light_index[i] = -1.0f;
        const SptMaterial *m = &out->mats[out->mat[i]];
        if (!LIT(i)) continue;
        const float *p = out->verts + i * 9;
        float e1[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]};
        float e2[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
        float cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2],
              cz = e1[0] * e2[1] - e1[1] * e2[0];
        double w = 0.5 * sqrt((double)(cx * cx + cy * cy + cz * cz)) * tex_mean(&m->ke);
        if (!m->emissive) w *= estr[i];
        out->light_tris[l] = (uint32_t)i;
        out->light_pmf[l] = (float)w;
        out->tri_light_index[i] = (float)l;
        total += w;
        l++;
    }
#undef LIT
    free(estr);
    double acc = 0.0;
    for (size_t i = 0; i < nl; i++) {
        out->light_pmf[i] = (float)(out->light_pmf[i] / total);
        acc += out->light_pmf[i];
        out->light_cdf[i] = (float)acc;
    }
    if (nl) out->light_cdf[nl - 1] = 1.0f;

    lrt_tri_build_options opt;
    memset(&opt, 0, sizeof opt);
    opt.quality = LRT_TRI_BUILD_DEFAULT;
    opt.layout = LRT_TRI_LAYOUT_BVH4; /* serializable: CUDA / Vulkan upload */
    lrt_result r = LRT_RESULT_OK;
    out->bvh = lrt_tri_scene_build(out->verts, ntris, &opt, &r);
    if (!out->bvh) {
        snprintf(err, errlen, "BVH build failed (%d)", (int)r);
        spt_scene_free(out);
        return 0;
    }
    return 1;
}

/* lb_* keys: an opaque spectral LightBSDF whose base colour is the material's
 * Kd spectrum. Lengths in nm. map_lb_* names an image whose first channel is
 * multiplied by the lb_* value if that is given; map_lb_normal is a normal map.
 * Returns 0 with a message on a bad key or value. */
/* Alternating n,d pairs in exterior-to-substrate order. A zero
 * thickness does not contribute a boundary or take a shader slot. */
static int parse_layers(const char *s, float *v) {
    int n = 0;
    if (!s || !*s) return 0;
    while (*s) {
        char *end;
        float index = strtof(s,&end);
        if (s == end || !(index >= 1 && index <= 3) || !strspn(end," \t")) return 0;
        s = end;
        float d = strtof(s,&end);
        if (s == end || !(d >= 0 && d <= 100000) || (*end && !strspn(end," \t\r"))) return 0;
        if (d > 0) {
            if (n == 4) return 0;
            v[2*n] = index;
            v[2*n+1] = d;
            ++n;
        }
        s = end + strspn(end," \t\r");
    }
    return 1;
}

static int lb_parse(const tobj_material *m, const char *dir, SptMaterial *d, SptGraph *g, char *err, size_t errlen) {
    static const struct { const char *key; int at, n; float lo, hi; } K[] = {
        {"lb_metalness", SPT_LB_METAL, 1, 0, 1}, {"lb_roughness", SPT_LB_ROUGH, 1, 0, 1},
        {"lb_specular", SPT_LB_SPEC, 1, 0, 1}, {"lb_ior", SPT_LB_IOR, 1, 1, 3},
        {"lb_ior_sellmeier", SPT_LB_B, 6, 0, 1e4f},
        {"lb_coat", SPT_LB_COAT, 1, 0, 1}, {"lb_coat_roughness", SPT_LB_COAT_ROUGH, 1, 0, 1},
        {"lb_coat_ior", SPT_LB_COAT_IOR, 1, 1, 3}, {"lb_coat_ior_sellmeier", SPT_LB_COAT_B, 6, 0, 1e4f},
        {"lb_wave", SPT_LB_WAVE, 1, 0, 1}, {"lb_wave_height", SPT_LB_WAVE + 1, 1, 0, 1e6f},
        {"lb_wave_length", SPT_LB_WAVE + 2, 1, 1e-3f, 1e6f},
        {"lb_coat_wave", SPT_LB_WAVE + 3, 1, 0, 1}, {"lb_coat_wave_height", SPT_LB_WAVE + 4, 1, 0, 1e6f},
        {"lb_coat_wave_length", SPT_LB_WAVE + 5, 1, 1e-3f, 1e6f},
        {"lb_wave_all_orders", SPT_LB_WAVE + 6, 1, 0, 1},
        {"lb_wave_length_v", SPT_LB_WAVE + 7, 1, 0, 1e6f}, {"lb_coat_wave_length_v", SPT_LB_WAVE + 8, 1, 0, 1e6f},
        {"lb_wave_rotation", SPT_LB_BRUSH, 1, -1, 1},
        {"lb_wave_fine_height", SPT_LB_FINE, 1, 0, 1e6f}, {"lb_wave_fine_length", SPT_LB_FINE + 1, 1, 0, 1e6f},
        {"lb_transmission", SPT_GR_TRANS, 1, 0, 1}, {"lb_transmission_depth", SPT_GR_TDEPTH, 1, 0, 1e30f},
        {"lb_thin_film_weight", SPT_LB_FILM, 1, 0, 1}, {"lb_thin_film_ior", SPT_LB_FILM + 1, 1, 1, 3},
        {"lb_thin_film_thickness", SPT_LB_FILM + 2, 1, 0, 1e5f}}; /* nm */
    enum { NK = sizeof K / sizeof K[0] };
    float v[SPT_GR_N] = {0};
    const char *tcol = NULL, *nk = NULL, *absorb = NULL, *scatter = NULL;
    int thin = 0;
    unsigned given = 0u;
    int maps = 0;
    v[SPT_LB_ROUGH] = 0.3f; v[SPT_LB_SPEC] = 1.0f; v[SPT_LB_IOR] = 1.5f; v[SPT_LB_COAT_IOR] = 1.6f;
    v[SPT_LB_WAVE + 1] = 27.0f; v[SPT_LB_WAVE + 2] = 1000.0f; /* lightbsdf_wave_surface's defaults */
    v[SPT_LB_WAVE + 4] = 20.0f; v[SPT_LB_WAVE + 5] = 1000.0f;
    v[SPT_LB_FILM] = 1.0f; v[SPT_LB_FILM + 1] = 1.4f;
    for (size_t i = 0; i < m->num_unknown_params; i++) {
        const char *key = m->unknown_params[i].key, *p = m->unknown_params[i].value;
        if (key && !strncmp(key, "map_lb_", 7)) { maps = d->has_lb = 1; continue; }
        if (!key || strncmp(key, "lb_", 3) != 0) continue;
        if (!strcmp(key, "lb_film_stack") || !strcmp(key, "lb_coat_film_stack")) {
            int slot = !strcmp(key, "lb_film_stack") ? SPT_GR_STACK : SPT_GR_COAT_STACK;
            if (!parse_layers(p,v+slot)) {
                snprintf(err,errlen,"material %s: invalid %s, expected up to four IOR/nm pairs",d->name,key);
                return 0;
            }
            d->has_lb = 1;
            continue;
        }
        if (!strcmp(key, "lb_metal_nk") && p) { nk = p; d->has_lb = 1; continue; }
        if (!strcmp(key, "lb_absorption_coefficient") && p) { absorb = p; d->has_lb = 1; continue; }
        if (!strcmp(key, "lb_scattering_coefficient") && p) { scatter = p; d->has_lb = 1; continue; }
        if (!strcmp(key, "lb_transmission_color") && p) { tcol = p; d->has_lb = 1; continue; }
        if (!strcmp(key, "lb_thin_walled") && p) { thin = atoi(p) != 0; d->has_lb = 1; continue; }
        if (!strcmp(key, "lb_priority") && p) {
            const int v = atoi(p);
            d->priority = v < 0 ? 0 : v > 255 ? 255 : v;
            d->has_lb = 1;
            continue;
        }
        int k = 0;
        while (k < NK && strcmp(key, K[k].key) != 0) k++;
        int ok = k < NK && p;
        for (int j = 0; ok && j < K[k].n; j++) {
            char *end;
            float x = strtof(p, &end);
            ok = end != p && x >= K[k].lo && x <= K[k].hi;
            v[K[k].at + j] = x;
            p = end;
        }
        if (k < NK) given |= 1u << k;
        if (ok) ok = p[strspn(p, " \t\r")] == '\0';
        if (!ok) {
            snprintf(err, errlen, "material %s: %s %s", d->name, k < NK ? "bad value for" : "unknown key", key);
            return 0;
        }
        d->has_lb = 1;
    }
    if ((v[SPT_LB_WAVE] > 0.0f && (v[SPT_LB_METAL] != 1.0f || v[SPT_LB_COAT] > 0.0f)) ||
        (v[SPT_LB_WAVE + 3] > 0.0f && (v[SPT_LB_METAL] != 0.0f || !(v[SPT_LB_COAT] > 0.0f))))
        fprintf(stderr, "warning: material %s: lb_wave needs lb_metalness 1 and no coat, lb_coat_wave "
                "lb_metalness 0 and a coat; ignored\n", d->name);
    if (v[SPT_GR_STACK+1] > 0) {
        if (v[SPT_LB_FILM+2] > 0) {
            snprintf(err,errlen,"material %s: conflicting base film inputs",d->name);
            return 0;
        }
        v[SPT_LB_FILM+1] = v[SPT_GR_STACK];
        v[SPT_LB_FILM+2] = v[SPT_GR_STACK+1];
        if (!v[SPT_GR_STACK+3]) v[SPT_GR_STACK] = v[SPT_GR_STACK+1] = 0; /* exact single layer */
    }
    int layers = v[SPT_GR_STACK+1] > 0 || v[SPT_GR_COAT_STACK+1] > 0;
    if (layers && (v[SPT_LB_WAVE] > 0 || v[SPT_LB_WAVE+3] > 0)) {
        snprintf(err,errlen,"material %s: film stacks cannot be combined with diffraction",d->name);
        return 0;
    }
    memcpy(d->lb, v, sizeof d->lb);
    int glass = v[SPT_GR_TRANS] > 0.0f;
    if ((v[SPT_LB_WAVE] > 0.0f || v[SPT_LB_WAVE + 3] > 0.0f) && v[SPT_LB_FILM] > 0.0f && v[SPT_LB_FILM + 2] > 0.0f)
        fprintf(stderr, "warning: material %s: no thin film with diffraction; ignored\n", d->name);
    if ((absorb || scatter) && (!glass || thin || tcol || v[SPT_GR_TDEPTH] > 0)) {
        snprintf(err,errlen,"material %s: direct coefficients require thick glass without tint or depth",d->name);
        return 0;
    }
    if (!maps && !glass && !nk && !layers) return 1;
    spt_graph_begin(g, NULL);
    memcpy(d->rec0, v, sizeof d->rec0);
    if (layers) spt_graph_stack(g, v);
    if (nk) {
        if (v[SPT_LB_WAVE] > 0 || v[SPT_LB_WAVE+3] > 0) {
            snprintf(err, errlen, "material %s: lb_metal_nk cannot be combined with diffraction", d->name);
            return 0;
        }
        if (!spt_graph_metal_nk(g, dir, nk, err, errlen)) return 0;
    }
    d->rec0[SPT_GR_BASEW] = 1.0f;
    for (int c = 0; c < 3; c++) d->rec0[SPT_GR_COATC + c] = 1.0f;
    for (size_t i = 0; i < m->num_unknown_params; i++) {
        const char *key = m->unknown_params[i].key;
        char file[1024], why[400] = "unknown key";
        if (!key || strncmp(key, "map_lb_", 7)) continue;
        snprintf(file, sizeof file, "%s", m->unknown_params[i].value ? m->unknown_params[i].value : "");
        for (size_t n = strlen(file); n && strchr(" \t\r", file[n - 1]); n--) file[n - 1] = '\0';
        int k = 0, ok = 0;
        while (k < NK && (strcmp(key + 4, K[k].key) || K[k].n != 1)) k++;
        if ((nk || layers) && k < NK && (K[k].at == SPT_LB_WAVE || K[k].at == SPT_LB_WAVE+3)) {
            snprintf(err, errlen, "material %s: lb_metal_nk cannot be combined with diffraction", d->name);
            return 0;
        }
        if ((absorb || scatter) && k < NK && K[k].at == SPT_GR_TDEPTH) {
            snprintf(err,errlen,"material %s: cannot map depth with direct coefficients",d->name);
            return 0;
        }
        if (v[SPT_GR_STACK+1] && k < NK && (K[k].at == SPT_LB_FILM+1 || K[k].at == SPT_LB_FILM+2)) {
            snprintf(err,errlen,"material %s: use only weight maps for a film stack",d->name);
            return 0;
        }
        if (!strcmp(key, "map_lb_normal")) ok = spt_graph_map_normal(g, file, why, sizeof why);
        else if (k < NK)
            ok = spt_graph_map(g, file, K[k].at, given >> k & 1u ? v[K[k].at] : 1.0f, K[k].lo, K[k].hi, why, sizeof why);
        if (!ok) { snprintf(err, errlen, "material %s: %s: %.300s", d->name, key, why); return 0; }
        glass |= k < NK && K[k].at == SPT_GR_TRANS;
    }
    if (glass) {
        char why[400] = "";
        if (v[SPT_LB_WAVE] > 0.0f || v[SPT_LB_WAVE + 3] > 0.0f) {
            snprintf(err, errlen, "material %s: diffraction cannot be combined with transmission", d->name);
            return 0;
        }
        if (absorb || scatter) {
            if (!spt_graph_coefficients(g,d,absorb,scatter,why,sizeof why)) {
                snprintf(err,errlen,"material %s: invalid volume coefficient: %.300s",d->name,why);
                return 0;
            }
        } else if (!spt_graph_glass(g, tcol ? tcol : "1", thin, why, sizeof why)) {
            snprintf(err, errlen, "material %s: lb_transmission_color: %.300s", d->name, why);
            return 0;
        }
    }
    if (!spt_graph_finish(g, d, err, errlen)) return 0;
    d->g_flags |= SPT_GF_KD;
    return 1;
}

/* A scene for volumes alone: one black triangle without area, which no ray hits, at p. */
int spt_scene_empty(const float p[3], SptScene *out, char *err, size_t errlen) {
    memset(out, 0, sizeof *out);
    out->ntris = out->nmats = 1;
    out->verts = (float *)calloc(9, sizeof(float));
    out->uvs = (float *)calloc(6, sizeof(float));
    out->nrm = (float *)calloc(9, sizeof(float));
    out->mat = (uint32_t *)calloc(1, sizeof(uint32_t));
    out->mats = (SptMaterial *)calloc(1, sizeof(SptMaterial));
    if (!out->verts || !out->uvs || !out->nrm || !out->mat || !out->mats ||
        !(out->mats[0].kd.data = (float *)calloc(SPT_NB, sizeof(float)))) {
        snprintf(err, errlen, "out of memory");
        spt_scene_free(out);
        return 0;
    }
    strcpy(out->mats[0].name, "none");
    out->mats[0].kd.w = out->mats[0].kd.h = 1;
    for (int i = 0; i < 9; i++) out->verts[i] = p[i % 3];
    return spt_scene_finish(out, err, errlen);
}

int spt_scene_load(const char *obj_path, SptScene *out, char *err,
                   size_t errlen) {
    memset(out, 0, sizeof *out);
    char dir[4096] = "";
    const char *slash = strrchr(obj_path, '/');
    if (slash) {
        size_t n = (size_t)(slash - obj_path) + 1;
        if (n >= sizeof dir) n = sizeof dir - 1;
        memcpy(dir, obj_path, n);
        dir[n] = '\0';
    }

    tobj_scene sc;
    memset(&sc, 0, sizeof sc);
    tobj_diag diag;
    memset(&diag, 0, sizeof diag);
    if (tobj_load_obj_from_file(&sc, obj_path, NULL, &diag) != TOBJ_OK) {
        snprintf(err, errlen, "%s: failed to load OBJ", obj_path);
        return 0;
    }

    /* materials (+1 default grey for faces without one) */
    out->nmats = sc.num_materials + 1;
    out->mats = (SptMaterial *)calloc(out->nmats, sizeof(SptMaterial));
    int ok = out->mats != NULL;
    TextureCache *images = texcache_create(dir[0] ? dir : ".");
    SptGraph *graph = NULL;
    for (size_t i = 0; ok && i < sc.num_materials; i++) {
        const tobj_material *m = &sc.materials[i];
        SptMaterial *d = &out->mats[i];
        snprintf(d->name, sizeof d->name, "%s", m->name ? m->name : "");
        tobj_spectral_material sm;
        tobj_spectral_error se;
        if (!tobj_spectral_parse(m->unknown_params, m->num_unknown_params, &sm,
                                 &se)) {
            fprintf(stderr, "warning: material %s: %s: %s (using RGB keys)\n",
                    d->name, se.key ? se.key : "", se.message);
        }
        float kd[3] = {(float)m->diffuse[0], (float)m->diffuse[1],
                       (float)m->diffuse[2]};
        float ke[3] = {(float)m->emission[0], (float)m->emission[1],
                       (float)m->emission[2]};
        if (sm.kd.values) ok = tex_const(&d->kd, &sm.kd, 1.0);
        else if (sm.map_kd) ok = tex_exr(&d->kd, dir, sm.map_kd, 1.0, err, errlen);
        else ok = tex_flat(&d->kd, kd);
        if (ok && sm.ke.values) ok = tex_const(&d->ke, &sm.ke, sm.ke_scale);
        else if (ok && sm.map_ke)
            ok = tex_exr(&d->ke, dir, sm.map_ke, sm.ke_scale, err, errlen);
        else if (ok && (ke[0] > 0 || ke[1] > 0 || ke[2] > 0))
            ok = tex_flat(&d->ke, ke);
        d->emissive = d->ke.data != NULL && tex_mean(&d->ke) > 0.0f;
        if (ok && sm.has_sss) {
            double one_v[2] = {1.0, 1.0};
            tobj_spectrum one = {380.0, 400.0, one_v, 2};
            d->sss = 1;
            d->eta = m->ior > 0.0f ? m->ior : 1.0f;
            d->g = (float)sm.sss_g;
            d->rough = fminf(fmaxf((float)m->roughness, 0.0f), 1.0f);
            ok = tex_const(&d->sigma_a, &sm.sss_sigma_a, sm.sss_unit_m) &&
                 tex_const(&d->sigma_s, &sm.sss_sigma_s, sm.sss_unit_m) &&
                 (sm.map_sss_boundary_t
                      ? tex_exr(&d->boundary_t, dir, sm.map_sss_boundary_t, 1.0, err, errlen)
                      : tex_const(&d->boundary_t,
                                  sm.sss_boundary_t.values ? &sm.sss_boundary_t : &one, 1.0)) &&
                 (sm.map_sss_boundary_r
                      ? tex_exr(&d->boundary_r, dir, sm.map_sss_boundary_r, 1.0, err, errlen)
                      : tex_const(&d->boundary_r,
                                  sm.sss_boundary_r.values ? &sm.sss_boundary_r : &one,
                                  sm.sss_boundary_r.values ? 1.0 : 0.0));
            if (ok && (d->boundary_t.w > 65535 || d->boundary_t.h > 65535 ||
                       d->boundary_r.w > 65535 || d->boundary_r.h > 65535)) {
                snprintf(err, errlen, "material %s: boundary map larger than 65535 texels",
                         m->name ? m->name : "?");
                ok = 0;
            }
        }
        if (ok && !graph) graph = spt_graph_new(out, images);
        if (ok) ok = lb_parse(m, dir, d, graph, err, errlen);
        if (ok && d->has_lb && d->sss) {
            snprintf(err, errlen, "material %s: lb_* and sss_* keys cannot be combined", d->name);
            ok = 0;
        }
        tobj_spectral_material_free(&sm);
    }
    spt_graph_free(graph);
    texcache_free(images);
    if (ok) {
        SptMaterial *d = &out->mats[out->nmats - 1];
        float grey[3] = {0.5f, 0.5f, 0.5f};
        snprintf(d->name, sizeof d->name, "(default)");
        ok = tex_flat(&d->kd, grey);
    }

    /* triangles */
    size_t ntris = 0;
    for (size_t s = 0; s < sc.num_shapes; s++)
        for (size_t f = 0; f < sc.shapes[s].mesh.num_faces; f++)
            if (sc.shapes[s].mesh.num_face_vertices[f] == 3) ntris++;
    out->ntris = ntris;
    out->verts = (float *)malloc(ntris * 9 * sizeof(float));
    out->uvs = (float *)calloc(ntris * 6, sizeof(float));
    out->nrm = (float *)calloc(ntris * 9, sizeof(float));
    out->mat = (uint32_t *)malloc(ntris * sizeof(uint32_t));
    ok = ok && ntris > 0 && out->verts && out->uvs && out->nrm && out->mat;
    if (ok) {
        const tobj_real *V = sc.attrib.vertices.ptr;
        const tobj_real *T = sc.attrib.texcoords.ptr;
        const tobj_real *Nn = sc.attrib.normals.ptr;
        size_t nv = sc.attrib.vertices.count / 3, nt = sc.attrib.texcoords.count / 2;
        size_t nn = sc.attrib.normals.count / 3;
        size_t t = 0;
        for (size_t s = 0; ok && s < sc.num_shapes; s++) {
            const tobj_mesh *mesh = &sc.shapes[s].mesh;
            size_t base = 0;
            for (size_t f = 0; f < mesh->num_faces; f++) {
                unsigned fv = mesh->num_face_vertices[f];
                if (fv == 3) {
                    for (int k = 0; k < 3; k++) {
                        tobj_index ix = mesh->indices[base + (size_t)k];
                        if (ix.vertex_index < 0 || (size_t)ix.vertex_index >= nv) {
                            snprintf(err, errlen, "bad vertex index");
                            ok = 0;
                            break;
                        }
                        for (int c = 0; c < 3; c++)
                            out->verts[t * 9 + (size_t)k * 3 + (size_t)c] =
                                (float)V[(size_t)ix.vertex_index * 3 + (size_t)c];
                        if (ix.texcoord_index >= 0 && (size_t)ix.texcoord_index < nt)
                            for (int c = 0; c < 2; c++)
                                out->uvs[t * 6 + (size_t)k * 2 + (size_t)c] =
                                    (float)T[(size_t)ix.texcoord_index * 2 + (size_t)c];
                        if (ix.normal_index >= 0 && (size_t)ix.normal_index < nn)
                            for (int c = 0; c < 3; c++)
                                out->nrm[t * 9 + (size_t)k * 3 + (size_t)c] =
                                    (float)Nn[(size_t)ix.normal_index * 3 + (size_t)c];
                    }
                    int mid = mesh->material_ids ? mesh->material_ids[f] : -1;
                    out->mat[t] = (mid >= 0 && (size_t)mid < sc.num_materials)
                                      ? (uint32_t)mid
                                      : (uint32_t)(out->nmats - 1);
                    t++;
                }
                base += fv;
            }
        }
    }
    tobj_scene_free(&sc);
    if (!ok) {
        if (!err[0]) snprintf(err, errlen, "scene load failed");
        spt_scene_free(out);
        return 0;
    }

    return spt_scene_finish(out, err, errlen);
}

int spt_env_load(const char *path, SptScene *s, char *err, size_t errlen) {
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errlen, "%s: cannot open", path); return 0; }
    char dir[4096] = "";
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t n = (size_t)(slash - path) + 1;
        if (n >= sizeof dir) n = sizeof dir - 1;
        memcpy(dir, path, n);
        dir[n] = '\0';
    }
    char line[4352], file[4096];
    int ok = 1, seen_dir = 0;
    s->sun_half_angle = 0.004654793f;
    while (ok && fgets(line, sizeof line, f)) {
        float a, b, c;
        if (!strncmp(line, "env_constant ", 13)) {
            /* a uniform sky: one inline spectrum, "<start_nm> <step_nm> v0 v1 ..." */
            tobj_spectrum sp;
            tobj_spectral_error se;
            free(s->env.data);
            s->env.data = NULL;
            ok = tobj_spectrum_parse(line + 13, &sp, &se);
            if (ok) {
                ok = tex_const(&s->env, &sp, 1.0);
                free(sp.values);
            } else
                snprintf(err, errlen, "%s: env_constant: %s", path, se.message);
        } else if (!strncmp(line, "sun_constant ", 13)) {
            /* the sun's radiance as an inline spectrum, like env_constant
             * (before "sun <exr>", which would also match this line) */
            tobj_spectrum sp;
            tobj_spectral_error se;
            free(s->sun.data);
            s->sun.data = NULL;
            ok = tobj_spectrum_parse(line + 13, &sp, &se);
            if (ok) {
                ok = tex_const(&s->sun, &sp, 1.0);
                free(sp.values);
            } else
                snprintf(err, errlen, "%s: sun_constant: %s", path, se.message);
        } else if (sscanf(line, "envmap %4095s", file) == 1) {
            free(s->env.data);
            ok = tex_exr(&s->env, dir, file, 1.0, err, errlen);
        } else if (sscanf(line, "sun_dir %f %f %f", &a, &b, &c) == 3) {
            float l = sqrtf(a * a + b * b + c * c);
            ok = l > 0.0f;
            if (ok) { s->sun_dir[0] = a / l; s->sun_dir[1] = b / l; s->sun_dir[2] = c / l; }
            seen_dir = 1;
        } else if (sscanf(line, "sun_half_angle %f", &a) == 1) {
            ok = a > 0.0f && a < 0.5f;
            s->sun_half_angle = a;
        } else if (sscanf(line, "sun %4095s", file) == 1) {
            free(s->sun.data);
            ok = tex_exr(&s->sun, dir, file, 1.0, err, errlen) && s->sun.w == 1 && s->sun.h == 1;
            if (!ok && !err[0]) snprintf(err, errlen, "%s: sun EXR must be 1x1", file);
        }
    }
    fclose(f);
    if (ok && s->sun.data && !seen_dir) {
        snprintf(err, errlen, "%s: sun without sun_dir", path);
        ok = 0;
    }
    if (!ok && !err[0]) snprintf(err, errlen, "%s: bad value", path);
    return ok;
}

void spt_scene_free(SptScene *s) {
    if (s->bvh) lrt_tri_scene_free(s->bvh);
    free(s->env.data);
    free(s->sun.data);
    for (size_t i = 0; s->mats && i < s->nmats; i++) {
        free(s->mats[i].kd.data);
        free(s->mats[i].ke.data);
        free(s->mats[i].sigma_a.data);
        free(s->mats[i].sigma_s.data);
        free(s->mats[i].boundary_t.data);
        free(s->mats[i].boundary_r.data);
        free(s->mats[i].code);
        free(s->mats[i].consts);
        free(s->mats[i].tabs);
    }
    free(s->mats);
    free(s->verts);
    free(s->uvs);
    free(s->nrm);
    free(s->mat);
    free(s->light_tris);
    free(s->light_cdf);
    free(s->light_pmf);
    free(s->tri_light_index);
    free(s->texels);
    memset(s, 0, sizeof *s);
}

int spt_camera_load(const char *path, SptCamera *cam) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    int seen = 0;
    while (fgets(line, sizeof line, f)) {
        float a, b, c;
        if (sscanf(line, "eye %f %f %f", &a, &b, &c) == 3) {
            cam->eye[0] = a; cam->eye[1] = b; cam->eye[2] = c; seen |= 1;
        } else if (sscanf(line, "target %f %f %f", &a, &b, &c) == 3) {
            cam->target[0] = a; cam->target[1] = b; cam->target[2] = c; seen |= 2;
        } else if (sscanf(line, "up %f %f %f", &a, &b, &c) == 3) {
            cam->up[0] = a; cam->up[1] = b; cam->up[2] = c; seen |= 4;
        } else if (sscanf(line, "fov %f", &a) == 1) {
            cam->fov_deg = a; seen |= 8;
        }
    }
    fclose(f);
    return seen == 15;
}
