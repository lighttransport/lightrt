/* Seam (watertightness) test for the main triangle leaf.
 *
 * A jittered heightfield mesh (adjacent triangles share exact vertices) is shot
 * with rays aimed at points ON shared edges (interior edges and diagonals) and
 * at shared vertices. Every such ray hits the mesh in exact arithmetic, so a
 * miss is a leak through a crack between two triangles. The same rays also go
 * through the multi-hit walk (lrt_tri_intersect_n), whose nearest hit must be
 * the closest hit bit for bit: it has its own node test, which must cull
 * exactly as the closest-hit traversal does. Built with -DLRT_TRI_WATERTIGHT_TRI the leaf
 * runs the proved-watertight Woop test (formal/LightRT/C/Proofs/WoopWatertight
 * .lean) and the test requires 0 leaks; otherwise it reports the default
 * Moller-Trumbore leak count. Exit 0 = pass. */
#include "lightrt_c_tri.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned long long rs = 88172645463325252ull;
static double frand(void) {
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return (double)(rs >> 11) * (1.0 / 9007199254740992.0);
}

int main(void) {
    const int g = 48;
    float *h = malloc(sizeof(float) * (g + 1) * (g + 1));
    for (int i = 0; i < (g + 1) * (g + 1); i++) h[i] = (float)(0.5 / g * frand()); /* slope <= ~1: no silhouette edges for near-vertical rays */
    size_t n = (size_t)2 * g * g;
    float *v = malloc(sizeof(float) * 9 * n);
    float P[(g + 1) * (g + 1)][3];
    for (int y = 0; y <= g; y++) for (int x = 0; x <= g; x++) {
        float *p = P[y * (g + 1) + x];
        p[0] = (float)x / g + (float)(0.3 / g * (frand() - 0.5)) * (x > 0 && x < g);
        p[1] = h[y * (g + 1) + x];
        p[2] = (float)y / g + (float)(0.3 / g * (frand() - 0.5)) * (y > 0 && y < g);
    }
    size_t k = 0;
    for (int y = 0; y < g; y++) for (int x = 0; x < g; x++) {
        int a = y * (g + 1) + x, b = a + 1, c = a + g + 1, d = c + 1;
        int T[2][3] = {{a, b, d}, {a, d, c}};
        for (int t = 0; t < 2; t++) for (int j = 0; j < 3; j++) for (int q = 0; q < 3; q++)
            v[k++] = P[T[t][j]][q];
    }
    int fails = 0;
    for (int layout = 4; layout <= 8; layout += 4) {
        lrt_tri_build_options o = {LRT_TRI_BUILD_DEFAULT, (lrt_tri_layout)layout, 0, 0};
        lrt_result err;
        lrt_tri_scene *s = lrt_tri_scene_build(v, n, &o, &err);
        if (!s) { printf("build failed\n"); return 1; }
        int rays = 0, leaks = 0, nleaks = 0;
        for (int r = 0; r < 200000; r++) {
            /* a random interior edge: diagonal a-d of a cell, or its right/top edge */
            int x = 1 + (int)(frand() * (g - 2)), y = 1 + (int)(frand() * (g - 2));
            int a = y * (g + 1) + x, e;
            int kind = r % 4;
            e = kind == 0 ? a + g + 2 : kind == 1 ? a + 1 : a + g + 1;
            double s_ = kind == 3 ? 0.0 : 0.05 + 0.9 * frand(); /* kind 3: the vertex a */
            double tgt[3];
            for (int q = 0; q < 3; q++) tgt[q] = P[a][q] + s_ * ((double)P[e][q] - P[a][q]);
            lrt_ray ray;
            double dir[3] = {0.4 * (frand() - 0.5), -1.0, 0.4 * (frand() - 0.5)};
            const int grazing = (r & 4) != 0; /* half the rays: any downward direction */
            if (grazing) {
                dir[0] = 2.0 * (frand() - 0.5);
                dir[1] = -0.02 - 0.5 * frand();
                dir[2] = 2.0 * (frand() - 0.5);
            }
            for (int q = 0; q < 3; q++) {
                ray.org[q] = (float)(tgt[q] - 2.0 * dir[q]);
                ray.dir[q] = (float)dir[q];
            }
            ray.tmin = 0.0f; ray.tmax = 1e30f;
            lrt_hit hit;
            rays++;
            int h1 = lrt_tri_intersect1(s, &ray, &hit);
            /* A grazing ray can touch a ridge from outside (both triangles on
             * one side of it), where a miss is correct; count leaks only for the
             * near-vertical rays, which always cross the surface. Both queries
             * must agree on every ray. */
            if (!h1 && !grazing) leaks++;
            lrt_hit hits[8];
            size_t nh = lrt_tri_intersect_n(s, &ray, hits, 8);
            /* The default closest hit is the nearest up to rounding (exact
             * nearest is LRT_TRI_EXACT_NEAREST): at a vertex the triangles'
             * t differ by an ulp or so, so allow a few. */
            if ((nh > 0) != (h1 != 0) ||
                (nh > 0 && fabsf(hits[0].t - hit.t) > 4.0f * 1.1920929e-7f * fabsf(hit.t)))
                nleaks++;
        }
        printf("BVH%d: %d edge/vertex rays, %d leaks, %d intersect_n mismatches [%s]\n",
               layout, rays, leaks, nleaks,
#ifdef LRT_TRI_WATERTIGHT_TRI
               "watertight"
#else
               "default MT"
#endif
        );
#ifdef LRT_TRI_WATERTIGHT_TRI
        if (leaks || nleaks) fails++;
#endif
        lrt_tri_scene_free(s);
    }
    /* A flat axis-aligned grid (y = 0.25 everywhere): every node box has zero
     * thickness in y, so a ray enters and leaves it at one rounded t, and only
     * the conservative far bound (SLAB_INFLATE) keeps it. The multi-hit walk
     * has its own node test and must keep the same boxes as the closest-hit
     * traversal. */
    for (int i = 0; i < (g + 1) * (g + 1); i++) P[i][1] = 0.25f;
    k = 0;
    for (int y = 0; y < g; y++) for (int x = 0; x < g; x++) {
        int a = y * (g + 1) + x, b = a + 1, c = a + g + 1, d = c + 1;
        int T[2][3] = {{a, b, d}, {a, d, c}};
        for (int t = 0; t < 2; t++) for (int j = 0; j < 3; j++) for (int q = 0; q < 3; q++)
            v[k++] = P[T[t][j]][q];
    }
    for (int layout = 4; layout <= 8; layout += 4) {
        lrt_tri_build_options o = {LRT_TRI_BUILD_DEFAULT, (lrt_tri_layout)layout, 0, 0};
        lrt_result err;
        lrt_tri_scene *s = lrt_tri_scene_build(v, n, &o, &err);
        if (!s) { printf("build failed\n"); return 1; }
        int misses = 0, nmiss = 0;
        for (int r = 0; r < 200000; r++) {
            double tgt[3] = {0.02 + 0.96 * frand(), 0.25, 0.02 + 0.96 * frand()};
            double dir[3] = {2.0 * (frand() - 0.5), -0.05 - frand(), 2.0 * (frand() - 0.5)};
            const double back = 1.0 + 3.0 * frand();
            lrt_ray ray;
            for (int q = 0; q < 3; q++) {
                ray.org[q] = (float)(tgt[q] - back * dir[q]);
                ray.dir[q] = (float)dir[q];
            }
            ray.tmin = 0.0f; ray.tmax = 1e30f;
            lrt_hit hit, hits[8];
            int h1 = lrt_tri_intersect1(s, &ray, &hit);
            size_t nh = lrt_tri_intersect_n(s, &ray, hits, 8);
            if (!h1) misses++;
            if ((nh > 0) != (h1 != 0)) nmiss++;
        }
        printf("BVH%d flat grid: 200000 rays, %d closest-hit misses, %d intersect_n disagree\n",
               layout, misses, nmiss);
#ifdef LRT_TRI_WATERTIGHT_TRI
        if (misses || nmiss) fails++;
#endif
        lrt_tri_scene_free(s);
    }
    free(v); free(h);
    printf("RESULT: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
