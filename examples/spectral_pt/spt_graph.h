/* spt_graph.h - interpreter of compiled material graphs (C and CUDA).
 *
 * A material's MaterialX graph is compiled at load (spt_graph.c) to a straight
 * line program over vec4 registers. spt_k_graph runs it at a path's hit, in a
 * pass of its own between traversal and shading, and writes the surface's
 * LightBSDF parameters to the pixel's record. The operations reproduce
 * ../mtlxrender/mtlx_eval.c in binary32; vk/spt_graph.comp is the GLSL port.
 * Included by spt_kernel.h. */
#ifndef SPECTRAL_PT_GRAPH_H_
#define SPECTRAL_PT_GRAPH_H_

#include <string.h>

typedef struct SptGHit {
    float uv[2], p[3], n[3], t[3], v[3]; /* n: interpolated normal, unit; t: dP/du */
    float lod; /* log2 of the footprint's width in uv (spt_g_lod) */
    float rnd; /* SPT_GG_RND */
} SptGHit;

SPT_FN float spt_g_bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* ---- noise (MaterialX mx_noise.glsl) --------------------------------------- */
SPT_FN uint32_t spt_g_rotl(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
SPT_FN uint32_t spt_g_final(uint32_t a, uint32_t b, uint32_t c) {
    c ^= b; c -= spt_g_rotl(b, 14);
    a ^= c; a -= spt_g_rotl(c, 11);
    b ^= a; b -= spt_g_rotl(a, 25);
    c ^= b; c -= spt_g_rotl(b, 16);
    a ^= c; a -= spt_g_rotl(c, 4);
    b ^= a; b -= spt_g_rotl(a, 14);
    c ^= b; c -= spt_g_rotl(b, 24);
    return c;
}
SPT_FN uint32_t spt_g_hash3(int x, int y, int z) {
    const uint32_t s = 0xdeadbeefu + (3u << 2u) + 13u;
    return spt_g_final(s + (uint32_t)x, s + (uint32_t)y, s + (uint32_t)z);
}
SPT_FN uint32_t spt_g_hash2(int x, int y) {
    const uint32_t s = 0xdeadbeefu + (2u << 2u) + 13u;
    return spt_g_final(s + (uint32_t)x, s + (uint32_t)y, s);
}
SPT_FN float spt_g_unit(uint32_t h) { return (float)h / (float)0xffffffffu; }
SPT_FN void spt_g_cell3v(int x, int y, int z, float *o) {
    uint32_t a = 0xdeadbeefu + (4u << 2u) + 13u, b = a, c = a;
    a += (uint32_t)x; b += (uint32_t)y; c += (uint32_t)z;
    a -= c; a ^= spt_g_rotl(c, 4); c += b;
    b -= a; b ^= spt_g_rotl(a, 6); a += c;
    c -= b; c ^= spt_g_rotl(b, 8); b += a;
    a -= c; a ^= spt_g_rotl(c, 16); c += b;
    b -= a; b ^= spt_g_rotl(a, 19); a += c;
    c -= b; c ^= spt_g_rotl(b, 4); b += a;
    for (uint32_t i = 0u; i < 3u; i++) o[i] = spt_g_unit(spt_g_final(a + i, b, c));
}
SPT_FN float spt_g_fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
SPT_FN float spt_g_grad3(uint32_t hash, float x, float y, float z) {
    uint32_t h = hash & 15u;
    float u = h < 8u ? x : y, v = h < 4u ? y : (h == 12u || h == 14u) ? x : z;
    float r = (h & 1u) ? -u : u;
    r += (h & 2u) ? -v : v;
    return r;
}
SPT_FN float spt_g_grad2(uint32_t hash, float x, float y) {
    uint32_t h = hash & 7u;
    float u = h < 4u ? x : y, v = 2.0f * (h < 4u ? y : x);
    return ((h & 1u) ? -u : u) + ((h & 2u) ? -v : v);
}
/* Lanes o[0..n): the scalar noise (byte < 0), or one hash byte per lane. */
SPT_FN void spt_g_perlin3(const float *p, int n, int bytes, float *o) {
    int X = (int)floorf(p[0]), Y = (int)floorf(p[1]), Z = (int)floorf(p[2]);
    float x = p[0] - (float)X, y = p[1] - (float)Y, z = p[2] - (float)Z;
    float s = spt_g_fade(x), t = spt_g_fade(y), r = spt_g_fade(z);
    float s1 = 1.0f - s, t1 = 1.0f - t, r1 = 1.0f - r;
    uint32_t h[8];
    for (int k = 0; k < 8; k++) h[k] = spt_g_hash3(X + (k & 1), Y + (k >> 1 & 1), Z + (k >> 2));
    for (int c = 0; c < n; c++) {
        float g[8];
        for (int k = 0; k < 8; k++)
            g[k] = spt_g_grad3(bytes ? h[k] >> (c * 8) : h[k], (k & 1) ? x - 1.0f : x,
                               (k & 2) ? y - 1.0f : y, (k & 4) ? z - 1.0f : z);
        o[c] = 0.9820f * (r1 * (t1 * (g[0] * s1 + g[1] * s) + t * (g[2] * s1 + g[3] * s)) +
                          r * (t1 * (g[4] * s1 + g[5] * s) + t * (g[6] * s1 + g[7] * s)));
    }
}
SPT_FN void spt_g_perlin2(float px, float py, int n, int bytes, float *o) {
    int X = (int)floorf(px), Y = (int)floorf(py);
    float x = px - (float)X, y = py - (float)Y, u = spt_g_fade(x), v = spt_g_fade(y);
    uint32_t h[4] = {spt_g_hash2(X, Y), spt_g_hash2(X + 1, Y), spt_g_hash2(X, Y + 1), spt_g_hash2(X + 1, Y + 1)};
    for (int i = 0; i < n; i++) {
        int k = bytes ? i * 8 : 0;
        float a = spt_g_grad2(h[0] >> k, x, y), b = spt_g_grad2(h[1] >> k, x - 1.0f, y);
        float c = spt_g_grad2(h[2] >> k, x, y - 1.0f), d = spt_g_grad2(h[3] >> k, x - 1.0f, y - 1.0f);
        o[i] = 0.6616f * ((1.0f - v) * (a + (b - a) * u) + v * (c + (d - c) * u));
    }
}
/* A result of width 1..4 as the noise nodes define it: widths 2 and 4 take
 * their last lane from the scalar noise at a shifted point. */
SPT_FN void spt_g_noise(int d3, const float *p, int width, float *o) {
    float q[3] = {p[0] + 19.0f, p[1] + 193.0f, d3 ? p[2] + 17.0f : 0.0f};
    int n = width >= 3 ? 3 : 1;
    if (d3) spt_g_perlin3(p, n, n == 3, o);
    else spt_g_perlin2(p[0], p[1], n, n == 3, o);
    if (width == 2 || width == 4) {
        if (d3) spt_g_perlin3(q, 1, 0, o + width - 1);
        else spt_g_perlin2(q[0], q[1], 1, 0, o + width - 1);
    }
}
SPT_FN void spt_g_fractal(int d3, const float *p0, float octaves, float lacunarity, float diminish,
                          int width, float *o) {
    float p[3] = {p0[0], p0[1], d3 ? p0[2] : 0.0f}, w = 1.0f, q[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int n = (int)octaves;
    o[0] = o[1] = o[2] = o[3] = 0.0f;
    for (int k = 0; k < n && k < 16; k++) {
        spt_g_noise(d3, p, width, q);
        for (int c = 0; c < width; c++) o[c] += w * q[c];
        w *= diminish;
        for (int c = 0; c < 3; c++) p[c] *= lacunarity;
    }
}
/* offsets (or, for style 1, colours) of a Worley cell */
SPT_FN void spt_g_worley_cell(int d3, int x, int y, int z, float *o) {
    if (d3) { spt_g_cell3v(x, y, z, o); return; }
    for (int c = 0; c < 3; c++) o[c] = spt_g_unit(spt_g_hash3(x, y, c));
}
SPT_FN void spt_g_worley(int d3, const float *p, float jitter, int style, int width, float *o) {
    int X = (int)floorf(p[0]), Y = (int)floorf(p[1]), Z = d3 ? (int)floorf(p[2]) : 0;
    float l[3] = {p[0] - (float)X, p[1] - (float)Y, d3 ? p[2] - (float)Z : 0.0f};
    float best[3] = {1e6f, 1e6f, 1e6f}, f[3] = {0.0f, 0.0f, 0.0f};
    for (int x = -1; x <= 1; x++)
        for (int y = -1; y <= 1; y++)
            for (int z = d3 ? -1 : 0; z <= (d3 ? 1 : 0); z++) {
                float r[3], q[3];
                spt_g_worley_cell(d3, X + x, Y + y, Z + z, r);
                q[0] = (float)x + (r[0] - 0.5f) * jitter + 0.5f;
                q[1] = (float)y + (r[1] - 0.5f) * jitter + 0.5f;
                q[2] = d3 ? (float)z + (r[2] - 0.5f) * jitter + 0.5f : 0.0f;
                float dx = q[0] - l[0], dy = q[1] - l[1], dz = d3 ? q[2] - l[2] : 0.0f;
                float d = dx * dx + dy * dy + dz * dz;
                if (d < best[0]) {
                    best[2] = best[1]; best[1] = best[0]; best[0] = d;
                    for (int c = 0; c < 3; c++) f[c] = q[c];
                } else if (d < best[1]) { best[2] = best[1]; best[1] = d; }
                else if (d < best[2]) best[2] = d;
            }
    if (width > 3) width = 3;
    if (style == 1) {
        int hx = (int)floorf(f[0] - l[0] + p[0]), hy = (int)floorf(f[1] - l[1] + p[1]);
        int hz = d3 ? (int)floorf(f[2] - l[2] + p[2]) : 0;
        float r[3];
        spt_g_worley_cell(d3, hx, hy, hz, r);
        if (width == 1) o[0] = spt_g_unit(d3 ? spt_g_hash3(hx, hy, hz) : spt_g_hash2(hx, hy));
        else for (int c = 0; c < width; c++) o[c] = r[c];
    } else
        for (int c = 0; c < width; c++) o[c] = sqrtf(best[c]);
}

/* ---- colour ------------------------------------------------------------------ */
SPT_FN void spt_g_rgb2hsv(const float *c, float *o) {
    float r = c[0], g = c[1], b = c[2], gb = g > b ? g : b, lb = g < b ? g : b;
    float mx = r > gb ? r : gb, mn = r < lb ? r : lb, d = mx - mn, h = 0.0f, s = mx > 0.0f ? d / mx : 0.0f;
    if (d > 1e-8f) {
        if (mx == r) h = (g - b) / d + (g < b ? 6.0f : 0.0f);
        else if (mx == g) h = (b - r) / d + 2.0f;
        else h = (r - g) / d + 4.0f;
        h /= 6.0f;
    }
    o[0] = h; o[1] = s; o[2] = mx;
}
SPT_FN void spt_g_hsv2rgb(const float *c, float *o) {
    float h = c[0] * 6.0f, s = c[1], v = c[2];
    int i = (int)floorf(h);
    float f = h - (float)i, p = v * (1.0f - s), q = v * (1.0f - s * f), t = v * (1.0f - s * (1.0f - f));
    i = ((i % 6) + 6) % 6;
    o[0] = i == 0 || i == 5 ? v : i == 1 ? q : i == 4 ? t : p;
    o[1] = i == 0 ? t : i == 1 || i == 2 ? v : i == 3 ? q : p;
    o[2] = i < 2 ? p : i == 2 ? t : i == 5 ? q : v;
}

/* ---- textures ---------------------------------------------------------------- */
SPT_FN int spt_g_wrap(int x, int n) { x %= n; return x < 0 ? x + n : x; }
SPT_FN int spt_g_address(int x, int n, uint32_t mode) {
    if (mode == 0u) return spt_g_wrap(x, n);
    if (mode == 2u) {
        int p = spt_g_wrap(x, 2 * n);
        return p < n ? p : 2 * n - 1 - p;
    }
    return x < 0 ? 0 : x >= n ? n - 1 : x;
}
/* An RGBA8 texel; words 0..255 of the texel buffer decode sRGB. */
SPT_FN void spt_g_texel(const uint32_t *tx, uint32_t at, uint32_t srgb, float *o) {
    uint32_t w = tx[at];
    for (int c = 0; c < 4; c++) {
        uint32_t b = w >> (8 * c) & 255u;
        o[c] = srgb && c < 3 ? spt_g_bits(tx[b]) : (float)b / 255.0f;
    }
}
SPT_FN int spt_g_finite(float x) { return x - x == 0.0f; }
SPT_FN void spt_g_level(const uint32_t *tx, uint32_t off, int w, int h, uint32_t ext, const float *uv,
                        const float *dflt, float *o) {
    uint32_t mu = ext / SPT_GT_U & 3u, mv = ext / SPT_GT_V & 3u, srgb = ext & SPT_GT_SRGB;
    float u = uv[0], v = uv[1];
    if (!spt_g_finite(u) || !spt_g_finite(v) || (mu == 3u && (u < 0.0f || u > 1.0f)) ||
        (mv == 3u && (v < 0.0f || v > 1.0f))) {
        for (int c = 0; c < 3; c++) o[c] = dflt[c];
        o[3] = 1.0f;
        return;
    }
    if (ext & SPT_GT_CLOSEST) {
        int x = spt_g_address((int)floorf(u * (float)w), w, mu);
        int y = spt_g_address((int)floorf((1.0f - v) * (float)h), h, mv);
        spt_g_texel(tx, off + (uint32_t)y * (uint32_t)w + (uint32_t)x, srgb, o);
        return;
    }
    float fu = u * (float)w - 0.5f, fv = (1.0f - v) * (float)h - 0.5f;
    int x0 = (int)floorf(fu), y0 = (int)floorf(fv);
    float dx = fu - (float)x0, dy = fv - (float)y0, c0[4], c1[4], c2[4], c3[4];
    uint32_t xa = (uint32_t)spt_g_address(x0, w, mu), xb = (uint32_t)spt_g_address(x0 + 1, w, mu);
    uint32_t ya = off + (uint32_t)spt_g_address(y0, h, mv) * (uint32_t)w;
    uint32_t yb = off + (uint32_t)spt_g_address(y0 + 1, h, mv) * (uint32_t)w;
    spt_g_texel(tx, ya + xa, srgb, c0);
    spt_g_texel(tx, ya + xb, srgb, c1);
    spt_g_texel(tx, yb + xa, srgb, c2);
    spt_g_texel(tx, yb + xb, srgb, c3);
    for (int c = 0; c < 4; c++) {
        float a = c0[c] * (1.0f - dx) + c1[c] * dx, b = c2[c] * (1.0f - dx) + c3[c] * dx;
        o[c] = a * (1.0f - dy) + b * dy;
    }
}
/* Mip levels for a lookup: the first texels, sizes and weight t of the finer level
 * l[0] and the coarser one l[1]. 0 if the image itself serves. */
typedef struct { uint32_t off[2]; int w[2], h[2]; float t; } SptGMip;
SPT_FN int spt_g_mip(uint32_t off, uint32_t wh, uint32_t ext, float lod, uint32_t words, SptGMip *m) {
    int w = (int)(wh & 0xffffu) + 1, h = (int)(wh >> 16) + 1;
    uint32_t bits = ext / SPT_GT_LOD;
    if (bits == 0u) return 0;
    lod += 0.5f * log2f((float)w * (float)h) + ((float)bits - 512.0f) * 0.125f;
    if (!(lod > 0.0f)) return 0;
    float l = floorf(lod);
    m->t = lod - l;
    for (float k = 0.0f; k < l && (w > 1 || h > 1); k += 1.0f) {
        off += (uint32_t)w * (uint32_t)h * words;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    m->off[0] = off; m->w[0] = w; m->h[0] = h;
    if (w > 1 || h > 1) {
        off += (uint32_t)w * (uint32_t)h * words;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    m->off[1] = off; m->w[1] = w; m->h[1] = h;
    return 1;
}
SPT_FN void spt_g_tex(const uint32_t *tx, uint32_t off, uint32_t wh, uint32_t ext, const float *uv,
                      const float *dflt, float lod, float *o) {
    SptGMip m;
    if (!spt_g_mip(off, wh, ext, lod, 1u, &m)) {
        spt_g_level(tx, off, (int)(wh & 0xffffu) + 1, (int)(wh >> 16) + 1, ext, uv, dflt, o);
        return;
    }
    float a[4], b[4];
    spt_g_level(tx, m.off[0], m.w[0], m.h[0], ext, uv, dflt, a);
    spt_g_level(tx, m.off[1], m.w[1], m.h[1], ext, uv, dflt, b);
    for (int c = 0; c < 4; c++) o[c] = a[c] + m.t * (b[c] - a[c]);
}
/* As spectex_sample: bilinear, periodic, 8 float words per texel. */
SPT_FN void spt_g_levels(const uint32_t *tx, uint32_t off, int w, int h, const float *uv, float *o) {
    float x = (uv[0] - floorf(uv[0])) * (float)w - 0.5f;
    float y = ((1.0f - uv[1]) - floorf(1.0f - uv[1])) * (float)h - 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - (float)x0, fy = y - (float)y0;
    uint32_t xa = (uint32_t)spt_g_wrap(x0, w), xb = (uint32_t)spt_g_wrap(x0 + 1, w);
    uint32_t ya = (uint32_t)spt_g_wrap(y0, h) * (uint32_t)w, yb = (uint32_t)spt_g_wrap(y0 + 1, h) * (uint32_t)w;
    for (uint32_t k = 0u; k < 8u; k++) {
        float a = spt_g_bits(tx[off + (ya + xa) * 8u + k]), b = spt_g_bits(tx[off + (ya + xb) * 8u + k]);
        float d = spt_g_bits(tx[off + (yb + xa) * 8u + k]), e = spt_g_bits(tx[off + (yb + xb) * 8u + k]);
        o[k] = (a + fx * (b - a)) * (1.0f - fy) + (d + fx * (e - d)) * fy;
    }
}

SPT_FN void spt_g_texs(const uint32_t *tx, uint32_t off, uint32_t wh, uint32_t ext, const float *uv,
                       float lod, float *o) {
    SptGMip m;
    if (!spt_g_mip(off, wh, ext, lod, 8u, &m)) {
        spt_g_levels(tx, off, (int)(wh & 0xffffu) + 1, (int)(wh >> 16) + 1, uv, o);
        return;
    }
    float b[8];
    spt_g_levels(tx, m.off[0], m.w[0], m.h[0], uv, o);
    spt_g_levels(tx, m.off[1], m.w[1], m.h[1], uv, b);
    for (int k = 0; k < 8; k++) o[k] += m.t * (b[k] - o[k]);
}

/* ---- geometry ------------------------------------------------------------------ */
SPT_FN void spt_g_unitv(float *a) { /* v3_normalize */
    float l = sqrtf(spt_dot(a, a));
    if (l > 0.0f) { l = 1.0f / l; a[0] *= l; a[1] *= l; a[2] *= l; }
}
SPT_FN void spt_g_onb(const float *n, float *t, float *b) {
    float s = n[2] < 0.0f || (n[2] == 0.0f && 1.0f / n[2] < 0.0f) ? -1.0f : 1.0f;
    float a = -1.0f / (s + n[2]), k = n[0] * n[1] * a;
    t[0] = 1.0f + s * n[0] * n[0] * a; t[1] = s * k; t[2] = -s * n[0];
    b[0] = k; b[1] = s + n[1] * n[1] * a; b[2] = -n[1];
}
SPT_FN void spt_g_normalmap(const SptGHit *h, const float *in, float scale, float *o) {
    float x = (2.0f * in[0] - 1.0f) * scale, y = (2.0f * in[1] - 1.0f) * scale, z = 2.0f * in[2] - 1.0f;
    float n[3] = {h->n[0], h->n[1], h->n[2]}, t[3], b[3];
    spt_g_unitv(n);
    float d = spt_dot(n, h->t);
    for (int c = 0; c < 3; c++) t[c] = h->t[c] - n[c] * d;
    float l = sqrtf(spt_dot(t, t));
    if (!spt_g_finite(l) || l < 1e-6f) spt_g_onb(n, t, b);
    else { spt_g_unitv(t); spt_cross(b, n, t); }
    for (int c = 0; c < 3; c++) o[c] = t[c] * x + b[c] * y + n[c] * z;
    spt_g_unitv(o);
    if (!spt_g_finite(o[0] + o[1] + o[2])) for (int c = 0; c < 3; c++) o[c] = n[c];
}

/* The hit point as mtlxrender's pt_fill_hit gives it to a graph. */
SPT_FN void spt_g_hit(const float *verts, const float *uvs, const float *nrm, uint32_t tri, float b1,
                      float b2, const float *dir, SptGHit *h) {
    const float *v = verts + tri * 9u, *t = uvs + tri * 6u, *n = nrm + tri * 9u;
    float b0 = 1.0f - b1 - b2, e1[3], e2[3];
    for (int c = 0; c < 3; c++) {
        e1[c] = v[3 + c] - v[c];
        e2[c] = v[6 + c] - v[c];
        h->p[c] = b0 * v[c] + b1 * v[3 + c] + b2 * v[6 + c];
        h->n[c] = b0 * n[c] + b1 * n[3 + c] + b2 * n[6 + c];
        h->v[c] = -dir[c];
    }
    h->uv[0] = b0 * t[0] + b1 * t[2] + b2 * t[4];
    h->uv[1] = b0 * t[1] + b1 * t[3] + b2 * t[5];
    if (!(spt_dot(h->n, h->n) > 1e-24f)) spt_cross(h->n, e1, e2);
    spt_g_unitv(h->n);
    float du1 = t[2] - t[0], dv1 = t[3] - t[1], du2 = t[4] - t[0], dv2 = t[5] - t[1];
    float det = du1 * dv2 - dv1 * du2;
    if (fabsf(det) > 1e-12f) {
        det = 1.0f / det;
        for (int c = 0; c < 3; c++) h->t[c] = (e1[c] * dv2 - e2[c] * dv1) * det;
    } else {
        float b[3];
        spt_g_onb(h->n, h->t, b);
    }
    h->lod = -1e30f;
    h->rnd = 0.5f;
}
/* A cone of the given width that meets the triangle: the width in uv of a square
 * with the footprint's area. */
SPT_FN float spt_g_lod(const float *verts, const float *uvs, uint32_t tri, const float *dir, float width) {
    const float *v = verts + tri * 9u, *t = uvs + tri * 6u;
    float e1[3], e2[3], g[3];
    if (!(width > 0.0f)) return -1e30f;
    for (int c = 0; c < 3; c++) { e1[c] = v[3 + c] - v[c]; e2[c] = v[6 + c] - v[c]; }
    spt_cross(g, e1, e2);
    float a = sqrtf(spt_dot(g, g)), c = fabsf(spt_dot(g, dir)) / a;
    float q = fabsf((t[2] - t[0]) * (t[5] - t[1]) - (t[3] - t[1]) * (t[4] - t[0]));
    if (!(a > 0.0f) || !(q > 0.0f)) return -1e30f;
    return 0.5f * log2f(width * width * q / (a * fmaxf(c, 0.01f)));
}

/* ---- the interpreter -------------------------------------------------------------- */
SPT_FN void spt_g_src(const float (*R)[4], const float *K, uint32_t s, float *o) {
    const float *p = (s & SPT_GS_CONST) ? K + (s & SPT_GS_INDEX) * 4u : R[s & (SPT_G_NREG - 1u)];
    if (s & SPT_GS_X) o[0] = o[1] = o[2] = o[3] = p[0];
    else for (int c = 0; c < 4; c++) o[c] = p[c];
}

SPT_FN float spt_g_lane(uint32_t op, float a, float b, float c, float d) {
    switch (op) {
    case SPT_G_ADD: return a + b;
    case SPT_G_SUB: return a - b;
    case SPT_G_MUL: return a * b;
    case SPT_G_DIV: return a / b;
    case SPT_G_MIN: return a < b ? a : b;
    case SPT_G_MAX: return a > b ? a : b;
    case SPT_G_POW: return powf(a, b);
    case SPT_G_ATAN2: return atan2f(a, b);
    case SPT_G_SIN: return sinf(a);
    case SPT_G_COS: return cosf(a);
    case SPT_G_TAN: return tanf(a);
    case SPT_G_ASIN: return asinf(a);
    case SPT_G_ACOS: return acosf(a);
    case SPT_G_ATAN: return atanf(a);
    case SPT_G_SQRT: return sqrtf(a);
    case SPT_G_LOG: return logf(a);
    case SPT_G_EXP: return expf(a);
    case SPT_G_ABS: return fabsf(a);
    case SPT_G_FLOOR: return floorf(a);
    case SPT_G_CEIL: return ceilf(a);
    case SPT_G_ROUND: return roundf(a);
    case SPT_G_SELGT: return a > b ? c : d;
    case SPT_G_SELGE: return a >= b ? c : d;
    case SPT_G_SELEQ: return a == b ? c : d;
    case SPT_G_CLAMP: return a < b ? b : a > c ? c : a;
    case SPT_G_MIX: return b * (1.0f - c) + a * c;
    case SPT_G_LERP: return b + c * (a - b);
    default: return 0.0f;
    }
}

/* Runs n instructions; rec has SPT_GR_N floats, tex is the scene's spectra. */
SPT_FN void spt_g_run(const uint32_t *code, uint32_t n, const float *K, const uint32_t *texels,
                      const float *tex, const float *lam, const SptGHit *h, float *rec) {
    float R[SPT_G_NREG][4];
    for (uint32_t pc = 0u; pc < n; pc++) {
        const uint32_t *w = code + pc * 4u;
        uint32_t op = w[0] & 255u, dst = w[0] >> 8 & (SPT_G_NREG - 1u), ext = w[0] >> 16, imm = w[3];
        float a[4], b[4], o[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        if (op != SPT_G_GEOM && op != SPT_G_OUTTAB) {
            spt_g_src(R, K, w[1] & 0xffffu, a);
            spt_g_src(R, K, w[1] >> 16, b);
        }
        if (op < 32u) {
            float c[4] = {0.0f, 0.0f, 0.0f, 0.0f}, d[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (op >= SPT_G_SELGT) {
                spt_g_src(R, K, w[2] & 0xffffu, c);
                spt_g_src(R, K, w[2] >> 16, d);
            }
            for (int i = 0; i < 4; i++) o[i] = spt_g_lane(op, a[i], b[i], c[i], d[i]);
        } else switch (op) {
        case SPT_G_DOT: {
            float s = 0.0f;
            for (uint32_t i = 0u; i < ext; i++) s += a[i] * b[i];
            o[0] = o[1] = o[2] = o[3] = s;
            break;
        }
        case SPT_G_CROSS: spt_cross(o, a, b); break;
        case SPT_G_SWIZ:
            for (int i = 0; i < 4; i++) {
                uint32_t k = imm >> (4 * i) & 15u;
                o[i] = k < 4u ? a[k] : k == 5u ? 1.0f : 0.0f;
            }
            break;
        case SPT_G_PACK: {
            float c[4], d[4];
            spt_g_src(R, K, w[2] & 0xffffu, c);
            spt_g_src(R, K, w[2] >> 16, d);
            o[0] = a[0]; o[1] = b[0]; o[2] = c[0]; o[3] = d[0];
            break;
        }
        case SPT_G_RGB2HSV: spt_g_rgb2hsv(a, o); o[3] = a[3]; break;
        case SPT_G_HSV2RGB: spt_g_hsv2rgb(a, o); o[3] = a[3]; break;
        case SPT_G_NOISE2: spt_g_noise(0, a, (int)ext, o); break;
        case SPT_G_NOISE3: spt_g_noise(1, a, (int)ext, o); break;
        case SPT_G_FRACT2: case SPT_G_FRACT3: {
            float c[4], d[4];
            spt_g_src(R, K, w[2] & 0xffffu, c);
            spt_g_src(R, K, w[2] >> 16, d);
            spt_g_fractal(op == SPT_G_FRACT3, a, b[0], c[0], d[0], (int)ext, o);
            break;
        }
        case SPT_G_CELL2: o[0] = spt_g_unit(spt_g_hash2((int)floorf(a[0]), (int)floorf(a[1]))); break;
        case SPT_G_CELL3:
            o[0] = spt_g_unit(spt_g_hash3((int)floorf(a[0]), (int)floorf(a[1]), (int)floorf(a[2])));
            break;
        case SPT_G_WORLEY:
            spt_g_worley((int)(ext >> 5 & 1u), a, b[0], (int)(ext >> 4 & 1u), (int)(ext & 15u), o);
            break;
        case SPT_G_GEOM:
            if (ext == SPT_GG_RND) o[0] = h->rnd;
            else if (ext == SPT_GG_UV) { o[0] = h->uv[0]; o[1] = h->uv[1]; }
            else {
                const float *s = ext == SPT_GG_P ? h->p : ext == SPT_GG_N ? h->n : ext == SPT_GG_V ? h->v : h->t;
                if (ext == SPT_GG_B) spt_cross(o, h->n, h->t);
                else for (int i = 0; i < 3; i++) o[i] = s[i];
                if (ext != SPT_GG_P) spt_g_unitv(o);
            }
            break;
        case SPT_G_TEX: spt_g_tex(texels, w[2], imm, ext, a, b, h->lod, o); break;
        case SPT_G_TEXS: spt_g_texs(texels, w[2], imm, ext, a, h->lod, o); break;
        case SPT_G_NORMALMAP: spt_g_normalmap(h, a, b[0], o); break;
        case SPT_G_OUT: for (uint32_t i = 0u; i < ext; i++) rec[imm + i] = a[i]; continue;
        case SPT_G_OUTRGB: {
            float s8[8], q[3];
            for (int i = 0; i < 3; i++) q[i] = a[i] < 0.0f ? 0.0f : a[i] > 1.0f ? 1.0f : a[i];
            for (uint32_t k = 0u; k < 8u; k++) {
                const float *r = K + (imm + k) * 4u;
                s8[k] = r[0] * q[0] + r[1] * q[1] + r[2] * q[2];
            }
            for (uint32_t i = 0u; i < 3u; i++) rec[ext + i] = sp_s8_eval(s8, lam[i], 0.0f, 1.0f);
            continue;
        }
        case SPT_G_OUTS8: {
            float s8[8];
            for (int k = 0; k < 4; k++) { s8[k] = a[k]; s8[4 + k] = b[k]; }
            for (uint32_t i = 0u; i < 3u; i++) rec[ext + i] = sp_s8_eval(s8, lam[i], 0.0f, 1.0f);
            continue;
        }
        case SPT_G_OUTTAB:
            for (uint32_t i = 0u; i < 3u; i++) {
                float x = spt_tex(tex, imm, 1u, 1u, 0.0f, 0.0f, lam[i]);
                rec[ext + i] = (ext == SPT_GR_METAL_N || ext == SPT_GR_METAL_K ||
                    ((ext == SPT_GR_TRANSC || ext == SPT_GR_SCATC) && rec[SPT_GR_TSCAT] == SPT_DIRECT_SIGMA)) ? x : lb_clamp01(x);
            }
            continue;
        default: break;
        }
        for (int i = 0; i < 4; i++) R[dst][i] = o[i];
        if (op == SPT_G_TEXS) for (int i = 0; i < 4; i++) R[(dst + 1u) & (SPT_G_NREG - 1u)][i] = o[4 + i];
    }
}

/* The graph pass for pixel i: s->rec[i] for a hit on a material with a program. */
/* Between shading and the shadow rays: the emission of the sampled light point, seen along the
 * shadow ray. Images are read at full resolution, also with --mipmaps. */
SPT_FN void spt_k_emit(const SptKScene *s, uint32_t i, const SptPath *P, const SptRay *srays, SptShadow *S) {
    SptShadow *sh = &S[i];
    if (!sh->valid || !sh->light) return;
    const uint32_t tri = sh->light - 1u;
    const SptMatK *m = &s->mats[s->mat[tri]];
    float rec[SPT_GR_N], b1, b2;
    for (uint32_t k = 0u; k < SPT_GR_N; k++) rec[k] = s->tex[m->lb + k];
    memcpy(&b1, &sh->b1, 4);
    memcpy(&b2, &sh->b2, 4);
    SptGHit g;
    spt_g_hit(s->verts, s->uvs, s->nrm, tri, b1, b2, srays[i].dir, &g);
    spt_g_run(s->prog + m->g_off, m->g_n, s->tex + m->g_const, s->texels, s->tex, P[i].lam, &g, rec);
    for (uint32_t j = 0u; j < SPT_NLAMBDA; j++) sh->L[j] *= j < 3u ? rec[SPT_GR_EMIT + j] * rec[SPT_GR_EMITS] : 0.0f;
}

SPT_FN void spt_k_graph(const SptKScene *s, uint32_t i, const SptPath *P, const SptRay *rays,
                        const SptHit *hits) {
    const SptPath *p = &P[i];
    const SptHit *h = &hits[i];
    if (!p->alive || p->medium || h->prim_id == SPT_NO_HIT) return;
    const SptMatK *m = &s->mats[s->mat[h->prim_id]];
    if (m->g_n == 0u) return;
    float *rec = s->rec + i * SPT_GR_N;
    for (uint32_t k = 0u; k < SPT_GR_N; k++) rec[k] = s->tex[m->lb + k];
    SptGHit g;
    spt_g_hit(s->verts, s->uvs, s->nrm, h->prim_id, h->u, h->v, rays[i].dir, &g);
    g.rnd = spt_rnd(i, p->sample, p->depth + 1u, 16u, s->seed);
    if (s->cone_px > 0.0f)
        g.lod = spt_g_lod(s->verts, s->uvs, h->prim_id, rays[i].dir, p->cone + spt_cone(s, p) * h->t);
    spt_g_run(s->prog + m->g_off, m->g_n, s->tex + m->g_const, s->texels, s->tex, p->lam, &g, rec);
    if (m->g_flags & SPT_GF_NORMAL) {
        /* The normal keeps its side of the interpolated one; both are turned
         * to the side of the geometric normal that faces the viewer. */
        SptSurf sp;
        spt_surf(s, h->prim_id, h->u, h->v, &sp);
        float *n = rec + SPT_GR_NORMAL, l = sqrtf(spt_dot(n, n));
        if (!spt_g_finite(l) || !(l > 0.1f)) for (int c = 0; c < 3; c++) n[c] = g.n[c];
        else spt_g_unitv(n);
        if ((spt_dot(sp.ng, rays[i].dir) > 0.0f) == (spt_dot(sp.ng, g.n) > 0.0f))
            for (int c = 0; c < 3; c++) n[c] = -n[c];
    }
}

#endif
