/*
 * pathtrace.h - the integrator: tiled, multi-threaded unidirectional path
 * tracer with next-event estimation + MIS against the environment.
 */
#ifndef MTLXRENDER_PATHTRACE_H_
#define MTLXRENDER_PATHTRACE_H_

#include <math.h>

#include "gltf_load.h"
#include "mtlx_doc.h"
#include "mtlx_eval.h"
#include "material_bind.h"
#include "texture.h"
#include "env.h"
#include "camera.h"
#include "framebuffer.h"

typedef struct {
    int   enabled;
    v3    dir;      /* direction TOWARD the sun (unit) */
    v3    radiance; /* color * intensity */
} SunLight;

struct SpecSurface;

/* Spectral rendering (render_spectral): hero wavelength sets, the surface evaluated by the
 * spectral LightBSDF, lights given a spectrum. mode 0 = off (RGB path), 1 = uniform wavelength
 * sampling, 2 = importance sampling by light spectrum x colour matching functions. */
typedef struct {
    int   mode;
    int   light;        /* SC_* illuminant id of spectral_color.h used for env and sun (default D65) */
    float kelvin;       /* blackbody temperature when light == SC_BB */
    /* Optional: replace the RGB-lifted spectral surface of the shade point (adaptive curves,
     * spectral textures). Called per hit with the evaluated RGB parameters. */
    void (*surface_hook)(void *user, int surface_node, const OpenPBRParams *p, struct SpecSurface *out);
    void *hook_user;
    /* Counters (filled by render_spectral): paths whose lanes collapsed for dispersion. */
    float budget_abs;   /* adaptive-spectrum budget for 'fit' spectra; 0 = default (0.02) */
    float budget_de;    /* CIEDE2000 budget; 0 = default (0.5) */
    const char *base_dir; /* directory of the MaterialX document: spectral texture paths are relative to it */
    int   stats;        /* print the form chosen for every spectral material input */
    long  collapsed_paths;
} SpectralConfig;

/* How a ray goes through the volumes of RenderConfig.volumes. */
enum {
    VOLUME_PATH = 0,   /* path tracing, any number of scattering events */
    VOLUME_SINGLE = 1, /* path tracing, at most one scattering event in a volume per path */
    VOLUME_MARCH = 2   /* ray tracing: fixed steps, single scattering, marched shadows */
};

typedef struct {
    int   width, height;
    int   spp;
    int   max_bounces;
    int   nthreads;
    int   sss_walk;     /* enable random-walk subsurface scattering */
    float hair_tube_radius; /* > 0: light_hair_bsdf geometry is tubes of this radius (h from the shading normal,
                               rays leave past the fiber); 0: ribbons (h = 2 v - 1) */
    int   pixel_filter_tent; /* use a tent reconstruction filter for camera rays */
    int   hide_env_bg;  /* primary-ray miss returns black, not the env (env still lights) */
    SunLight sun;       /* optional directional delta light */
    SpectralConfig spectral;
    const struct VdbVolumes *volumes; /* vdb_volume.h, or NULL */
    int   volume_mode;
    float volume_step;  /* VOLUME_MARCH: step in voxels */
    unsigned seed;
} RenderConfig;

/* Match testrender's tent filter, with support of one pixel either side of
 * the pixel center. The default box filter samples the pixel itself. */
static inline float mtlx_pixel_offset(float u, int tent) {
    if (!tent) return u;
    float x = 2.0f * u;
    return 0.5f + (x < 1.0f ? sqrtf(x) - 1.0f : 1.0f - sqrtf(2.0f - x));
}

void render(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
            TextureCache *tex, const Env *env, const Camera *cam,
            const RenderConfig *cfg, Framebuffer *fb);

/* Light spectrum name -> SC_* id ("A", "D50", "D65", "E", "F1", "F2", "F7", "F11",
 * "blackbody:<kelvin>"). Returns 0 on success. */
int spectral_parse_light(const char *name, int *id, float *kelvin);

/* Spectral path tracer: same scene, camera and framebuffer as render(); the surface is the
 * spectral LightBSDF (lightbsdf_spectral.h) for every material. */
void render_spectral(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                     TextureCache *tex, const Env *env, const Camera *cam,
                     RenderConfig *cfg, Framebuffer *fb);

#endif /* MTLXRENDER_PATHTRACE_H_ */
