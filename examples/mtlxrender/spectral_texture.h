/*
 * spectral_texture.h - spectral reflectance textures for the spectral path tracer (EXT-004).
 * A texel is eight cosine coefficients. Loaded from a spectral OpenEXR (T.<nm> channels or the
 * Fourier layout, projected by least squares) or from the `.spdtex` file of lusd-spectral-export.
 */
#ifndef MTLXRENDER_SPECTRAL_TEXTURE_H_
#define MTLXRENDER_SPECTRAL_TEXTURE_H_

typedef struct SpecTex {
    int w, h;
    float *coef; /* w * h * 8, row-major from the top row */
} SpecTex;

/* NULL (message on stderr) on failure. */
SpecTex *spectex_load(const char *path);
void spectex_free(SpecTex *t);
/* Bilinear, periodic, v = 0 at the bottom row. */
void spectex_sample(const SpecTex *t, float u, float v, float c[8]);

#endif
