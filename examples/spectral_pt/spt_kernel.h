/*
 * spt_kernel.h - spectral_pt shading kernels, shared by the CPU (C11) and the
 * CUDA backend. vk/spt_shade.comp is a line-for-line GLSL port: keep the two
 * in step.
 *
 * One path at a time per pixel; a pixel whose path ends starts its next
 * sample at once (path regeneration), until it has rendered spp samples, so
 * long paths (subsurface walks) do not hold up the others. Per iteration:
 *   spt_k_raygen  (once)  first camera ray of every pixel
 *   <closest-hit trace of rays>
 *   spt_k_shade   emission (MIS), NEE shadow ray, cosine bounce, roulette
 *   <occlusion trace of shadow rays>
 *   spt_k_resolve add unoccluded NEE; end paths at max_depth; start the
 *                 pixel's next sample, or make its ray inert when it is done
 * The host repeats the iteration until no pixel is alive. Random numbers are
 * keyed by (pixel, sample, depth), so the image does not depend on how the
 * iterations interleave. Every pixel is owned by one invocation, so
 * accumulation needs no atomics.
 *
 * Subsurface media (SptMatK.sss): a path that crosses the smooth dielectric
 * boundary into a medium does a random walk, one free flight per bounce
 * iteration (the "closest hit" of a flight with tmax = the sampled distance
 * is either the boundary or nothing, i.e. a scattering event). Distances are
 * sampled from one hero lane's sigma_t, chosen uniformly, and weighted by the
 * balance heuristic over the lanes (spectral MIS). Light leaving the medium
 * is Fresnel-weighted at its actual angle and then leaves by spt_exit_lobe,
 * whatever its direction inside, so the exit point gets next-event estimation;
 * the boundary layer's transmittance multiplies it. Light that has crossed the
 * interface inward is either scattered back by the boundary layer (by
 * the same lobe, reflectance br) or transmitted into the medium
 * (times bt), chosen with probability pr = mean(br / (br + bt)).
 *
 * LightBSDF surfaces (SptMatK.lb): the opaque spectral LightBSDF of
 * ../mtlxrender/lightbsdf_spectral.h with the diffraction lobes of
 * lightbsdf_wave.h. That code carries three wavelengths, so in a scene with
 * such a material (SptKScene.lb) paths use lanes 0-2 and leave lane 3 at zero
 * throughput. A dispersive surface keeps lane 0 only. The mirror part of a
 * diffracting surface is a delta lobe: bounce rays alone find it, the sun too.
 *
 * Glass (SPT_GF_GLASS) samples lb_sample_mode with the microsurface walk. The
 * geometric normal, outward by the mesh winding, tells inside from outside at
 * every hit; the shading stays in the viewer's frame. Light sampling finds a
 * thick surface's single reflection, and both sides of a thin wall; whatever
 * else the walk returns is taken from bounce rays alone, like a mirror. Inside,
 * the path carries the absorption coefficients of the surface it entered by.
 */
#ifndef SPECTRAL_PT_KERNEL_H_
#define SPECTRAL_PT_KERNEL_H_

#include <math.h>
#include <stdint.h>

#ifdef __CUDACC__
#define SPT_FN __host__ __device__ static inline
#define SPT_FORCE_FN __host__ __device__ static __forceinline__
#define LB_FN SPT_FN
#define SP_FN SPT_FN
#else
#define SPT_FN static inline
#define SPT_FORCE_FN static inline
#endif

#ifndef SPT_HOST_TABLES /* defined by host files that convert spectra */
#define SP_NO_TABLES
#endif
#define LBS_WL_WAYS 3 /* three lanes; one light and one bounce direction per vertex */
#include "../mtlxrender/lightbsdf_wave.h"
#include "spt_graph_ops.h"
#define LV_FN SPT_FN
#include "../mtlxrender/vdb_volume.h"

#define SPT_NB 81
#define SPT_LAMBDA0 380.0f
#define SPT_DLAMBDA 5.0f
#define SPT_LAMBDA1 780.0f
#define SPT_NLAMBDA 4
#define SPT_NBANDS 80
#define SPT_PI 3.14159265358979f
#define SPT_NO_HIT 0xFFFFFFFFu

/* ---- device-friendly layouts (std430-compatible, 4-byte words) ---------- */
typedef struct SptRay { float org[3], tmin, dir[3], tmax; } SptRay;   /* == lrt_ray */
typedef struct SptHit { float t, u, v; uint32_t prim_id; } SptHit;    /* == lrt_hit */

/* SptPath.mirror: the last bounce was a diffracting surface's delta lobe or glass that light
 * sampling cannot evaluate; with caustics also: a path from the lamps could end at the first
 * vertex (and has met no skin since), and the last vertex casts caustics: thick glass, and with
 * SptKScene.gather mirrors (SPT_GF_MIRROR). PEND: no first vertex yet, only casters and mirror
 * lobes (with gather) */
enum { SPT_VIA_MIRROR = 1, SPT_VIA_OPEN = 2, SPT_VIA_GLASS = 4, SPT_VIA_CAUSTIC = 6, SPT_VIA_PEND = 8 };

typedef struct SptPath {
    float T[SPT_NLAMBDA];
    float lam[SPT_NLAMBDA];
    float pdf_bsdf; /* solid-angle pdf of the last bounce; 0 = camera ray or
                       specular, so emission is taken without MIS */
    uint32_t alive;  /* 1 until the pixel has rendered all its samples */
    uint32_t medium; /* 0 = outside, else 1 + material of the medium the path is in */
    uint32_t sample; /* sample index of the current path */
    uint32_t depth;  /* events so far on the current path */
    uint32_t mirror; /* SPT_VIA_* */
    uint32_t mono;   /* 1 once a dispersive surface has left only lane 0 */
    float cone;      /* --mipmaps: width of the path's cone at the ray's origin */
    float sigma[3];  /* absorption per unit length at lanes 0-2, inside glass */
    float dist;      /* spt_light.h: length of a view path; a particle's cell of SptKScene.aim */
} SptPath; /* 20 words */

/* spt_light.h: where a pixel's view path ended, for particles that land within r */
typedef struct SptView {
    float p[3], r; /* these first: a search reads them of many that are too far away */
    float ng[3];
    uint32_t next; /* in its cell of the grid */
    float dir[3];
    uint32_t info; /* 0: none, else 2^31 | SPT_VIEW_INSIDE | vertices before it << 1 | mono */
    float T[3];
    uint32_t pixel;
    float sum[3], pad; /* light so far at lanes 0-2, which all particles of an iteration share */
} SptView; /* 20 words */

typedef struct SptShadow {
    float L[SPT_NLAMBDA];
    uint32_t valid;
    uint32_t light, b1, b2; /* a light whose graph spt_k_emit still has to run: triangle + 1, barycentrics (float bits) */
} SptShadow; /* 8 words */

/* A spectral texture is w*h texels of SPT_NB floats at tex[off]. A medium
 * (sss != 0) has 1x1 spectra sigma_a, sigma_s [scene unit^-1] at sa_off,
 * ss_off (glass that scatters: the latter and g), and the boundary layer's transmittance and diffuse reflectance at
 * bt_off, br_off: textures looked up by uv, of size bt_wh, br_wh (w | h << 16;
 * 1x1 for a constant). */
typedef struct SptMatK {
    uint32_t kd_off, kd_w, kd_h;
    uint32_t ke_off, ke_w, ke_h;
    uint32_t emissive, sss;
    uint32_t sa_off, ss_off, bt_off;
    float eta, g;
    uint32_t br_off;
    uint32_t bt_wh, br_wh;
    float alpha;     /* GGX roughness of the medium's outer reflection (Pr^2); 0 = smooth */
    uint32_t e_off;  /* alpha > 0: tables E, T (2 SPT_GGX_NE floats) at tex[e_off];
                      * SPT_GF_ANISO: spt_aniso_albedo's */
    float exit_norm; /* 1 / A of the exit lobe, spt_exit_lobe */
    uint32_t lb;     /* LightBSDF surface: its SPT_LB_N parameters are at tex[lb]; 0 = off */
    uint32_t g_off, g_n;   /* graph program: g_n instructions at prog[g_off], 0 = none */
    uint32_t g_const;      /* its constants at tex[g_const]; tex[lb] has SPT_GR_N values then */
    uint32_t g_flags;      /* SPT_GF_* */
} SptMatK; /* 24 words */

typedef struct SptCamK {
    float eye[3], fwd[3], right[3], up[3];
    float tan_h, tan_w;
} SptCamK;

/* Nested glass: the media a path is inside, at rec[pixels * SPT_GR_N + i * SPT_MED_N]: their
 * number, then per medium its material, index and absorption at lanes 0-2 (below 0: not yet
 * known, a medium the camera started in). */

typedef struct SptKScene {
    const float *verts;      /* 9 per triangle */
    const float *uvs;        /* 6 per triangle */
    const float *nrm;        /* 9 per triangle: vertex normals, 0 = use the face normal */
    const uint32_t *mat;     /* per triangle */
    const SptMatK *mats;
    const float *tex;
    const uint32_t *light_tris;
    const float *light_cdf;
    const float *light_pmf;
    const float *tri_light;  /* per triangle: light index, -1 if none */
    const float *cmf;        /* SPT_NB * 3, CIE 1931 2 deg, 380..780 nm */
    uint32_t nlights;
    /* environment (lat-long spectral texture in tex, 0 = none) and sun:
     * a uniform disc of half-angle acos(1 - sun_omc), radiance at tex[sun_off] */
    uint32_t env_off, env_w, env_h;
    uint32_t sun_off, has_sun;
    float sun_dir[3];
    float sun_omc;   /* 1 - cos(half-angle), precomputed in double: in float,
                        cos(0.27 deg) loses ~0.3 % of 1 - cos */
    const float *env_cdf; /* env_w*env_h+1 cumulative weights; env_n = 0 disables */
    uint32_t env_n;
    float p_sun;     /* NEE probabilities: sun, environment map, flames of the volumes, area lights */
    float p_env;
    float p_fire;
    float p_light;
    /* --mipmaps: a path stands for the area between it and the pixel's other
     * samples. Spread angle of a camera or mirror segment, and 1/sqrt(spp), which over
     * sqrt(pdf) is that of other bounces. 0: off */
    float cone_px, cone_b;
    float clamp;     /* max indirect specular radiance per band; 0 disables */
    uint32_t w, h;
    uint32_t seed;
    uint32_t spp, max_depth;
    float eps;
    uint32_t lb;     /* a material has lb != 0: three wavelengths per path */
    uint32_t glass;  /* a material has SPT_GF_GLASS or SPT_GF_LOBE */
    uint32_t scatter; /* a thick glass scatters: spt_scatter.h */
    uint32_t emit;   /* a sampled light has SPT_GF_EMIT */
    /* spt_light.h: particles per pixel (0: off), the casters' triangles after the lights in
     * light_tris and light_cdf, their area, and a distance that leaves the scene. With a sun,
     * light_cdf has ncast more entries: where its particles aim (host_sun_cdf) */
    uint32_t caustics, ncast;
    float cast_area, far;   /* cast_area: polished triangles (SPT_GF_POLISH) count cast_polish of theirs */
    float cast_polish;
    float gather;           /* radius of a view point per unit of path length, 0: none */
    uint32_t iter, iters;   /* now, and in all */
    uint32_t per, extra;    /* an iteration's particles: per for every pixel, and one more for the first extra */
    float hero, perpix;     /* the iteration's wavelengths; particles per pixel over all iterations */
    SptView *views;         /* one per pixel */
    uint32_t *grid;         /* bits of the largest r, then gridn heads of lists of views; gridn: a power of 2 */
    uint32_t gridn;
    float *aim;             /* where particles start, learned: spt_k_aim_build */
    uint32_t aimdir, aimsub;
    const uint32_t *prog;   /* graph programs, null if no material has one */
    const uint32_t *texels; /* their images */
    float *rec;             /* SPT_GR_N per pixel, written by spt_k_graph, then the media stacks */
    float cam_med[SPT_MED_N]; /* the media the camera is in, laid out as a path's */
    uint32_t med_sig; /* tex offset, 0 = none: per material SPT_NB absorptions over the range, -1 first if not known */
    uint32_t lamp_med;        /* per lamp triangle the media it is in, at tex[lamp_med]; 0 = all in air */
    const VdbVolumes *vol;  /* spt_volume.h, null if there are none */
    SptCamK cam;
} SptKScene;

/* Spread angle of the current segment's cone. */
SPT_FN float spt_cone(const SptKScene *s, const SptPath *p) {
    return p->pdf_bsdf > 0.0f ? fminf(s->cone_b / sqrtf(p->pdf_bsdf), 1.0f) : s->cone_px;
}

/* ---- RNG: counter-based, identical on every backend --------------------- */
SPT_FN uint32_t spt_hash4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= (c + 0x165667B1u) * 0xC2B2AE3Du;
    h ^= (d + 0x27D4EB2Fu) * 0x9E3779B1u;
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return h;
}
SPT_FN float spt_rnd(uint32_t pix, uint32_t pass, uint32_t depth, uint32_t dim,
                     uint32_t seed) {
    return (float)(spt_hash4(pix, pass ^ (seed << 16), depth, dim) >> 8) *
           (1.0f / 16777216.0f);
}

/* ---- spectra ------------------------------------------------------------- */
/* Linear in lambda, nearest texel; uv wraps, row 0 is the image top. */
SPT_FN float spt_tex(const float *tex, uint32_t off, uint32_t w, uint32_t h,
                     float u, float v, float nm) {
    if (w == 0u) return 0.0f;
    uint32_t x = 0u, y = 0u;
    if (w > 1u || h > 1u) {
        u -= floorf(u);
        v -= floorf(v);
        int xi = (int)(u * (float)w), yi = (int)((1.0f - v) * (float)h);
        x = (uint32_t)(xi < 0 ? 0 : xi >= (int)w ? (int)w - 1 : xi);
        y = (uint32_t)(yi < 0 ? 0 : yi >= (int)h ? (int)h - 1 : yi);
    }
    const float *s = tex + off + (y * w + x) * (uint32_t)SPT_NB;
    float f = (nm - SPT_LAMBDA0) / SPT_DLAMBDA;
    if (f < 0.0f || f > (float)(SPT_NB - 1)) return 0.0f;
    int i = (int)f;
    if (i >= SPT_NB - 1) return s[SPT_NB - 1];
    float a = f - (float)i;
    return s[i] * (1.0f - a) + s[i + 1] * a;
}

SPT_FN void spt_cmf(const float *cmf, float nm, float xyz[3]) {
    float f = (nm - SPT_LAMBDA0) / SPT_DLAMBDA;
    int i = (int)f;
    if (f < 0.0f || i >= SPT_NB) { xyz[0] = xyz[1] = xyz[2] = 0.0f; return; }
    if (i >= SPT_NB - 1) { i = SPT_NB - 2; f = (float)(SPT_NB - 1); }
    float t = f - (float)i;
    for (int c = 0; c < 3; c++)
        xyz[c] = cmf[i * 3 + c] * (1.0f - t) + cmf[(i + 1) * 3 + c] * t;
}

/* E[f(lambda)/p(lambda)], p = 1/400 per wavelength, averaged over N. */
SPT_FN void spt_accum(const float *cmf, float *xyz, float *bands, const float *lam,
                      const float *L) {
    const float w = (SPT_LAMBDA1 - SPT_LAMBDA0) / (float)SPT_NLAMBDA;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        if (!(L[j] > 0.0f)) continue;
        float c[3];
        spt_cmf(cmf, lam[j], c);
        for (int k = 0; k < 3; k++) xyz[k] += L[j] * c[k] * w;
        /* The last draw below one can round to exactly 780 nm. */
        int b = lam[j] == SPT_LAMBDA1 ? SPT_NBANDS - 1 : (int)((lam[j] - SPT_LAMBDA0) / 5.0f);
        if (b >= 0 && b < SPT_NBANDS) bands[b] += L[j] * w / 5.0f;
    }
}

/* ---- geometry ------------------------------------------------------------ */
SPT_FN float spt_dot(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
SPT_FN void spt_cross(float *o, const float *a, const float *b) {
    float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2],
          z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z;
}
SPT_FN void spt_normalize(float *a) {
    float l = sqrtf(spt_dot(a, a));
    if (l > 0.0f) { a[0] /= l; a[1] /= l; a[2] /= l; }
}

typedef struct SptSurf { float p[3], ng[3], uv[2], area; } SptSurf;

SPT_FN void spt_surf(const SptKScene *s, uint32_t tri, float b1, float b2,
                     SptSurf *o) {
    const float *v = s->verts + tri * 9u;
    const float *t = s->uvs + tri * 6u;
    float b0 = 1.0f - b1 - b2;
    for (int c = 0; c < 3; c++) o->p[c] = b0 * v[c] + b1 * v[3 + c] + b2 * v[6 + c];
    o->uv[0] = b0 * t[0] + b1 * t[2] + b2 * t[4];
    o->uv[1] = b0 * t[1] + b1 * t[3] + b2 * t[5];
    float e1[3] = {v[3] - v[0], v[4] - v[1], v[5] - v[2]};
    float e2[3] = {v[6] - v[0], v[7] - v[1], v[8] - v[2]};
    spt_cross(o->ng, e1, e2);
    o->area = 0.5f * sqrtf(spt_dot(o->ng, o->ng));
}

SPT_FN void spt_inert(SptRay *r) { r->tmin = 0.0f; r->tmax = -1.0f; }

/* a boundary-layer texture (offset, w | h << 16) at uv */
SPT_FN float spt_tex_wh(const float *tex, uint32_t off, uint32_t wh, const float *uv, float nm) {
    return spt_tex(tex, off, wh & 0xffffu, wh >> 16, uv[0], uv[1], nm);
}

/* Shading normal at barycentrics (b1, b2) of tri: the interpolated vertex
 * normals (OBJ vn), on the side of the unit geometric normal ng; ng itself if
 * the triangle has none. The geometric normal still decides sides and
 * offsets: a direction that the shading normal sends through the surface is
 * rejected or falls back to ng where it is used. */
SPT_FN void spt_shading_normal(const SptKScene *s, uint32_t tri, float b1, float b2,
                               const float *ng, float *ns) {
    const float *v = s->nrm + tri * 9u;
    float b0 = 1.0f - b1 - b2;
    for (int c = 0; c < 3; c++) ns[c] = b0 * v[c] + b1 * v[3 + c] + b2 * v[6 + c];
    float l = sqrtf(spt_dot(ns, ns));
    if (!(l > 1e-12f)) {
        for (int c = 0; c < 3; c++) ns[c] = ng[c];
        return;
    }
    float sg = spt_dot(ns, ng) < 0.0f ? -1.0f / l : 1.0f / l;
    for (int c = 0; c < 3; c++) ns[c] *= sg;
}

/* Environment radiance seen along unit direction d (Y up; lat-long with
 * u = atan2(d.x, -d.z) / 2pi + 0.5 and image row 0 at the zenith). */
SPT_FN float spt_env(const SptKScene *s, const float *d, float nm) {
    if (s->env_w == 0u) return 0.0f;
    float u = atan2f(d[0], -d[2]) * (0.5f / SPT_PI) + 0.5f;
    float v = 1.0f - acosf(fminf(fmaxf(d[1], -1.0f), 1.0f)) / SPT_PI;
    return spt_tex(s->tex, s->env_off, s->env_w, s->env_h, u, v, nm);
}

/* Direction density of environment texel idx (probability mass / solid angle). */
SPT_FN float spt_env_texel_pdf(const SptKScene *s, uint32_t idx) {
    uint32_t w = s->env_w, h = s->env_h, y = idx / w;
    float t0 = SPT_PI * (float)y / (float)h;
    float t1 = SPT_PI * (float)(y + 1u) / (float)h;
    float sa = (2.0f * SPT_PI / (float)w) * (cosf(t0) - cosf(t1));
    float mass = s->env_cdf[idx + 1u] - s->env_cdf[idx];
    return sa > 0.0f ? mass / sa : 0.0f;
}

SPT_FN float spt_env_pdf(const SptKScene *s, const float *d) {
    if (!s->env_n) return 0.0f;
    float u = atan2f(d[0], -d[2]) * (0.5f / SPT_PI) + 0.5f;
    float v = 1.0f - acosf(fminf(fmaxf(d[1], -1.0f), 1.0f)) / SPT_PI;
    u -= floorf(u);
    v -= floorf(v);
    int xi = (int)(u * (float)s->env_w), yi = (int)((1.0f - v) * (float)s->env_h);
    uint32_t x = (uint32_t)(xi < 0 ? 0 : xi >= (int)s->env_w ? (int)s->env_w - 1 : xi);
    uint32_t y = (uint32_t)(yi < 0 ? 0 : yi >= (int)s->env_h ? (int)s->env_h - 1 : yi);
    return spt_env_texel_pdf(s, y * s->env_w + x);
}

/* Sample a direction from the sky's lat-long CDF (u0 picks the texel, u1/u2
 * pick a uniform solid-angle point inside it). Returns 0 if there is no table. */
SPT_FN int spt_env_sample(const SptKScene *s, float u0, float u1, float u2,
                          float *d, float *pdf) {
    if (!s->env_n || !s->env_cdf) return 0;
    uint32_t w = s->env_w, h = s->env_h;
    uint32_t lo = 0u, hi = s->env_n - 1u;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (s->env_cdf[mid + 1u] <= u0) lo = mid + 1u; else hi = mid;
    }
    uint32_t idx = lo, x = idx % w, y = idx / w;
    float t0 = SPT_PI * (float)y / (float)h;
    float t1 = SPT_PI * (float)(y + 1u) / (float)h;
    float c0 = cosf(t0), c1 = cosf(t1);
    float ct = c1 + u2 * (c0 - c1);
    float st = sqrtf(fmaxf(0.0f, 1.0f - ct * ct));
    float phi = (2.0f * SPT_PI) * ((float)x + u1) / (float)w - SPT_PI;
    d[0] = st * sinf(phi);
    d[1] = ct;
    d[2] = -st * cosf(phi);
    *pdf = spt_env_texel_pdf(s, idx);
    return 1;
}

/* Orthonormal tangents of unit n. */
SPT_FN void spt_frame(const float *n, float *tx, float *ty) {
    float a[3] = {fabsf(n[0]) > 0.9f ? 0.0f : 1.0f, fabsf(n[0]) > 0.9f ? 1.0f : 0.0f, 0.0f};
    spt_cross(tx, a, n);
    spt_normalize(tx);
    spt_cross(ty, n, tx);
}

/* Unpolarised Fresnel reflectance for incidence cosine ci > 0 going from
 * index ni to nt. */
SPT_FN float spt_fresnel(float ci, float ni, float nt) {
    float e = ni / nt, st2 = e * e * fmaxf(0.0f, 1.0f - ci * ci);
    if (st2 >= 1.0f) return 1.0f;
    float ct = sqrtf(1.0f - st2);
    float rs = (ni * ci - nt * ct) / (ni * ci + nt * ct);
    float rp = (nt * ci - ni * ct) / (nt * ci + ni * ct);
    return 0.5f * (rs * rs + rp * rp);
}

/* The rough lobe's tables at cos = k / (SPT_GGX_NE - 1), written by
 * spt_khost_build at tex[e_off]: E(cos) = E[spt_ggx_sample's weight], the
 * reflection's directional albedo, then T(cos) = E[spt_ggx_refract's weight],
 * the single-scatter transmission's. The light not reflected is transmitted:
 * the entering side carries 1 - E in all, in the exact shape of the
 * single-scatter transmission lobe (weight (1 - E) / T times its own), so a
 * lossless medium returns everything (the furnace check). */
#define SPT_GGX_NE 32
SPT_FN float spt_ggx_albedo(const float *tex, uint32_t off, float c) {
    float f = fminf(fmaxf(c, 0.0f), 1.0f) * (float)(SPT_GGX_NE - 1);
    int k = (int)f;
    if (k >= SPT_GGX_NE - 1) return tex[off + SPT_GGX_NE - 1];
    float t = f - (float)k;
    return (1.0f - t) * tex[off + k] + t * tex[off + k + 1];
}

/* GGX (Trowbridge-Reitz) microfacets with the separable Smith shadowing
 * G = G1(wv) G1(wl), in the frame of the shading normal (z = cos).
 * Lambda of a direction with cosine c to the normal (|c| below). */
SPT_FN float spt_ggx_lambda(float a, float c) {
    float c2 = c * c, t2 = fmaxf(0.0f, 1.0f - c2) / fmaxf(c2, 1e-12f);
    return 0.5f * (-1.0f + sqrtf(1.0f + a * a * t2));
}
SPT_FN float spt_ggx_d(float a, float ch) {
    float a2 = a * a, k = ch * ch * (a2 - 1.0f) + 1.0f;
    return a2 / (SPT_PI * k * k);
}
/* Reflection lobe toward wl seen from wv (both unit, away from the surface):
 * returns f cos(wl) and sets *pdf, the solid-angle pdf of spt_ggx_sample
 * (visible normals, Heitz 2018): G1(wv) D(h) / (4 cos(wv)). */
SPT_FN float spt_ggx_eval(float a, float eta, const float *ns, const float *wv,
                          const float *wl, float *pdf) {
    *pdf = 0.0f;
    float cv = spt_dot(ns, wv), cl = spt_dot(ns, wl);
    if (!(cv > 0.0f) || !(cl > 0.0f)) return 0.0f;
    float hv[3] = {wv[0] + wl[0], wv[1] + wl[1], wv[2] + wl[2]};
    spt_normalize(hv);
    float d = spt_ggx_d(a, spt_dot(ns, hv));
    float g1v = 1.0f / (1.0f + spt_ggx_lambda(a, cv));
    float g1l = 1.0f / (1.0f + spt_ggx_lambda(a, cl));
    *pdf = g1v * d / (4.0f * cv);
    return d * g1v * g1l * spt_fresnel(fmaxf(spt_dot(wv, hv), 0.0f), 1.0f, eta) / (4.0f * cv);
}
/* Samples the reflected direction wl from the visible normals of wv; returns
 * the weight f cos / pdf = F(wv.h) G1(wl), 0 if wl falls below ns. */
/* a visible microfacet normal hv of the GGX lobe about ns, seen from wv
 * (Heitz 2018) */
SPT_FN void spt_ggx_vndf(float a, const float *ns, const float *wv, float u1, float u2,
                         float *hv) {
    float tx[3], ty[3];
    spt_frame(ns, tx, ty);
    float vx = spt_dot(wv, tx), vy = spt_dot(wv, ty), vz = spt_dot(wv, ns);
    /* stretch, sample the projected hemisphere, unstretch */
    float sx = a * vx, sy = a * vy, sz = vz;
    float l = sqrtf(sx * sx + sy * sy + sz * sz);
    sx /= l; sy /= l; sz /= l;
    float lensq = sx * sx + sy * sy;
    float t1x = 1.0f, t1y = 0.0f, t1z = 0.0f;
    if (lensq > 0.0f) { float il = 1.0f / sqrtf(lensq); t1x = -sy * il; t1y = sx * il; }
    float t2x = sy * t1z - sz * t1y, t2y = sz * t1x - sx * t1z, t2z = sx * t1y - sy * t1x;
    float r = sqrtf(u1), ph = 2.0f * SPT_PI * u2;
    float p1 = r * cosf(ph), p2 = r * sinf(ph), s = 0.5f * (1.0f + sz);
    p2 = (1.0f - s) * sqrtf(fmaxf(0.0f, 1.0f - p1 * p1)) + s * p2;
    float p3 = sqrtf(fmaxf(0.0f, 1.0f - p1 * p1 - p2 * p2));
    float hx = a * (p1 * t1x + p2 * t2x + p3 * sx);
    float hy = a * (p1 * t1y + p2 * t2y + p3 * sy);
    float hz = fmaxf(0.0f, p1 * t1z + p2 * t2z + p3 * sz);
    float hl = sqrtf(hx * hx + hy * hy + hz * hz);
    for (int c = 0; c < 3; c++) hv[c] = (hx * tx[c] + hy * ty[c] + hz * ns[c]) / hl;
}

SPT_FN float spt_ggx_sample(float a, float eta, const float *ns, const float *wv, float u1,
                            float u2, float *wl) {
    float hv[3];
    spt_ggx_vndf(a, ns, wv, u1, u2, hv);
    float vh = spt_dot(wv, hv);
    for (int c = 0; c < 3; c++) wl[c] = 2.0f * vh * hv[c] - wv[c];
    float cl = spt_dot(ns, wl);
    if (!(cl > 0.0f)) return 0.0f;
    return spt_fresnel(fmaxf(vh, 0.0f), 1.0f, eta) / (1.0f + spt_ggx_lambda(a, cl));
}

/* Samples the refracted direction wt (into the side opposite ns) of the
 * visible normals of wv, from outside (index 1) into index eta: refraction
 * about h. Returns the weight f_t |cos wt| / pdf = (1 - F(wv.h)) G1(wt)
 * (Walter et al. 2007, with Heitz's visible-normal pdf), 0 if wt does not
 * cross ns. */
SPT_FN float spt_ggx_refract(float a, float eta, const float *ns, const float *wv, float u1,
                             float u2, float *wt) {
    float hv[3];
    spt_ggx_vndf(a, ns, wv, u1, u2, hv);
    float ch = spt_dot(wv, hv);
    if (!(ch > 0.0f)) return 0.0f;
    float e = 1.0f / eta, cth = sqrtf(fmaxf(0.0f, 1.0f - e * e * (1.0f - ch * ch)));
    for (int c = 0; c < 3; c++) wt[c] = -e * wv[c] + (e * ch - cth) * hv[c];
    float ct = -spt_dot(ns, wt);
    if (!(ct > 0.0f)) return 0.0f;
    return (1.0f - spt_fresnel(ch, 1.0f, eta)) / (1.0f + spt_ggx_lambda(a, ct));
}

/* Light leaving medium m at cosine c, relative to a Lambertian: what the
 * interface passes at c over its cosine-weighted mean, (1 - R(c)) / A. The
 * entering side carries the same 1 - R(c), so the boundary is reciprocal, and
 * the lobe has unit mass, so it conserves energy. */
SPT_FN float spt_exit_lobe(const float *tex, const SptMatK *m, float c) {
    float r = m->alpha > 0.0f ? spt_ggx_albedo(tex, m->e_off, c)
                              : spt_fresnel(fminf(fmaxf(c, 0.0f), 1.0f), 1.0f, m->eta);
    return (1.0f - r) * m->exit_norm;
}

/* sigma_a, sigma_s of a medium at nm */
SPT_FN void spt_medium(const SptKScene *s, const SptMatK *m, float nm, float *sa, float *ss) {
    *sa = spt_tex(s->tex, m->sa_off, 1u, 1u, 0.0f, 0.0f, nm);
    *ss = spt_tex(s->tex, m->ss_off, 1u, 1u, 0.0f, 0.0f, nm);
}

/* Free-flight distance from the sigma_t of one lane chosen uniformly. */
SPT_FN float spt_flight(const SptKScene *s, const SptMatK *m, const float *lam, float u0,
                        float u1) {
    int k = (int)(u0 * (float)SPT_NLAMBDA);
    if (k > SPT_NLAMBDA - 1) k = SPT_NLAMBDA - 1;
    float sa, ss;
    spt_medium(s, m, lam[k], &sa, &ss);
    float st = sa + ss;
    return st > 0.0f ? -logf(fmaxf(1.0f - u1, 1e-30f)) / st : 1e30f;
}

/* Offset for a point just inside a medium: s->eps, but at most a thousandth
 * of the mean free path (s->eps is sized for the scene, and a start that deep
 * would shorten the walks near the surface). */
SPT_FN float spt_medium_eps(const SptKScene *s, const SptMatK *m, const float *lam) {
    float sa, ss;
    spt_medium(s, m, lam[0], &sa, &ss);
    return sa + ss > 0.0f ? fminf(s->eps, 1e-3f / (sa + ss)) : s->eps;
}

/* Henyey-Greenstein direction about unit d. */
SPT_FN void spt_hg(float g, const float *d, float u1, float u2, float *o) {
    float ct;
    if (fabsf(g) < 1e-3f) ct = 1.0f - 2.0f * u1;
    else {
        float q = (1.0f - g * g) / (1.0f - g + 2.0f * g * u1);
        ct = (1.0f + g * g - q * q) / (2.0f * g);
    }
    ct = fminf(fmaxf(ct, -1.0f), 1.0f);
    float st = sqrtf(fmaxf(0.0f, 1.0f - ct * ct)), ph = 2.0f * SPT_PI * u2;
    float tx[3], ty[3];
    spt_frame(d, tx, ty);
    for (int c = 0; c < 3; c++) o[c] = st * cosf(ph) * tx[c] + st * sinf(ph) * ty[c] + ct * d[c];
    spt_normalize(o);
}

SPT_FN void spt_set_ray(SptRay *r, const float *o, const float *d, float tmax) {
    for (int c = 0; c < 3; c++) { r->org[c] = o[c]; r->dir[c] = d[c]; }
    r->tmin = 0.0f;
    r->tmax = tmax;
}

/* Russian roulette on the largest lane throughput (q <= qmax). Returns 0 if killed. */
SPT_FN int spt_roulette(SptPath *p, float u, float qmax) {
    float q = 0.0f;
    for (int j = 0; j < SPT_NLAMBDA; j++) q = fmaxf(q, p->T[j]);
    q = fminf(q, qmax);
    if (q >= 1.0f) return 1;
    if (u >= q) return 0;
    q = rr_grid_probability(q);
    for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] /= q;
    return 1;
}

/* ---- LightBSDF surfaces ---------------------------------------------------- */
/* Parameter order at tex[SptMatK.lb]. The base colour is the material's Kd. */
enum {
    SPT_LB_METAL, SPT_LB_ROUGH, SPT_LB_SPEC, SPT_LB_IOR, SPT_LB_B, SPT_LB_C = SPT_LB_B + 3,
    SPT_LB_COAT = SPT_LB_C + 3, SPT_LB_COAT_ROUGH, SPT_LB_COAT_IOR,
    SPT_LB_COAT_B, SPT_LB_COAT_C = SPT_LB_COAT_B + 3,
    SPT_LB_WAVE = SPT_LB_COAT_C + 3, /* the first 9 fields of LbsWave */
    SPT_LB_BRUSH = SPT_LB_WAVE + 9,  /* turns from the texture's u direction to the first length */
    SPT_LB_FINE = SPT_LB_BRUSH + 1,  /* the last two fields of LbsWave */
    SPT_LB_FILM = SPT_LB_FINE + 2,  /* thin film on the base: weight, index, thickness in nm */
    SPT_LB_N = SPT_LB_FILM + 3
};
typedef char spt_record_layout[(int)SPT_LB_N == (int)SPT_GR_BASEW ? 1 : -1]; /* the graph record continues it */
typedef struct SptLb {
    LbsParams p;
    LbParams q;   /* at the path's wavelengths */
    LbsWave w;
    float nm[3], tx[3], ty[3], ns[3];
    LbV v;        /* towards the viewer, local frame */
    LbsWaveCache cache;
    int one;      /* one wavelength in every lane */
} SptLb;

/* A film on glass decides where a path goes, so it needs one wavelength per path; elsewhere it is a colour. */
SPT_FN int spt_collapse_lb(SptPath *p, const float *t, const float *g) {
    if (p->mono) return 0;
    int film = g && g[SPT_GR_TRANS] > 0.0f && t[SPT_LB_FILM] > 0.0f && t[SPT_LB_FILM + 2] > 0.0f;
    if (!film && !sp_sellmeier_on(t + SPT_LB_B) && !sp_sellmeier_on(t + SPT_LB_COAT_B)) return 0;
    p->mono = 1u;
    p->T[0] *= 3.0f;
    p->T[1] = p->T[2] = 0.0f;
    return 1;
}

/* Turn the frame (tx, ty) about ns so that tx is the brush direction: du projected, then turned. */
SPT_FN void spt_lb_brush(const float *ns, const float *du, float turns, float *tx, float *ty) {
    float t[3], b[3], d = spt_dot(du, ns);
    for (int c = 0; c < 3; c++) t[c] = du[c] - d * ns[c];
    d = sqrtf(spt_dot(t, t));
    if (!(d > 1e-6f * sqrtf(spt_dot(du, du)))) return; /* no direction: keep the frame */
    for (int c = 0; c < 3; c++) t[c] /= d;
    spt_cross(b, ns, t);
    float cs = cosf(2.0f * SPT_PI * turns), sn = sinf(2.0f * SPT_PI * turns);
    for (int c = 0; c < 3; c++) tx[c] = cs * t[c] + sn * b[c];
    spt_cross(ty, ns, tx);
}
/* Direction of the texture's u in a triangle; zero without texture coordinates. */
SPT_FN void spt_tri_du(const SptKScene *s, uint32_t tri, float *du) {
    const float *v = s->verts + tri * 9u, *t = s->uvs + tri * 6u;
    float dv1 = t[3] - t[1], dv2 = t[5] - t[1], det = (t[2] - t[0]) * dv2 - dv1 * (t[4] - t[0]);
    for (int c = 0; c < 3; c++)
        du[c] = fabsf(det) > 1e-12f ? ((v[3 + c] - v[c]) * dv2 - (v[6 + c] - v[c]) * dv1) / det : 0.0f;
}

/* t: the parameters; g: the hit's record if a graph wrote them, else null.
 * one: a dispersive evaluation, which uses wavelength 0 in every lane.
 * du: the texture's u direction, for a brushed surface; may be null. */
SPT_FN void spt_lb_init(const float *t, const float *g, int one, const float *kd, const float *lam,
                        const float *ns, const float *dir, const float *du, SptLb *b) {
    LbsParams zero = {0};
    b->p = zero;
    b->one = one;
    b->p.base_weight = g ? g[SPT_GR_BASEW] : 1.0f;
    b->p.subsurface_weight = g ? g[SPT_GR_SSW] : 0.0f;
    b->p.base_metalness = t[SPT_LB_METAL];
    b->p.specular_roughness = t[SPT_LB_ROUGH];
    b->p.specular_weight = t[SPT_LB_SPEC];
    b->p.specular_ior = t[SPT_LB_IOR];
    b->p.coat_weight = t[SPT_LB_COAT];
    b->p.coat_color[0] = 1.0f; /* flat: an untinted coat */
    b->p.coat_roughness = t[SPT_LB_COAT_ROUGH];
    b->p.coat_ior = t[SPT_LB_COAT_IOR];
    for (int c = 0; c < 3; c++) {
        b->p.specular_b[c] = t[SPT_LB_B + c];
        b->p.specular_c[c] = t[SPT_LB_C + c];
        b->p.coat_b[c] = t[SPT_LB_COAT_B + c];
        b->p.coat_c[c] = t[SPT_LB_COAT_C + c];
        b->nm[c] = lam[c];
        b->ns[c] = ns[c];
    }
    b->p.film_weight = t[SPT_LB_FILM]; b->p.film_ior = t[SPT_LB_FILM + 1];
    b->p.film_thickness = t[SPT_LB_FILM + 2];
    const float *u = t + SPT_LB_WAVE;
    LbsWave w = {u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], t[SPT_LB_FINE], t[SPT_LB_FINE + 1]};
    b->w = w;
    lbs_lane_params(&b->p, b->nm, &b->q);
    if (g && (g[SPT_GR_STACK+1] > 0 || g[SPT_GR_COAT_STACK+1] > 0))
        for (int j=0; j<4; ++j) {
            b->q.film.layers.n[j] = g[SPT_GR_STACK+2*j];
            b->q.film.layers.d[j] = g[SPT_GR_STACK+2*j+1];
            b->q.coat_layers.n[j] = g[SPT_GR_COAT_STACK+2*j];
            b->q.coat_layers.d[j] = g[SPT_GR_COAT_STACK+2*j+1];
        }
    if (w.wave_weight > 0.0f || w.coat_wave_weight > 0.0f) for (int c = 0; c < 3; c++) b->q.film_nm[c] = 0.0f; /* not with diffraction */
    for (int c = 0; c < 3; c++) {
        b->q.base_color[c] = kd[c];
        if (g) {
            b->q.metal_n[c] = g[SPT_GR_METAL_N + (one ? 0 : c)];
            b->q.metal_k[c] = g[SPT_GR_METAL_K + (one ? 0 : c)];
            b->q.coat_color[c] = g[SPT_GR_COATC + (one ? 0 : c)];
            b->q.subsurface_color[c] = g[SPT_GR_SSC + (one ? 0 : c)];
        }
    }
    spt_frame(ns, b->tx, b->ty);
    if (du && (w.correlation_length_v_nm > 0.0f || w.coat_correlation_length_v_nm > 0.0f))
        spt_lb_brush(ns, du, t[SPT_LB_BRUSH], b->tx, b->ty);
    b->v = lb_normalize(lb_v(-spt_dot(dir, b->tx), -spt_dot(dir, b->ty), -spt_dot(dir, ns)));
    for (int k = 0; k < LBS_WL_WAYS; k++) b->cache.out.e[k].s = b->cache.in.e[k].s = 0.0f;
    b->cache.out.next = b->cache.in.next = 0u;
}

/* f |cos| per lane without the delta part, and the sampling density, for local wi. */
SPT_FN float spt_lb_eval_local(SptLb *b, LbV wi, float *f) {
    LbState st;
    f[0] = f[1] = f[2] = 0.0f;
    if (!(wi.z > 0.0f) || !lb_prepare(&b->q, b->v, &st)) return 0.0f;
    float pdf = lb_eval_terms_mode(&st, wi, f, 0, 1, 1);
    return lbs_wave_terms_prepared(&b->p, b->w, b->v, wi, b->nm, f, 0, pdf, &b->q, &b->cache);
}

SPT_FN float spt_lb_eval(SptLb *b, const float *wi, float *f) {
    return spt_lb_eval_local(b, lb_v(spt_dot(wi, b->tx), spt_dot(wi, b->ty), spt_dot(wi, b->ns)), f);
}

/* Glass: transmission parameters of the record g on top of spt_lb_init. b->v
 * stays on the viewer's side; the functions below pass an inside view on. */
SPT_FN void spt_lb_glass(SptLb *b, const float *g, int one, int thin) {
    b->q.transmission_weight = g[SPT_GR_TRANS];
    b->q.transmission_depth = g[SPT_GR_TDEPTH];
    for (int c = 0; c < 3; c++) b->q.transmission_color[c] = g[SPT_GR_TRANSC + (one ? 0 : c)];
    b->q.thin_walled = thin;
    b->q.compensate = 1;
}

/* f |cos| and the density for wi in the viewer's frame, on either side */
SPT_FN float spt_lb_glass_eval(const SptLb *b, int inside, LbV wi, float *f) {
    LbState st;
    LbV v = b->v;
    if (inside) v.z = -v.z;
    f[0] = f[1] = f[2] = 0.0f;
    if (wi.z == 0.0f || !lb_prepare(&b->q, v, &st)) return 0.0f;
    return lb_eval_terms_mode(&st, wi, f, 0, 1, 1);
}

/* lb_sample_mode with out->wi in the viewer's frame */
SPT_FN int spt_lb_glass_draw(const SptLb *b, int inside, float u, float x, float y, float z, float seed,
                             LbSample *out) {
    LbV v = b->v;
    if (inside) v.z = -v.z;
    if (!lb_sample_mode(&b->q, 1, v, u, x, y, z, (uint32_t)(seed * 16777216.0f), out)) return 0;
    if (inside) out->wi.z = -out->wi.z;
    return 1;
}

/* The absorption of glass, as OpenPBR has it: Beer's law gives transmission_color after
 * transmission_depth by absorption and scattering together. shift: in units of 1 / depth,
 * so that the least of red, green and blue is not negative */
SPT_FN float spt_glass_sigma(float colour, float depth, float scatter, float shift) {
    if (shift == SPT_DIRECT_SIGMA) return colour;
    if (!(depth > 0.0f)) return 0.0f; /* the surface tints instead */
    float s = -logf(fminf(fmaxf(colour, 1e-3f), 1.0f)) / depth;
    return fmaxf(s + (shift - scatter) / depth, 0.0f);
}

/* A direction of the opaque surface, as lb_sample_mode's coat, base and diffuse
 * lobes and lbs_wave_sample's wave lobes pick it. Returns 0 if absorbed, 1 for
 * a local direction *l still to be evaluated, 2 for the mirror part, whose
 * weight[] is complete. */
/* ---- SPT_GR_LOBE ----------------------------------------------------------
 * MaterialX's formulas (genglsl), as in ../mtlxrender/bsdf.c; graph sheen albedos: spt_graph.c. */
SPT_FN float spt_conty_albedo(float nv, float r) {
    float a = 13.673f - 68.78018f * nv + (799.08825f - 905.00061f * nv) * r + 60.28956f * nv * nv + 1086.96473f * r * r;
    float b = 1.0f + 61.57746f * nv + (442.78211f + 2597.49308f * nv) * r + 121.81241f * nv * nv + 3045.55075f * r * r;
    return fminf(fmaxf(a / b, 1e-4f), 1.0f);
}
SPT_FN void spt_zeltner_ltc(float x, float y, float *a, float *b) {
    *a = (2.58126f * x + 0.813703f * y) * y / (1.0f + 0.310327f * x * x + 2.60994f * x * y);
    *b = sqrtf(fmaxf(0.0f, 1.0f - x)) * (y - 1.0f) * y * y * y /
         (0.0000254053f + 1.71228f * x - 1.71506f * x * y + 1.34174f * y * y);
}
/* Smith's Lambda + 1/2, times |w.z|, for the widths ax, ay. */
SPT_FN float spt_aniso_len(float ax, float ay, LbV w) {
    return 0.5f * sqrtf(ax * ax * w.x * w.x + ay * ay * w.y * w.y + w.z * w.z);
}
/* GGX's directional albedo for white, E(w; ax, ay), for the compensation of SPT_LOBE_ANISO:
 * table[z][azimuth][ax][ay] over the stretched direction (ax x, ay y, z), in which E is smooth,
 * then its cosine-weighted mean per (ax, ay). spt_host.c fills it, 0.011 too high: above the largest
 * interpolation error, so that a white metal never returns more than it receives. */
#define SPT_AE_Z 16
#define SPT_AE_P 3
#define SPT_AE_A 8
#define SPT_AE_N (SPT_AE_Z * SPT_AE_P * SPT_AE_A * SPT_AE_A)
SPT_FN float spt_aniso_albedo(const float *e, float ax, float ay, LbV w) {
    float x = fabsf(ax * w.x), y = fabsf(ay * w.y), z = fmaxf(w.z, 0.0f);
    float q[4] = {z / sqrtf(x * x + y * y + z * z + 1e-20f) * (float)(SPT_AE_Z - 1),
                  atan2f(y, x + 1e-20f) * (2.0f / SPT_PI) * (float)(SPT_AE_P - 1),
                  fminf(ax, 1.0f) * (float)(SPT_AE_A - 1), fminf(ay, 1.0f) * (float)(SPT_AE_A - 1)};
    const int n[4] = {SPT_AE_Z, SPT_AE_P, SPT_AE_A, SPT_AE_A};
    int k[4];
    for (int i = 0; i < 4; i++) {
        k[i] = (int)q[i] < n[i] - 2 ? (int)q[i] : n[i] - 2;
        q[i] -= (float)k[i];
    }
    float r = 0.0f;
    for (int c = 0; c < 16; c++) {
        float t = 1.0f;
        int at = 0;
        for (int i = 0; i < 4; i++) {
            int up = (c >> i) & 1;
            t *= up ? q[i] : 1.0f - q[i];
            at = at * n[i] + k[i] + up;
        }
        r += t * e[at];
    }
    return fminf(r, 1.0f);
}
SPT_FN float spt_aniso_mean(const float *e, float ax, float ay) {
    float a = fminf(ax, 1.0f) * (float)(SPT_AE_A - 1), b = fminf(ay, 1.0f) * (float)(SPT_AE_A - 1);
    int i = (int)a < SPT_AE_A - 2 ? (int)a : SPT_AE_A - 2, j = (int)b < SPT_AE_A - 2 ? (int)b : SPT_AE_A - 2;
    a -= (float)i;
    b -= (float)j;
    e += SPT_AE_N + i * SPT_AE_A + j;
    return (1.0f - a) * ((1.0f - b) * e[0] + b * e[1]) + a * ((1.0f - b) * e[SPT_AE_A] + b * e[SPT_AE_A + 1]);
}
/* ---- SPT_LOBE_HAIR: Chiang et al. 2016, as MaterialX's chiang_hair_bsdf ----
 * x is the fibre, z the normal. Without the 1/pi that genglsl marks as a deviation from the
 * specification, so that a fibre that absorbs nothing returns all the light. */
SPT_FN float spt_hair_log_i0(float x) {
    if (x > 12.0f) return x - 0.5f * logf(2.0f * SPT_PI * x) + logf(1.0f + (0.125f + 0.0703125f / x) / x);
    float t = 1.0f, s = 1.0f;
    for (int k = 1; k <= 20; k++) { t *= 0.25f * x * x / (float)(k * k); s += t; }
    return logf(s);
}
/* longitudinal: a density over sin(theta_i) */
SPT_FN float spt_hair_m(float si, float ci, float so, float co, float v) {
    float r = 1.0f / v;
    return expf(spt_hair_log_i0(fabsf(ci * co) * r) - si * so * r - r - logf(v * (1.0f - expf(-2.0f * r))));
}
SPT_FN float spt_hair_cdf(float x, float s) { return 1.0f / (1.0f + expf(-x / s)); }
/* azimuthal: a density over the difference d from the lobe's centre */
SPT_FN float spt_hair_n(float d, float s) {
    d -= 2.0f * SPT_PI * floorf(d / (2.0f * SPT_PI) + 0.5f);
    float f = expf(-fabsf(d) / s);
    return f / (s * (1.0f + f) * (1.0f + f)) / (2.0f * spt_hair_cdf(SPT_PI, s) - 1.0f);
}
typedef struct SptHair {
    float so, co, az;           /* the view's inclination and azimuth */
    float phi[3], v[3], s[3];   /* centre, longitudinal variance and azimuthal scale of R, TT, TRT */
    float st[3], ct[3];         /* cuticle tilt */
    float a[4][3], pick[4];     /* attenuation of R, TT, TRT and the rest; probabilities */
} SptHair;
SPT_FN void spt_hair_init(const SptLb *b, const float *g, SptHair *h) {
    h->so = fminf(fmaxf(b->v.x, -1.0f), 1.0f);
    h->co = sqrtf(fmaxf(0.0f, 1.0f - h->so * h->so));
    h->az = atan2f(b->v.z, b->v.y);
    const float go = h->az - 0.5f * SPT_PI, eta = fmaxf(g[SPT_LB_IOR], 1.0001f);
    float ep = sqrtf(fmaxf(eta * eta - h->so * h->so, 0.0f)) / fmaxf(h->co, 1e-6f);
    float sg = fminf(fmaxf(sinf(go) / ep, -1.0f), 1.0f), gt = asinf(sg);
    float len = 2.0f * sqrtf(1.0f - sg * sg) / sqrtf(1.0f - h->so * h->so / (eta * eta));
    float f = spt_fresnel(h->co * cosf(go), 1.0f, eta), sum = 0.0f;
    const float tilt = (g[SPT_GR_HAIR_TILT] - 0.5f) * SPT_PI;
    const float vs[6] = {g[SPT_GR_AX], g[SPT_LB_ROUGH], g[SPT_GR_TDEPTH], g[SPT_GR_AY], g[SPT_LB_COAT_ROUGH], g[SPT_GR_TSCAT]};
    for (int p = 0; p < 3; p++) {
        h->phi[p] = 2.0f * (float)p * gt - 2.0f * go + (float)p * SPT_PI;
        h->v[p] = fminf(fmaxf(vs[p], 0.001f), 1.0f);
        h->s[p] = 0.626657f * fminf(fmaxf(vs[3 + p], 0.001f), 1.0f);
        h->st[p] = sinf((2.0f - 3.0f * (float)p) * tilt);
        h->ct[p] = cosf((2.0f - 3.0f * (float)p) * tilt);
    }
    for (int p = 0; p < 4; p++) h->pick[p] = 0.0f;
    for (int c = 0; c < 3; c++) {
        const int k = b->one ? 0 : c;
        float t = powf(fminf(fmaxf(g[SPT_GR_HAIR_T + k], 1e-6f), 1.0f), len), trt = g[SPT_GR_HAIR_TRT + k];
        float tt = (1.0f - f) * (1.0f - f) * t;
        h->a[0][c] = f * b->q.base_color[c];
        h->a[1][c] = tt * g[SPT_GR_HAIR_TT + k];
        h->a[2][c] = tt * t * f * trt;
        h->a[3][c] = tt * t * f * t * f / fmaxf(1.0f - t * f, 1e-6f) * trt;
        for (int p = 0; p < 4; p++) { h->pick[p] += h->a[p][c]; sum += h->a[p][c]; }
    }
    for (int p = 0; p < 4; p++) h->pick[p] = sum > 0.0f ? h->pick[p] / sum : 0.0f;
}
/* f |cos| and the density at l on either side */
SPT_FN float spt_hair_eval(const SptHair *h, LbV l, float *f) {
    float si = fminf(fmaxf(l.x, -1.0f), 1.0f), ci = sqrtf(fmaxf(0.0f, 1.0f - si * si));
    float phi = atan2f(l.z, l.y) - h->az, pdf = 0.0f;
    f[0] = f[1] = f[2] = 0.0f;
    for (int p = 0; p < 4; p++) {
        const int k = p < 3 ? p : 2;
        float n = p < 3 ? spt_hair_n(phi - h->phi[k], h->s[k]) : 0.5f / SPT_PI;
        float st = p < 3 ? h->st[k] : 0.0f, ct = p < 3 ? h->ct[k] : 1.0f;
        float m = spt_hair_m(si * ct + ci * st, ci * ct - si * st, h->so, h->co, h->v[k]);
        /* drawn with the view tilted instead, which keeps the density normalized */
        pdf += h->pick[p] * n * (st == 0.0f ? m : spt_hair_m(si, ci, h->so * ct + h->co * st, h->co * ct - h->so * st, h->v[k]));
        for (int c = 0; c < 3; c++) f[c] += m * n * h->a[p][c];
    }
    return pdf;
}
SPT_FN LbV spt_hair_draw(const SptHair *h, float u, float x, float y, float z) {
    int p = 0;
    while (p < 3 && u >= h->pick[p]) u -= h->pick[p++];
    const int k = p < 3 ? p : 2;
    float st = p < 3 ? h->st[k] : 0.0f, ct = p < 3 ? h->ct[k] : 1.0f, v = h->v[k];
    float so = h->so * ct + h->co * st, co = fabsf(h->co * ct - h->so * st);
    float c = 1.0f + v * logf(fmaxf(x + (1.0f - x) * expf(-2.0f / v), 1e-30f)), sp, cp;
    c = fminf(fmaxf(c, -1.0f), 1.0f);
    lb_sincos_turn(y, &sp, &cp);
    float si = fminf(fmaxf(sqrtf(fmaxf(0.0f, 1.0f - c * c)) * cp * co - c * so, -1.0f), 1.0f);
    float phi = 2.0f * SPT_PI * z;
    if (p < 3) {
        float s = h->s[k], lo = spt_hair_cdf(-SPT_PI, s);
        float q = fminf(fmaxf(lo + z * (1.0f - 2.0f * lo), 1e-7f), 0.9999999f);
        phi = h->phi[k] + fminf(fmaxf(-s * logf(1.0f / q - 1.0f), -SPT_PI), SPT_PI);
    }
    float ci = sqrtf(fmaxf(0.0f, 1.0f - si * si));
    return lb_v(si, ci * cosf(h->az + phi), ci * sinf(h->az + phi));
}
/* f |cos| for unit colour and the density at local l, for the record g; v = b->v. */
SPT_FN float spt_lobe_value(const SptLb *b, const float *g, LbV l, float *pdf, float *voh) {
    const float lobe = g[SPT_GR_LOBE], nv = fminf(fmaxf(b->v.z, 1e-4f), 1.0f);
    *pdf = 0.0f;
    *voh = 1.0f;
    if (lobe == SPT_LOBE_TRANSLUCENT) return *pdf = fmaxf(-l.z, 0.0f) / SPT_PI;
    if (!(l.z > 0.0f)) return 0.0f;
    if (lobe == SPT_LOBE_CONTY) {
        LbV h = lb_normalize(lb_v(b->v.x + l.x, b->v.y + l.y, b->v.z + l.z));
        float r = fmaxf(g[SPT_LB_ROUGH], 0.005f), s2 = h.x * h.x + h.y * h.y;
        *pdf = 0.5f / SPT_PI;
        return (2.0f + 1.0f / r) * powf(s2, 0.5f / r) / (2.0f * SPT_PI) / (4.0f * (l.z + nv - l.z * nv)) * l.z /
               spt_conty_albedo(nv, r);
    }
    if (lobe == SPT_LOBE_ZELTNER) {
        float a, c, t = sqrtf(b->v.x * b->v.x + b->v.y * b->v.y);
        float x = t > 1e-6f ? b->v.x / t : 1.0f, y = t > 1e-6f ? b->v.y / t : 0.0f;
        spt_zeltner_ltc(nv, fminf(fmaxf(g[SPT_LB_ROUGH], 0.01f), 1.0f), &a, &c);
        float wx = a * (l.x * x + l.y * y) + c * l.z, wy = a * (l.y * x - l.x * y);
        float q = a / (wx * wx + wy * wy + l.z * l.z);
        return *pdf = l.z / SPT_PI * q * q;
    }
    const float ax = g[SPT_GR_AX], ay = g[SPT_GR_AY]; /* SPT_LOBE_ANISO */
    LbV h = lb_normalize(lb_v(b->v.x + l.x, b->v.y + l.y, b->v.z + l.z));
    float hx = h.x / ax, hy = h.y / ay, d = hx * hx + hy * hy + h.z * h.z;
    float D = 1.0f / (SPT_PI * ax * ay * d * d), sv = spt_aniso_len(ax, ay, b->v), sl = spt_aniso_len(ax, ay, l);
    *voh = fminf(fmaxf(lb_dot(b->v, h), 0.0f), 1.0f);
    *pdf = D / (4.0f * (sv + 0.5f * b->v.z));       /* visible normals: D G1 / (4 v.z) */
    return D * l.z / (4.0f * (b->v.z * sl + l.z * sv)); /* D G2 / (4 v.z), height-correlated */
}
/* e: the albedo table, for SPT_LOBE_ANISO */
SPT_FN float spt_lobe_eval(const SptLb *b, const float *g, const float *e, LbV l, float *f) {
    if (g[SPT_GR_LOBE] == SPT_LOBE_HAIR) {
        SptHair h;
        spt_hair_init(b, g, &h);
        return spt_hair_eval(&h, l, f);
    }
    float pdf, voh, x = spt_lobe_value(b, g, l, &pdf, &voh);
    for (int c = 0; c < 3; c++)
        f[c] = x * (g[SPT_GR_LOBE] == SPT_LOBE_ANISO ? lb_schlick(lb_clamp01(b->q.base_color[c]), voh) : b->q.base_color[c]);
    if (g[SPT_GR_LOBE] == SPT_LOBE_ANISO && l.z > 0.0f) {
        /* the light that single scattering loses, 1 - E(v), over (1 - E(l)) cos (Kulla and
         * Conty 2017), with the colour of Schlick's mean over several bounces */
        const float ax = g[SPT_GR_AX], ay = g[SPT_GR_AY], lost = 1.0f - spt_aniso_albedo(e, ax, ay, b->v);
        const float mean = spt_aniso_mean(e, ax, ay);
        float ms = mean < 1.0f ? lost * (1.0f - spt_aniso_albedo(e, ax, ay, l)) / (1.0f - mean) * l.z / SPT_PI : 0.0f;
        for (int c = 0; c < 3; c++) {
            float fa = (1.0f + 20.0f * lb_clamp01(b->q.base_color[c])) / 21.0f;
            f[c] += ms * fa * fa * mean / (1.0f - fa * (1.0f - mean));
        }
        pdf = (1.0f - lost) * pdf + lost * l.z / SPT_PI;
    }
    return pdf;
}
SPT_FN int spt_lobe_draw(const SptLb *b, const float *g, const float *e, float u, float x, float y, float w, LbSample *o) {
    const float lobe = g[SPT_GR_LOBE];
    float sp, cp, r = sqrtf(x), z = sqrtf(fmaxf(0.0f, 1.0f - x));
    lb_sincos_turn(y, &sp, &cp);
    LbV l = lb_v(r * cp, r * sp, z);                  /* cosine */
    if (lobe == SPT_LOBE_TRANSLUCENT) l.z = -z;
    else if (lobe == SPT_LOBE_CONTY) {                /* uniform */
        z = 1.0f - x;
        r = sqrtf(fmaxf(0.0f, x * (2.0f - x)));
        l = lb_v(r * cp, r * sp, z);
    } else if (lobe == SPT_LOBE_ZELTNER) {
        float a, c, t = sqrtf(b->v.x * b->v.x + b->v.y * b->v.y);
        float ex = t > 1e-6f ? b->v.x / t : 1.0f, ey = t > 1e-6f ? b->v.y / t : 0.0f;
        spt_zeltner_ltc(fminf(fmaxf(b->v.z, 1e-4f), 1.0f), fminf(fmaxf(g[SPT_LB_ROUGH], 0.01f), 1.0f), &a, &c);
        float wx = (l.x - l.z * c) / a, wy = l.y / a;
        l = lb_normalize(lb_v(wx * ex - wy * ey, wx * ey + wy * ex, l.z));
    } else if (lobe == SPT_LOBE_HAIR) {
        SptHair h;
        spt_hair_init(b, g, &h);
        l = spt_hair_draw(&h, u, x, y, w);
    } else if (u >= 1.0f - spt_aniso_albedo(e, g[SPT_GR_AX], g[SPT_GR_AY], b->v)) {
        /* visible normals (Dupuy and Benyoub 2023): a cap of the sphere around the stretched v */
        const float ax = g[SPT_GR_AX], ay = g[SPT_GR_AY];
        LbV s = lb_normalize(lb_v(ax * b->v.x, ay * b->v.y, b->v.z));
        z = (1.0f - x) * (1.0f + s.z) - s.z;
        r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
        LbV h = lb_normalize(lb_v(ax * (r * cp + s.x), ay * (r * sp + s.y), fmaxf(z + s.z, 0.0f)));
        float d = 2.0f * lb_dot(b->v, h);
        l = lb_normalize(lb_v(d * h.x - b->v.x, d * h.y - b->v.y, d * h.z - b->v.z));
    }
    o->wi = l;
    o->delta = 0;
    o->transmitted = l.z < 0.0f;
    o->pdf = spt_lobe_eval(b, g, e, l, o->weight);
    if (!(o->pdf > 0.0f)) return 0;
    for (int c = 0; c < 3; c++) o->weight[c] /= o->pdf;
    return 1;
}

/* A polished surface (SPT_GF_POLISH) has a sharp lobe and others in one point. For spt_light.h a
 * bounce there counts as one by a mirror if its half vector lies in the sharp lobe:
 * tan^2 < SPT_POLISH_T alpha^2, which holds T / (1 + T) of a GGX lobe. That is symmetric in the
 * two directions, so a path has the same bounces of that kind from both of its ends. */
#define SPT_POLISH_T 16.0f
#define SPT_POLISH_ROUGH 0.3f
/* alphas of the sharp lobes (0: not sharp), specular and coat; returns the larger */
SPT_FN float spt_polish_alpha(const SptLb *b, float a[2]) {
    a[0] = b->q.specular_roughness < SPT_POLISH_ROUGH && (b->q.base_metalness > 0.0f || b->q.specular_weight > 0.0f)
               ? lb_alpha(b->q.specular_roughness) : 0.0f;
    a[1] = b->q.coat_roughness < SPT_POLISH_ROUGH && b->q.coat_weight > 0.0f ? lb_alpha(b->q.coat_roughness) : 0.0f;
    return fmaxf(a[0], a[1]);
}
SPT_FN int spt_polished(const SptLb *b, LbV l) {
    float a[2], x = b->v.x + l.x, y = b->v.y + l.y, z = b->v.z + l.z, m = spt_polish_alpha(b, a);
    return m > 0.0f && x * x + y * y < SPT_POLISH_T * m * m * z * z;
}
/* Draws such a bounce: a half vector by D cos of a sharp lobe, cut off where spt_polished ends.
 * Returns the density per solid angle, 0: none. */
SPT_FN float spt_polish_draw(const SptLb *b, float u, float x, float y, LbV *l) {
    float a[2], sp, cp, p = 0.0f, m = spt_polish_alpha(b, a);
    if (!(m > 0.0f)) return 0.0f;
    const int k = a[0] > 0.0f && a[1] > 0.0f ? u >= 0.5f : a[1] > 0.0f;
    const float cut = SPT_POLISH_T * m * m, q = cut / (a[k] * a[k]), e = x * q / (1.0f + q);
    const float t2 = fminf(a[k] * a[k] * e / (1.0f - e), cut), c = 1.0f / sqrtf(1.0f + t2), r = sqrtf(t2) * c;
    lb_sincos_turn(y, &sp, &cp);
    const LbV h = lb_v(r * cp, r * sp, c);
    const float vh = lb_dot(b->v, h);
    if (!(vh > 0.0f)) return 0.0f;
    *l = lb_normalize(lb_v(2.0f * vh * h.x - b->v.x, 2.0f * vh * h.y - b->v.y, 2.0f * vh * h.z - b->v.z));
    if (!(l->z > 0.0f)) return 0.0f;
    for (int j = 0; j < 2; j++) {
        if (!(a[j] > 0.0f)) continue;
        const float a2 = a[j] * a[j], g = 1.0f + t2 / a2;
        p += (a2 + cut) / (cut * SPT_PI * a2 * c * c * c * g * g);
    }
    return p * (a[0] > 0.0f && a[1] > 0.0f ? 0.5f : 1.0f) / (4.0f * vh);
}
SPT_FN int spt_lb_draw(SptLb *b, float u, float x, float y, float z, LbV *l, float *weight) {
    LbState st;
    float t = lbs_wave_pick(&b->p, lbs_wave_mix(&b->p, b->w, b->v));
    if (u >= 1.0f - t) {
        u = (u - (1.0f - t)) / t;
        if (u >= 0.5f) return lbs_wave_draw(&b->p, b->w, b->v, x, y, z, b->nm, l, &b->cache);
        *l = lb_v(-b->v.x, -b->v.y, b->v.z);
        lbs_wave_terms_prepared(&b->p, b->w, b->v, *l, b->nm, 0, weight, 0.0f, &b->q, &b->cache);
        for (int c = 0; c < 3; c++) weight[c] /= 0.5f * t;
        return 2;
    }
    u /= 1.0f - t;
    if (!lb_prepare(&b->q, b->v, &st)) return 0;
    float pc = st.prob[LB_COAT], ps = pc + st.prob[LB_SPEC];
    if (u >= ps && st.prob[LB_UP] > 0.0f) {
        float r = sqrtf(x), sp, cp;
        lb_sincos_turn(y, &sp, &cp);
        *l = lb_v(r * cp, r * sp, sqrtf(fmaxf(0.0f, 1.0f - x)));
        return 1;
    }
    *l = lb_reflect(st.v, lb_half(u < pc ? st.ac : st.a, st.v, x, y));
    if (!(l->z > 0.0f)) return 0;
    *l = lb_normalize(*l);
    return 1;
}

#include "spt_graph.h"

/* ---- kernels --------------------------------------------------------------- */
SPT_FN float *spt_med(const SptKScene *s, uint32_t i) {
    if (!s->glass || !s->rec) return (float *)0;
    return s->rec + (size_t)s->w * s->h * SPT_GR_N + (size_t)i * SPT_MED_N;
}

/* The index of medium k of a stack; 1 for k < 0, air. */
SPT_FN float spt_med_ior(const float *md, int k) { return k < 0 ? 1.0f : md[2 + SPT_MED_W * k]; }

SPT_FN uint32_t spt_med_prio(const SptKScene *s, uint32_t mat) { return s->mats[mat].g_flags >> 16; }

/* The entry, other than skip, that is there: of the highest priority, the latest entered. */
SPT_FN int spt_med_top(const SptKScene *s, const float *md, int skip) {
    int best = -1;
    uint32_t at = 0u;
    for (int k = 0; k < (int)md[0]; k++) {
        uint32_t p = spt_med_prio(s, (uint32_t)md[1 + SPT_MED_W * k]);
        if (k != skip && p >= at) { best = k; at = p; }
    }
    return best;
}

/* The radiance a path brings to the camera from the medium it is in: (n camera / n there)^2,
 * since radiance over the squared index is what a refraction preserves. */
SPT_FN float spt_med_scale(const SptKScene *s, const float *md) {
    if (!md) return 1.0f;
    float q = spt_med_ior(s->cam_med, spt_med_top(s, s->cam_med, -1)) / spt_med_ior(md, spt_med_top(s, md, -1));
    return q * q;
}

/* A colour below 0 is not known yet: -1 - v holds the estimate v (host_glass_tables). */
SPT_FN float spt_med_value(float v) { return fmaxf(v < 0.0f ? -1.0f - v : v, 0.0f); }

SPT_FN void spt_med_sigma(const SptKScene *s, const float *md, float sigma[3]) {
    int k = spt_med_top(s, md, -1);
    for (int j = 0; j < 3; j++) sigma[j] = k < 0 ? 0.0f : spt_med_value(md[3 + SPT_MED_W * k + j]);
}

/* The scattering coefficients at lanes 0-2 of the medium on top; its material + 1, or 0 if it does not scatter. */
SPT_FN uint32_t spt_med_scatter(const SptKScene *s, const float *md, const float *lam, float ss[3]) {
    const int k = md && s->scatter ? spt_med_top(s, md, -1) : -1;
    const uint32_t mat = k < 0 ? 0u : (uint32_t)md[1 + SPT_MED_W * k];
    if (k < 0 || !s->mats[mat].ss_off) return 0u;
    for (int j = 0; j < 3; j++) ss[j] = spt_tex(s->tex, s->mats[mat].ss_off, 1u, 1u, 0.0f, 0.0f, lam[j]);
    return mat + 1u;
}

/* The stretch ending on triangle tri leaves the medium on top, whose colour is not known yet:
 * the surface there has it, so the flight step applies nothing and the surface step this colour.
 * Every stretch is absorbed by exactly one of the two (the Lean model: MediaAbsorb.lean). */
SPT_FN int spt_med_leaving(const SptKScene *s, const float *md, uint32_t tri, const float *dir) {
    const int k = spt_med_top(s, md, -1);
    if (k < 0 || !(md[3 + SPT_MED_W * k] < 0.0f) || (uint32_t)md[1 + SPT_MED_W * k] != s->mat[tri]) return 0;
    if (s->mats[s->mat[tri]].g_flags & SPT_GF_LOBE) return 0; /* its surface step keeps no media */
    SptSurf sp;
    spt_surf(s, tri, 0.0f, 0.0f, &sp);
    return spt_dot(sp.ng, dir) > 0.0f;
}

/* The flight step of a stretch of length t: it absorbs by the colour held for the medium on top
 * (sigma), unless the surface at its end does. */
SPT_FN void spt_med_flight(float *T, const float *sigma, int leaving, float t) {
    for (int j = 0; j < 3; j++) if (!leaving && sigma[j] > 0.0f) T[j] *= expf(-sigma[j] * t);
}

/* The surface step, at a surface of colour sig that leaves entry left (-1: none): the camera's or
 * lamp's medium learns its colour here, and the stretch is absorbed by it if the flight step did
 * not. spt_media_check replays both against the Lean model. */
SPT_FN void spt_med_learn(float *md, int left, int leaving, const float *sig, float *sigma, float *T, float t) {
    if (left < 0) return;
    const int learn = md[3 + SPT_MED_W * left] < 0.0f;
    for (int j = 0; j < 3; j++) {
        if (learn) md[3 + SPT_MED_W * left + j] = sig[j];
        if (leaving) { sigma[j] = sig[j]; T[j] *= expf(-sig[j] * t); }
    }
}

/* Enters medium mat (k < 0), or leaves entry k. A medium beyond SPT_MED_MAX is not recorded. */
SPT_FN void spt_med_cross(float *md, int k, uint32_t mat, float ior, const float sigma[3]) {
    int n = (int)md[0];
    if (k < 0) {
        if (n >= SPT_MED_MAX) {
            md[SPT_MED_NOTE] = (float)((uint32_t)md[SPT_MED_NOTE] | SPT_NOTE_DEEP);
            return;
        }
        float *e = md + 1 + SPT_MED_W * n;
        e[0] = (float)mat;
        e[1] = ior;
        for (int j = 0; j < 3; j++) e[2 + j] = sigma[j];
        md[0] = (float)(n + 1);
    } else {
        for (int a = 1 + SPT_MED_W * k; a < 1 + SPT_MED_W * (n - 1); a++) md[a] = md[a + SPT_MED_W];
        md[0] = (float)(n - 1);
    }
}

/* The media of src, which the camera or a lamp is in, for a path of wavelengths lam: what each
 * absorbs, where the material is the same everywhere. A path learns the others at their glass. */
SPT_FN void spt_med_begin(const SptKScene *s, float *md, const float *src, const float *lam, float sigma[3]) {
    for (int a = 0; a < SPT_MED_NOTE; a++) md[a] = src[a];
    for (int k = 0; s->med_sig && k < (int)md[0]; k++) {
        float *e = md + 1 + SPT_MED_W * k;
        const float *row = s->tex + s->med_sig + (size_t)e[0] * SPT_NB;
        if (!(e[2] < 0.0f)) continue;
        for (int j = 0; j < 3; j++) {
            float x = fminf(fmaxf((lam[j] - SPT_LAMBDA0) / 5.0f, 0.0f), (float)(SPT_NB - 1));
            int at = (int)x < SPT_NB - 2 ? (int)x : SPT_NB - 2;
            e[2 + j] = row[at] + (row[at + 1] - row[at]) * (x - (float)at);
        }
    }
    spt_med_sigma(s, md, sigma);
}

/* The path goes through the surface: in, or out of entry left. Leaving a medium that was never
 * recorded changes nothing. The model's `cross`. */
SPT_FN void spt_med_pass(float *md, int inside, int left, uint32_t mat, float ior, const float sigma[3]) {
    if (!(inside && left < 0)) spt_med_cross(md, left, mat, ior, sigma);
}

/* A surface of nested glass of material mat and index ior, met from inside or not: the entry
 * being left (-1 none), the entry on the other side (-1 air), its index (0: against air, as a
 * lone surface), whether it was crossed (see spt_med_note_cross) and whether the path goes
 * straight through: no step in the index, or a medium
 * of higher priority on the other side, so that the surface is not there. The Lean model of
 * this is `surface` in materialx-conformance's NestedMedia.lean; spt_media_check replays it. */
typedef struct SptMedSurf {
    int left, top, through;
    float outer;
    int crossed; /* left while another medium of no lower priority is on top: the meshes cross */
} SptMedSurf;

SPT_FN SptMedSurf spt_med_surface(const SptKScene *s, const float *md, uint32_t mat, int inside, float ior) {
    SptMedSurf f = {-1, -1, 0, 0.0f, 0};
    if (inside)
        for (f.left = (int)md[0] - 1; f.left >= 0 && (uint32_t)md[1 + SPT_MED_W * f.left] != mat;) f.left--;
    f.top = spt_med_top(s, md, f.left);
    if (f.top >= 0 && !(inside && f.left < 0)) {
        f.outer = spt_med_ior(md, f.top);
        f.through = fabsf(ior - f.outer) < 1e-4f ||
                    spt_med_prio(s, (uint32_t)md[1 + SPT_MED_W * f.top]) > spt_med_prio(s, mat);
    }
    f.crossed = !f.through && f.left >= 0 && spt_med_top(s, md, -1) != f.left;
    return f;
}
/* A rounded third can carry the phase to one too early. Both
 * complementary thresholds round upward, so the strict comparison
 * separates the two sides for binary32 hero values. */
SPT_FN float spt_third_nm(float hero, int j) {
    float offset = j == 1 ? 0.3333333432674408f : j == 2 ? 0.6666666865348816f : 0.0f;
    float x = hero + offset;
    float cut = j == 1 ? 0.6666666865348816f : 0.3333333432674408f;
    if (x == 1.0f && hero < cut) return SPT_LAMBDA1;
    return SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
}

/* Starts the path of sample p->sample of pixel i. */
SPT_FN void spt_start_path(const SptKScene *s, uint32_t i, SptPath *p, SptRay *r) {
    uint32_t px = i % s->w, py = i / s->w, pass = p->sample;
    p->alive = 1u;
    p->depth = 0u;
    p->medium = 0u;
    p->pdf_bsdf = 0.0f;
    p->cone = 0.0f;
    p->mirror = p->mono = 0u;
    p->sigma[0] = p->sigma[1] = p->sigma[2] = 0.0f;
    float hero = spt_rnd(i, pass, 0u, 0u, s->seed);
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        p->T[j] = 1.0f;
        float x = hero + (float)j / (float)SPT_NLAMBDA;
        p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
    }
    if (s->lb) { /* lanes 0-2 a third of the range apart, scaled by 4/3 for the sums over 4 */
        for (int j = 0; j < 3; j++) {
            p->T[j] = (float)SPT_NLAMBDA / 3.0f;
            p->lam[j] = spt_third_nm(hero, j);
        }
        p->T[3] = 0.0f;
        p->lam[3] = p->lam[0];
    }
    float *md = spt_med(s, i);
    if (md) spt_med_begin(s, md, s->cam_med, p->lam, p->sigma);
    float sx = ((float)px + spt_rnd(i, pass, 0u, 1u, s->seed)) / (float)s->w;
    float sy = ((float)py + spt_rnd(i, pass, 0u, 2u, s->seed)) / (float)s->h;
    float a = (2.0f * sx - 1.0f) * s->cam.tan_w, b = (1.0f - 2.0f * sy) * s->cam.tan_h;
    for (int c = 0; c < 3; c++) {
        r->org[c] = s->cam.eye[c];
        r->dir[c] = s->cam.fwd[c] + a * s->cam.right[c] + b * s->cam.up[c];
    }
    spt_normalize(r->dir);
    r->tmin = 0.0f;
    r->tmax = 1e30f;
}

SPT_FN void spt_k_raygen(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays) {
    P[i].sample = 0u;
    if (s->spp == 0u) { P[i].alive = 0u; spt_inert(&rays[i]); return; }
    spt_start_path(s, i, &P[i], &rays[i]);
}

/* prim_mat (optional): material of the primary hit of sample 0. */
/* with_lb = 0 leaves out the LightBSDF surfaces: the CUDA backend compiles both, since their
 * stack would slow down the scenes that have none. */
SPT_FORCE_FN void spt_k_shade_mode(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays,
                                   const SptHit *hits, SptRay *srays, SptShadow *S, float *xyz,
                                   float *bands, int32_t *prim_mat, const int with_lb) {
    SptPath *p = &P[i];
    SptShadow *sh = &S[i];
    sh->valid = 0u;
    sh->light = 0u;
    SptRay *sr = &srays[i];
    for (int c = 0; c < 3; c++) { sr->org[c] = 0.0f; sr->dir[c] = 0.0f; }
    sr->dir[2] = 1.0f;
    spt_inert(sr);
    if (!p->alive) return;
    const uint32_t pass = p->sample, depth = p->depth++;
    const SptHit *h = &hits[i];
    SptRay *r = &rays[i];
    uint32_t d1 = depth + 1u;
    const uint32_t mirror = p->mirror;
    p->mirror = 0u;
    const int caustic = s->caustics && (mirror & SPT_VIA_CAUSTIC) == SPT_VIA_CAUSTIC; /* spt_light.h draws it */
    if (s->cone_px > 0.0f && !p->medium && h->prim_id != SPT_NO_HIT) p->cone += spt_cone(s, p) * h->t;
    const float *md0 = with_lb == 2 ? spt_med(s, i) : (const float *)0;
    const int leaving = md0 && !p->medium && h->prim_id != SPT_NO_HIT && spt_med_leaving(s, md0, h->prim_id, r->dir);
    if (with_lb == 2 && !p->medium && h->prim_id != SPT_NO_HIT) /* a segment inside glass */
        spt_med_flight(p->T, p->sigma, leaving, h->t);
    /* inside a medium: the flight ended in a scattering event (no hit) or at
     * the boundary */
    int exiting = 0, ggx = 0; /* ggx: a rough reflection off a medium, NEE below */
    float wv[3] = {0.0f, 0.0f, 0.0f}, g_alpha = 0.0f, g_eta = 1.0f;
    float n_ex[3] = {0.0f, 0.0f, 0.0f}, ns_ex[3] = {0.0f, 0.0f, 0.0f}, bt[SPT_NLAMBDA];
    const SptMatK *mx = NULL; /* exiting: the medium left */
    if (p->medium) {
        const SptMatK *mm = &s->mats[p->medium - 1u];
        int scatter = h->prim_id == SPT_NO_HIT;
        float dist = scatter ? r->tmax : h->t;
        float st[SPT_NLAMBDA], ss[SPT_NLAMBDA], tr[SPT_NLAMBDA], pm = 0.0f;
        for (int j = 0; j < SPT_NLAMBDA; j++) {
            float sa;
            spt_medium(s, mm, p->lam[j], &sa, &ss[j]);
            st[j] = sa + ss[j];
            tr[j] = expf(-st[j] * dist);
            pm += (scatter ? st[j] * tr[j] : tr[j]) / (float)SPT_NLAMBDA;
        }
        for (int j = 0; j < SPT_NLAMBDA; j++)
            p->T[j] = pm > 0.0f ? p->T[j] * (scatter ? ss[j] * tr[j] : tr[j]) / pm : 0.0f;
        if (!spt_roulette(p, spt_rnd(i, pass, d1, 10u, s->seed), 1.0f)) {
            p->alive = 0u; spt_inert(r); return;
        }
        float u0 = spt_rnd(i, pass, d1, 0u, s->seed), u7 = spt_rnd(i, pass, d1, 7u, s->seed);
        if (scatter) {
            float pos[3], wo[3];
            for (int c = 0; c < 3; c++) pos[c] = r->org[c] + r->dir[c] * dist;
            spt_hg(mm->g, r->dir, spt_rnd(i, pass, d1, 3u, s->seed),
                   spt_rnd(i, pass, d1, 4u, s->seed), wo);
            spt_set_ray(r, pos, wo, spt_flight(s, mm, p->lam, u0, u7));
            return;
        }
        SptSurf sb;
        spt_surf(s, h->prim_id, h->u, h->v, &sb);
        float no[3] = {sb.ng[0], sb.ng[1], sb.ng[2]};
        spt_normalize(no);
        if (spt_dot(no, r->dir) < 0.0f) { no[0] = -no[0]; no[1] = -no[1]; no[2] = -no[2]; }
        float ns[3];
        spt_shading_normal(s, h->prim_id, h->u, h->v, no, ns);
        float ci = spt_dot(ns, r->dir);
        if (!(ci > 0.0f)) { for (int c = 0; c < 3; c++) ns[c] = no[c]; ci = spt_dot(no, r->dir); }
        float u9 = spt_rnd(i, pass, d1, 9u, s->seed);
        if (mm->alpha > 0.0f) {
            /* rough: sample a visible microfacet and reflect back in with
             * probability F(vh) G1(wl), spt_ggx_sample's weight at relative
             * index 1 / eta (total internal reflection included); otherwise
             * leave. Every weight is 1, so the walk's many boundary hits add
             * no variance, and reflection plus exit conserve energy exactly.
             * A reflection the geometric normal would send out leaves.
             * Dims 11, 12 are its own: 3, 4 drive the exit bounce below,
             * which this sample's outcome would otherwise bias (check 14) */
            float nsi[3], wvi[3], wl[3];
            for (int c = 0; c < 3; c++) { nsi[c] = -ns[c]; wvi[c] = -r->dir[c]; }
            float gw = spt_ggx_sample(mm->alpha, 1.0f / mm->eta, nsi, wvi,
                                      spt_rnd(i, pass, d1, 11u, s->seed),
                                      spt_rnd(i, pass, d1, 12u, s->seed), wl);
            if (u9 < gw && spt_dot(wl, no) < 0.0f) {
                float o[3], em = spt_medium_eps(s, mm, p->lam);
                for (int c = 0; c < 3; c++) o[c] = sb.p[c] - no[c] * em;
                spt_set_ray(r, o, wl, spt_flight(s, mm, p->lam, u0, u7));
                return;
            }
        } else if (u9 < spt_fresnel(ci, mm->eta, 1.0f)) {
            /* internal reflection (about the geometric normal if the shading
             * normal would send it out) */
            float o[3], wr[3], em = spt_medium_eps(s, mm, p->lam);
            for (int c = 0; c < 3; c++) wr[c] = r->dir[c] - 2.0f * ci * ns[c];
            if (spt_dot(wr, no) >= 0.0f) {
                float cg = spt_dot(no, r->dir);
                for (int c = 0; c < 3; c++) wr[c] = r->dir[c] - 2.0f * cg * no[c];
            }
            for (int c = 0; c < 3; c++) o[c] = sb.p[c] - no[c] * em;
            spt_set_ray(r, o, wr, spt_flight(s, mm, p->lam, u0, u7));
            return;
        }
        exiting = 1;
        mx = mm;
        for (int c = 0; c < 3; c++) { n_ex[c] = no[c]; ns_ex[c] = ns[c]; }
        for (int j = 0; j < SPT_NLAMBDA; j++)
            bt[j] = spt_tex_wh(s->tex, mm->bt_off, mm->bt_wh, sb.uv, p->lam[j]);
        p->medium = 0u;
    } else if (h->prim_id == SPT_NO_HIT) {
        /* escaped: environment, MIS against sky NEE when the table exists */
        if (s->env_w) {
            float wgt = 1.0f;
            if (s->env_n && s->p_env > 0.0f && p->pdf_bsdf > 0.0f) {
                float pe = s->p_env * spt_env_pdf(s, rays[i].dir);
                float pb = p->pdf_bsdf;
                wgt = pb * pb / (pb * pb + pe * pe);
            }
            float L[SPT_NLAMBDA];
            for (int j = 0; j < SPT_NLAMBDA; j++)
                L[j] = wgt * p->T[j] * spt_env(s, rays[i].dir, p->lam[j]) * spt_med_scale(s, spt_med(s, i));
            if (s->clamp > 0.0f && depth > 0u && p->pdf_bsdf == 0.0f)
                for (int j = 0; j < SPT_NLAMBDA; j++) L[j] = fminf(L[j], s->clamp);
            spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, p->lam, L);
        }
        if ((mirror & SPT_VIA_MIRROR) && s->has_sun && !caustic) { /* the sun in a mirror: light sampling cannot find it */
            float d2 = 0.0f; /* 2 (1 - cos), without cancellation */
            for (int c = 0; c < 3; c++) d2 += (r->dir[c] - s->sun_dir[c]) * (r->dir[c] - s->sun_dir[c]);
            if (d2 < 2.0f * s->sun_omc) {
                float L[SPT_NLAMBDA];
                for (int j = 0; j < SPT_NLAMBDA; j++) {
                    L[j] = p->T[j] * spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]) *
                           spt_med_scale(s, spt_med(s, i));
                    if (s->clamp > 0.0f) L[j] = fminf(L[j], s->clamp);
                }
                spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, p->lam, L);
            }
        }
        p->alive = 0u;
        spt_inert(&rays[i]);
        return;
    }
    uint32_t tri = h->prim_id;
    const SptMatK *m = &s->mats[s->mat[tri]];
    if (depth == 0u && pass == 0u && prim_mat) prim_mat[i] = (int32_t)s->mat[tri];
    SptSurf sp;
    spt_surf(s, tri, h->u, h->v, &sp);
    float ng[3] = {sp.ng[0], sp.ng[1], sp.ng[2]};
    spt_normalize(ng);
    float cos_front = -spt_dot(ng, r->dir);
    float *pxyz = xyz + i * 3u, *pbands = bands + i * (uint32_t)SPT_NBANDS;

    /* entering a medium: Fresnel reflection or refraction through the
     * boundary layer */
    if (!exiting && m->sss) {
        float no[3] = {ng[0], ng[1], ng[2]};
        if (cos_front < 0.0f) { no[0] = -no[0]; no[1] = -no[1]; no[2] = -no[2]; }
        float ns[3];
        spt_shading_normal(s, tri, h->u, h->v, no, ns);
        float ci = -spt_dot(ns, r->dir);
        if (!(ci > 0.0f)) { for (int c = 0; c < 3; c++) ns[c] = no[c]; ci = -spt_dot(no, r->dir); }
        float o[3], w2[3], br[SPT_NLAMBDA], tb[SPT_NLAMBDA], pr = 0.0f;
        for (int j = 0; j < SPT_NLAMBDA; j++) {
            br[j] = spt_tex_wh(s->tex, m->br_off, m->br_wh, sp.uv, p->lam[j]);
            tb[j] = spt_tex_wh(s->tex, m->bt_off, m->bt_wh, sp.uv, p->lam[j]);
            if (br[j] + tb[j] > 0.0f) pr += br[j] / (br[j] + tb[j]) / (float)SPT_NLAMBDA;
        }
        pr = fminf(pr, 0.95f);
        {
            /* Fresnel reflection is often a bright, narrow endpoint (torch in a
             * glance). Pick it with probability at least 1/4 and weight by
             * F/q (and the transmitted side by (1-F)/(1-q)); unbiased, with
             * far less variance than picking reflection only at probability F. */
            float F = spt_fresnel(ci, 1.0f, m->eta);
            float q = F > 0.0f ? fmaxf(F, 0.25f) : 0.0f;
            if (spt_rnd(i, pass, d1, 9u, s->seed) < q && m->alpha > 0.0f) {
                /* rough: GGX visible-normal sample, NEE below with the same
                 * lobe. Both strategies run only on this branch (probability
                 * q), so MIS uses the lobe pdfs without q. */
                for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] /= q;
                for (int c = 0; c < 3; c++) wv[c] = -r->dir[c];
                float wl[3];
                float gw = spt_ggx_sample(m->alpha, m->eta, ns, wv,
                                          spt_rnd(i, pass, d1, 3u, s->seed),
                                          spt_rnd(i, pass, d1, 4u, s->seed), wl);
                float pv = 0.0f;
                spt_ggx_eval(m->alpha, m->eta, ns, wv, wl, &pv);
                for (int c = 0; c < 3; c++) o[c] = sp.p[c] + no[c] * s->eps;
                spt_set_ray(r, o, wl, 1e30f);
                ggx = 1;
                g_alpha = m->alpha;
                g_eta = m->eta;
                for (int c = 0; c < 3; c++) { n_ex[c] = no[c]; ns_ex[c] = ns[c]; }
                /* the shading normal may send wl through the surface: drop it */
                if (!(gw > 0.0f) || !(pv > 0.0f) || spt_dot(wl, no) <= 0.0f) {
                    gw = 0.0f;
                    pv = 0.0f;
                }
                for (int j = 0; j < SPT_NLAMBDA; j++) bt[j] = gw; /* applied after NEE */
                p->pdf_bsdf = pv;
            } else if (spt_rnd(i, pass, d1, 9u, s->seed) < q) {
                float w = q > 0.0f ? F / q : 0.0f;
                for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= w;
                for (int c = 0; c < 3; c++) w2[c] = r->dir[c] + 2.0f * ci * ns[c];
                if (spt_dot(w2, no) <= 0.0f) {
                    float cg = -spt_dot(no, r->dir);
                    for (int c = 0; c < 3; c++) w2[c] = r->dir[c] + 2.0f * cg * no[c];
                }
                for (int c = 0; c < 3; c++) o[c] = sp.p[c] + no[c] * s->eps;
                spt_set_ray(r, o, w2, 1e30f);
                p->pdf_bsdf = 0.0f; /* specular: emission is taken without MIS */
            } else {
                float fr = m->alpha > 0.0f ? spt_ggx_albedo(s->tex, m->e_off, ci) : F;
                float w = q < 1.0f ? (1.0f - fr) / (1.0f - q) : 0.0f;
                for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= w;
                if (pr > 0.0f && spt_rnd(i, pass, d1, 8u, s->seed) < pr) {
                    /* scattered back by the boundary layer: br / pr, leaving by the exit lobe */
                    exiting = 1;
                    mx = m;
                    for (int c = 0; c < 3; c++) { n_ex[c] = no[c]; ns_ex[c] = ns[c]; }
                    for (int j = 0; j < SPT_NLAMBDA; j++) bt[j] = br[j] / pr;
                } else {
                    float e = 1.0f / m->eta;
                    float ct = sqrtf(fmaxf(0.0f, 1.0f - e * e * (1.0f - ci * ci)));
                    float em = spt_medium_eps(s, m, p->lam);
                    for (int c = 0; c < 3; c++) w2[c] = e * r->dir[c] + (e * ci - ct) * ns[c];
                    if (m->alpha > 0.0f) {
                        /* rough: the single-scatter transmission lobe, scaled to
                         * carry the 1 - E applied above ((1 - E) / T in all). A
                         * sample the shading normal sends back out falls back to
                         * the smooth direction below */
                        float wv2[3], wr[3];
                        for (int c = 0; c < 3; c++) wv2[c] = -r->dir[c];
                        float gt = spt_ggx_refract(m->alpha, m->eta, ns, wv2,
                                                   spt_rnd(i, pass, d1, 3u, s->seed),
                                                   spt_rnd(i, pass, d1, 4u, s->seed), wr);
                        float tt = spt_ggx_albedo(s->tex, m->e_off + SPT_GGX_NE, ci);
                        if (gt > 0.0f && tt > 0.0f && spt_dot(wr, no) < 0.0f) {
                            for (int c = 0; c < 3; c++) w2[c] = wr[c];
                            for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= gt / tt;
                        }
                    }
                    if (spt_dot(w2, no) >= 0.0f) { /* refract about the geometric normal */
                        float cg = -spt_dot(no, r->dir);
                        ct = sqrtf(fmaxf(0.0f, 1.0f - e * e * (1.0f - cg * cg)));
                        for (int c = 0; c < 3; c++) w2[c] = e * r->dir[c] + (e * cg - ct) * no[c];
                    }
                    for (int c = 0; c < 3; c++) o[c] = sp.p[c] - no[c] * em;
                    spt_normalize(w2);
                    for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= tb[j] / (1.0f - pr);
                    p->medium = s->mat[tri] + 1u;
                    spt_set_ray(r, o, w2,
                                spt_flight(s, m, p->lam, spt_rnd(i, pass, d1, 0u, s->seed),
                                           spt_rnd(i, pass, d1, 7u, s->seed)));
                }
            }
        }
        if (!exiting && !ggx) {
            if (depth >= 2u && !spt_roulette(p, spt_rnd(i, pass, d1, 10u, s->seed), 0.95f)) {
                p->alive = 0u; spt_inert(r);
            }
            return;
        }
    }

    /* emission hit by the path (front face only), MIS against NEE */
    const int varying = with_lb && (m->g_flags & SPT_GF_EMIT); /* emission from the graph */
    if (!exiting && (m->emissive || varying) && cos_front > 0.0f && (varying || !caustic)) {
        float w = 1.0f;
        if (p->pdf_bsdf > 0.0f && s->tri_light[tri] >= 0.0f) { /* no light: a graph that seemed dark there */
            uint32_t li = (uint32_t)s->tri_light[tri];
            float pl = s->p_light * s->light_pmf[li] / sp.area * h->t * h->t / cos_front;
            w = p->pdf_bsdf * p->pdf_bsdf / (p->pdf_bsdf * p->pdf_bsdf + pl * pl);
        }
        float L[SPT_NLAMBDA];
        for (int j = 0; j < SPT_NLAMBDA; j++)
            L[j] = w * p->T[j] * spt_med_scale(s, spt_med(s, i)) *
                   spt_tex(s->tex, m->ke_off, m->ke_w, m->ke_h, sp.uv[0], sp.uv[1], p->lam[j]);
        if (varying) {
            const float *g = s->rec + i * SPT_GR_N;
            for (int j = 0; j < SPT_NLAMBDA; j++) L[j] *= j < 3 ? g[SPT_GR_EMIT + (uint32_t)j] * g[SPT_GR_EMITS] : 0.0f;
        }
        if (s->clamp > 0.0f && depth > 0u && p->pdf_bsdf == 0.0f)
            for (int j = 0; j < SPT_NLAMBDA; j++) L[j] = fminf(L[j], s->clamp);
        spt_accum(s->cmf, pxyz, pbands, p->lam, L);
    }
    if (with_lb && !exiting && (m->g_flags & SPT_GF_SCALE)) { /* weight of the BSDF graph */
        const float *g = s->rec + i * SPT_GR_N;
        for (int j = 0; j < 3; j++) p->T[j] *= g[SPT_GR_SCALE + (uint32_t)j] * g[SPT_GR_SCALES];
    }

    /* two-sided Lambertian; a medium's exit point is one of reflectance bt
     * shaped by spt_exit_lobe */
    float n[3] = {ng[0], ng[1], ng[2]}, ns[3];
    if (cos_front < 0.0f) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    if (exiting || ggx) for (int c = 0; c < 3; c++) { n[c] = n_ex[c]; ns[c] = ns_ex[c]; }
    else spt_shading_normal(s, tri, h->u, h->v, n, ns);
    float kd[SPT_NLAMBDA], kmax = 0.0f;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        kd[j] = ggx ? 1.0f : exiting ? bt[j]
                        : fminf(fmaxf(spt_tex(s->tex, m->kd_off, m->kd_w, m->kd_h, sp.uv[0],
                                              sp.uv[1], p->lam[j]), 0.0f), 1.0f);
        kmax = fmaxf(kmax, kd[j]);
    }
    const int is_lb = with_lb && !exiting && !ggx && m->lb != 0u;
    if (kmax <= 0.0f && !is_lb) { p->alive = 0u; spt_inert(r); return; }
    SptLb lb;
    float nee_pdf = 0.0f; /* is_lb: the light's density, 0 = no MIS */
    const int glass = with_lb == 2 && is_lb && (m->g_flags & (SPT_GF_GLASS | SPT_GF_LOBE));
    const float *lobe = glass && (m->g_flags & SPT_GF_LOBE) && s->rec[i * SPT_GR_N + SPT_GR_LOBE] > 0.0f ? s->rec + i * SPT_GR_N : 0;
    /* thin: light reaches the surface from both sides */
    const int thin = lobe ? lobe[SPT_GR_LOBE] == SPT_LOBE_TRANSLUCENT || lobe[SPT_GR_LOBE] == SPT_LOBE_HAIR : glass && (m->g_flags & SPT_GF_THIN);
    const int thick = glass && !lobe && !thin && (m->g_flags & SPT_GF_GLASS);
    const int inside = thick && cos_front < 0.0f;
    /* open: the path has had a vertex that is neither thick glass, a mirror, skin nor (below) left
     * by a mirror lobe, only such ones before it (without gather: none), and no skin since */
    const uint32_t was_open = s->caustics && !exiting && !ggx ? mirror & SPT_VIA_OPEN : 0u;
    const uint32_t pend = s->caustics && !exiting && !ggx && !was_open && (depth == 0u || (mirror & SPT_VIA_PEND));
    const int spec = thick || (is_lb && (m->g_flags & SPT_GF_MIRROR));
    const uint32_t open = was_open || (pend && !spec) ? SPT_VIA_OPEN : 0u;
    const int polish = is_lb && (m->g_flags & SPT_GF_POLISH); /* spec at some bounces only: spt_polished */
    const uint32_t stay = was_open ? SPT_VIA_OPEN : pend && s->gather > 0.0f ? SPT_VIA_PEND : 0u; /* left by a mirror lobe */
    float *md = (float *)0; /* the media stack, at thick glass */
    int left = -1, matched = 0; /* left: this material's entry, when leaving it */
    float ior = 1.0f;
    if (is_lb) {
        const float *g = m->g_n ? s->rec + i * SPT_GR_N : (const float *)0;
        const float *t = g ? g : s->tex + m->lb;
        if (g && (m->g_flags & SPT_GF_NORMAL)) for (int c = 0; c < 3; c++) ns[c] = g[SPT_GR_NORMAL + c];
        if (g && !(m->g_flags & SPT_GF_KD)) for (int c = 0; c < 3; c++) kd[c] = g[SPT_GR_BASE + c];
        if (!(spt_dot(ns, r->dir) < 0.0f)) for (int c = 0; c < 3; c++) ns[c] = n[c];
        spt_collapse_lb(p, t, g);
        /* a dispersive evaluation uses wavelength 0 in every lane */
        float k3[3] = {kd[0], p->mono ? kd[0] : kd[1], p->mono ? kd[0] : kd[2]};
        float l3[3] = {p->lam[0], p->mono ? p->lam[0] : p->lam[1], p->mono ? p->lam[0] : p->lam[2]};
        float du[3] = {0.0f, 0.0f, 0.0f};
        if (t[SPT_LB_WAVE + 7] > 0.0f || t[SPT_LB_WAVE + 8] > 0.0f) spt_tri_du(s, tri, du);
        spt_lb_init(t, g, p->mono != 0u, k3, l3, ns, r->dir, du, &lb);
        if (glass) spt_lb_glass(&lb, g, p->mono != 0u, thin);
        /* the other side of this surface: the medium on top, leaving out the one being left */
        md = glass && !lobe && (m->g_flags & SPT_GF_GLASS) ? spt_med(s, i) : (float *)0;
        ior = md ? fmaxf(1.0f, fminf(3.0f, lb.q.specular_ior)) : 1.0f;
        if (md) {
            /* A film can reflect even between index-matched media. A sentinel
             * disables the bare match while preserving the priority check. */
            const SptMedSurf f = spt_med_surface(s, md, s->mat[tri], inside, lb_film_on(lb.q.film) ? 0.0f : ior);
            left = f.left;
            if (left >= 0 && (leaving || md[3 + SPT_MED_W * left] < 0.0f)) {
                float sig[3];
                for (int j = 0; j < 3; j++)
                    sig[j] = spt_glass_sigma(lb.q.transmission_color[j], g[SPT_GR_TDEPTH], g[SPT_GR_SCATC + j], g[SPT_GR_TSCAT]);
                spt_med_learn(md, left, leaving, sig, p->sigma, p->T, h->t);
            }
            if (f.outer > 0.0f) {
                lb.q.outer_ior = f.outer;
            }
            matched = f.through;
            if (f.crossed) md[SPT_MED_NOTE] = (float)((uint32_t)md[SPT_MED_NOTE] | SPT_NOTE_CROSS);
        }
        if (lobe && lobe[SPT_GR_LOBE] >= SPT_LOBE_ANISO) {
            spt_tri_du(s, tri, du);
            spt_lb_brush(ns, du, 0.0f, lb.tx, lb.ty);
            lb.v = lb_normalize(lb_v(-spt_dot(r->dir, lb.tx), -spt_dot(r->dir, lb.ty), -spt_dot(r->dir, ns)));
        }
        /* the light branches below fill in a white Lambertian without MIS;
         * the BSDF and the MIS weight are applied once after them */
        for (int j = 0; j < SPT_NLAMBDA; j++) kd[j] = 1.0f;
    }
    float org[3];
    for (int c = 0; c < 3; c++) org[c] = sp.p[c] + n[c] * s->eps;

    /* next-event estimation: sun (uniform cone), environment map (CDF
     * importance sample), or an area light by power, point uniform */
    float sel = spt_rnd(i, pass, d1, 6u, s->seed);
    if (s->has_sun && sel < s->p_sun) {
        float u1 = spt_rnd(i, pass, d1, 1u, s->seed);
        float u2 = spt_rnd(i, pass, d1, 2u, s->seed);
        float t = u1 * s->sun_omc; /* 1 - cos(theta), uniform in solid angle */
        float ct = 1.0f - t, st = sqrtf(t * (2.0f - t));
        float ph = 2.0f * SPT_PI * u2;
        float sx[3], sy[3];
        spt_frame(s->sun_dir, sx, sy);
        float wi[3];
        for (int c = 0; c < 3; c++)
            wi[c] = st * cosf(ph) * sx[c] + st * sinf(ph) * sy[c] + ct * s->sun_dir[c];
        float cos_s = spt_dot(ns, wi), pg = 0.0f;
        if (thin) cos_s = fabsf(cos_s);
        /* a GGX vertex: kd / pi * cos_s stands for f cos_s */
        float kg = ggx ? SPT_PI * spt_ggx_eval(g_alpha, g_eta, ns, wv, wi, &pg) /
                             fmaxf(cos_s, 1e-12f)
                       : 0.0f;
        float fx = exiting ? spt_exit_lobe(s->tex, mx, cos_s) : 1.0f;
        if (cos_s > 0.0f && (thin || spt_dot(n, wi) > 0.0f)) {
            float omega = 2.0f * SPT_PI * s->sun_omc; /* 1 / pdf */
            for (int j = 0; j < SPT_NLAMBDA; j++)
                sh->L[j] = p->T[j] * (ggx ? kg : kd[j] * fx) / SPT_PI *
                           spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]) *
                           cos_s * omega / s->p_sun;
            sh->valid = 1u;
            for (int c = 0; c < 3; c++) { sr->org[c] = org[c]; sr->dir[c] = wi[c]; }
            sr->tmin = 0.0f;
            sr->tmax = 1e30f;
        }
    } else if (s->env_n && s->p_env > 0.0f && sel < s->p_sun + s->p_env) {
        float e1 = spt_rnd(i, pass, d1, 0u, s->seed);
        float e2 = spt_rnd(i, pass, d1, 1u, s->seed);
        float e3 = spt_rnd(i, pass, d1, 2u, s->seed);
        float wi[3], e_pdf = 0.0f;
        if (spt_env_sample(s, e1, e2, e3, wi, &e_pdf)) {
            float cos_s = spt_dot(ns, wi), pg = 0.0f;
            if (thin) cos_s = fabsf(cos_s);
            float kg = ggx ? SPT_PI * spt_ggx_eval(g_alpha, g_eta, ns, wv, wi, &pg) /
                                 fmaxf(cos_s, 1e-12f)
                           : 0.0f;
            float fx = exiting ? spt_exit_lobe(s->tex, mx, cos_s) : 1.0f;
            if (cos_s > 0.0f && (thin || spt_dot(n, wi) > 0.0f)) {
                float pl = s->p_env * e_pdf;
                if (pl > 0.0f) {
                    float pb = is_lb ? 0.0f : ggx ? pg : cos_s / SPT_PI;
                    nee_pdf = pl;
                    float wgt = pl * pl / (pl * pl + pb * pb);
                    for (int j = 0; j < SPT_NLAMBDA; j++)
                        sh->L[j] = wgt * p->T[j] * (ggx ? kg : kd[j] * fx) / SPT_PI *
                                   spt_env(s, wi, p->lam[j]) * cos_s / pl;
                    sh->valid = 1u;
                    for (int c = 0; c < 3; c++) { sr->org[c] = org[c]; sr->dir[c] = wi[c]; }
                    sr->tmin = 0.0f;
                    sr->tmax = 1e30f;
                }
            }
        }
    } else if (s->p_fire > 0.0f && sel < s->p_sun + s->p_env + s->p_fire) {
        const float u[4] = {(sel - s->p_sun - s->p_env) / s->p_fire, spt_rnd(i, pass, d1, 0u, s->seed),
                            spt_rnd(i, pass, d1, 1u, s->seed), spt_rnd(i, pass, d1, 2u, s->seed)};
        LvLanes L[LV_MAX];
        float wi[3], dist, e[3], pl;
        vdb_lanes(s->vol, p->lam, L);
        if (!inside && lv_flame_sample(&s->vol->lv, L, p->lam, org, u, wi, &dist, e, &pl)) {
            float cos_s = spt_dot(ns, wi), pg = 0.0f;
            if (thin) cos_s = fabsf(cos_s);
            float kg = ggx ? SPT_PI * spt_ggx_eval(g_alpha, g_eta, ns, wv, wi, &pg) / fmaxf(cos_s, 1e-12f) : 0.0f;
            float fx = exiting ? spt_exit_lobe(s->tex, mx, cos_s) : 1.0f;
            if (cos_s > 0.0f && (thin || spt_dot(n, wi) > 0.0f)) {
                pl *= s->p_fire;
                float pb = is_lb ? 0.0f : ggx ? pg : cos_s / SPT_PI;
                nee_pdf = pl;
                float w = pl * pl / (pl * pl + pb * pb);
                for (int j = 0; j < 3; j++) sh->L[j] = w * p->T[j] * (ggx ? kg : kd[j] * fx) / SPT_PI * e[j] * cos_s / pl;
                sh->L[3] = 0.0f;
                sh->valid = 1u;
                spt_set_ray(sr, org, wi, dist);
            }
        }
    } else if (s->nlights > 0u) {
        float u0 = spt_rnd(i, pass, d1, 0u, s->seed);
        float u1 = spt_rnd(i, pass, d1, 1u, s->seed);
        float u2 = spt_rnd(i, pass, d1, 2u, s->seed);
        uint32_t lo = 0u, hi = s->nlights - 1u;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2u;
            if (s->light_cdf[mid] < u0) lo = mid + 1u; else hi = mid;
        }
        uint32_t lt = s->light_tris[lo];
        float su = sqrtf(u1);
        SptSurf lp;
        spt_surf(s, lt, u2 * su, 1.0f - su, &lp);
        float d[3] = {lp.p[0] - org[0], lp.p[1] - org[1], lp.p[2] - org[2]};
        float dist2 = spt_dot(d, d), dist = sqrtf(dist2);
        float wi[3] = {d[0] / dist, d[1] / dist, d[2] / dist};
        float lng[3] = {lp.ng[0], lp.ng[1], lp.ng[2]};
        spt_normalize(lng);
        float cos_s = spt_dot(ns, wi), cos_l = -spt_dot(lng, wi), pg = 0.0f;
        if (thin) cos_s = fabsf(cos_s);
        float kg = ggx ? SPT_PI * spt_ggx_eval(g_alpha, g_eta, ns, wv, wi, &pg) /
                             fmaxf(cos_s, 1e-12f)
                       : 0.0f;
        float fx = exiting ? spt_exit_lobe(s->tex, mx, cos_s) : 1.0f;
        if (cos_s > 0.0f && cos_l > 0.0f && (thin || spt_dot(n, wi) > 0.0f)) {
            const SptMatK *lm = &s->mats[s->mat[lt]];
            float pl = s->p_light * s->light_pmf[lo] / lp.area * dist2 / cos_l;
            float pb = is_lb ? 0.0f : ggx ? pg : cos_s / SPT_PI;
            nee_pdf = pl;
            float w = pl * pl / (pl * pl + pb * pb);
            for (int j = 0; j < SPT_NLAMBDA; j++)
                sh->L[j] = w * p->T[j] * (ggx ? kg : kd[j] * fx) / SPT_PI *
                           spt_tex(s->tex, lm->ke_off, lm->ke_w, lm->ke_h, lp.uv[0],
                                   lp.uv[1], p->lam[j]) *
                           cos_s / pl;
            sh->valid = 1u;
            if (with_lb && (lm->g_flags & SPT_GF_EMIT)) {
                float b1 = u2 * su, b2 = 1.0f - su;
                sh->light = lt + 1u;
                memcpy(&sh->b1, &b1, 4);
                memcpy(&sh->b2, &b2, 4);
            }
            for (int c = 0; c < 3; c++) { sr->org[c] = org[c]; sr->dir[c] = wi[c]; }
            sr->tmin = 0.0f;
            sr->tmax = dist * (1.0f - 1e-4f);
        }
    }

    if (thin && sh->valid) {
        float sg = spt_dot(n, sr->dir);
        if (!(sg * spt_dot(ns, sr->dir) > 0.0f)) sh->valid = 0u; /* the normals disagree on the side */
        else if (sg < 0.0f) { /* leave from the far side */
            for (int c = 0; c < 3; c++) sr->org[c] -= 2.0f * s->eps * n[c];
            sr->tmax += 2.0f * s->eps * sg;
        }
    }
    /* a lamp or the sun reflected in thick glass or a mirror: spt_light.h draws it, except at the last
     * vertex, where the path could not have gone on to the lamp */
    if (spec && open && d1 < s->max_depth && sh->valid && (nee_pdf == 0.0f || (sr->tmax < 1e30f && !sh->light))) sh->valid = 0u;
    if (with_lb == 2 && sh->valid)
        for (int j = 0; j < 3; j++) if (p->sigma[j] > 0.0f) sh->L[j] *= expf(-p->sigma[j] * sr->tmax);
    float ss[3];
    if (with_lb == 2 && sh->valid && !p->medium && spt_med_scatter(s, spt_med(s, i), p->lam, ss)) /* what scatters out on the way */
        for (int j = 0; j < 3; j++) sh->L[j] *= expf(-ss[j] * sr->tmax);
    if (sh->valid)
        for (int j = 0; j < SPT_NLAMBDA; j++) sh->L[j] *= spt_med_scale(s, spt_med(s, i));

    if (ggx) { /* the reflected ray is already set */
        for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= bt[j];
        if (!(p->pdf_bsdf > 0.0f)) p->alive = 0u;
        if (p->alive && depth >= 2u &&
            !spt_roulette(p, spt_rnd(i, pass, d1, 10u, s->seed), 0.95f))
            p->alive = 0u;
        if (!p->alive) spt_inert(r);
        return;
    }

    if (glass) {
        float f[3], wi[3];
        if (sh->valid) {
            float cos_s = spt_dot(ns, sr->dir);
            LbV wl = lb_v(spt_dot(sr->dir, lb.tx), spt_dot(sr->dir, lb.ty), cos_s);
            float pb = lobe ? spt_lobe_eval(&lb, lobe, s->tex + m->e_off, wl, f) : spt_lb_glass_eval(&lb, inside, wl, f);
            float w = nee_pdf > 0.0f ? nee_pdf * nee_pdf / (nee_pdf * nee_pdf + pb * pb) : 1.0f;
            for (int j = 0; j < 3; j++) sh->L[j] *= w * SPT_PI * f[j] / fabsf(cos_s);
            if (!(f[0] + f[1] + f[2] > 0.0f)) sh->valid = 0u;
        }
        LbSample b;
        float u = spt_rnd(i, pass, d1, 13u, s->seed), x = spt_rnd(i, pass, d1, 3u, s->seed), y = spt_rnd(i, pass, d1, 4u, s->seed);
        float z = spt_rnd(i, pass, d1, 14u, s->seed);
        int ok = lobe ? spt_lobe_draw(&lb, lobe, s->tex + m->e_off, u, x, y, z, &b)
                      : spt_lb_glass_draw(&lb, inside, u, x, y, z,
                                          spt_rnd(i, pass, d1, 15u, s->seed), &b);
        if (ok) {
            for (int c = 0; c < 3; c++) wi[c] = b.wi.x * lb.tx[c] + b.wi.y * lb.ty[c] + b.wi.z * ns[c];
            spt_normalize(wi);
            ok = spt_dot(wi, n) * b.wi.z > 0.0f; /* the normals agree on the side */
        }
        if (matched) {
            ok = 1;
            sh->valid = 0u;
            float o2[3];
            for (int c = 0; c < 3; c++) { wi[c] = r->dir[c]; o2[c] = org[c] - 2.0f * s->eps * n[c]; }
            if (!thin) {
                float sig[3];
                for (int j = 0; j < 3; j++)
                    sig[j] = inside ? 0.0f : spt_glass_sigma(lb.q.transmission_color[j], s->rec[i * SPT_GR_N + SPT_GR_TDEPTH],
                                                             s->rec[i * SPT_GR_N + SPT_GR_SCATC + j], s->rec[i * SPT_GR_N + SPT_GR_TSCAT]);
                spt_med_pass(md, inside, left, s->mat[tri], ior, sig);
                spt_med_sigma(s, md, p->sigma);
            }
            spt_set_ray(r, o2, wi, 1e30f);
            /* light sampling from before was blocked by this surface: the ray alone finds lamps and sun */
            p->mirror = mirror; /* not a vertex: the path is what it was */
            if (p->pdf_bsdf > 0.0f) {
                p->pdf_bsdf = 0.0f;
                p->mirror |= SPT_VIA_MIRROR;
            }
            return;
        }
        if (!ok) { p->alive = 0u; spt_inert(r); return; }
        if (b.wi.z < 0.0f) {
            const float *g = s->rec + i * SPT_GR_N;
            for (int c = 0; c < 3; c++) org[c] -= 2.0f * s->eps * n[c];
            if (!thin && !lobe) {
                float sig[3];
                for (int j = 0; j < 3; j++)
                    sig[j] = inside ? 0.0f : spt_glass_sigma(lb.q.transmission_color[j], g[SPT_GR_TDEPTH], g[SPT_GR_SCATC + j], g[SPT_GR_TSCAT]);
                if (md && !(inside && left < 0)) {
                    spt_med_pass(md, inside, left, s->mat[tri], ior, sig);
                    spt_med_sigma(s, md, p->sigma);
                } else
                    for (int j = 0; j < 3; j++) p->sigma[j] = sig[j];
            }
        }
        spt_set_ray(r, org, wi, 1e30f);
        p->pdf_bsdf = b.delta ? 0.0f : b.pdf;
        p->mirror = (b.delta ? SPT_VIA_MIRROR : 0u) | (spec ? stay | SPT_VIA_GLASS : open);
        for (int j = 0; j < 3; j++) p->T[j] *= b.weight[j];
        /* Roulette only what has lost throughput: clear glass keeps the path, or the light that
         * stays inside for hundreds of bounces is drawn so rarely that images come out dark. */
        if (fmaxf(fmaxf(p->T[0], p->T[1]), p->T[2]) <= 0.0f ||
            (depth >= 2u && !spt_roulette(p, spt_rnd(i, pass, d1, 5u, s->seed), 1.0f))) {
            p->alive = 0u;
            spt_inert(r);
        }
        return;
    }

    if (is_lb) {
        float f[3], wi[3], weight[3];
        LbV l = {0.0f, 0.0f, 1.0f};
        if (sh->valid) {
            float pb = spt_lb_eval(&lb, sr->dir, f), cos_s = spt_dot(ns, sr->dir);
            float w = nee_pdf > 0.0f ? nee_pdf * nee_pdf / (nee_pdf * nee_pdf + pb * pb) : 1.0f;
            for (int j = 0; j < 3; j++) sh->L[j] *= w * SPT_PI * f[j] / cos_s;
            if (polish && was_open && d1 < s->max_depth && (nee_pdf == 0.0f || (sr->tmax < 1e30f && !sh->light)) &&
                spt_polished(&lb, lb_v(spt_dot(sr->dir, lb.tx), spt_dot(sr->dir, lb.ty), cos_s))) sh->valid = 0u;
        }
        int kind = spt_lb_draw(&lb, spt_rnd(i, pass, d1, 13u, s->seed), spt_rnd(i, pass, d1, 3u, s->seed),
                               spt_rnd(i, pass, d1, 4u, s->seed), spt_rnd(i, pass, d1, 14u, s->seed), &l,
                               weight);
        float pdf = 0.0f; /* 0: mirror, emission is taken without MIS */
        if (kind == 1) {
            pdf = spt_lb_eval_local(&lb, l, f);
            for (int j = 0; j < 3; j++) weight[j] = f[j] / pdf;
            if (!(pdf > 0.0f)) kind = 0;
        }
        for (int c = 0; c < 3; c++) wi[c] = l.x * lb.tx[c] + l.y * lb.ty[c] + l.z * ns[c];
        spt_normalize(wi);
        if (kind == 0 || !(spt_dot(wi, n) > 0.0f)) { p->alive = 0u; spt_inert(r); return; }
        spt_set_ray(r, org, wi, 1e30f);
        p->pdf_bsdf = pdf;
        p->mirror = kind == 2 ? SPT_VIA_MIRROR | stay
                  : spec || (polish && spt_polished(&lb, l)) ? stay | SPT_VIA_GLASS : open;
        for (int j = 0; j < 3; j++) p->T[j] *= weight[j];
        if (fmaxf(fmaxf(p->T[0], p->T[1]), p->T[2]) <= 0.0f ||
            (depth >= 2u && !spt_roulette(p, spt_rnd(i, pass, d1, 5u, s->seed), 0.95f))) {
            p->alive = 0u;
            spt_inert(r);
        }
        return;
    }

    /* cosine-weighted bounce */
    float r1 = spt_rnd(i, pass, d1, 3u, s->seed);
    float r2 = spt_rnd(i, pass, d1, 4u, s->seed);
    float tx[3], ty[3];
    spt_frame(ns, tx, ty);
    float rr = sqrtf(r1), phi = 2.0f * SPT_PI * r2;
    float lx = rr * cosf(phi), ly = rr * sinf(phi), lz = sqrtf(fmaxf(0.0f, 1.0f - r1));
    for (int c = 0; c < 3; c++) {
        r->org[c] = org[c];
        r->dir[c] = lx * tx[c] + ly * ty[c] + lz * ns[c];
    }
    r->tmin = 0.0f;
    r->tmax = 1e30f;
    p->pdf_bsdf = lz / SPT_PI;
    p->mirror = open;
    float fb = exiting ? spt_exit_lobe(s->tex, mx, lz) : 1.0f;
    for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= kd[j] * fb; /* f cos / pdf */
    if (depth >= 2u && !spt_roulette(p, spt_rnd(i, pass, d1, 5u, s->seed), 0.95f))
        p->alive = 0u;
    if (spt_dot(r->dir, n) <= 0.0f) p->alive = 0u; /* below the geometric surface */
    if (p->pdf_bsdf <= 0.0f) p->alive = 0u;
    if (!p->alive) spt_inert(r);
}

SPT_FN void spt_k_shade(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays,
                        const SptHit *hits, SptRay *srays, SptShadow *S, float *xyz,
                        float *bands, int32_t *prim_mat) {
    spt_k_shade_mode(s, i, P, rays, hits, srays, S, xyz, bands, prim_mat, s->glass ? 2 : 1);
}

/* occ[i]: nonzero if the shadow ray is blocked. Returns 1 while the pixel
 * still has a path to trace. */
SPT_FN uint32_t spt_k_resolve(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays,
                              const SptShadow *S, uint32_t blocked, float *xyz,
                              float *bands) {
    SptPath *p = &P[i];
    if (S[i].valid && !blocked)
        spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, p->lam, S[i].L);
    if (p->sample >= s->spp) return 0u; /* done: alive is already 0 */
    if (p->alive && p->depth < s->max_depth) return 1u;
    /* the path ended: next sample, or done */
    p->sample++;
    if (p->sample < s->spp) {
        spt_start_path(s, i, p, &rays[i]);
        return 1u;
    }
    p->alive = 0u;
    spt_inert(&rays[i]);
    return 0u;
}

#include "spt_volume.h"
#include "spt_light.h"
#include "spt_scatter.h"

#endif
