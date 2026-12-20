/*
 * spectral_pt - spectral wavefront path tracer for OBJ/MTL/EXR scenes.
 *
 *   spectral_pt scene.obj [--cam scene.cam] [--backend cpu|cuda|vk]
 *               [--spp N] [--w W] [--h H] [--depth D] [--seed S]
 *               [--exposure E] [--out prefix] [--check-uniform]
 *   spectral_pt --diff a.exr b.exr
 *
 * Integrator: hero-wavelength sampling (SPT_NLAMBDA wavelengths per path,
 * uniform on 380-780 nm), Lambertian BSDF, next-event estimation on emissive
 * triangles with power-heuristic MIS, Russian roulette from depth 3. No
 * environment. Shading runs on the host; ray queries go to the selected
 * backend (spt_tracer.c), so backends share every random number.
 *
 * Outputs <prefix>.exr (emissive spectral EXR, 80 bands of 5 nm centred at
 * 382.5..777.5 nm, mean spectral radiance in W sr^-1 m^-2 nm^-1) and
 * <prefix>.ppm (CIE 1931 2 deg -> linear sRGB, exposure, sRGB OETF).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "exr.h"
#include "spt.h"

/* SP_CMF[81][3] (380..780 nm, 5 nm) and SP_YBAR_INTEGRAL, from mtlxrender. */
#include "../mtlxrender/spectral_tables.inc"

#define NBANDS 80
#define PI_F 3.14159265358979f

/* ---- small vector helpers ------------------------------------------------ */
static void v_sub(float *o, const float *a, const float *b) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}
static float v_dot(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static void v_cross(float *o, const float *a, const float *b) {
    float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2],
          z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z;
}
static void v_norm(float *a) {
    float l = sqrtf(v_dot(a, a));
    if (l > 0) { a[0] /= l; a[1] /= l; a[2] /= l; }
}

/* ---- counter-based RNG: identical numbers for every backend ------------ */
static uint32_t hash4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= (c + 0x165667B1u) * 0xC2B2AE3Du;
    h ^= (d + 0x27D4EB2Fu) * 0x9E3779B1u;
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return h;
}
static float rnd(uint32_t pix, uint32_t pass, uint32_t depth, uint32_t dim,
                 uint32_t seed) {
    return (float)(hash4(pix, pass ^ (seed << 16), depth, dim) >> 8) * (1.0f / 16777216.0f);
}

static void cmf(float nm, float xyz[3]) {
    float f = (nm - SPT_LAMBDA0) / SPT_DLAMBDA;
    int i = (int)f;
    if (f < 0 || i >= SPT_NB) { xyz[0] = xyz[1] = xyz[2] = 0; return; }
    if (i >= SPT_NB - 1) { i = SPT_NB - 2; f = (float)(SPT_NB - 1); }
    float t = f - (float)i;
    for (int c = 0; c < 3; c++) xyz[c] = SP_CMF[i][c] * (1 - t) + SP_CMF[i + 1][c] * t;
}

/* ---- scene geometry queries --------------------------------------------- */
typedef struct {
    float p[3], ng[3]; /* ng: unnormalized geometric normal (winding) */
    float uv[2];
    float area;
} SurfPt;

static void surf(const SptScene *s, uint32_t tri, float b1, float b2, SurfPt *o) {
    const float *v = s->verts + (size_t)tri * 9;
    const float *t = s->uvs + (size_t)tri * 6;
    float b0 = 1.0f - b1 - b2;
    for (int c = 0; c < 3; c++) o->p[c] = b0 * v[c] + b1 * v[3 + c] + b2 * v[6 + c];
    o->uv[0] = b0 * t[0] + b1 * t[2] + b2 * t[4];
    o->uv[1] = b0 * t[1] + b1 * t[3] + b2 * t[5];
    float e1[3], e2[3];
    v_sub(e1, v + 3, v);
    v_sub(e2, v + 6, v);
    v_cross(o->ng, e1, e2);
    o->area = 0.5f * sqrtf(v_dot(o->ng, o->ng));
}

/* ---- path state ---------------------------------------------------------- */
typedef struct {
    float T[SPT_NLAMBDA];
    float lam[SPT_NLAMBDA];
    float pdf_bsdf; /* solid-angle pdf of the last bounce; 0 = camera ray */
    uint32_t pix;
    int alive;
} Path;

typedef struct {
    float L[SPT_NLAMBDA]; /* unoccluded NEE contribution */
    int valid;
} Shadow;

typedef struct {
    int w, h, spp, depth;
    uint32_t seed;
    float exposure;
    SptCamera cam;
} Opts;

static void add_sample(double *xyz, double *bands, const float *lam,
                       const float *L) {
    /* E[f(lambda)/p(lambda)] with p = 1/400 per wavelength, averaged over N */
    const float w = (SPT_LAMBDA1 - SPT_LAMBDA0) / (float)SPT_NLAMBDA;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        if (!(L[j] > 0.0f)) continue;
        float c[3];
        cmf(lam[j], c);
        for (int k = 0; k < 3; k++) xyz[k] += (double)(L[j] * c[k] * w);
        int b = (int)((lam[j] - SPT_LAMBDA0) / 5.0f);
        if (b >= 0 && b < NBANDS) bands[b] += (double)(L[j] * w / 5.0f);
    }
}

static void render(const SptScene *s, SptTracer *tr, const Opts *o, double *xyz,
                   double *bands, int32_t *prim_mat) {
    const uint32_t N = (uint32_t)o->w * (uint32_t)o->h;
    Path *P = (Path *)calloc(N, sizeof(Path));
    Shadow *S = (Shadow *)calloc(N, sizeof(Shadow));
    lrt_ray *rays = (lrt_ray *)malloc(N * sizeof(lrt_ray));
    lrt_ray *srays = (lrt_ray *)malloc(N * sizeof(lrt_ray));
    lrt_hit *hits = (lrt_hit *)malloc(N * sizeof(lrt_hit));
    uint8_t *occ = (uint8_t *)malloc(N);
    if (!P || !S || !rays || !srays || !hits || !occ) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }

    float fwd[3], right[3], up[3];
    v_sub(fwd, o->cam.target, o->cam.eye);
    v_norm(fwd);
    v_cross(right, fwd, o->cam.up);
    v_norm(right);
    v_cross(up, right, fwd);
    float th = tanf(o->cam.fov_deg * PI_F / 360.0f), tw = th * (float)o->w / (float)o->h;
    float scale = 0.0f;
    for (size_t i = 0; i < s->ntris * 9; i++) scale = fmaxf(scale, fabsf(s->verts[i]));
    const float eps = 1e-5f * (scale > 1 ? scale : 1);

    for (int pass = 0; pass < o->spp; pass++) {
        /* camera rays */
#pragma omp parallel for
        for (long i = 0; i < (long)N; i++) {
            uint32_t px = (uint32_t)i % (uint32_t)o->w, py = (uint32_t)i / (uint32_t)o->w;
            Path *p = &P[i];
            p->pix = (uint32_t)i;
            p->alive = 1;
            p->pdf_bsdf = 0.0f;
            float hero = rnd((uint32_t)i, (uint32_t)pass, 0, 0, o->seed);
            for (int j = 0; j < SPT_NLAMBDA; j++) {
                p->T[j] = 1.0f;
                float x = hero + (float)j / (float)SPT_NLAMBDA;
                p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
            }
            float sx = ((float)px + rnd((uint32_t)i, (uint32_t)pass, 0, 1, o->seed)) / (float)o->w;
            float sy = ((float)py + rnd((uint32_t)i, (uint32_t)pass, 0, 2, o->seed)) / (float)o->h;
            float a = (2 * sx - 1) * tw, b = (1 - 2 * sy) * th;
            lrt_ray *r = &rays[i];
            for (int c = 0; c < 3; c++) {
                r->org[c] = o->cam.eye[c];
                r->dir[c] = fwd[c] + a * right[c] + b * up[c];
            }
            v_norm(r->dir);
            r->tmin = 0.0f;
            r->tmax = 1e30f;
        }

        for (int depth = 0; depth < o->depth; depth++) {
            tr->closest(tr, rays, hits, N);
            uint32_t ns = 0; /* shadow rays are indexed like paths */
            (void)ns;
#pragma omp parallel for
            for (long i = 0; i < (long)N; i++) {
                Path *p = &P[i];
                Shadow *sh = &S[i];
                sh->valid = 0;
                srays[i].tmin = 0; srays[i].tmax = -1.0f; /* inert */
                memcpy(srays[i].org, rays[i].org, sizeof srays[i].org);
                srays[i].dir[0] = 0; srays[i].dir[1] = 0; srays[i].dir[2] = 1;
                if (!p->alive) continue;
                const lrt_hit *h = &hits[i];
                if (h->prim_id == LRT_TRI_NO_HIT) { p->alive = 0; continue; }
                const lrt_ray *r = &rays[i];
                uint32_t tri = h->prim_id;
                const SptMaterial *m = &s->mats[s->mat[tri]];
                if (depth == 0 && pass == 0 && prim_mat) prim_mat[i] = (int32_t)s->mat[tri];
                SurfPt sp;
                surf(s, tri, h->u, h->v, &sp);
                float ng[3] = {sp.ng[0], sp.ng[1], sp.ng[2]};
                v_norm(ng);
                float cos_front = -v_dot(ng, r->dir);

                /* emission hit by the path (front face only) */
                if (m->emissive && cos_front > 0.0f) {
                    float w = 1.0f;
                    if (p->pdf_bsdf > 0.0f) {
                        int li = (int)s->tri_light_index[tri];
                        float pl = s->light_pmf[li] / sp.area * h->t * h->t / cos_front;
                        w = p->pdf_bsdf * p->pdf_bsdf /
                            (p->pdf_bsdf * p->pdf_bsdf + pl * pl);
                    }
                    float L[SPT_NLAMBDA];
                    for (int j = 0; j < SPT_NLAMBDA; j++)
                        L[j] = w * p->T[j] * spt_tex_eval(&m->ke, sp.uv[0], sp.uv[1], p->lam[j]);
                    double *px = xyz + (size_t)p->pix * 3;
                    add_sample(px, bands + (size_t)p->pix * NBANDS, p->lam, L);
                }

                /* two-sided Lambertian */
                float n[3] = {ng[0], ng[1], ng[2]};
                if (cos_front < 0.0f) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
                float kd[SPT_NLAMBDA], kmax = 0.0f;
                for (int j = 0; j < SPT_NLAMBDA; j++) {
                    kd[j] = fminf(fmaxf(spt_tex_eval(&m->kd, sp.uv[0], sp.uv[1], p->lam[j]), 0.0f), 1.0f);
                    kmax = fmaxf(kmax, kd[j]);
                }
                if (kmax <= 0.0f) { p->alive = 0; continue; }
                float org[3];
                for (int c = 0; c < 3; c++) org[c] = sp.p[c] + n[c] * eps;

                /* next-event estimation */
                if (s->nlights > 0) {
                    float u0 = rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 0, o->seed);
                    float u1 = rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 1, o->seed);
                    float u2 = rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 2, o->seed);
                    size_t lo = 0, hi = s->nlights - 1;
                    while (lo < hi) {
                        size_t mid = (lo + hi) / 2;
                        if (s->light_cdf[mid] < u0) lo = mid + 1; else hi = mid;
                    }
                    uint32_t lt = s->light_tris[lo];
                    float su = sqrtf(u1);
                    SurfPt lp;
                    surf(s, lt, u2 * su, 1.0f - su, &lp);
                    float d[3];
                    v_sub(d, lp.p, org);
                    float dist2 = v_dot(d, d), dist = sqrtf(dist2);
                    float wi[3] = {d[0] / dist, d[1] / dist, d[2] / dist};
                    float lng[3] = {lp.ng[0], lp.ng[1], lp.ng[2]};
                    v_norm(lng);
                    float cos_s = v_dot(n, wi), cos_l = -v_dot(lng, wi);
                    if (cos_s > 0.0f && cos_l > 0.0f) {
                        const SptMaterial *lm = &s->mats[s->mat[lt]];
                        float pl = s->light_pmf[lo] / lp.area * dist2 / cos_l;
                        float pb = cos_s / PI_F;
                        float w = pl * pl / (pl * pl + pb * pb);
                        for (int j = 0; j < SPT_NLAMBDA; j++)
                            sh->L[j] = w * p->T[j] * kd[j] / PI_F *
                                       spt_tex_eval(&lm->ke, lp.uv[0], lp.uv[1], p->lam[j]) *
                                       cos_s / pl;
                        sh->valid = 1;
                        lrt_ray *sr = &srays[i];
                        memcpy(sr->org, org, sizeof org);
                        memcpy(sr->dir, wi, sizeof wi);
                        sr->tmin = 0.0f;
                        sr->tmax = dist * (1.0f - 1e-4f);
                    }
                }

                /* cosine-weighted bounce */
                float r1 = rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 3, o->seed);
                float r2 = rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 4, o->seed);
                float tx[3], ty[3];
                float a[3] = {fabsf(n[0]) > 0.9f ? 0.0f : 1.0f, fabsf(n[0]) > 0.9f ? 1.0f : 0.0f, 0.0f};
                v_cross(tx, a, n);
                v_norm(tx);
                v_cross(ty, n, tx);
                float rr = sqrtf(r1), phi = 2.0f * PI_F * r2;
                float lx = rr * cosf(phi), ly = rr * sinf(phi), lz = sqrtf(fmaxf(0.0f, 1.0f - r1));
                lrt_ray *nr = &rays[i];
                for (int c = 0; c < 3; c++) {
                    nr->org[c] = org[c];
                    nr->dir[c] = lx * tx[c] + ly * ty[c] + lz * n[c];
                }
                nr->tmin = 0.0f;
                nr->tmax = 1e30f;
                p->pdf_bsdf = lz / PI_F;
                for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] *= kd[j]; /* f cos / pdf */
                if (depth >= 2) {
                    float q = 0.0f;
                    for (int j = 0; j < SPT_NLAMBDA; j++) q = fmaxf(q, p->T[j]);
                    q = fminf(q, 0.95f);
                    if (rnd(p->pix, (uint32_t)pass, (uint32_t)depth + 1, 5, o->seed) >= q) p->alive = 0;
                    else for (int j = 0; j < SPT_NLAMBDA; j++) p->T[j] /= q;
                }
                if (p->pdf_bsdf <= 0.0f) p->alive = 0;
            }

            tr->occluded(tr, srays, occ, N);
            for (uint32_t i = 0; i < N; i++)
                if (S[i].valid && !occ[i])
                    add_sample(xyz + (size_t)P[i].pix * 3, bands + (size_t)P[i].pix * NBANDS,
                               P[i].lam, S[i].L);
            /* dead paths keep an inert ray: tmax < tmin never hits */
            for (uint32_t i = 0; i < N; i++)
                if (!P[i].alive) { rays[i].tmin = 0.0f; rays[i].tmax = -1.0f; }
        }
    }
    free(P); free(S); free(rays); free(srays); free(hits); free(occ);
}

/* ---- output -------------------------------------------------------------- */
static unsigned char to8(float v) {
    v = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    return (unsigned char)(v * 255.0f + 0.5f);
}

static int write_ppm(const char *path, const double *xyz, int w, int h, int spp,
                     float exposure) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        /* XYZ normalized so that a flat spectral radiance of 1 has Y = 1 */
        float X = (float)(xyz[i * 3] / spp / SP_YBAR_INTEGRAL) * exposure;
        float Y = (float)(xyz[i * 3 + 1] / spp / SP_YBAR_INTEGRAL) * exposure;
        float Z = (float)(xyz[i * 3 + 2] / spp / SP_YBAR_INTEGRAL) * exposure;
        unsigned char c[3] = {to8(3.2404542f * X - 1.5371385f * Y - 0.4985314f * Z),
                              to8(-0.9692660f * X + 1.8760108f * Y + 0.0415560f * Z),
                              to8(0.0556434f * X - 0.2040259f * Y + 1.0572252f * Z)};
        fwrite(c, 1, 3, f);
    }
    fclose(f);
    return 1;
}

static int write_exr(const char *path, const double *bands, int w, int h, int spp) {
    size_t npix = (size_t)w * (size_t)h;
    float wl[NBANDS];
    float *planes = (float *)malloc(npix * NBANDS * sizeof(float));
    if (!planes) return 0;
    for (int b = 0; b < NBANDS; b++) {
        wl[b] = 382.5f + 5.0f * (float)b;
        for (size_t p = 0; p < npix; p++)
            planes[(size_t)b * npix + p] = (float)(bands[p * NBANDS + (size_t)b] / spp);
    }
    exr_image img;
    memset(&img, 0, sizeof img);
    exr_result r = exr_spectral_setup_emissive(NULL, w, h, NBANDS, wl, planes,
                                               "W.m^-2.sr^-1.nm^-1", &img);
    free(planes);
    if (r != EXR_SUCCESS) return 0;
    r = exr_save_to_file(path, &img, EXR_COMPRESSION_ZIP);
    exr_image_free(&img);
    return r == EXR_SUCCESS;
}

/* ---- validation ---------------------------------------------------------- */

/* Under a uniform emitter covering the hemisphere, a Lambertian patch reflects
 * L_o(lambda) = rho(lambda) L_e(lambda). Compares the mean rendered band
 * radiance over each patch's pixels with that prediction. */
static int check_uniform(const SptScene *s, const double *bands, const int32_t *pm,
                         int w, int h, int spp) {
    const SptMaterial *lamp = NULL;
    for (size_t i = 0; i < s->nmats; i++)
        if (s->mats[i].emissive) lamp = &s->mats[i];
    if (!lamp) { fprintf(stderr, "check-uniform: no emitter\n"); return 0; }
    double worst = 0.0;
    int npatch = 0;
    for (size_t mi = 0; mi < s->nmats; mi++) {
        const SptMaterial *m = &s->mats[mi];
        if (strncmp(m->name, "patch_", 6) != 0) continue;
        double acc[NBANDS] = {0};
        size_t cnt = 0;
        for (int i = 0; i < w * h; i++) {
            if (pm[i] != (int32_t)mi) continue;
            /* keep interior pixels: all 4-neighbours on the same patch */
            int x = i % w, y = i / w;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1) continue;
            if (pm[i - 1] != pm[i] || pm[i + 1] != pm[i] || pm[i - w] != pm[i] ||
                pm[i + w] != pm[i])
                continue;
            for (int b = 0; b < NBANDS; b++) acc[b] += bands[(size_t)i * NBANDS + (size_t)b];
            cnt++;
        }
        if (!cnt) continue;
        double num = 0.0, den = 0.0, maxrel = 0.0;
        for (int b = 0; b < NBANDS; b++) {
            /* band mean of rho * Le over [380 + 5b, 385 + 5b] */
            double ref = 0.0;
            for (int k = 0; k < 8; k++) {
                float nm = SPT_LAMBDA0 + 5.0f * (float)b + 5.0f * ((float)k + 0.5f) / 8.0f;
                ref += spt_tex_eval(&m->kd, 0.5f, 0.5f, nm) * spt_tex_eval(&lamp->ke, 0.5f, 0.5f, nm);
            }
            ref /= 8.0;
            double got = acc[b] / (double)cnt / spp;
            num += (got - ref) * (got - ref);
            den += ref * ref;
            float c = 382.5f + 5.0f * (float)b;
            if (c >= 420.0f && c <= 700.0f && ref > 1e-3)
                maxrel = fmax(maxrel, fabs(got - ref) / ref);
        }
        double rel = sqrt(num / (den > 0 ? den : 1));
        printf("  %-16s px %5zu  rel RMS %.4f  max rel (420-700 nm) %.4f\n", m->name,
               cnt, rel, maxrel);
        worst = fmax(worst, rel);
        npatch++;
    }
    printf("check-uniform: %d patches, worst rel RMS %.4f\n", npatch, worst);
    return npatch == 24 && worst < 0.02;
}

static int diff_exr(const char *a, const char *b) {
    exr_spectral_image A, B;
    memset(&A, 0, sizeof A);
    memset(&B, 0, sizeof B);
    if (exr_spectral_load_from_file(a, NULL, &A) != EXR_SUCCESS ||
        exr_spectral_load_from_file(b, NULL, &B) != EXR_SUCCESS) {
        fprintf(stderr, "diff: cannot load inputs\n");
        return 2;
    }
    int ok = A.width == B.width && A.height == B.height &&
             A.num_wavelengths == B.num_wavelengths;
    if (!ok) { fprintf(stderr, "diff: size mismatch\n"); return 2; }
    size_t n = (size_t)A.width * (size_t)A.height * (size_t)A.num_wavelengths;
    size_t npix = (size_t)A.width * (size_t)A.height, badpix = 0;
    double se = 0.0, ref = 0.0;
    for (size_t i = 0; i < n; i++) {
        double d = (double)A.stokes[0][i] - (double)B.stokes[0][i];
        se += d * d;
        ref += (double)A.stokes[0][i] * (double)A.stokes[0][i];
    }
    for (size_t p = 0; p < npix; p++) {
        double pd = 0.0, pr = 0.0;
        for (int b = 0; b < A.num_wavelengths; b++) {
            double x = A.stokes[0][(size_t)b * npix + p], y = B.stokes[0][(size_t)b * npix + p];
            pd += (x - y) * (x - y);
            pr += x * x;
        }
        if (pd > 1e-6 * (pr + 1e-12)) badpix++;
    }
    double rel = sqrt(se / (ref > 0 ? ref : 1));
    printf("diff: rel RMSE %.3e, pixels differing (>1e-3 rel) %zu / %zu (%.3f%%)\n", rel,
           badpix, npix, 100.0 * (double)badpix / (double)npix);
    exr_spectral_image_free(&A);
    exr_spectral_image_free(&B);
    return rel < 1e-2 ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--diff") == 0) return diff_exr(argv[2], argv[3]);
    const char *obj = NULL, *camfile = NULL, *backend = "cpu", *outp = "spectral_pt";
    int check = 0;
    Opts o = {640, 400, 16, 8, 1u, 1.0f, {{0, 0, 9}, {0, 0, 0}, {0, 1, 0}, 32.0f}};
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (!strcmp(a, "--cam") && more) camfile = argv[++i];
        else if (!strcmp(a, "--backend") && more) backend = argv[++i];
        else if (!strcmp(a, "--spp") && more) o.spp = atoi(argv[++i]);
        else if (!strcmp(a, "--w") && more) o.w = atoi(argv[++i]);
        else if (!strcmp(a, "--h") && more) o.h = atoi(argv[++i]);
        else if (!strcmp(a, "--depth") && more) o.depth = atoi(argv[++i]);
        else if (!strcmp(a, "--seed") && more) o.seed = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(a, "--exposure") && more) o.exposure = (float)atof(argv[++i]);
        else if (!strcmp(a, "--out") && more) outp = argv[++i];
        else if (!strcmp(a, "--check-uniform")) check = 1;
        else if (a[0] != '-' && !obj) obj = a;
        else { fprintf(stderr, "unknown argument %s\n", a); return 2; }
    }
    if (!obj || o.w <= 0 || o.h <= 0 || o.spp <= 0 || o.depth <= 0) {
        fprintf(stderr,
                "usage: spectral_pt scene.obj [--cam f] [--backend cpu|cuda|vk] [--spp N]\n"
                "       [--w W] [--h H] [--depth D] [--seed S] [--exposure E]\n"
                "       [--out prefix] [--check-uniform]\n"
                "       spectral_pt --diff a.exr b.exr\n");
        return 2;
    }
    char cambuf[4096];
    if (!camfile) {
        /* default: <scene>.cam next to the OBJ */
        snprintf(cambuf, sizeof cambuf, "%s", obj);
        char *dot = strrchr(cambuf, '.');
        if (dot && (size_t)(dot - cambuf) + 5 < sizeof cambuf) strcpy(dot, ".cam");
        camfile = cambuf;
        if (!spt_camera_load(camfile, &o.cam)) camfile = NULL;
    } else if (!spt_camera_load(camfile, &o.cam)) {
        fprintf(stderr, "%s: cannot read camera\n", camfile);
        return 1;
    }

    SptScene scene;
    char err[512] = "";
    if (!spt_scene_load(obj, &scene, err, sizeof err)) {
        fprintf(stderr, "error: %s\n", err);
        return 1;
    }
    SptTracer *tr = NULL;
    if (!strcmp(backend, "cpu")) tr = spt_tracer_cpu(&scene);
    else if (!strcmp(backend, "cuda")) tr = spt_tracer_cuda(&scene);
    else if (!strcmp(backend, "vk")) tr = spt_tracer_vk(&scene);
    if (!tr) {
        fprintf(stderr, "backend '%s' unavailable (not built or no device)\n", backend);
        spt_scene_free(&scene);
        return 1;
    }
    printf("scene: %zu triangles, %zu materials, %zu emissive triangles; backend %s\n",
           scene.ntris, scene.nmats, scene.nlights, tr->name);

    size_t npix = (size_t)o.w * (size_t)o.h;
    double *xyz = (double *)calloc(npix * 3, sizeof(double));
    double *bands = (double *)calloc(npix * NBANDS, sizeof(double));
    int32_t *pm = (int32_t *)malloc(npix * sizeof(int32_t));
    for (size_t i = 0; i < npix; i++) pm[i] = -1;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    render(&scene, tr, &o, xyz, bands, pm);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (double)(t1.tv_nsec - t0.tv_nsec);
    printf("rendered %dx%d, %d spp, depth %d in %.2f s\n", o.w, o.h, o.spp, o.depth, secs);

    char path[4096];
    snprintf(path, sizeof path, "%s.exr", outp);
    int ok = write_exr(path, bands, o.w, o.h, o.spp);
    printf("%s %s\n", ok ? "wrote" : "FAILED to write", path);
    snprintf(path, sizeof path, "%s.ppm", outp);
    ok = write_ppm(path, xyz, o.w, o.h, o.spp, o.exposure) && ok;
    printf("%s %s\n", ok ? "wrote" : "FAILED to write", path);
    int rc = ok ? 0 : 1;
    if (check && !check_uniform(&scene, bands, pm, o.w, o.h, o.spp)) rc = 1;
    tr->destroy(tr);
    spt_scene_free(&scene);
    free(xyz); free(bands); free(pm);
    return rc;
}
