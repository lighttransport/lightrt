/*
 * test_lightrt_c_subd.c -- correctness of the Bezier-clipping patch tracer
 * (lightrt_c_subd.h). Pure C11.
 *
 *   1. Reversal-invariant crop: cropping a reversed curve to the mirrored
 *      range gives bitwise the reversed result.
 *   2. Closest hit vs brute force: random bumpy patches, random rays; the
 *      oracle intersects a dense (128x128 per patch) double-precision
 *      triangulation of the same surface. Hit/miss must agree away from
 *      silhouettes and t / position must agree within tessellation error.
 *   3. Watertightness: a uniform bicubic B-spline sheet (converted to
 *      seam-sharing Bezier patches), rays aimed inside it must never miss.
 *   4. Occlusion agrees with closest hit.
 *   5. Twisted patches: rays through a known surface point must hit at or
 *      before it, including saddles whose control rows cross the clip axis in
 *      opposite directions (a union of per-row clip ranges loses those).
 *   6. A hit's t lies in the queried [tmin, tmax].
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lightrt_c_subd.h"
#include "../lightrt_subd_kernel.h"

static int g_fail = 0;
#define CHECK(c, ...)                                     \
  do {                                                    \
    if (!(c)) {                                           \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                       \
      fprintf(stderr, "\n");                              \
      g_fail++;                                           \
    }                                                     \
  } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static double rnd(void) { /* [0,1) */
  g_rng ^= g_rng << 13;
  g_rng ^= g_rng >> 7;
  g_rng ^= g_rng << 17;
  return (double)(g_rng >> 11) * (1.0 / 9007199254740992.0);
}

/* ---- 1. crop reversal invariance ---------------------------------------- */
static void test_crop_reversal(void) {
  int bad = 0;
  for (int it = 0; it < 200000; ++it) {
    float p[12], q[12], r[12], rr[12];
    for (int k = 0; k < 12; ++k) p[k] = (float)(rnd() * 200.0 - 100.0);
    for (int k = 0; k < 4; ++k)
      for (int c = 0; c < 3; ++c) q[k * 3 + c] = p[(3 - k) * 3 + c];
    float s = (float)rnd(), t = (float)rnd();
    if (s > t) { float x = s; s = t; t = x; }
    lrt_subd_crop_curve(r, p, 3, s, t);
    lrt_subd_crop_curve(rr, q, 3, 1.0f - t, 1.0f - s);
    for (int k = 0; k < 4; ++k)
      for (int c = 0; c < 3; ++c)
        if (memcmp(&r[k * 3 + c], &rr[(3 - k) * 3 + c], sizeof(float)) != 0) bad++;
  }
  CHECK(bad == 0, "crop not reversal invariant: %d mismatches", bad);
  printf("crop reversal invariance: %s\n", bad ? "FAIL" : "ok");
}

/* ---- brute-force oracle -------------------------------------------------- */
typedef struct { double t; int hit; } bf_hit;

static void evald(const float cp[48], double u, double v, double P[3]) {
  double bu[4], bv[4];
  double su = 1 - u, sv = 1 - v;
  bu[0] = su * su * su; bu[1] = 3 * u * su * su; bu[2] = 3 * u * u * su; bu[3] = u * u * u;
  bv[0] = sv * sv * sv; bv[1] = 3 * v * sv * sv; bv[2] = 3 * v * v * sv; bv[3] = v * v * v;
  P[0] = P[1] = P[2] = 0;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i)
      for (int c = 0; c < 3; ++c) P[c] += bu[i] * bv[j] * cp[(4 * j + i) * 3 + c];
}

static int tri_d(const double o[3], const double d[3], const double a[3],
                 const double b[3], const double c[3], double *t) {
  double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
  double e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
  double p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2],
                 d[0] * e2[1] - d[1] * e2[0]};
  double det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
  if (fabs(det) < 1e-300) return 0;
  double inv = 1.0 / det;
  double s[3] = {o[0] - a[0], o[1] - a[1], o[2] - a[2]};
  double u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) * inv;
  if (u < 0 || u > 1) return 0;
  double q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2],
                 s[0] * e1[1] - s[1] * e1[0]};
  double v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
  if (v < 0 || u + v > 1) return 0;
  *t = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
  return 1;
}

#define BF_RES 128
typedef struct { double *grid; int n; } tess;

static void tessellate(const float *cps, int npatch, tess *out) {
  out->n = npatch;
  out->grid = (double *)malloc(sizeof(double) * 3 * (BF_RES + 1) * (BF_RES + 1) * npatch);
  for (int p = 0; p < npatch; ++p)
    for (int j = 0; j <= BF_RES; ++j)
      for (int i = 0; i <= BF_RES; ++i)
        evald(&cps[p * 48], (double)i / BF_RES, (double)j / BF_RES,
              &out->grid[(((size_t)p * (BF_RES + 1) + j) * (BF_RES + 1) + i) * 3]);
}

static bf_hit brute(const tess *ts, const double o[3], const double d[3]) {
  bf_hit h = {1e300, 0};
  for (int p = 0; p < ts->n; ++p) {
    const double *g = &ts->grid[(size_t)p * (BF_RES + 1) * (BF_RES + 1) * 3];
    for (int j = 0; j < BF_RES; ++j)
      for (int i = 0; i < BF_RES; ++i) {
        const double *a = &g[(j * (BF_RES + 1) + i) * 3];
        const double *b = &g[(j * (BF_RES + 1) + i + 1) * 3];
        const double *c = &g[((j + 1) * (BF_RES + 1) + i) * 3];
        const double *e = &g[((j + 1) * (BF_RES + 1) + i + 1) * 3];
        double t;
        if (tri_d(o, d, a, b, e, &t) && t > 0 && t < h.t) { h.t = t; h.hit = 1; }
        if (tri_d(o, d, a, e, c, &t) && t > 0 && t < h.t) { h.t = t; h.hit = 1; }
      }
  }
  return h;
}

/* bumpy patch over the unit square at height ~ z0 */
static void make_patch(float cp[48], float x0, float y0, float z0, float amp) {
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      float *q = &cp[(4 * j + i) * 3];
      q[0] = x0 + i / 3.0f + (float)(rnd() - 0.5) * 0.2f;
      q[1] = y0 + j / 3.0f + (float)(rnd() - 0.5) * 0.2f;
      q[2] = z0 + (float)(rnd() - 0.5) * amp;
    }
}

/* ---- 2. closest hit vs brute force ------------------------------------- */
static void test_vs_brute(void) {
  enum { NP = 12 };
  float cps[NP * 48];
  for (int p = 0; p < NP; ++p)
    make_patch(&cps[p * 48], (float)(p % 4) * 1.2f, (float)(p / 4) * 1.2f,
               (float)(rnd() * 0.6), 1.5f);
  tess ts;
  tessellate(cps, NP, &ts);
  lrt_subd_options o;
  lrt_subd_options_init(&o);
  o.eps = 1e-4f;
  char err[128];
  lrt_subd_scene *s = lrt_subd_scene_build(cps, NULL, NP, &o, err, sizeof err);
  CHECK(s != NULL, "build: %s", err);
  if (!s) return;
  int nray = 4000, agree = 0, miss_only_bf = 0, miss_only_bc = 0, tbad = 0;
  double max_dt = 0;
  for (int r = 0; r < nray; ++r) {
    double o3[3] = {rnd() * 6 - 1, rnd() * 5 - 1, 4 + rnd()};
    double tgt[3] = {rnd() * 4.6, rnd() * 3.4, rnd() * 0.6};
    double d3[3] = {tgt[0] - o3[0], tgt[1] - o3[1], tgt[2] - o3[2]};
    bf_hit b = brute(&ts, o3, d3);
    float of[3] = {(float)o3[0], (float)o3[1], (float)o3[2]};
    float df[3] = {(float)d3[0], (float)d3[1], (float)d3[2]};
    lrt_subd_hit h;
    int hit = lrt_subd_intersect1(s, of, df, 0.0f, 1e30f, 0.0f, &h);
    int occ = lrt_subd_occluded1(s, of, df, 0.0f, 1e30f, 0.0f);
    CHECK(occ == hit, "occluded %d vs intersect %d (ray %d)", occ, hit, r);
    if (hit == b.hit) {
      agree++;
      if (hit) {
        double dl = sqrt(d3[0] * d3[0] + d3[1] * d3[1] + d3[2] * d3[2]);
        double dt = fabs((double)h.t - b.t) * dl;
        if (dt > max_dt) max_dt = dt;
        /* tessellation chord error at 128^2 is ~1e-4 here; allow 2e-3 */
        if (dt > 2e-3) tbad++;
      }
    } else if (b.hit) {
      miss_only_bc++;
    } else {
      miss_only_bf++;
    }
  }
  double frac = (double)agree / nray;
  printf("vs brute force: agree %.4f (bc-only miss %d, bf-only miss %d), max |dt| %.3g, t>tol %d\n",
         frac, miss_only_bc, miss_only_bf, max_dt, tbad);
  /* disagreements are silhouette grazes within the tessellation error */
  CHECK(frac > 0.997, "hit/miss agreement %.4f", frac);
  CHECK(tbad == 0, "%d hits with |dt| beyond tolerance", tbad);
  free(ts.grid);
  lrt_subd_scene_free(s);
}

/* ---- 3. watertight B-spline sheet ---------------------------------------- */
static void bspline_to_bezier(float G[16][3], float B[48]) {
  /* B = M G M^T, M rows (1,4,1,0)/6 (0,4,2,0)/6 (0,2,4,0)/6 (0,1,4,1)/6 */
  static const float M[4][4] = {{1, 4, 1, 0}, {0, 4, 2, 0}, {0, 2, 4, 0}, {0, 1, 4, 1}};
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i)
      for (int c = 0; c < 3; ++c) {
        double acc = 0;
        for (int b = 0; b < 4; ++b)
          for (int a = 0; a < 4; ++a) acc += M[j][b] * M[i][a] * G[4 * b + a][c];
        B[(4 * j + i) * 3 + c] = (float)(acc / 36.0);
      }
}

static void test_watertight(void) {
  enum { N = 12 }; /* control grid N x N -> (N-3)^2 patches */
  static float ctrl[N][N][3];
  for (int j = 0; j < N; ++j)
    for (int i = 0; i < N; ++i) {
      ctrl[j][i][0] = (float)i;
      ctrl[j][i][1] = (float)j;
      ctrl[j][i][2] = (float)(sin(i * 1.3) * cos(j * 0.7) * 1.5 + rnd() * 0.5);
    }
  int np = (N - 3) * (N - 3);
  float *cps = (float *)malloc(sizeof(float) * 48 * np);
  int p = 0;
  for (int pj = 0; pj < N - 3; ++pj)
    for (int pi = 0; pi < N - 3; ++pi) {
      float G[16][3];
      for (int b = 0; b < 4; ++b)
        for (int a = 0; a < 4; ++a)
          for (int c = 0; c < 3; ++c) G[4 * b + a][c] = ctrl[pj + b][pi + a][c];
      bspline_to_bezier(G, &cps[48 * p++]);
    }
  lrt_subd_options o;
  lrt_subd_options_init(&o);
  char err[128];
  lrt_subd_scene *s = lrt_subd_scene_build(cps, NULL, (uint32_t)np, &o, err, sizeof err);
  CHECK(s != NULL, "build: %s", err);
  if (!s) { free(cps); return; }
  /* Rays from above toward points well inside the sheet (avoid outer rim):
   * the sheet covers x,y in [~2, ~N-3]; it is a height field so every
   * vertical-ish ray must hit. Dense near seams (integer x / y). */
  int nray = 200000, miss = 0;
  for (int r = 0; r < nray; ++r) {
    float x = 2.5f + (float)rnd() * (N - 6);
    float y = 2.5f + (float)rnd() * (N - 6);
    if (r & 1) x = floorf(x) + (float)(rnd() - 0.5) * 1e-3f; /* on a u seam */
    if (r & 2) y = floorf(y) + (float)(rnd() - 0.5) * 1e-3f; /* on a v seam */
    float org[3] = {x + (float)(rnd() - 0.5) * 2, y + (float)(rnd() - 0.5) * 2, 10.0f};
    float dir[3] = {x - org[0], y - org[1], -10.0f};
    lrt_subd_hit h;
    if (!lrt_subd_intersect1(s, org, dir, 0.0f, 1e30f, 0.0f, &h)) miss++;
  }
  printf("watertight sheet: %d patches, %d / %d rays missed\n", np, miss, nray);
  CHECK(miss == 0, "%d rays fell through seams", miss);
  printf("scene memory %zu bytes (%.1f B/patch)\n", lrt_subd_scene_memory(s),
         (double)lrt_subd_scene_memory(s) / np);
  lrt_subd_scene_free(s);
  free(cps);
}

/* ---- 6. hit depth stays inside the ray interval --------------------------- */
static void test_interval(void) {
  int n = 0, bad = 0;
  for (int it = 0; it < 4000; ++it) {
    float cp[48];
    make_patch(cp, -0.5f, -0.5f, 0.0f, 6.0f);
    lrt_subd_options o;
    lrt_subd_options_init(&o);
    o.eps = 0.1f; /* coarse leaves: bilinear and cubic depths differ */
    char err[128];
    lrt_subd_scene *s = lrt_subd_scene_build(cp, NULL, 1, &o, err, sizeof err);
    CHECK(s != NULL, "build: %s", err);
    if (!s) return;
    float org[3] = {(float)(rnd() - 0.5) * 0.4f, (float)(rnd() - 0.5) * 0.4f, -5.0f};
    float dir[3] = {(float)(rnd() - 0.5) * 0.1f, (float)(rnd() - 0.5) * 0.1f, 1.0f};
    lrt_subd_hit h;
    if (lrt_subd_intersect1(s, org, dir, 0.0f, 1e30f, 0.0f, &h)) {
      /* end or start the interval within a leaf's depth error of the hit */
      for (int k = -8; k <= 8; ++k) {
        float lim = h.t * (1.0f + (float)k * 1e-4f);
        lrt_subd_hit g;
        n += 2;
        if (lrt_subd_intersect1(s, org, dir, 0.0f, lim, 0.0f, &g) && g.t > lim * 1.000001f) bad++;
        if (lrt_subd_intersect1(s, org, dir, lim, 1e30f, 0.0f, &g) && g.t < lim * 0.999999f) bad++;
      }
    }
    lrt_subd_scene_free(s);
  }
  printf("ray interval: %d queries, %d hits outside it\n", n, bad);
  CHECK(bad == 0, "%d hits outside [tmin, tmax]", bad);
}

/* ---- 5. known points on twisted patches ---------------------------------- */

/* Shoot +z through the surface point at (u, v); xy of the patch must be
 * centred on it. Returns 0 when nothing is hit at or before the point. */
static int hits_known_point(const float cp[48], double u, double v) {
  double P[3];
  evald(cp, u, v, P);
  lrt_subd_options o;
  lrt_subd_options_init(&o);
  char err[128];
  lrt_subd_scene *s = lrt_subd_scene_build(cp, NULL, 1, &o, err, sizeof err);
  CHECK(s != NULL, "build: %s", err);
  if (!s) return 0;
  float org[3] = {(float)P[0], (float)P[1], -10.0f}, dir[3] = {0, 0, 1};
  lrt_subd_hit h;
  int hit = lrt_subd_intersect1(s, org, dir, 0.0f, 1e30f, 0.0f, &h);
  lrt_subd_scene_free(s);
  return hit && h.t <= (float)(P[2] + 10.0) + 2e-2f;
}

static void test_twisted(void) {
  /* Directed: in the sub-domain [1/4,1/2]^2, with U = 4u-1, V = 4v-1,
   * y = (U-1/2)(V-1/2) (rows rise and fall through U = 1/2) and
   * x = (V-1/2) + 0.3 (U-1/10): a transversal hit at U = 1/10, V = 1/2. */
  float cp[48];
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      double U = 4.0 * i / 3.0 - 1.0, V = 4.0 * j / 3.0 - 1.0;
      float *q = &cp[(4 * j + i) * 3];
      q[0] = (float)((V - 0.5) + 0.3 * (U - 0.1));
      q[1] = (float)((U - 0.5) * (V - 0.5));
      q[2] = (float)(0.5 * U); /* the other sheet (U = 1/2) is farther */
    }
  int saddle = hits_known_point(cp, 1.1 / 4.0, 1.5 / 4.0);
  CHECK(saddle, "directed saddle: hit lost");
  int n = 0, lost = 0;
  while (n < 40000) {
    double g[6];
    for (int k = 0; k < 6; ++k) g[k] = (rnd() + rnd() + rnd() - 1.5) * 2.0;
    double amp = n & 1 ? 0.3 : 0.0;
    for (int j = 0; j < 4; ++j)
      for (int i = 0; i < 4; ++i) {
        float *q = &cp[(4 * j + i) * 3];
        double a = i / 3.0, b = j / 3.0;
        for (int c = 0; c < 2; ++c)
          q[c] = (float)(g[3 * c] * a + g[3 * c + 1] * b + 3.0 * g[3 * c + 2] * a * b +
                         amp * (rnd() - 0.5));
        q[2] = (float)(rnd() * 0.5);
      }
    double u = 0.02 + 0.96 * rnd(), v = 0.02 + 0.96 * rnd();
    /* transversal hits only: xy Jacobian away from zero */
    float du[3], dv[3];
    lrt_subd_eval(cp, (float)u, (float)v, NULL, du, dv);
    if (fabsf(du[0] * dv[1] - du[1] * dv[0]) < 0.05f) continue;
    n++;
    if (!hits_known_point(cp, u, v)) lost++;
  }
  printf("twisted patches: directed saddle %s, %d / %d known hits lost\n",
         saddle ? "ok" : "LOST", lost, n);
  CHECK(lost == 0, "%d of %d known hits lost", lost, n);
}

int main(void) {
  test_crop_reversal();
  test_vs_brute();
  test_watertight();
  test_twisted();
  test_interval();
  if (g_fail) {
    fprintf(stderr, "%d failure(s)\n", g_fail);
    return 1;
  }
  printf("lightrt_c_subd: all tests passed\n");
  return 0;
}
