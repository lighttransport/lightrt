/*
 * skin_maps - spectral skin boundary maps from an RGB albedo texture.
 *
 * The skin medium of skin_mtl is homogeneous: one dermis (blood fraction
 * --blood-ref, oxygenation --oxygen) for the whole mesh. Colour variation
 * goes into the thin boundary layer, per texel:
 *
 *  1. Each texel's linear sRGB (times --scale) is matched to the skin model's
 *     closed-form albedo (../mtlxrender/skin.h) under D65, over a grid of
 *     melanin (0.002..0.4) and blood (0.002..0.08) fractions, nearest in log
 *     RGB. That gives the texel's melanin m and blood b.
 *  2. The epidermis of melanin m transmits Te(m) at each crossing (as in
 *     skin_mtl). The texel's blood differs from the medium's, so the dermal
 *     part of the closed form, Rd(v), changes by Rd(v_b) / Rd(v_ref). The
 *     walk crosses the layer twice, so each crossing gets the square root:
 *       bt = Te(m) sqrt(Rd(v_b) / Rd(v_ref)), at most 1,
 *       br = B (1 - Te(m)^2) (1 - v_b)^2   (the closed form's epidermal term).
 *     For a flat semi-infinite slab under the closed form's assumptions, the
 *     texel then reflects Te^2 Rd(v_b) + br, the closed-form albedo of (m, b).
 *     Light still spreads by the medium's dermis, not the texel's.
 *  3. --texel-mm X (the texel's size on the mesh): step 2 assumes that light
 *     leaves at the texel where it entered. In the dermis it spreads about
 *     1/sigma_tr(lambda) first (0.2-0.5 mm in blue/green, 2 mm in red), so
 *     light that leaves under a detail smaller than that (a brow, stubble)
 *     entered partly through the skin around it. With R = (Te g)^2 the
 *     attenuation wanted at each texel, the map solves
 *       bt(x) (K * bt)(x) = R(x),  K = f delta + (1 - f) Gaussian(1/sigma_tr)
 *     by a damped fixed point from sqrt(R): sqrt(R) wherever R is smooth over
 *     the width, more contrast across finer detail. The exit profile is a
 *     sharp local peak plus a wide tail; f (--kernel-local, default 0.5) is
 *     calibrated so that 1- and 3-texel stripes keep the contrast of the
 *     uniform maps (scripts/check_map_detail.py). Without --texel-mm, every
 *     texel gets sqrt(R).
 *
 * Writes <out>/skin_bt.exr, <out>/skin_br.exr (reflective spectral EXRs,
 * 81 bands 380..780 nm) and the .mtl lines on stdout. --blood-ref 0 (the
 * default) takes the --blood-pct percentile (default 1) of the fitted blood
 * for the medium: a texel with less blood than the medium needs an
 * attenuation above 1, which is clipped, so a low percentile clips few
 * texels (0.1 % on the head scan; 2.6 % at the 10th percentile). The texels'
 * extra blood then lives in the boundary layer, which matches the closed
 * form for a flat slab either way.
 *
 * --inline also prints the first texel's spectra as inline
 * sss_boundary_transmittance_spectral and sss_boundary_reflectance_spectral
 * lines (380..780 nm, 5 nm), the exact equivalent for a constant input map.
 *
 * usage: skin_maps in.ppm out_dir [--scale 1] [--blood-ref 0] [--oxygen 0.75]
 *        [--eumelanin 0.9] [--epidermis 60] [--inline]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"
#include "skin.h"

#define NB 81
#define NM 64
#define NBL 48

static float *read_ppm(const char *path, int *w, int *h) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    int maxv = 0;
    if (fscanf(f, "P6 %d %d %d", w, h, &maxv) != 3 || maxv != 255 || *w <= 0 || *h <= 0) {
        fclose(f);
        return NULL;
    }
    fgetc(f);
    size_t n = (size_t)*w * (size_t)*h * 3;
    unsigned char *b = (unsigned char *)malloc(n);
    float *o = (float *)malloc(n * sizeof(float));
    if (!b || !o || fread(b, 1, n, f) != n) { free(b); free(o); fclose(f); return NULL; }
    fclose(f);
    for (size_t i = 0; i < n; i++) {
        float c = b[i] / 255.0f; /* sRGB decode */
        o[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    }
    free(b);
    return o;
}

/* linear sRGB of a reflectance spectrum (81 bins) under D65, white = 1 */
static void refl_rgb(const double *r, float rgb[3]) {
    double xyz[3] = {0, 0, 0}, yw = 0;
    for (int k = 0; k < NB; k++) {
        double e = SP_D65[k];
        for (int c = 0; c < 3; c++) xyz[c] += r[k] * e * SP_CMF[k][c];
        yw += e * SP_CMF[k][1];
    }
    float x[3] = {(float)(xyz[0] / yw), (float)(xyz[1] / yw), (float)(xyz[2] / yw)};
    sp_xyz_to_rgb(x, rgb);
}

static double rd_v(double v) {
    const float *c = LBS_SKIN_COEF;
    return c[1] * (1.0 - v) / (1.0 + c[2] * v + c[3] * v * v);
}

static int save(const char *path, int w, int h, const float *planes) {
    float wl[NB];
    for (int b = 0; b < NB; b++) wl[b] = 380.0f + 5.0f * (float)b;
    exr_image img;
    memset(&img, 0, sizeof img);
    if (exr_spectral_setup_reflective(NULL, w, h, NB, wl, planes, NULL, &img) != EXR_SUCCESS)
        return 0;
    int ok = exr_save_to_file(path, &img, EXR_COMPRESSION_ZIP) == EXR_SUCCESS;
    exr_image_free(&img);
    return ok;
}

/* separable Gaussian of sigma s texels in place, radius ceil(3 s), edges clamped */
static void blur_plane(float *a, int w, int h, double sigma, float *tmp) {
    int r = (int)ceil(3.0 * sigma);
    if (r < 1) r = 1;
    if (r > 64) r = 64;
    double k[129], ks = 0.0;
    for (int j = -r; j <= r; j++) ks += k[j + r] = exp(-0.5 * j * j / (sigma * sigma));
    for (int j = 0; j <= 2 * r; j++) k[j] /= ks;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double acc = 0.0;
            for (int j = -r; j <= r; j++) {
                int xx = x + j < 0 ? 0 : x + j >= w ? w - 1 : x + j;
                acc += k[j + r] * a[(size_t)y * w + xx];
            }
            tmp[(size_t)y * w + x] = (float)acc;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double acc = 0.0;
            for (int j = -r; j <= r; j++) {
                int yy = y + j < 0 ? 0 : y + j >= h ? h - 1 : y + j;
                acc += k[j + r] * tmp[(size_t)yy * w + x];
            }
            a[(size_t)y * w + x] = (float)acc;
        }
}

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: skin_maps in.ppm out_dir [--scale s] [--blood-ref b] "
                        "[--oxygen o] [--eumelanin e] [--epidermis um] [--texel-mm x] [--kernel-local f] [--blood-pct p] "
                        "[--inline]\n");
        return 2;
    }
    double scale = 1.0, blood_ref = 0.0, texel_mm = 0.0, klocal = 0.5, blood_pct = 1.0;
    int inl = 0;
    LbsSkin base;
    lbs_skin_defaults(&base);
    base.weight = 1.0f;
    for (int i = 3; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--inline")) { inl = 1; continue; }
        if (strcmp(a, "--scale") && strcmp(a, "--blood-ref") && strcmp(a, "--oxygen") &&
            strcmp(a, "--eumelanin") && strcmp(a, "--epidermis") && strcmp(a, "--texel-mm") && strcmp(a, "--kernel-local") &&
            strcmp(a, "--blood-pct")) {
            fprintf(stderr, "skin_maps: unknown option %s\n", a);
            return 2;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "skin_maps: option %s needs a value\n", a);
            return 2;
        }
        double v = atof(argv[++i]);
        if (!strcmp(a, "--scale")) scale = v;
        else if (!strcmp(a, "--blood-ref")) blood_ref = v;
        else if (!strcmp(a, "--oxygen")) base.oxygen = (float)v;
        else if (!strcmp(a, "--eumelanin")) base.eumelanin = (float)v;
        else if (!strcmp(a, "--epidermis")) base.epidermis = (float)v;
        else if (!strcmp(a, "--texel-mm")) texel_mm = v;
        else if (!strcmp(a, "--kernel-local")) klocal = v;
        else if (!strcmp(a, "--blood-pct")) blood_pct = v;
    }
    int w, h;
    float *img = read_ppm(argv[1], &w, &h);
    if (!img) { fprintf(stderr, "skin_maps: cannot read %s (binary PPM, maxval 255)\n", argv[1]); return 1; }

    /* the grid: closed-form albedo and its colour; per-wavelength tau, v */
    static float lut_rgb[NM][NBL][3];
    static float te_m[NM][NB], v_b[NBL][NB];
    double mel[NM], bl[NBL];
    for (int a = 0; a < NM; a++) mel[a] = 0.002 * pow(0.40 / 0.002, a / (double)(NM - 1));
    for (int b = 0; b < NBL; b++) bl[b] = 0.002 * pow(0.08 / 0.002, b / (double)(NBL - 1));
    for (int a = 0; a < NM; a++)
        for (int b = 0; b < NBL; b++) {
            LbsSkin s = base;
            s.melanin = (float)mel[a];
            s.blood = (float)bl[b];
            double r[NB];
            for (int k = 0; k < NB; k++) {
                float tau, v;
                lbs_skin_tv(&s, 380.0f + 5.0f * k, &tau, &v);
                r[k] = lbs_skin_albedo_tv(tau, v);
                if (b == 0) te_m[a][k] = 1.0f / (1.0f + tau + 0.5f * tau * tau + tau * tau * tau / 6.0f);
                if (a == 0) v_b[b][k] = v; /* v depends on the dermis only */
            }
            refl_rgb(r, lut_rgb[a][b]);
        }

    /* fit every texel: nearest in log RGB */
    size_t n = (size_t)w * h;
    int *fa = (int *)malloc(n * sizeof(int)), *fb = (int *)malloc(n * sizeof(int));
    float *fbl = (float *)malloc(n * sizeof(float));
    double err_sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        float t[3];
        for (int c = 0; c < 3; c++) t[c] = logf(fmaxf(1e-4f, (float)(img[i * 3 + c] * scale)));
        float best = 1e30f;
        int ba = 0, bb = 0;
        for (int a = 0; a < NM; a++)
            for (int b = 0; b < NBL; b++) {
                float d = 0.0f;
                for (int c = 0; c < 3; c++) {
                    float e = logf(fmaxf(1e-4f, lut_rgb[a][b][c])) - t[c];
                    d += e * e;
                }
                if (d < best) { best = d; ba = a; bb = b; }
            }
        fa[i] = ba; fb[i] = bb; fbl[i] = (float)bl[bb];
        err_sum += sqrtf(best / 3.0f);
    }
    if (!(blood_ref > 0.0)) {
        float *sorted = (float *)malloc(n * sizeof(float));
        memcpy(sorted, fbl, n * sizeof(float));
        qsort(sorted, n, sizeof(float), cmp_float);
        size_t q = (size_t)(blood_pct / 100.0 * (double)n);
        blood_ref = sorted[q < n ? q : n - 1];
        free(sorted);
    }
    LbsSkin ref = base;
    ref.blood = (float)blood_ref;
    double vref[NB];
    for (int k = 0; k < NB; k++) {
        float tau, v;
        lbs_skin_tv(&ref, 380.0f + 5.0f * k, &tau, &v);
        vref[k] = v;
    }

    /* maps: planes[wavelength][y * w + x] */
    float *pt = (float *)malloc(n * NB * sizeof(float)), *pr = (float *)malloc(n * NB * sizeof(float));
    size_t clipped = 0;
    double mel_sum = 0.0, bl_sum = 0.0;
    /* pass 1: log of the two-crossing attenuation R = (Te g)^2 in pt */
    for (size_t i = 0; i < n; i++) {
        int a = fa[i], b = fb[i];
        mel_sum += mel[a];
        bl_sum += bl[b];
        for (int k = 0; k < NB; k++) {
            double g = sqrt(rd_v(v_b[b][k]) / rd_v(vref[k]));
            pt[(size_t)k * n + i] = (float)(2.0 * log(te_m[a][k] * g));
        }
    }
    /* pass 2: bt, from sqrt(R) or (--texel-mm) the fixed point of bt (K*bt) = R */
    float *cur = NULL, *kt = NULL, *tmp = NULL;
    if (texel_mm > 0.0) {
        cur = (float *)malloc(n * sizeof(float));
        kt = (float *)malloc(n * sizeof(float));
        tmp = (float *)malloc(n * sizeof(float));
    }
    unsigned char *clip = (unsigned char *)calloc(n, 1);
    double sig_lo = 1e30, sig_hi = 0.0;
    for (int k = 0; k < NB; k++) {
        float *lr = pt + (size_t)k * n;
        double sig = 0.0; /* kernel width in texels */
        if (texel_mm > 0.0) {
            float tau, v, ext;
            lbs_skin_tve(&ref, 380.0f + 5.0f * k, &tau, &v, &ext);
            double sa = 100.0 * ext * v * v, ss = 100.0 * ext * (1.0 - (double)v * v);
            sig = 1000.0 / sqrt(3.0 * sa * (sa + ss)) / texel_mm;
            sig_lo = fmin(sig_lo, sig);
            sig_hi = fmax(sig_hi, sig);
        }
        if (sig > 0.05) {
            for (size_t i = 0; i < n; i++) cur[i] = expf(0.5f * lr[i]);
            for (int it = 0; it < 12; it++) {
                memcpy(kt, cur, n * sizeof(float));
                blur_plane(kt, w, h, sig, tmp);
                for (size_t i = 0; i < n; i++) /* K = f delta + (1 - f) G */
                    kt[i] = (float)(klocal * cur[i] + (1.0 - klocal) * kt[i]);
                for (size_t i = 0; i < n; i++)
                    cur[i] = sqrtf(cur[i] * expf(lr[i]) / fmaxf(kt[i], 1e-12f));
            }
        }
        for (size_t i = 0; i < n; i++) {
            double t = sig > 0.05 ? cur[i] : exp(0.5 * lr[i]);
            if (t > 1.0) { t = 1.0; clip[i] = 1; }
            double te = te_m[fa[i]][k], v = v_b[fb[i]][k];
            double r = LBS_SKIN_COEF[4] * (1.0 - te * te) * (1.0 - v) * (1.0 - v);
            if (r > 1.0 - t) r = 1.0 - t;
            lr[i] = (float)t;
            pr[(size_t)k * n + i] = (float)r;
        }
    }
    free(cur); free(kt); free(tmp);
    for (size_t i = 0; i < n; i++) clipped += clip[i];
    free(clip);
    char path[4096];
    snprintf(path, sizeof path, "%s/skin_bt.exr", argv[2]);
    int ok = save(path, w, h, pt);
    snprintf(path, sizeof path, "%s/skin_br.exr", argv[2]);
    ok = ok && save(path, w, h, pr);
    if (!ok) { fprintf(stderr, "skin_maps: cannot write the EXRs in %s\n", argv[2]); return 1; }

    /* the medium: the dermis at blood_ref */
    printf("# skin maps from %s (%dx%d): mean melanin %.4f, mean blood %.4f, medium blood %.4f,\n"
           "# mean log-RGB fit error %.3f, %zu texels (%.1f %%) with the blood attenuation "
           "clipped at 1\n# detail kernel %.2f..%.2f texels (texel %.3f mm)\n",
           strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1], w, h, mel_sum / n, bl_sum / n, blood_ref, err_sum / n, clipped,
           100.0 * clipped / n, texel_mm > 0.0 ? sig_lo : 0.0, sig_hi, texel_mm);
    printf("sss_sigma_a_spectral 380 5");
    for (int k = 0; k < NB; k++) {
        float tau, v, ext;
        lbs_skin_tve(&ref, 380.0f + 5.0f * k, &tau, &v, &ext);
        printf(" %.6g", 100.0 * ext * v * v);
    }
    printf("\nsss_sigma_s_spectral 380 5");
    for (int k = 0; k < NB; k++) {
        float tau, v, ext;
        lbs_skin_tve(&ref, 380.0f + 5.0f * k, &tau, &v, &ext);
        printf(" %.6g", 100.0 * ext * (1.0 - (double)v * v));
    }
    printf("\nmap_sss_boundary_transmittance_spectral skin_bt.exr\n"
           "map_sss_boundary_reflectance_spectral skin_br.exr\n");
    if (inl) {
        const char *key[2] = {"sss_boundary_transmittance_spectral",
                              "sss_boundary_reflectance_spectral"};
        const float *val[2] = {pt, pr};
        for (int q = 0; q < 2; q++) {
            printf("%s 380 5", key[q]);
            for (int k = 0; k < NB; k++) printf(" %.9g", val[q][(size_t)k * n + 0]);
            printf("\n");
        }
    }
    printf("Ni 1.4\nsss_g 0\n");
    free(img); free(fa); free(fb); free(fbl); free(pt); free(pr);
    return 0;
}
