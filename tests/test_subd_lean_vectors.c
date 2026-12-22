/*
 * Checks the subd kernel against exact-rational vectors generated from the
 * Lean model (formal/LightRT/Subd/Bezier.lean, formal/SubdVec.lean):
 *
 *   crop  lrt_subd_crop_curve vs the exact crop (relative rounding bound)
 *   root  lrt_subd_hull_range must cover every exact sign change of the cubic
 *         (Bezier clipping never discards a root: Lean clip_*_sound)
 *   clip  lrt_subd_clip_range must equal the exact range, which covers the
 *         patch's zero (Lean clipRange_sound), along u and along v
 *   bsp   (checked by LightUSD's test_subdiv_patch against tsd)
 *
 *   test_subd_lean_vectors [tests/subd_lean_vectors.txt]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../lightrt_subd_kernel.h"

static double rat(const char *tok) {
  const char *slash = strchr(tok, '/');
  double n = strtod(tok, NULL);
  double d = slash ? strtod(slash + 1, NULL) : 1.0;
  return n / d;
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "tests/subd_lean_vectors.txt";
  FILE *f = fopen(path, "r");
  if (!f) {
    fprintf(stderr, "cannot open %s\n", path);
    return 2;
  }
  char line[1024];
  long ncrop = 0, nroot = 0, nclip = 0, fail = 0;
  double max_crop_err = 0.0;
  while (fgets(line, sizeof(line), f)) {
    char *tok[24];
    int nt = 0;
    for (char *t = strtok(line, " \n"); t && nt < 24; t = strtok(NULL, " \n")) tok[nt++] = t;
    if (nt == 11 && !strcmp(tok[0], "crop")) {
      float p[12];
      double ex[4];
      for (int i = 0; i < 4; ++i) {
        p[i * 3] = (float)rat(tok[1 + i]);
        p[i * 3 + 1] = 0.0f;
        p[i * 3 + 2] = 0.0f;
        ex[i] = rat(tok[7 + i]);
      }
      float s = (float)rat(tok[5]), t = (float)rat(tok[6]);
      lrt_subd_crop_curve(p, p, 3, s, t);
      /* inputs are exact in binary32; ~12 roundings of terms bounded by 1 */
      for (int i = 0; i < 4; ++i) {
        double e = fabs((double)p[i * 3] - ex[i]);
        if (e > max_crop_err) max_crop_err = e;
        if (e > 32.0 * 5.96e-8) {
          if (fail < 10) fprintf(stderr, "crop mismatch: r%d %.9g vs %.9g\n", i, p[i * 3], ex[i]);
          fail++;
        }
      }
      ncrop++;
    } else if (nt == 6 && !strcmp(tok[0], "root")) {
      float y[4], rng[2];
      for (int i = 0; i < 4; ++i) y[i] = (float)rat(tok[1 + i]);
      int k = atoi(tok[5]);
      double a = k / 64.0, b = (k + 1) / 64.0, slack = 1e-5;
      if (!lrt_subd_hull_range(y, rng) || rng[1] < a - slack || rng[0] > b + slack) {
        /* zero at a grid point with all control values of one sign cannot
         * happen (convex hull); a missing range here is a missed root */
        if (fail < 10)
          fprintf(stderr, "missed root: y = %g %g %g %g, bracket [%g, %g]\n", y[0], y[1], y[2],
                  y[3], a, b);
        fail++;
      }
      nroot++;
    } else if (nt == 20 && !strcmp(tok[0], "clip")) {
      double t0 = rat(tok[17]), t1 = rat(tok[18]), u = rat(tok[19]);
      for (int dir = 0; dir < 2; ++dir) {
        float tp[48] = {0}, rng[2] = {2.0f, -1.0f};
        for (int r = 0; r < 4; ++r)
          for (int c = 0; c < 4; ++c) {
            int i = dir == 0 ? c : r, j = dir == 0 ? r : c;
            tp[(4 * j + i) * 3 + 1] = (float)rat(tok[1 + 4 * r + c]);
          }
        int ok = lrt_subd_clip_range(tp, dir, 1.0f / 1024.0f, rng);
        if (!ok || fabs(rng[0] - t0) > 1e-5 || fabs(rng[1] - t1) > 1e-5 || rng[0] > u + 1e-5 ||
            rng[1] < u - 1e-5) {
          if (fail < 10)
            fprintf(stderr, "clip mismatch (dir %d): [%g, %g] vs exact [%g, %g], zero at %g\n", dir,
                    rng[0], rng[1], t0, t1, u);
          fail++;
        }
      }
      nclip++;
    }
  }
  fclose(f);
  printf("crop vectors %ld (max abs err %.3g), root brackets %ld, patch clips %ld, failures %ld\n", ncrop,
         max_crop_err, nroot, nclip, fail);
  if (!ncrop || !nroot || !nclip) {
    fprintf(stderr, "no vectors read\n");
    return 2;
  }
  printf("%s\n", fail ? "subd_lean_vectors: FAILED" : "subd_lean_vectors: ok");
  return fail ? 1 : 0;
}
