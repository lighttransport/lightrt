/* volume_path.h - one stretch of a path through the volumes of a scene, shared by the RGB
 * (pathtrace.c) and the spectral (pathtrace_spec.c) integrator. The three lanes are R, G, B or the
 * path's wavelengths. */
#ifndef VOLUME_PATH_H_
#define VOLUME_PATH_H_

#include "pathtrace_internal.h"
#include "vdb_volume.h"

/* Light of the sky, the sun and the flames that arrives at P and is scattered into the direction of a ray
 * travelling along d, visibility included. mis: weight the sky against phase function sampling. */
typedef void (*VolumeLight)(void *ctx, v3 P, v3 d, const LvVolume *phase, int mis, float L[3]);

typedef struct {
    const VdbVolumes *v; /* NULL: no volumes */
    LvLanes L[LV_MAX];
    float nm[3];
    LvRng rng;
    int mode, scattered;
    float step;
} VolumePath;

static inline void volume_begin(VolumePath *p, const RenderConfig *cfg, const float *nm, pcg32 *rng) {
    p->v = cfg->volumes;
    if (!p->v) return;
    vdb_lanes(p->v, nm, p->L);
    for (int j = 0; j < 3; j++) p->nm[j] = nm ? nm[j] : 0.0f;
    const uint32_t a = pcg32_next(rng), b = pcg32_next(rng);
    lv_seed(&p->rng, a, b);
    p->mode = cfg->volume_mode;
    p->scattered = 0;
    p->step = p->v->voxel * (cfg->volume_step > 0.0f ? cfg->volume_step : 1.0f);
}

/* Multiplies L by the transmittance of the volumes along a shadow ray. */
static inline void volume_shadow(VolumePath *p, const lrt_ray *r, float L[3]) {
    if (!p->v) return;
    float T[3];
    if (p->mode == VOLUME_MARCH) lv_march_transmittance(&p->v->lv, p->L, r->org, r->dir, r->tmax, p->step, T);
    else lv_transmittance(&p->v->lv, p->L, r->org, r->dir, r->tmax, T, &p->rng);
    for (int j = 0; j < 3; j++) L[j] *= T[j];
}

/* A flame seen from P (lv_flame_sample): the direction, radiance times transmittance, and density.
 * Only when paths scatter any number of times, for only then do rays from everywhere collect the
 * flames' light, less the share of these samples: volume_step's flame_pdf. */
static inline int volume_flames(const VolumePath *p) { return p->v && p->v->lv.nflame && p->mode == VOLUME_PATH; }
static inline int volume_flame(VolumePath *p, v3 P, lrt_ray *r, float e[3], float *pdf) {
    const float o[3] = {P.x, P.y, P.z}, u[4] = {lv_rnd(&p->rng), lv_rnd(&p->rng), lv_rnd(&p->rng), lv_rnd(&p->rng)};
    if (!lv_flame_sample(&p->v->lv, p->L, p->nm, o, u, r->dir, &r->tmax, e, pdf)) return 0;
    r->org[0] = P.x; r->org[1] = P.y; r->org[2] = P.z;
    r->tmin = 0.0f;
    return 1;
}

static inline void volume_march(VolumePath *p, const lrt_ray *r, float tmax, float T[3], float rad[3], VolumeLight light, void *ctx) {
    const LvScene *s = &p->v->lv;
    LvState w;
    float t, t1;
    if (!lv_begin(s, r->org, r->dir, tmax, &w, &t, &t1)) return;
    const v3 d = v3_make(r->dir[0], r->dir[1], r->dir[2]);
    while (t < t1 && lv_max3(T) > 1e-4f) {
        float end = t1;
        const float M = lv_majorant(s, p->L, &w, t, &end);
        if (!(end > t)) end = nextafterf(t, 3.0e38f);
        if (M > 0.0f) {
            const int n = 1 + (int)((end - t) / p->step);
            const float h = (end - t) / (float)n;
            for (int m = 0; m < n; m++) {
                const float x = t + h * ((float)m + 0.5f);
                float st[3] = {0, 0, 0}, src[3] = {0, 0, 0};
                for (int i = 0; i < s->n; i++) {
                    const LvVolume *v = &s->v[i];
                    const float a = lv_walk_value(&v->rho, &w.rho[i], x), q = lv_walk_value(&v->soot, &w.soot[i], x);
                    float in[3] = {0, 0, 0}, B[3] = {0, 0, 0};
                    if (a * lv_max3(p->L[i].ss) > 0.0f) light(ctx, pt_ray_point(r, x), d, v, 0, in);
                    const float b = lv_soot(v, q);
                    if (b > 0.0f) {
                        const v3 at = pt_ray_point(r, x);
                        const float y[3] = {at.x, at.y, at.z};
                        const float k = v->temp_is_soot ? q : lv_present(&v->temp) ? lv_field_at(&v->temp, y) : 0.0f;
                        lv_blackbody(s, p->nm, v->t_off + v->t_scale * k, B);
                    }
                    for (int j = 0; j < 3; j++) {
                        st[j] += a * p->L[i].st[j] + b * p->L[i].ks[j];
                        src[j] += a * (p->L[i].ss[j] * in[j] + p->L[i].em[j]) + b * p->L[i].ks[j] * v->bb * B[j];
                    }
                }
                for (int j = 0; j < 3; j++) {
                    const float e = expf(-st[j] * h);
                    rad[j] += T[j] * src[j] * (st[j] * h > 1e-4f ? (1.0f - e) / st[j] : h);
                    T[j] *= e;
                }
            }
        }
        t = end;
    }
}

/* From the ray's origin to the surface at tmax. T and rad are the path's throughput and radiance.
 * LV_SCATTER: *ray is the scattered ray and *pdf its density; LV_PASS: go on at the surface or the
 * sky; LV_END: the path is over. flame_pdf: the density of the ray's direction if a flame was
 * sampled at its origin, else 0. */
static inline int volume_step(VolumePath *p, lrt_ray *ray, float tmax, float flame_pdf, float T[3], float rad[3], float *pdf, VolumeLight light, void *ctx) {
    if (!p->v) return LV_PASS;
    const LvScene *s = &p->v->lv;
    if (p->mode == VOLUME_MARCH) {
        volume_march(p, ray, tmax, T, rad, light, ctx);
        return lv_max3(T) > 1e-4f ? LV_PASS : LV_END;
    }
    if (p->mode == VOLUME_SINGLE && p->scattered) {
        float tr[3];
        lv_transmittance(s, p->L, ray->org, ray->dir, tmax, tr, &p->rng);
        for (int j = 0; j < 3; j++) T[j] *= tr[j];
        return lv_max3(T) > 0.0f ? LV_PASS : LV_END;
    }
    float t;
    int k;
    const int e = lv_track(s, p->L, p->nm, ray->org, ray->dir, tmax, flame_pdf > 0.0f ? 1.0f / flame_pdf : 0.0f, T, rad, &p->rng, &t, &k);
    if (e != LV_SCATTER) return e;
    p->scattered = 1;
    const float d[3] = {ray->dir[0], ray->dir[1], ray->dir[2]};
    const v3 P = pt_ray_point(ray, t);
    float in[3] = {0, 0, 0}, w[3];
    light(ctx, P, v3_make(d[0], d[1], d[2]), &s->v[k], 1, in);
    for (int j = 0; j < 3; j++) rad[j] += T[j] * in[j];
    const float u0 = lv_rnd(&p->rng), u1 = lv_rnd(&p->rng), u2 = lv_rnd(&p->rng);
    *pdf = lv_phase_sample(&s->v[k], d, u0, u1, u2, w);
    const float m = lv_max3(T);
    if (m < 0.5f) { /* roulette; white media keep their paths */
        if (!(lv_rnd(&p->rng) < 2.0f * m)) return LV_END;
        const float q = rr_grid_probability(2.0f * m);
        for (int j = 0; j < 3; j++) T[j] /= q;
    }
    const float l = 1.0f / sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    ray->org[0] = P.x; ray->org[1] = P.y; ray->org[2] = P.z;
    for (int j = 0; j < 3; j++) ray->dir[j] = w[j] * l;
    ray->tmin = 0.0f;
    ray->tmax = 1e30f;
    return LV_SCATTER;
}

#endif
