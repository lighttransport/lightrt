/* pathtrace_internal.h - geometry helpers shared by the RGB (pathtrace.c) and spectral
 * (pathtrace_spec.c) integrators. */
#ifndef MTLXRENDER_PATHTRACE_INTERNAL_H_
#define MTLXRENDER_PATHTRACE_INTERNAL_H_

#include "pathtrace.h"

/* Per-hit shading geometry pulled from the flat side tables. */
typedef struct {
    v3  P;       /* world hit point */
    v3  Ns;      /* interpolated shading normal */
    v3  Ng;      /* geometric normal */
    v3  dpdu;    /* UV tangent */
    float uv[2];
    int surface_node;
} HitInfo;

v3 pt_ray_point(const lrt_ray *r, float t);
void pt_fill_hit(const Scene *s, const MaterialBinding *bind, const lrt_ray *ray, const lrt_hit *hit,
                 HitInfo *hi);
lrt_ray pt_make_ray(v3 org, v3 dir, v3 ng, float tmax);
float pt_mis_power(float a, float b);

/* A scene may hold volumes only. */
static inline int pt_intersect(const Scene *s, const lrt_ray *r, lrt_hit *h) { return s->bvh && lrt_tri_intersect1(s->bvh, r, h); }
static inline int pt_occluded(const Scene *s, const lrt_ray *r) { return s->bvh && lrt_tri_occluded1(s->bvh, r); }

#endif
