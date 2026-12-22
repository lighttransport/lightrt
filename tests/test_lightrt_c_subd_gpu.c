/*
 * GPU vs CPU parity for lrt_subd (HIP / CUDA / Vulkan; whichever is built).
 *
 *   test_lightrt_c_subd_gpu [patches.bin ...]
 *
 * patches.bin: uint32 count, then count * 48 floats, then count transition
 * bytes (as written by LightUSD's tsd patch export). Without files, a seeded
 * set of bumpy patches is used. Rays: camera-like fans plus rays aimed at
 * random patch points. Parity: identical hit/miss and patch id, |dt| <= 1e-4
 * relative (device sqrt/div may round differently; near-coincident layers may
 * legitimately swap -- reported, bounded by 1e-3 of the rays).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _POSIX_C_SOURCE 199309L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lightrt_c_subd.h"
#include "lightrt_c_subd_gpu.h"

static uint32_t rng_state = 12345u;
static float frand(void) {
  rng_state = rng_state * 1664525u + 1013904223u;
  return (float)((rng_state >> 8) & 0xFFFFFF) / 16777216.0f;
}

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec * 1e-9;
}

typedef struct {
  float *cp;
  uint8_t *tr;
  uint32_t n;
} patches_t;

static int load_bin(const char *path, patches_t *p) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  uint32_t n = 0;
  if (fread(&n, 4, 1, f) != 1 || n == 0 || n > (1u << 26)) { fclose(f); return 0; }
  p->cp = (float *)malloc((size_t)n * 48 * sizeof(float));
  p->tr = (uint8_t *)malloc(n);
  int ok = fread(p->cp, sizeof(float) * 48, n, f) == n && fread(p->tr, 1, n, f) == n;
  fclose(f);
  p->n = n;
  return ok;
}

static void gen_bumpy(patches_t *p, uint32_t n) {
  p->n = n;
  p->cp = (float *)malloc((size_t)n * 48 * sizeof(float));
  p->tr = (uint8_t *)calloc(n, 1);
  for (uint32_t k = 0; k < n; ++k) {
    float ox = (float)(k % 8) * 1.1f, oy = (float)(k / 8) * 1.1f, oz = frand() * 0.5f;
    for (int j = 0; j < 4; ++j)
      for (int i = 0; i < 4; ++i) {
        float *q = &p->cp[(size_t)k * 48 + (4 * j + i) * 3];
        q[0] = ox + i / 3.0f;
        q[1] = oy + j / 3.0f;
        q[2] = oz + (frand() - 0.5f) * 0.8f;
      }
  }
}

static void make_rays(const patches_t *p, const lrt_subd_scene *s, uint32_t n, lrt_subd_ray *rays) {
  lrt_subd_image img;
  lrt_subd_scene_image(s, &img);
  float c[3], ext = 0.0f;
  for (int a = 0; a < 3; ++a) {
    c[a] = 0.5f * (img.bmin[a] + img.bmax[a]);
    float e = img.bmax[a] - img.bmin[a];
    ext = e > ext ? e : ext;
  }
  for (uint32_t r = 0; r < n; ++r) {
    float tgt[3];
    if (r & 1) {
      uint32_t k = (uint32_t)(frand() * (p->n - 1));
      int i = (int)(frand() * 3.99f), j = (int)(frand() * 3.99f);
      memcpy(tgt, &p->cp[(size_t)k * 48 + (4 * j + i) * 3], sizeof(tgt));
    } else {
      for (int a = 0; a < 3; ++a) tgt[a] = img.bmin[a] + frand() * (img.bmax[a] - img.bmin[a]);
    }
    float d[3], l = 0.0f;
    do {
      for (int a = 0; a < 3; ++a) d[a] = frand() * 2.0f - 1.0f;
      l = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    } while (l > 1.0f || l < 1e-3f);
    l = sqrtf(l);
    for (int a = 0; a < 3; ++a) {
      d[a] /= l;
      rays[r].org[a] = tgt[a] - d[a] * ext * 1.5f;
      rays[r].dir[a] = d[a] * (r % 3 == 0 ? 2.0f : 1.0f); /* non-unit dirs too */
    }
    (void)c;
    rays[r].tmin = 0.0f;
    rays[r].tmax = 1e30f;
  }
}

typedef struct {
  uint32_t mism_edge; /* of mism_hit: rays aimed at a control point (often a patch corner) */
  uint32_t mism_hit, mism_patch, mism_t, hits, ties;
  double max_dt;
} parity_t;

/* any_hit: only hit/miss is defined (any hit may be returned). */
static parity_t compare(const lrt_subd_gpu_hit *a, const lrt_subd_gpu_hit *b, uint32_t n, int any) {
  parity_t r = {0};
  for (uint32_t i = 0; i < n; ++i) {
    int ha = a[i].patch != LRT_SUBD_NO_HIT, hb = b[i].patch != LRT_SUBD_NO_HIT;
    if (ha != hb) { r.mism_hit++; r.mism_edge += i & 1u; continue; }
    if (!ha) continue;
    r.hits++;
    if (any) continue;
    double dt = fabs((double)a[i].t - b[i].t) / (fabs((double)a[i].t) + 1e-20);
    /* a different patch at (nearly) the same t is a tie on a shared patch
     * edge: both answers are correct, rounding picks one (GLSL division and
     * sqrt are not correctly rounded, so Vulkan may resolve ties differently) */
    if (a[i].patch != b[i].patch) {
      if (dt <= 1e-4) r.ties++;
      else r.mism_patch++;
    }
    if (dt > r.max_dt) r.max_dt = dt;
    if (dt > 1e-4) r.mism_t++;
  }
  return r;
}

static int check(const char *name, parity_t p, uint32_t n, double secs, double cpu_secs) {
  int ok = p.mism_hit + p.mism_patch <= n / 1000 && p.mism_t <= n / 1000;
  printf("  %-12s %u rays: hits %u, hit/miss mismatch %u (%u at control points), patch mismatch %u (edge ties %u), |dt|>1e-4 %u, max rel dt %.2e, %.2f Mrays/s (CPU %.2f) %s\n",
         name, n, p.hits, p.mism_hit, p.mism_edge, p.mism_patch, p.ties, p.mism_t, p.max_dt, n / secs * 1e-6,
         n / cpu_secs * 1e-6, ok ? "ok" : "FAIL");
  return ok;
}

int main(int argc, char **argv) {
  int fails = 0, ran = 0;
  int nsets = argc > 1 ? argc - 1 : 1;
  for (int si = 0; si < nsets; ++si) {
    patches_t p;
    memset(&p, 0, sizeof(p));
    const char *label = "bumpy";
    if (argc > 1) {
      label = argv[si + 1];
      if (!load_bin(argv[si + 1], &p)) { fprintf(stderr, "cannot read %s\n", argv[si + 1]); return 2; }
    } else {
      gen_bumpy(&p, 256);
    }
    lrt_subd_options o;
    lrt_subd_options_init(&o);
    char err[256];
    lrt_subd_scene *s = lrt_subd_scene_build(p.cp, p.tr, p.n, &o, err, sizeof(err));
    if (!s) { fprintf(stderr, "build: %s\n", err); return 2; }
    const uint32_t n = 1u << 18;
    lrt_subd_ray *rays = (lrt_subd_ray *)malloc(n * sizeof(lrt_subd_ray));
    lrt_subd_gpu_hit *ref = (lrt_subd_gpu_hit *)malloc(n * sizeof(lrt_subd_gpu_hit));
    lrt_subd_gpu_hit *got = (lrt_subd_gpu_hit *)malloc(n * sizeof(lrt_subd_gpu_hit));
    make_rays(&p, s, n, rays);
    printf("%s: %u patches\n", label, p.n);
    for (int any = 0; any <= 1; ++any) {
      double t0 = now();
      lrt_subd_cpu_trace(s, rays, n, any, 0.0f, ref);
      double cpu = now() - t0;
      (void)cpu;
#ifdef LRT_SUBD_TEST_HIP
      {
        lrt_subd_hip *g = lrt_subd_hip_create(s, 0, err, sizeof(err));
        if (!g) { printf("  HIP: unavailable (%s)\n", err); }
        else {
          lrt_subd_hip_trace(g, rays, 1024, any, 0.0f, got); /* warm-up */
          double g0 = now();
          int ok = lrt_subd_hip_trace(g, rays, n, any, 0.0f, got);
          double gs = now() - g0;
          if (!ok) { printf("  HIP: %s\n", lrt_subd_hip_error(g)); fails++; }
          else { fails += !check(any ? "HIP any" : "HIP closest", compare(ref, got, n, any), n, gs, cpu); ran++; }
          lrt_subd_hip_free(g);
        }
      }
#endif
#ifdef LRT_SUBD_TEST_CUDA
      {
        lrt_subd_cuda *g = lrt_subd_cuda_create(s, 0, err, sizeof(err));
        if (!g) { printf("  CUDA: unavailable (%s)\n", err); }
        else {
          lrt_subd_cuda_trace(g, rays, 1024, any, 0.0f, got);
          double g0 = now();
          int ok = lrt_subd_cuda_trace(g, rays, n, any, 0.0f, got);
          double gs = now() - g0;
          if (!ok) { printf("  CUDA: %s\n", lrt_subd_cuda_error(g)); fails++; }
          else { fails += !check(any ? "CUDA any" : "CUDA closest", compare(ref, got, n, any), n, gs, cpu); ran++; }
          lrt_subd_cuda_free(g);
        }
      }
#endif
#ifdef LRT_SUBD_TEST_VK
      {
        extern int lrt_subd_test_vk(const lrt_subd_scene *, const lrt_subd_ray *, uint32_t, int,
                                    lrt_subd_gpu_hit *, double *, int rtx, char *, size_t);
        for (int rtx = 0; rtx <= 1; ++rtx) {
          double gs = 0.0;
          int ok = lrt_subd_test_vk(s, rays, n, any, got, &gs, rtx, err, sizeof(err));
          const char *nm = rtx ? (any ? "VK-RTX any" : "VK-RTX closest") : (any ? "VK any" : "VK closest");
          if (ok < 0) { printf("  %s: unavailable (%s)\n", nm, err); continue; }
          if (!ok) { printf("  %s: %s\n", nm, err); fails++; continue; }
          fails += !check(nm, compare(ref, got, n, any), n, gs, cpu);
          ran++;
        }
      }
#endif
    }
    free(rays); free(ref); free(got);
    lrt_subd_scene_free(s);
    free(p.cp); free(p.tr);
  }
  if (!ran) printf("no GPU backend ran\n");
  printf("%s\n", fails ? "lightrt_c_subd_gpu: FAILED" : "lightrt_c_subd_gpu: ok");
  return fails ? 1 : 0;
}

#ifdef LRT_SUBD_TEST_VK
#include "lightrt_c_vk.h"
static lrt_vk_engine *g_vk;
int lrt_subd_test_vk(const lrt_subd_scene *s, const lrt_subd_ray *rays, uint32_t n,
                     int any, lrt_subd_gpu_hit *hits, double *secs, int rtx, char *err,
                     size_t errlen) {
  lrt_result r;
  if (!g_vk) {
    lrt_vk_engine_options o;
    memset(&o, 0, sizeof(o));
    o.device_index = -1;
    o.prefer_discrete = 1;
    o.want_ray_tracing = 1;
    g_vk = lrt_vk_engine_create(&o, &r);
    if (!g_vk) { snprintf(err, errlen, "no Vulkan engine"); return -1; }
  }
  if (rtx && !(lrt_vk_engine_caps(g_vk) & LRT_VK_CAP_RAY_QUERY)) {
    snprintf(err, errlen, "no ray query");
    return -1;
  }
  lrt_vk_subd_scene *g = lrt_vk_subd_scene_build(g_vk, s, rtx, &r);
  if (!g) { snprintf(err, errlen, "build: %s", lrt_vk_engine_last_error(g_vk)); return 0; }
  lrt_vk_subd_scene_trace(g_vk, g, rays, n < 1024 ? n : 1024, any, 0.0f, hits, &r);
  double t0 = now();
  int rc = lrt_vk_subd_scene_trace(g_vk, g, rays, n, any, 0.0f, hits, &r);
  *secs = now() - t0;
  if (rc != 0) snprintf(err, errlen, "trace: %s", lrt_vk_engine_last_error(g_vk));
  lrt_vk_subd_scene_free(g_vk, g);
  return rc == 0;
}
#endif
