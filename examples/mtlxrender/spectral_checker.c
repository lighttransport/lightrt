/*
 * Spectral ColorChecker render (EXT-004): the 24 measured patch EXRs become one spectrum8
 * coefficient texture (the layout of `wavelength:reflectance:texture`, 8 cosine coefficients per
 * texel), which is sampled bilinearly per pixel and shaded by lbs_eval with hero wavelengths under
 * CIE illuminants. Accuracy is the CIEDE2000 distance of the rendered patch colour to the colour
 * integrated from the full measured bands, and to an RGB per-channel render of the same patches.
 *
 * usage: spectral_checker <dir with 1.DS.exr .. 24.BK.exr> [out dir for PPMs]
 *        spectral_checker --spdtex <texture from lusd-spectral-export> <the patch EXR it came from> [--light A|D50|D65|E|F1|F2|F7|F11|blackbody:<K>]
 * exit status: 0 on success, 1 when an accuracy bound fails, 2 on a missing input
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"
#include "lightbsdf_spectral.h"

#define NP 24
#define PW 4 /* texels per patch side in the coefficient texture */
#define TW (6 * PW)
#define TH (4 * PW)
#define PIX 8 /* pixels per texel */
#define IW (TW * PIX)
#define IH (TH * PIX)

static const char *k_names[NP] = {"1.DS", "2.LS", "3.BS", "4.FA", "5.BF", "6.BG", "7.OR", "8.PB",
    "9.MR", "10.PP", "11.YG", "12.OY", "13.BL", "14.GR", "15.RD", "16.YL", "17.MG", "18.CY",
    "19.WH", "20.N8", "21.N6", "22.N5", "23.N3", "24.BK"};
enum { I_A, I_D50, I_D65, I_E, I_F1, I_F2, I_F7, I_F11, N_ILL };
static const float k_ill[N_ILL][81] = {
#include "spectral_illuminants.inc"
};
#define I_BB N_ILL /* blackbody at g_bb_kelvin (not in the table) */
static const char *k_ill_name[N_ILL + 1] = {"A", "D50", "D65", "E", "F1", "F2", "F7", "F11", "blackbody"};
static float g_bb_kelvin = 3200.0f;

/* Planck spectral radiance shape, scaled to 100 at 560 nm like the CIE tables. */
static double planck(double nm, double kelvin) {
    const double c2 = 1.438776877e-2; /* second radiation constant, m K */
    double l = nm * 1e-9;
    return 1.0 / (pow(l, 5) * (exp(c2 / (l * kelvin)) - 1.0));
}

static float illum(int id, float nm) {
    if (id == I_BB) return (float)(100.0 * planck(nm, g_bb_kelvin) / planck(560.0, g_bb_kelvin));
    float u = (nm - SP_LAMBDA_MIN) * 0.2f;
    if (!(u >= 0.0f && u <= 80.0f)) return 0.0f;
    int j = (int)u;
    if (j > 79) j = 79;
    return k_ill[id][j] + (u - (float)j) * (k_ill[id][j + 1] - k_ill[id][j]);
}
/* Scale that makes the illuminant white Y = 1 (same convention as sp_d65 in the tests). */
static float illum_scale(int id) {
    float y = 0.0f;
    for (int j = 0; j <= 80; ++j) y += SP_CMF[j][1] * illum(id, SP_LAMBDA_MIN + 5.0f * (float)j);
    return SP_YBAR_INTEGRAL / (5.0f * y); /* the table sum is on a 5 nm grid */
}

/* ---- least-squares fit of a band spectrum onto the 8 cosine terms -------------------------- */
static void fit_bands(const float *wl, const float *v, int n, float c[8]) {
    enum { N = 401, K = 8 };
    static double gi[K][K];
    static int have;
    if (!have) { /* Gram matrix of cos(k pi t) on the 1 nm grid, inverted by Gauss-Jordan */
        double g[K][2 * K];
        for (int j = 0; j < K; ++j) {
            for (int k = 0; k < K; ++k) {
                double s = 0.0;
                for (int i = 0; i < N; ++i) s += cos(j * M_PI * i / (N - 1)) * cos(k * M_PI * i / (N - 1));
                g[j][k] = s; g[j][K + k] = (j == k);
            }
        }
        for (int i = 0; i < K; ++i) {
            int p = i;
            for (int r = i + 1; r < K; ++r) if (fabs(g[r][i]) > fabs(g[p][i])) p = r;
            for (int q = 0; q < 2 * K; ++q) { double t = g[i][q]; g[i][q] = g[p][q]; g[p][q] = t; }
            double d = g[i][i];
            for (int q = 0; q < 2 * K; ++q) g[i][q] /= d;
            for (int r = 0; r < K; ++r) if (r != i) {
                double f = g[r][i];
                for (int q = 0; q < 2 * K; ++q) g[r][q] -= f * g[i][q];
            }
        }
        for (int j = 0; j < K; ++j) for (int k = 0; k < K; ++k) gi[j][k] = g[j][K + k];
        have = 1;
    }
    double b[K] = {0};
    int seg = 0;
    for (int i = 0; i < N; ++i) {
        double w = SP_LAMBDA_MIN + i, y;
        if (w <= wl[0]) y = v[0];
        else if (w >= wl[n - 1]) y = v[n - 1];
        else {
            while (seg + 2 < n && w >= wl[seg + 1]) ++seg;
            double h = (double)wl[seg + 1] - wl[seg];
            y = v[seg] + (h > 0 ? (w - wl[seg]) / h : 0.0) * ((double)v[seg + 1] - v[seg]);
        }
        for (int k = 0; k < K; ++k) b[k] += y * cos(k * M_PI * i / (N - 1));
    }
    for (int k = 0; k < K; ++k) {
        double s = 0.0;
        for (int j = 0; j < K; ++j) s += gi[k][j] * b[j];
        c[k] = (float)s;
    }
}

/* ---- colour ---------------------------------------------------------------------------------- */
static void xyz_to_lab(const float xyz[3], const float white[3], double lab[3]) {
    double f[3];
    for (int i = 0; i < 3; ++i) {
        double t = xyz[i] / white[i];
        f[i] = t > 216.0 / 24389.0 ? cbrt(t) : (24389.0 / 27.0 * t + 16.0) / 116.0;
    }
    lab[0] = 116.0 * f[1] - 16.0; lab[1] = 500.0 * (f[0] - f[1]); lab[2] = 200.0 * (f[1] - f[2]);
}
static double deg(double r) { return r * 180.0 / M_PI; }
static double rad(double d) { return d * M_PI / 180.0; }
static double de2000(const double a[3], const double b[3]) {
    double c1 = hypot(a[1], a[2]), c2 = hypot(b[1], b[2]), cb = 0.5 * (c1 + c2);
    double g = 0.5 * (1.0 - sqrt(pow(cb, 7) / (pow(cb, 7) + pow(25.0, 7))));
    double a1 = (1 + g) * a[1], a2 = (1 + g) * b[1];
    double C1 = hypot(a1, a[2]), C2 = hypot(a2, b[2]);
    double h1 = (C1 == 0) ? 0 : fmod(deg(atan2(a[2], a1)) + 360.0, 360.0);
    double h2 = (C2 == 0) ? 0 : fmod(deg(atan2(b[2], a2)) + 360.0, 360.0);
    double dL = b[0] - a[0], dC = C2 - C1, dh;
    if (C1 * C2 == 0) dh = 0;
    else { dh = h2 - h1; if (dh > 180) dh -= 360; else if (dh < -180) dh += 360; }
    double dH = 2 * sqrt(C1 * C2) * sin(rad(dh) / 2);
    double Lb = 0.5 * (a[0] + b[0]), Cb = 0.5 * (C1 + C2), hb;
    if (C1 * C2 == 0) hb = h1 + h2;
    else if (fabs(h1 - h2) <= 180) hb = 0.5 * (h1 + h2);
    else hb = (h1 + h2 < 360) ? 0.5 * (h1 + h2 + 360) : 0.5 * (h1 + h2 - 360);
    double T = 1 - 0.17 * cos(rad(hb - 30)) + 0.24 * cos(rad(2 * hb)) + 0.32 * cos(rad(3 * hb + 6)) - 0.20 * cos(rad(4 * hb - 63));
    double dth = 30 * exp(-pow((hb - 275) / 25, 2));
    double Rc = 2 * sqrt(pow(Cb, 7) / (pow(Cb, 7) + pow(25.0, 7)));
    double Sl = 1 + 0.015 * pow(Lb - 50, 2) / sqrt(20 + pow(Lb - 50, 2)), Sc = 1 + 0.045 * Cb, Sh = 1 + 0.015 * Cb * T;
    double Rt = -sin(rad(2 * dth)) * Rc;
    return sqrt(pow(dL / Sl, 2) + pow(dC / Sc, 2) + pow(dH / Sh, 2) + Rt * (dC / Sc) * (dH / Sh));
}

/* ---- coefficient texture --------------------------------------------------------------------- */
static float g_tex[TH][TW][8];
static void tex_sample(float u, float v, float out[8]) {
    float x = u * TW - 0.5f, y = v * TH - 0.5f;
    x = fminf(fmaxf(x, 0.0f), TW - 1.0f); y = fminf(fmaxf(y, 0.0f), TH - 1.0f);
    int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < TW ? x0 + 1 : x0, y1 = y0 + 1 < TH ? y0 + 1 : y0;
    float fx = x - x0, fy = y - y0;
    for (int k = 0; k < 8; ++k) {
        float t = g_tex[y0][x0][k] + fx * (g_tex[y0][x1][k] - g_tex[y0][x0][k]);
        float b = g_tex[y1][x0][k] + fx * (g_tex[y1][x1][k] - g_tex[y1][x0][k]);
        out[k] = t + fy * (b - t);
    }
}

static float srgb_gamma(float v) {
    v = fminf(fmaxf(v, 0.0f), 1.0f);
    return v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}
static uint32_t hash(uint32_t x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return x; }


/* Colour (XYZ, illuminant white Y = 1) of one texel, shaded by lbs_eval with hero wavelengths. */
static void shade_texel(const float colour[8], int id, int spp, uint32_t seed, float k_white, float xyz[3]) {
    LbsParams prm;
    memset(&prm, 0, sizeof prm);
    prm.base_weight = 1.0f; prm.specular_ior = 1.5f; prm.coat_ior = 1.5f;
    memcpy(prm.base_color, colour, 8 * sizeof(float));
    lbs_prepare(&prm);
    const LbV wo = lb_v(0.0f, 0.0f, 1.0f);
    const float scale = illum_scale(id), r = (float)(hash(seed) & 0xffffff) / 16777216.0f;
    xyz[0] = xyz[1] = xyz[2] = 0.0f;
    for (int k = 0; k < spp; ++k) {
        float nm[3], val[3];
        sp_hero((k + r) / spp, nm);
        lbs_eval(&prm, wo, wo, nm, val);
        for (int i = 0; i < 3; ++i) sp_xyz_add(nm[i], illum(id, nm[i]) * scale * val[i] * 3.14159265f / k_white, xyz);
    }
    for (int k = 0; k < 3; ++k) xyz[k] /= (float)(spp * 3);
}

/* `.spdtex` from lusd-spectral-export (LightUSD Tydra): "SPDT", int32 version 1, width, height,
 * then width * height * 8 float32 coefficients. */
static float *read_spdtex(const char *path, int *w, int *h) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char magic[4];
    int32_t hdr[3];
    float *c = NULL;
    if (fread(magic, 1, 4, f) == 4 && memcmp(magic, "SPDT", 4) == 0 && fread(hdr, 4, 3, f) == 3 &&
        hdr[0] == 1 && hdr[1] > 0 && hdr[2] > 0 && (int64_t)hdr[1] * hdr[2] <= (1 << 24)) {
        size_t n = (size_t)hdr[1] * hdr[2] * 8;
        c = (float *)malloc(n * sizeof(float));
        if (c && fread(c, sizeof(float), n, f) != n) { free(c); c = NULL; }
        *w = hdr[1]; *h = hdr[2];
    }
    fclose(f);
    return c;
}

/* --spdtex mode: render the texture a LightUSD stage produced and check it against the EXR the
 * stage referenced (a single patch): the exported coefficients must equal this tool's own fit and
 * the render must match the colour integrated from the measured bands. */
static int check_spdtex(const char *tex_path, const char *exr_path, const char *light) {
    int w = 0, h = 0;
    float *tex = read_spdtex(tex_path, &w, &h);
    if (!tex) { fprintf(stderr, "cannot read %s\n", tex_path); return 2; }
    exr_spectral_image img;
    memset(&img, 0, sizeof img);
    if (exr_spectral_load_from_file(exr_path, NULL, &img) != EXR_SUCCESS || !img.stokes[0] || img.num_wavelengths > 401) {
        fprintf(stderr, "cannot load %s\n", exr_path);
        return 2;
    }
    int fails = 0;
    float own[8];
    fit_bands(img.wavelengths, img.stokes[0], img.num_wavelengths, own);
    double worst = 0.0;
    for (int k = 0; k < 8; ++k) worst = fmax(worst, fabs(own[k] - tex[k]));
    printf("texture %d x %d; exported vs own fit of %s: max coefficient difference %.2e\n", w, h, exr_path, worst);
    if (!(worst < 1e-4)) { ++fails; printf("FAIL: exported coefficients differ from the fit\n"); }

    float k_white;
    {
        LbsParams wp;
        memset(&wp, 0, sizeof wp);
        wp.base_weight = 1.0f; wp.specular_ior = 1.5f; wp.coat_ior = 1.5f;
        sp_s8_flat(1.0f, wp.base_color);
        lbs_prepare(&wp);
        float nm[3] = {550.0f, 550.0f, 550.0f}, v[3];
        lbs_eval(&wp, lb_v(0, 0, 1), lb_v(0, 0, 1), nm, v);
        k_white = v[0] * 3.14159265f;
    }
    static float truth[400];
    {
        int seg = 0;
        for (int i = 0; i < 400; ++i) {
            float wv = SP_LAMBDA_MIN + (float)i + 0.5f, y;
            if (wv <= img.wavelengths[0]) y = img.stokes[0][0];
            else if (wv >= img.wavelengths[img.num_wavelengths - 1]) y = img.stokes[0][img.num_wavelengths - 1];
            else {
                while (seg + 2 < img.num_wavelengths && wv >= img.wavelengths[seg + 1]) ++seg;
                float hh = img.wavelengths[seg + 1] - img.wavelengths[seg];
                y = img.stokes[0][seg] + (hh > 0 ? (wv - img.wavelengths[seg]) / hh : 0.0f) * (img.stokes[0][seg + 1] - img.stokes[0][seg]);
            }
            truth[i] = y;
        }
    }
    int ills[3] = {I_D65, I_A, I_F11}, nills = 3;
    if (light) { /* the light the stage authored: a preset name (A, D50, D65, E, F1, F2, F7, F11) or blackbody:<K> */
        nills = 1;
        ills[0] = -1;
        if (strncmp(light, "blackbody:", 10) == 0) { ills[0] = I_BB; g_bb_kelvin = (float)atof(light + 10); }
        for (int i = 0; i < N_ILL && ills[0] < 0; ++i) if (strcmp(light, k_ill_name[i]) == 0) ills[0] = i;
        if (ills[0] < 0 || (ills[0] == I_BB && !(g_bb_kelvin > 0.0f))) { fprintf(stderr, "unknown light %s\n", light); return 2; }
    }
    for (int li = 0; li < nills; ++li) {
        int id = ills[li];
        float scale = illum_scale(id), white[3] = {0, 0, 0}, xt[3] = {0, 0, 0}, xs[3];
        for (int i = 0; i < 400; ++i) {
            float nm = SP_LAMBDA_MIN + (float)i + 0.5f;
            sp_xyz_add(nm, illum(id, nm) * scale, white);
            sp_xyz_add(nm, illum(id, nm) * scale * truth[i], xt);
        }
        for (int k = 0; k < 3; ++k) { white[k] /= 400.0f; xt[k] /= 400.0f; }
        shade_texel(tex, id, 2048, 7u, k_white, xs);
        double lt[3], ls[3];
        xyz_to_lab(xt, white, lt); xyz_to_lab(xs, white, ls);
        double e = de2000(lt, ls);
        printf("  %-4s render vs measured bands: dE00 %.2f\n", k_ill_name[id], e);
        if (!(e < 3.0)) { ++fails; printf("FAIL: render under %s\n", k_ill_name[id]); }
    }
    exr_spectral_image_free(&img);
    free(tex);
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}

int main(int argc, char **argv) {
    if ((argc == 4 || argc == 6) && strcmp(argv[1], "--spdtex") == 0)
        return check_spdtex(argv[2], argv[3], argc == 6 && strcmp(argv[4], "--light") == 0 ? argv[5] : NULL);
    if (argc < 2) { fprintf(stderr, "usage: %s <patch dir> [out dir]\n       %s --spdtex <file.spdtex> <patch.exr>\n", argv[0], argv[0]); return 2; }
    static float bands[NP][401], wl[NP][401];
    int nb = 0;
    float coef[NP][8];
    for (int p = 0; p < NP; ++p) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.exr", argv[1], k_names[p]);
        exr_spectral_image img;
        memset(&img, 0, sizeof img);
        if (exr_spectral_load_from_file(path, NULL, &img) != EXR_SUCCESS || !img.stokes[0] || img.num_wavelengths > 401) {
            fprintf(stderr, "cannot load %s\n", path);
            return 2;
        }
        nb = img.num_wavelengths;
        for (int i = 0; i < nb; ++i) { wl[p][i] = img.wavelengths[i]; bands[p][i] = img.stokes[0][i]; }
        exr_spectral_image_free(&img);
        fit_bands(wl[p], bands[p], nb, coef[p]);
    }
    for (int p = 0; p < NP; ++p)
        for (int y = 0; y < PW; ++y) for (int x = 0; x < PW; ++x)
            memcpy(g_tex[(p / 6) * PW + y][(p % 6) * PW + x], coef[p], sizeof coef[p]);

    /* measured reflectance on the 1 nm cell centres, linear between bands */
    static float truth[NP][400];
    for (int p = 0; p < NP; ++p) {
        int seg = 0;
        for (int i = 0; i < 400; ++i) {
            float w = SP_LAMBDA_MIN + (float)i + 0.5f, y;
            if (w <= wl[p][0]) y = bands[p][0];
            else if (w >= wl[p][nb - 1]) y = bands[p][nb - 1];
            else {
                while (seg + 2 < nb && w >= wl[p][seg + 1]) ++seg;
                float h = wl[p][seg + 1] - wl[p][seg];
                y = bands[p][seg] + (h > 0 ? (w - wl[p][seg]) / h : 0.0f) * (bands[p][seg + 1] - bands[p][seg]);
            }
            truth[p][i] = y;
        }
    }

    /* White card: the BSDF keeps a little energy for the (zero-weight) specular layer, so a
     * perfect white diffuse base reflects k < 1 at normal incidence. Calibrate it out, as one
     * would with a white card; it does not depend on wavelength for a non-dispersive material. */
    float k_white;
    {
        LbsParams w;
        memset(&w, 0, sizeof w);
        w.base_weight = 1.0f; w.specular_ior = 1.5f; w.coat_ior = 1.5f;
        sp_s8_flat(1.0f, w.base_color);
        lbs_prepare(&w);
        float nm[3] = {450.0f, 550.0f, 650.0f}, v[3];
        lbs_eval(&w, lb_v(0, 0, 1), lb_v(0, 0, 1), nm, v);
        k_white = v[1] * 3.14159265f;
        printf("white card reflectance %.4f (spread %.1e)\n", k_white, fabsf(v[0] - v[2]) * 3.14159265f);
    }
    const int spp = 128, ills[] = {I_D65, I_D50, I_A, I_F2, I_F11};
    int fails = 0;
    double rgb65[NP][3]; /* RGB baseline: patch colour under D65, then multiplied per channel */
    for (int p = 0; p < NP; ++p) {
        float xyz[3] = {0, 0, 0}, s = illum_scale(I_D65);
        for (int i = 0; i < 400; ++i) sp_xyz_add(SP_LAMBDA_MIN + i + 0.5f, illum(I_D65, SP_LAMBDA_MIN + i + 0.5f) * s * truth[p][i], xyz);
        float rgb[3];
        for (int k = 0; k < 3; ++k) xyz[k] /= 400.0f;
        sp_xyz_to_rgb(xyz, rgb);
        for (int k = 0; k < 3; ++k) rgb65[p][k] = rgb[k];
    }
    printf("%-5s %22s %22s %22s\n", "light", "spectral dE00 mean/max", "fit only (no MC)", "RGB dE00 mean/max");
    for (size_t li = 0; li < sizeof ills / sizeof *ills; ++li) {
        int id = ills[li];
        float scale = illum_scale(id), white[3] = {0, 0, 0};
        for (int i = 0; i < 400; ++i) sp_xyz_add(SP_LAMBDA_MIN + i + 0.5f, illum(id, SP_LAMBDA_MIN + i + 0.5f) * scale, white);
        for (int k = 0; k < 3; ++k) white[k] /= 400.0f;
        float wrgb[3];
        sp_xyz_to_rgb(white, wrgb);

        static float img[IH][IW][3];
        double sum_s[NP][3] = {{0}};
        int cnt[NP] = {0};
        for (int y = 0; y < IH; ++y) {
            for (int x = 0; x < IW; ++x) {
                float colour[8];
                tex_sample((x + 0.5f) / IW, (y + 0.5f) / IH, colour);
                LbsParams prm;
                memset(&prm, 0, sizeof prm);
                prm.base_weight = 1.0f; prm.specular_ior = 1.5f; prm.coat_ior = 1.5f;
                memcpy(prm.base_color, colour, sizeof colour);
                lbs_prepare(&prm);
                const LbV wo = lb_v(0.0f, 0.0f, 1.0f);
                float xyz[3] = {0, 0, 0}, rnd = (float)(hash((uint32_t)(y * IW + x)) & 0xffffff) / 16777216.0f;
                for (int k = 0; k < spp; ++k) {
                    float nm[3], val[3];
                    sp_hero((k + rnd) / spp, nm);
                    lbs_eval(&prm, wo, wo, nm, val);
                    for (int i = 0; i < 3; ++i) sp_xyz_add(nm[i], illum(id, nm[i]) * scale * val[i] * 3.14159265f / k_white, xyz);
                }
                for (int k = 0; k < 3; ++k) xyz[k] /= (float)(spp * 3);
                float rgb[3];
                sp_xyz_to_rgb(xyz, rgb);
                for (int k = 0; k < 3; ++k) img[y][x][k] = srgb_gamma(rgb[k]);
                int tx = x / PIX, ty = y / PIX;
                int px = tx / PW, py = ty / PW;
                /* inner texels of a patch only: bilinear blends at the patch borders */
                if (tx % PW >= 1 && tx % PW <= PW - 2 && ty % PW >= 1 && ty % PW <= PW - 2) {
                    int p = py * 6 + px;
                    for (int k = 0; k < 3; ++k) sum_s[p][k] += xyz[k];
                    ++cnt[p];
                }
            }
        }
        double ds = 0, dsm = 0, dr = 0, drm = 0, df = 0, dfm = 0;
        for (int p = 0; p < NP; ++p) {
            float xt[3] = {0, 0, 0}, xs[3], xr[3], rgbb[3];
            for (int i = 0; i < 400; ++i) sp_xyz_add(SP_LAMBDA_MIN + i + 0.5f, illum(id, SP_LAMBDA_MIN + i + 0.5f) * scale * truth[p][i], xt);
            for (int k = 0; k < 3; ++k) { xt[k] /= 400.0f; xs[k] = (float)(sum_s[p][k] / cnt[p]); }
            for (int k = 0; k < 3; ++k) rgbb[k] = (float)rgb65[p][k] * wrgb[k];
            /* back to XYZ through the sRGB matrix inverse */
            xr[0] = 0.4124564f * rgbb[0] + 0.3575761f * rgbb[1] + 0.1804375f * rgbb[2];
            xr[1] = 0.2126729f * rgbb[0] + 0.7151522f * rgbb[1] + 0.0721750f * rgbb[2];
            xr[2] = 0.0193339f * rgbb[0] + 0.1191920f * rgbb[1] + 0.9503041f * rgbb[2];
            double lt[3], ls[3], lr[3];
            xyz_to_lab(xt, white, lt); xyz_to_lab(xs, white, ls); xyz_to_lab(xr, white, lr);
            float xf[3] = {0, 0, 0};
            for (int i = 0; i < 400; ++i) {
                float nm = SP_LAMBDA_MIN + (float)i + 0.5f;
                sp_xyz_add(nm, illum(id, nm) * scale * sp_refl(coef[p], nm), xf);
            }
            for (int k = 0; k < 3; ++k) xf[k] /= 400.0f;
            double lf[3];
            xyz_to_lab(xf, white, lf);
            double e3 = de2000(lt, lf);
            df += e3; if (e3 > dfm) dfm = e3;
            double e1 = de2000(lt, ls), e2 = de2000(lt, lr);
            ds += e1; dr += e2; if (e1 > dsm) dsm = e1; if (e2 > drm) drm = e2;
        }
        printf("%-5s %10.2f / %-9.2f %10.2f / %-9.2f %10.2f / %-9.2f\n", k_ill_name[id], ds / NP, dsm, df / NP, dfm, dr / NP, drm);
        /* The render adds only Monte Carlo noise to the deterministic fit error. */
        if (!(ds / NP <= df / NP + 0.2 && dsm <= dfm + 0.6)) { ++fails; printf("FAIL: render differs from the fit under %s\n", k_ill_name[id]); }
        if (!(df / NP < 1.3 && dfm < 3.0)) { ++fails; printf("FAIL: fit accuracy under %s\n", k_ill_name[id]); }
        if (id != I_D65 && id != I_D50 && !(ds < dr)) { ++fails; printf("FAIL: spectral not better than RGB under %s\n", k_ill_name[id]); }
        if (argc > 2) {
            char path[1024];
            snprintf(path, sizeof path, "%s/checker_%s.ppm", argv[2], k_ill_name[id]);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", IW, IH);
                for (int y = 0; y < IH; ++y) for (int x = 0; x < IW; ++x)
                    for (int k = 0; k < 3; ++k) fputc((int)(img[y][x][k] * 255.0f + 0.5f), f);
                fclose(f);
            }
        }
    }
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
