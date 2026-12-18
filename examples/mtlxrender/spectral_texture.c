#include "spectral_texture.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"
#include "spectrum_fit.h"

/* projector[k][i]: coefficient k of a spectrum given on the 400 one-nm cells */
static void make_projector(double P[8][400]) {
    double g[8][16];
    for (int j = 0; j < 8; ++j)
        for (int k = 0; k < 8; ++k) {
            double s = 0.0;
            for (int i = 0; i < 400; ++i) {
                double t = 3.14159265358979323846 * (i + 0.5) / 400.0;
                s += cos(j * t) * cos(k * t);
            }
            g[j][k] = s;
            g[j][8 + k] = j == k;
        }
    for (int i = 0; i < 8; ++i) {
        int p = i;
        for (int r = i + 1; r < 8; ++r) if (fabs(g[r][i]) > fabs(g[p][i])) p = r;
        for (int q = 0; q < 16; ++q) { double t = g[i][q]; g[i][q] = g[p][q]; g[p][q] = t; }
        double d = g[i][i];
        for (int q = 0; q < 16; ++q) g[i][q] /= d;
        for (int r = 0; r < 8; ++r) {
            if (r == i) continue;
            double f = g[r][i];
            for (int q = 0; q < 16; ++q) g[r][q] -= f * g[i][q];
        }
    }
    for (int k = 0; k < 8; ++k)
        for (int i = 0; i < 400; ++i) {
            double t = 3.14159265358979323846 * (i + 0.5) / 400.0, s = 0.0;
            for (int j = 0; j < 8; ++j) s += g[k][8 + j] * cos(j * t);
            P[k][i] = s;
        }
}

static SpecTex *load_exr(const char *path) {
    exr_spectral_image img;
    memset(&img, 0, sizeof img);
    if (exr_spectral_load_from_file(path, NULL, &img) != EXR_SUCCESS || !img.stokes[0] || img.num_wavelengths < 1) {
        fprintf(stderr, "spectral texture: cannot read %s\n", path);
        return NULL;
    }
    int w = img.width, h = img.height, nw = img.num_wavelengths;
    SpecTex *t = (SpecTex *)calloc(1, sizeof *t);
    t->w = w; t->h = h;
    t->coef = (float *)malloc(sizeof(float) * 8 * (size_t)w * (size_t)h);
    static double P[8][400];
    make_projector(P);
    float *band = (float *)malloc(sizeof(float) * (size_t)nw), target[400];
    size_t plane = (size_t)w * (size_t)h;
    for (size_t px = 0; px < plane; ++px) {
        for (int k = 0; k < nw; ++k) band[k] = img.stokes[0][(size_t)k * plane + px];
        spv_resample(img.wavelengths, band, nw, target);
        for (int k = 0; k < 8; ++k) {
            double s = 0.0;
            for (int i = 0; i < 400; ++i) s += P[k][i] * target[i];
            t->coef[px * 8 + (size_t)k] = (float)s;
        }
    }
    free(band);
    exr_spectral_image_free(&img);
    return t;
}

static SpecTex *load_spdtex(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "spectral texture: cannot open %s\n", path); return NULL; }
    char magic[4];
    int32_t hdr[3];
    SpecTex *t = NULL;
    if (fread(magic, 1, 4, f) == 4 && !memcmp(magic, "SPDT", 4) && fread(hdr, 4, 3, f) == 3 && hdr[0] == 1 &&
        hdr[1] > 0 && hdr[2] > 0 && hdr[1] <= 16384 && hdr[2] <= 16384) {
        t = (SpecTex *)calloc(1, sizeof *t);
        t->w = hdr[1]; t->h = hdr[2];
        size_t n = 8 * (size_t)t->w * (size_t)t->h;
        t->coef = (float *)malloc(sizeof(float) * n);
        if (fread(t->coef, sizeof(float), n, f) != n) { spectex_free(t); t = NULL; }
    }
    fclose(f);
    if (!t) fprintf(stderr, "spectral texture: %s is not a valid .spdtex\n", path);
    return t;
}

SpecTex *spectex_load(const char *path) {
    size_t n = strlen(path);
    if (n > 7 && !strcmp(path + n - 7, ".spdtex")) return load_spdtex(path);
    return load_exr(path);
}

void spectex_free(SpecTex *t) {
    if (!t) return;
    free(t->coef);
    free(t);
}

void spectex_sample(const SpecTex *t, float u, float v, float c[8]) {
    float x = (u - floorf(u)) * (float)t->w - 0.5f, y = ((1.0f - v) - floorf(1.0f - v)) * (float)t->h - 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - (float)x0, fy = y - (float)y0;
    int xs[2] = {((x0 % t->w) + t->w) % t->w, (((x0 + 1) % t->w) + t->w) % t->w};
    int ys[2] = {((y0 % t->h) + t->h) % t->h, (((y0 + 1) % t->h) + t->h) % t->h};
    for (int k = 0; k < 8; ++k) {
        float a = t->coef[((size_t)ys[0] * (size_t)t->w + (size_t)xs[0]) * 8 + (size_t)k];
        float b = t->coef[((size_t)ys[0] * (size_t)t->w + (size_t)xs[1]) * 8 + (size_t)k];
        float d = t->coef[((size_t)ys[1] * (size_t)t->w + (size_t)xs[0]) * 8 + (size_t)k];
        float e = t->coef[((size_t)ys[1] * (size_t)t->w + (size_t)xs[1]) * 8 + (size_t)k];
        c[k] = (a + fx * (b - a)) * (1.0f - fy) + (d + fx * (e - d)) * fy;
    }
}
