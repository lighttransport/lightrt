/*
 * spt.h - spectral_pt: a small spectral path tracer for OBJ/MTL/EXR scenes.
 *
 * Materials come from the spectral MTL extension of tinyobjloader
 * (Kd_spectral / map_Kd_spectral / Ke_spectral / map_Ke_spectral,
 * doc/spectral-mtl.md): Lambertian reflectors and one-sided Lambertian
 * emitters. Spectra are resampled to SPT_NB bins on 380-780 nm (5 nm), the
 * grid of the CIE tables in ../mtlxrender/spectral_tables.inc.
 */
#ifndef SPECTRAL_PT_SPT_H_
#define SPECTRAL_PT_SPT_H_

#include <stddef.h>
#include <stdint.h>

#include "lightrt_c_tri.h"
#include "spt_kernel.h"

/* A spectral texture: w*h texels of SPT_NB bins, [y][x][bin]; 1x1 = constant. */
typedef struct SptTexture {
    int w, h;
    float *data;
} SptTexture;

typedef struct SptMaterial {
    char name[128];
    SptTexture kd;      /* reflectance */
    SptTexture ke;      /* spectral radiance, already scaled; data NULL if none */
    int emissive;
    /* subsurface medium (sss_* keys): 1x1 spectral textures, coefficients
     * already in scene units^-1 */
    int sss;
    SptTexture sigma_a, sigma_s, boundary_t, boundary_r;
    float eta, g;
    float rough; /* Pr of a medium: GGX alpha = Pr^2 for its outer reflection */
    int has_lb;             /* LightBSDF surface (lb_* keys); base colour kd */
    float lb[SPT_LB_N];
    /* graph program (spt_graph_build.h), code NULL if none; then rec0, not lb,
     * holds the parameters that do not vary */
    uint32_t *code;         /* ncode instructions of 4 words */
    float *consts;          /* nconst vec4 */
    float *tabs;            /* ntab floats: spectra of SPT_NB bins */
    size_t ncode, nconst, ntab;
    uint32_t g_flags;
    int priority; /* nested glass: where media overlap, the higher one is there (0..255) */
    float rec0[SPT_GR_N];
} SptMaterial;

typedef struct SptScene {
    size_t ntris;
    float *verts;       /* 9 floats per triangle */
    float *uvs;         /* 6 floats per triangle (0 if absent) */
    float *nrm;         /* 9 floats per triangle: vertex normals (vn), 0 if absent */
    uint32_t *mat;      /* material per triangle */
    SptMaterial *mats;
    size_t nmats;
    lrt_tri_scene *bvh;
    /* emitters: triangles with an emissive material, sampled by power */
    uint32_t *light_tris;
    float *light_cdf;   /* nlights entries, last == 1 */
    float *light_pmf;   /* probability of choosing light i */
    size_t nlights;
    float *tri_light_index; /* ntris: index into light arrays, -1 if none */
    uint32_t *texels;       /* images of graph programs, after 256 words of sRGB decoding */
    size_t ntexels;
    /* environment (sky) and sun, from an .env file (spt_env_load) */
    SptTexture env;         /* lat-long, data NULL if none */
    SptTexture sun;         /* 1x1 spectral radiance, data NULL if none */
    float sun_dir[3];       /* unit, towards the sun */
    float sun_half_angle;   /* radians */
    int caustics;           /* particles per pixel, spt_light.h; ignored without thick glass and a lamp or sun */
    int volumes;            /* --vdb volumes, set before the renderer is made (spt_vk.c) */
    float gather;           /* with caustics: the blur in pixels of those seen in glass and mirrors, 0 = none gathered */
} SptScene;

typedef struct SptCamera {
    float eye[3], target[3], up[3], fov_deg;
} SptCamera;

int spt_scene_load(const char *obj_path, SptScene *out, char *err, size_t errlen);
int spt_scene_empty(const float p[3], SptScene *out, char *err, size_t errlen);
/* A .glb, .gltf or .obj whose materials come from a MaterialX document, bound
 * to geometry names as mtlxrender does (spt_mtlx.c). */
int spt_scene_load_mtlx(const char *geom_path, const char *mtlx_path, SptScene *out, char *err, size_t errlen);
/* Emitter table and BVH, once verts, mat and mats are set. */
int spt_scene_finish(SptScene *out, char *err, size_t errlen);
/* Mean emission strength of a triangle whose material has SPT_GF_EMIT. */
float spt_emit_mean(const SptScene *s, size_t tri, int n);
void spt_scene_free(SptScene *s);
int spt_camera_load(const char *path, SptCamera *cam);
/* Reads an .env file (envmap <exr>, sun <exr>, sun_constant <spectrum>, sun_dir x y z,
 * sun_half_angle rad; paths relative to the file). 0 on error. */
int spt_env_load(const char *path, SptScene *s, char *err, size_t errlen);

/* Evaluates a spectral texture at uv for wavelength nm (linear in lambda,
 * nearest texel). */
float spt_tex_eval(const SptTexture *t, float u, float v, float nm);

/* Ray-query backend: CPU (lrt_tri_*1N), CUDA (resident scene) or Vulkan. */
typedef struct SptTracer SptTracer;
struct SptTracer {
    void (*closest)(SptTracer *, const lrt_ray *, lrt_hit *, uint32_t);
    void (*occluded)(SptTracer *, const lrt_ray *, uint8_t *, uint32_t);
    void (*destroy)(SptTracer *);
    const char *name;
};
SptTracer *spt_tracer_cpu(const SptScene *s);
SptTracer *spt_tracer_cuda(const SptScene *s); /* NULL if not built/no device */
SptTracer *spt_tracer_vk(const SptScene *s);   /* NULL if not built/no device */

/* Flattened scene for the shading kernels (spt_kernel.h). Owns mats/tex. */
typedef struct SptKHost {
    SptKScene k;
    SptMatK *mats;
    float *tex;
    float *env_cdf;   /* env.w * env.h + 1 cumulative weights, or NULL */
    uint32_t *prog;   /* instructions of all graph programs */
    uint32_t *cast_tris; /* with caustics: the lights and the thick glass triangles */
    float *cast_cdf;
    int glass_closed;    /* all thick glass is closed with the normals out */
    float cmf[SPT_NB * 3];
    size_t nprog, ntexels; /* words */
    size_t ntris, nmats, ntex, nlights, env_n;
} SptKHost;

void spt_mat_boundary(SptMatK *d, float *tex); /* E, T tables and exit_norm of a medium */
int spt_khost_build(const SptScene *s, const SptCamera *cam, uint32_t w,
                    uint32_t h, uint32_t seed, SptKHost *out);
void spt_khost_volumes(SptKHost *k, const VdbVolumes *v); /* borrowed */
void spt_khost_free(SptKHost *k);

/* Full renderer: all shading + traversal for spp passes. Accumulators are
 * per-pixel sums (xyz: 3, bands: SPT_NBANDS floats); prim_mat may be NULL. */
typedef struct SptRenderer SptRenderer;
struct SptRenderer {
    int (*render)(SptRenderer *, const SptKHost *, int spp, int depth, float *xyz,
                  float *bands, int32_t *prim_mat);
    void (*destroy)(SptRenderer *);
    /* Only the graph pass, on n given paths, rays and hits (n <= w * h of the
     * SptKHost): rec gets SPT_GR_N floats each. For the checks. */
    int (*graph)(SptRenderer *, const SptKHost *, uint32_t n, const SptPath *, const SptRay *, const SptHit *,
                 float *rec);
    const char *name;
    uint32_t notes[3]; /* after render: pixels with SPT_NOTE_DEEP, SPT_NOTE_FILM, SPT_NOTE_CROSS */
};
/* Counts the notes of n media records (SPT_MED_N floats each). */
void spt_med_notes(const float *med, size_t n, uint32_t notes[3]);
/* Host shading over any tracer (cpu, cuda-trace, vk-trace); takes ownership. */
SptRenderer *spt_renderer_host(SptTracer *tr);
SptRenderer *spt_renderer_cuda(const SptScene *s); /* NULL if not built/no device */
SptRenderer *spt_renderer_vk(const SptScene *s);   /* NULL if not built/no device */

#endif
