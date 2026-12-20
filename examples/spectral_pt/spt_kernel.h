/*
 * spt_kernel.h - spectral_pt shading kernels, shared by the CPU (C11) and the
 * CUDA backend. vk/spt_shade.comp is a line-for-line GLSL port: keep the two
 * in step.
 *
 * One path per pixel per pass. Per bounce:
 *   spt_k_raygen  (depth 0 only)  camera ray + path init
 *   <closest-hit trace of rays>
 *   spt_k_shade   emission (MIS), NEE shadow ray, cosine bounce, roulette
 *   <occlusion trace of shadow rays>
 *   spt_k_resolve add unoccluded NEE, make dead paths' rays inert
 * Every pixel is owned by one invocation, so accumulation needs no atomics.
 */
#ifndef SPECTRAL_PT_KERNEL_H_
#define SPECTRAL_PT_KERNEL_H_

#include <math.h>
#include <stdint.h>

#ifdef __CUDACC__
#define SPT_FN __host__ __device__ static inline
#else
#define SPT_FN static inline
#endif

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

typedef struct SptPath {
    float T[SPT_NLAMBDA];
    float lam[SPT_NLAMBDA];
    float pdf_bsdf; /* solid-angle pdf of the last bounce; 0 = camera ray */
    uint32_t alive;
    uint32_t pad[2];
} SptPath; /* 12 words */

typedef struct SptShadow {
    float L[SPT_NLAMBDA];
    uint32_t valid;
    uint32_t pad[3];
} SptShadow; /* 8 words */

/* A spectral texture is w*h texels of SPT_NB floats at tex[off]. */
typedef struct SptMatK {
    uint32_t kd_off, kd_w, kd_h;
    uint32_t ke_off, ke_w, ke_h;
    uint32_t emissive, pad;
} SptMatK; /* 8 words */

typedef struct SptCamK {
    float eye[3], fwd[3], right[3], up[3];
    float tan_h, tan_w;
} SptCamK;

typedef struct SptKScene {
    const float *verts;      /* 9 per triangle */
    const float *uvs;        /* 6 per triangle */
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
    float p_sun;     /* probability that NEE samples the sun, not an area light */
    uint32_t w, h;
    uint32_t seed;
    float eps;
    SptCamK cam;
} SptKScene;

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
        int b = (int)((lam[j] - SPT_LAMBDA0) / 5.0f);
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

/* Environment radiance seen along unit direction d (Y up; lat-long with
 * u = atan2(d.x, -d.z) / 2pi + 0.5 and image row 0 at the zenith). */
SPT_FN float spt_env(const SptKScene *s, const float *d, float nm) {
    if (s->env_w == 0u) return 0.0f;
    float u = atan2f(d[0], -d[2]) * (0.5f / SPT_PI) + 0.5f;
    float v = 1.0f - acosf(fminf(fmaxf(d[1], -1.0f), 1.0f)) / SPT_PI;
    return spt_tex(s->tex, s->env_off, s->env_w, s->env_h, u, v, nm);
}

/* Orthonormal tangents of unit n. */
SPT_FN void spt_frame(const float *n, float *tx, float *ty) {
    float a[3] = {fabsf(n[0]) > 0.9f ? 0.0f : 1.0f, fabsf(n[0]) > 0.9f ? 1.0f : 0.0f, 0.0f};
    spt_cross(tx, a, n);
    spt_normalize(tx);
    spt_cross(ty, n, tx);
}

/* ---- kernels --------------------------------------------------------------- */
SPT_FN void spt_k_raygen(const SptKScene *s, uint32_t i, uint32_t pass,
                         SptPath *P, SptRay *rays) {
    uint32_t px = i % s->w, py = i / s->w;
    SptPath *p = &P[i];
    p->alive = 1u;
    p->pdf_bsdf = 0.0f;
    float hero = spt_rnd(i, pass, 0u, 0u, s->seed);
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        p->T[j] = 1.0f;
        float x = hero + (float)j / (float)SPT_NLAMBDA;
        p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
    }
    float sx = ((float)px + spt_rnd(i, pass, 0u, 1u, s->seed)) / (float)s->w;
    float sy = ((float)py + spt_rnd(i, pass, 0u, 2u, s->seed)) / (float)s->h;
    float a = (2.0f * sx - 1.0f) * s->cam.tan_w, b = (1.0f - 2.0f * sy) * s->cam.tan_h;
    SptRay *r = &rays[i];
    for (int c = 0; c < 3; c++) {
        r->org[c] = s->cam.eye[c];
        r->dir[c] = s->cam.fwd[c] + a * s->cam.right[c] + b * s->cam.up[c];
    }
    spt_normalize(r->dir);
    r->tmin = 0.0f;
    r->tmax = 1e30f;
}

/* prim_mat (optional): material of the primary hit, written at depth 0. */
SPT_FN void spt_k_shade(const SptKScene *s, uint32_t i, uint32_t pass,
                        uint32_t depth, SptPath *P, SptRay *rays, const SptHit *hits,
                        SptRay *srays, SptShadow *S, float *xyz, float *bands,
                        int32_t *prim_mat) {
    SptPath *p = &P[i];
    SptShadow *sh = &S[i];
    sh->valid = 0u;
    SptRay *sr = &srays[i];
    for (int c = 0; c < 3; c++) { sr->org[c] = 0.0f; sr->dir[c] = 0.0f; }
    sr->dir[2] = 1.0f;
    spt_inert(sr);
    if (!p->alive) return;
    const SptHit *h = &hits[i];
    if (h->prim_id == SPT_NO_HIT) {
        /* escaped: environment (it holds no sun, so no MIS is needed) */
        if (s->env_w) {
            float L[SPT_NLAMBDA];
            for (int j = 0; j < SPT_NLAMBDA; j++)
                L[j] = p->T[j] * spt_env(s, rays[i].dir, p->lam[j]);
            spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, p->lam, L);
        }
        p->alive = 0u;
        spt_inert(&rays[i]);
        return;
    }
    SptRay *r = &rays[i];
    uint32_t tri = h->prim_id;
    const SptMatK *m = &s->mats[s->mat[tri]];
    if (depth == 0u && prim_mat) prim_mat[i] = (int32_t)s->mat[tri];
    SptSurf sp;
    spt_surf(s, tri, h->u, h->v, &sp);
    float ng[3] = {sp.ng[0], sp.ng[1], sp.ng[2]};
    spt_normalize(ng);
    float cos_front = -spt_dot(ng, r->dir);
    float *pxyz = xyz + i * 3u, *pbands = bands + i * (uint32_t)SPT_NBANDS;

    /* emission hit by the path (front face only), MIS against NEE */
    if (m->emissive && cos_front > 0.0f) {
        float w = 1.0f;
        if (p->pdf_bsdf > 0.0f) {
            uint32_t li = (uint32_t)s->tri_light[tri];
            float pl = (1.0f - s->p_sun) * s->light_pmf[li] / sp.area * h->t * h->t / cos_front;
            w = p->pdf_bsdf * p->pdf_bsdf / (p->pdf_bsdf * p->pdf_bsdf + pl * pl);
        }
        float L[SPT_NLAMBDA];
        for (int j = 0; j < SPT_NLAMBDA; j++)
            L[j] = w * p->T[j] *
                   spt_tex(s->tex, m->ke_off, m->ke_w, m->ke_h, sp.uv[0], sp.uv[1], p->lam[j]);
        spt_accum(s->cmf, pxyz, pbands, p->lam, L);
    }

    /* two-sided Lambertian */
    float n[3] = {ng[0], ng[1], ng[2]};
    if (cos_front < 0.0f) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    float kd[SPT_NLAMBDA], kmax = 0.0f;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        kd[j] = fminf(fmaxf(spt_tex(s->tex, m->kd_off, m->kd_w, m->kd_h, sp.uv[0],
                                    sp.uv[1], p->lam[j]), 0.0f), 1.0f);
        kmax = fmaxf(kmax, kd[j]);
    }
    if (kmax <= 0.0f) { p->alive = 0u; spt_inert(r); return; }
    float org[3];
    for (int c = 0; c < 3; c++) org[c] = sp.p[c] + n[c] * s->eps;
    uint32_t d1 = depth + 1u;

    /* next-event estimation: the sun with probability p_sun (uniform cone),
     * else an area light by power, point uniform on the triangle */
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
        float cos_s = spt_dot(n, wi);
        if (cos_s > 0.0f) {
            float omega = 2.0f * SPT_PI * s->sun_omc; /* 1 / pdf */
            for (int j = 0; j < SPT_NLAMBDA; j++)
                sh->L[j] = p->T[j] * kd[j] / SPT_PI *
                           spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]) *
                           cos_s * omega / s->p_sun;
            sh->valid = 1u;
            for (int c = 0; c < 3; c++) { sr->org[c] = org[c]; sr->dir[c] = wi[c]; }
            sr->tmin = 0.0f;
            sr->tmax = 1e30f;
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
        float cos_s = spt_dot(n, wi), cos_l = -spt_dot(lng, wi);
        if (cos_s > 0.0f && cos_l > 0.0f) {
            const SptMatK *lm = &s->mats[s->mat[lt]];
            float pl = (1.0f - s->p_sun) * s->light_pmf[lo] / lp.area * dist2 / cos_l;
            float pb = cos_s / SPT_PI;
            float w = pl * pl / (pl * pl + pb * pb);
            for (int j = 0; j < SPT_NLAMBDA; j++)
                sh->L[j] = w * p->T[j] * kd[j] / SPT_PI *
                           spt_tex(s->tex, lm->ke_off, lm->ke_w, lm->ke_h, lp.uv[0],
                                   lp.uv[1], p->lam[j]) *
                           cos_s / pl;
            sh->valid = 1u;
            for (int c = 0; c < 3; c++) { sr->org[c] = org[c]; sr->dir[c] = wi[c]; }
            sr->tmin = 0.0f;
            sr->tmax = dist * (1.0f - 1e-4f);
        }
    }

    /* cosine-weighted bounce */
    float r1 = spt_rnd(i, pass, d1, 3u, s->seed);
    float r2 = spt_rnd(i, pass, d1, 4u, s->seed);
    float tx[3], ty[3];
    spt_frame(n, tx, ty);
    float rr = sqrtf(r1), phi = 2.0f * SPT_PI * r2;
    float lx = rr * cosf(phi), ly = rr * sinf(phi), lz = sqrtf(fmaxf(0.0f, 1.0f - r1));
    for (int c = 0; c < 3; c++) {
        r->org[c] = org[c];
        r->dir[c] = lx * tx[c] + ly * ty[c] + lz * n[c];
    }
    r->tmin = 0.0f;
    r->tmax = 1e30f;
    p->pdf_bsdf = lz / SPT_PI;
    for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= kd[j]; /* f cos / pdf */
    if (depth >= 2u) {
        float q = 0.0f;
        for (int j = 0; j < SPT_NLAMBDA; j++) q = fmaxf(q, p->T[j]);
        q = fminf(q, 0.95f);
        if (spt_rnd(i, pass, d1, 5u, s->seed) >= q) p->alive = 0u;
        else for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] /= q;
    }
    if (p->pdf_bsdf <= 0.0f) p->alive = 0u;
    if (!p->alive) spt_inert(r);
}

/* occ[i]: nonzero if the shadow ray is blocked. */
SPT_FN void spt_k_resolve(const SptKScene *s, uint32_t i, const SptPath *P,
                          const SptShadow *S, uint32_t blocked, float *xyz,
                          float *bands) {
    if (S[i].valid && !blocked)
        spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, P[i].lam, S[i].L);
}

#endif
