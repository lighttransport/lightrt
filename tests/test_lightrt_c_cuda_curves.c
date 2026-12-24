/*
 * test_lightrt_c_cuda_curves.c: moving round curves on CUDA against the CPU.
 *
 * A scene is uploaded in an unrelated first pose, then rebuilt, refitted and
 * rebuilt again on the device for the pose under test. Its hits must match a CPU
 * scene of that pose. The scenes are small or degenerate: few segments, uneven
 * strands, many segments in one place, one line, points without length, far from
 * the origin. Skips (exit 0) when no CUDA device exists.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lightrt_c_cuda.h"
#include "lightrt_c_tri.h"

enum { KINDS = 6, RAYS = 4000, MAX_SEGS = 20011 };
static const char *const kind_name[KINDS] = {
    "random", "one place", "line", "zero length", "far", "one strand far away"};

static uint32_t rng_state = 0x12345678u;
static float frand(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return (float)(rng_state & 0xFFFFFF) / (float)0x1000000;
}

/* At most two points per segment. */
static float xyz[MAX_SEGS * 2 * 3], start[MAX_SEGS * 2 * 3], radius[MAX_SEGS * 2];
static uint32_t first[MAX_SEGS], count[MAX_SEGS];
static lrt_ray rays[RAYS];
static lrt_hit hits[RAYS];

static void make_strands(int kind, uint32_t segs, lrt_hair_strands *h) {
    uint32_t npts = 0, nstrands = 0, left = segs, i;
    int a;
    memset(h, 0, sizeof(*h));
    while (left) {
        uint32_t m = 1 + (uint32_t)(frand() * 9);
        float x[3];
        if (m > left) m = left;
        for (a = 0; a < 3; a++) x[a] = frand() * 10;
        first[nstrands] = npts;
        count[nstrands++] = m + 1;
        for (i = 0; i <= m; i++) {
            for (a = 0; a < 3; a++) {
                float far_off = 0;
                if (kind == 1) x[a] = 5 + 0.5f * (float)(i % 2);
                else if (kind == 2) x[a] = a ? 5.0f : 10.0f * (float)npts / (float)(2 * segs + 1);
                else if (kind != 3) x[a] += frand() - 0.5f;
                if (kind == 4 || (kind == 5 && nstrands == 1)) far_off = 1e4f;
                xyz[npts * 3 + a] = x[a] + far_off;
                start[npts * 3 + a] = frand() * 10;
            }
            radius[npts++] = 0.05f + 0.1f * frand();
        }
        left -= m;
    }
    h->npoints = npts;
    h->radius = radius;
    h->nstrands = nstrands;
    h->strand_first = first;
    h->strand_count = count;
}

/* 0: the device agrees with the CPU in every pass. */
static int test_scene(lrt_cuda_engine *e, int kind, uint32_t segs) {
    lrt_result err = LRT_RESULT_OK;
    lrt_tri_build_options o;
    lrt_hair_strands h;
    lrt_tri_scene *was, *now;
    lrt_cuda_curves *c = NULL;
    const float *points = NULL;
    int bad, pass, a;
    uint32_t i;

    memset(&o, 0, sizeof(o));
    o.layout = LRT_TRI_LAYOUT_BVH4;
    make_strands(kind, segs, &h);
    h.points = start;
    was = lrt_roundcurve_shared_scene_build(&h, &o, &err);
    h.points = xyz;
    now = lrt_roundcurve_shared_scene_build(&h, &o, &err);
    if (was) c = lrt_cuda_curves_upload(e, was, &err);
    bad = !now || !c || lrt_tri_curve_shared_data(now, &points, NULL, NULL, NULL) != LRT_RESULT_OK;
    if (bad) printf("FAIL: %s, %u segments: no scene (%s)\n", kind_name[kind], segs,
                    lrt_cuda_engine_last_error(e));

    for (i = 0; i < RAYS; i++) {
        uint32_t to = (uint32_t)(frand() * (float)h.npoints);
        if (to >= h.npoints) to = h.npoints - 1;
        for (a = 0; a < 3; a++) {
            const float d = frand() - 0.5f;
            rays[i].org[a] = xyz[to * 3 + a] - 20 * d + 0.2f * (frand() - 0.5f);
            rays[i].dir[a] = d;
        }
        rays[i].tmin = 0;
        rays[i].tmax = 1e9f;
    }
    /* A refit between two rebuilds: the buffers are reused. */
    for (pass = 0; pass < 3 && !bad; pass++) {
        int differ = 0, nhit = 0;
        if (pass == 1)
            bad = lrt_cuda_curves_refit(e, c, points, h.npoints, 0, &err) ||
                  lrt_cuda_curves_wait(e, &err);
        else
            bad = lrt_cuda_curves_rebuild(e, c, points, h.npoints, 0, &err);
        if (!bad) bad = lrt_cuda_curves_trace(e, c, rays, RAYS, hits, &err) < 0;
        if (bad) {
            printf("FAIL: %s, %u segments, pass %d: %s\n", kind_name[kind], segs, pass,
                   lrt_cuda_engine_last_error(e));
            break;
        }
        for (i = 0; i < RAYS; i++) {
            lrt_hit want;
            const int hit = lrt_tri_intersect1(now, &rays[i], &want);
            nhit += hit;
            differ += hit != (hits[i].prim_id != LRT_TRI_NO_HIT) ||
                      (hit && fabsf(want.t - hits[i].t) > 1e-3f * want.t + 1e-2f);
        }
        if (differ > RAYS / 1000 || nhit == 0) { /* rays that graze a tube may differ */
            printf("FAIL: %s, %u segments, pass %d: %d of %d hits differ\n", kind_name[kind],
                   segs, pass, differ, nhit);
            bad = 1;
        }
    }
    lrt_cuda_curves_free(e, c);
    lrt_tri_scene_free(was);
    lrt_tri_scene_free(now);
    return bad;
}

int main(void) {
    static const uint32_t segs[] = {1, 2, 4, 5, 6, 9, 16, 17, 31, 33, 64, 127, 129, 1000, MAX_SEGS};
    const int nsizes = (int)(sizeof(segs) / sizeof(segs[0]));
    lrt_result err = LRT_RESULT_OK;
    lrt_cuda_engine *e = lrt_cuda_engine_create(NULL, &err);
    int kind, i, bad = 0;
    if (!e) {
        printf("SKIP: no CUDA device\n");
        return 0;
    }
    for (kind = 0; kind < KINDS; kind++)
        for (i = 0; i < nsizes; i++) bad += test_scene(e, kind, segs[i]);
    lrt_cuda_engine_destroy(e);
    printf("%s: %d of %d scenes\n", bad ? "FAILED" : "PASS", bad ? bad : KINDS * nsizes, KINDS * nsizes);
    return bad != 0;
}
