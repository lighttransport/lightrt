/*
 * Adaptive spectra (spectrum_var.h / spectrum_fit.c).
 *  1. curve properties: knot values reproduced, segments stay inside their knots' range
 *  2. the encoder meets its budget with as few knots as needed, and keeps the cosine series
 *     whenever that already meets it
 *  3. peaky spectra (notch filter, cut-on edge, line spectrum) against cosine series of 8..32 terms
 *  4. the 24 measured ColorChecker patches: form, knot count, error
 * usage: spectrum_var_test <dir with 1.DS.exr .. 24.BK.exr>
 * SPV_ABS / SPV_DE in the environment override the budget (to explore the knot-count trade-off).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exr.h"
#include "spectrum_fit.h"
#include "spectrum_parse.h"
#include "spectral_color.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static float cell(int i) { return SP_LAMBDA_MIN + (float)i + 0.5f; }

static void report_cosine(const char *name, const float target[400]) {
    printf("  %-14s cosine N:", name);
    for (int terms = 8; terms <= 32; terms += 8) {
        float c[32], fit[400];
        spv_cosine_fit(target, terms, c);
        float worst = 0.0f;
        for (int i = 0; i < 400; ++i) {
            fit[i] = fmaxf(0.0f, fminf(1.0f, spv_cosine_eval(c, terms, cell(i))));
            worst = fmaxf(worst, fabsf(fit[i] - target[i]));
        }
        double de = 0.0;
        for (int k = 0; k < 3; ++k) {
            static const int ids[3] = {SC_D65, SC_A, SC_F11};
            double e = sc_de_refl(ids[k], 0.0f, target, fit);
            if (e > de) de = e;
        }
        printf("  %d: abs %.3f dE %.2f;", terms, worst, de);
    }
    printf("\n");
}

static void t_curve_properties(void) {
    /* a hand-built curve with all three modes */
    SpCurve c;
    memset(&c, 0, sizeof c);
    c.n = 6;
    const float lam[6] = {400, 450, 500, 560, 600, 700}, val[6] = {0.1f, 0.6f, 0.2f, 0.2f, 0.9f, 0.4f};
    const uint8_t mode[5] = {SPV_HERMITE, SPV_HERMITE, SPV_HELD, SPV_LINEAR, SPV_HERMITE};
    for (int i = 0; i < 6; ++i) { c.lam[i] = lam[i]; c.val[i] = val[i]; }
    for (int i = 0; i < 5; ++i) c.mode[i] = mode[i];
    spv_curve_finish(&c);
    for (int i = 0; i < 6; ++i)
        CHECK(fabsf(spv_curve_eval(&c, lam[i]) - val[i]) < 1e-6f, "knot %d value %g", i, spv_curve_eval(&c, lam[i]));
    CHECK(spv_curve_eval(&c, 380.0f) == 0.1f && spv_curve_eval(&c, 780.0f) == 0.4f, "ends are held");
    CHECK(spv_curve_eval(&c, 499.0f) < 0.6f && spv_curve_eval(&c, 540.0f) == 0.2f, "held segment is a step");
    float worst_over = 0.0f;
    for (float nm = 400.0f; nm <= 700.0f; nm += 0.25f) {
        int s = 0;
        while (s + 2 < 6 && lam[s + 1] <= nm) ++s;
        float lo = fminf(val[s], val[s + 1]), hi = fmaxf(val[s], val[s + 1]), v = spv_curve_eval(&c, nm);
        if (c.mode[s] == SPV_HELD) { lo = hi = val[s]; }
        worst_over = fmaxf(worst_over, fmaxf(lo - v, v - hi));
    }
    CHECK(worst_over <= 1e-5f, "segment leaves its knot range by %g", worst_over);
    printf("curve properties: knots reproduced, no overshoot (worst %.1e)\n", worst_over);
}

typedef struct { const char *name; float t[400]; } Spec;

static void make_synthetic(Spec *s) {
    for (int i = 0; i < 400; ++i) {
        float nm = cell(i);
        s[0].t[i] = 0.15f + 0.7f * expf(-0.5f * (nm - 560.0f) * (nm - 560.0f) / (70.0f * 70.0f)); /* wide bump */
        s[1].t[i] = (nm >= 570.0f && nm < 590.0f) ? 0.05f : 0.92f;                     /* notch filter */
        s[2].t[i] = nm < 550.0f ? 0.05f : 0.90f;                                       /* cut-on edge */
        float l = 0.02f;                                                               /* line spectrum */
        const float c0[3] = {436.0f, 546.0f, 611.0f};
        for (int k = 0; k < 3; ++k) l += 0.9f * expf(-0.5f * (nm - c0[k]) * (nm - c0[k]) / (2.5f * 2.5f));
        s[3].t[i] = fminf(l, 1.0f);
    }
    s[0].name = "wide bump"; s[1].name = "notch 570-590"; s[2].name = "cut-on 550"; s[3].name = "3 lines";
}

static void t_synthetic(void) {
    Spec sp[4];
    make_synthetic(sp);
    SpvBudget b = spv_default_budget();
    if (getenv("SPV_ABS")) b.max_abs = (float)atof(getenv("SPV_ABS"));
    if (getenv("SPV_DE")) b.max_de = (float)atof(getenv("SPV_DE"));
    printf("budget: abs %.3f, dE00 %.2f\n", b.max_abs, b.max_de);
    printf("%-14s %-9s %6s %9s %7s\n", "spectrum", "form", "knots", "abs", "dE00");
    for (int k = 0; k < 4; ++k) {
        SpVar v;
        SpvReport r, rs, rc;
        spv_fit_auto(sp[k].t, 1, b, SPV_MAXK, 1, 1, &v, &r);
        SpVar tmp;
        spv_fit_auto(sp[k].t, 1, b, SPV_MAXK, 1, 0, &tmp, &rs);
        spv_fit_auto(sp[k].t, 1, b, SPV_MAXK, 0, 1, &tmp, &rc);
        printf("%-14s %-9s %6d %9.4f %7.3f   (cosine-8 abs %.3f dE %.2f; curve-only %d knots abs %.4f dE %.3f)\n",
               sp[k].name, r.kind == SPV_S8 ? "cosine-8" : "curve", r.nknots, r.max_abs, r.max_de,
               rs.max_abs, rs.max_de, rc.nknots, rc.max_abs, rc.max_de);
        report_cosine(sp[k].name, sp[k].t);
        CHECK(r.met, "%s: budget not met (abs %.4f dE %.3f, %d knots)", sp[k].name, r.max_abs, r.max_de, r.nknots);
        if (k == 0) CHECK(r.kind == SPV_S8, "wide bump should stay cosine-8");
        else {
            CHECK(r.kind == SPV_CURVE, "%s should use a curve (cosine-8 abs %.3f)", sp[k].name, rs.max_abs);
            CHECK(rs.max_abs > 0.03f, "%s: cosine-8 should ring (abs %.3f)", sp[k].name, rs.max_abs);
        }
        if (k == 1 || k == 2) CHECK(r.nknots <= 12, "%s: %d knots", sp[k].name, r.nknots);
    }
}

static void t_patches(const char *dir) {
    static const char *names[24] = {"1.DS", "2.LS", "3.BS", "4.FA", "5.BF", "6.BG", "7.OR", "8.PB",
        "9.MR", "10.PP", "11.YG", "12.OY", "13.BL", "14.GR", "15.RD", "16.YL", "17.MG", "18.CY",
        "19.WH", "20.N8", "21.N6", "22.N5", "23.N3", "24.BK"};
    SpvBudget b = spv_default_budget();
    if (getenv("SPV_ABS")) b.max_abs = (float)atof(getenv("SPV_ABS"));
    if (getenv("SPV_DE")) b.max_de = (float)atof(getenv("SPV_DE"));
    int n_s8 = 0, total_knots = 0, n_curve = 0;
    double worst_de = 0.0;
    printf("24 measured patches, budget abs %.3f dE %.2f:\n", b.max_abs, b.max_de);
    for (int p = 0; p < 24; ++p) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.exr", dir, names[p]);
        exr_spectral_image img;
        memset(&img, 0, sizeof img);
        if (exr_spectral_load_from_file(path, NULL, &img) != EXR_SUCCESS || !img.stokes[0]) {
            printf("cannot load %s\n", path);
            ++fails;
            return;
        }
        float t[400];
        spv_resample(img.wavelengths, img.stokes[0], img.num_wavelengths, t);
        exr_spectral_image_free(&img);
        SpVar v, tmp;
        SpvReport r, rs;
        spv_fit_auto(t, 1, b, SPV_MAXK, 1, 1, &v, &r);
        spv_fit_auto(t, 1, b, SPV_MAXK, 1, 0, &tmp, &rs);
        printf("  %-5s %-9s %2d knots  abs %.4f dE %.3f  (cosine-8: abs %.4f dE %.3f)%s\n", names[p],
               r.kind == SPV_S8 ? "cosine-8" : "curve", r.nknots, r.max_abs, r.max_de, rs.max_abs, rs.max_de,
               r.met ? "" : "  BUDGET NOT MET");
        CHECK(r.met || r.max_de <= rs.max_de + 1e-4f, "%s: unmet budget and worse than cosine-8", names[p]);
        if (r.kind == SPV_S8) ++n_s8; else { ++n_curve; total_knots += r.nknots; }
        if (r.max_de > worst_de) worst_de = r.max_de;
    }
    printf("  %d keep cosine-8, %d use curves (mean %.1f knots); worst dE00 %.3f\n", n_s8, n_curve,
           n_curve ? (double)total_knots / n_curve : 0.0, worst_de);
}

static void t_parse_options(void) {
    /* a notch sampled finely: auto picks a curve, enc=cosine8 forces the series, a huge tolerance accepts it */
    char text[16000];
    int o = snprintf(text, sizeof text, "fit");
    float t[400];
    for (int i = 0; i < 400; ++i) t[i] = (cell(i) >= 570.0f && cell(i) < 590.0f) ? 0.05f : 0.92f;
    for (int i = 0; i < 400; ++i) o += snprintf(text + o, sizeof text - (size_t)o, " %g:%g", cell(i), t[i]);
    SpVar v;
    SpvReport r;
    char err[100];
    CHECK(!spv_parse(text, 1, spv_default_budget(), &v, &r, err, sizeof err), "%s", err);
    CHECK(v.kind == SPV_CURVE, "auto should pick a curve for a notch");
    char forced[16400];
    snprintf(forced, sizeof forced, "fit enc=cosine8 %s", text + 4);
    CHECK(!spv_parse(forced, 1, spv_default_budget(), &v, &r, err, sizeof err), "%s", err);
    CHECK(v.kind == SPV_S8, "enc=cosine8 must force the series");
    snprintf(forced, sizeof forced, "fit tol=50 abs=1 %s", text + 4);
    CHECK(!spv_parse(forced, 1, spv_default_budget(), &v, &r, err, sizeof err), "%s", err);
    CHECK(v.kind == SPV_S8, "a loose budget keeps cosine-8");
    snprintf(forced, sizeof forced, "fit enc=knots %s", text + 4);
    CHECK(!spv_parse(forced, 1, spv_default_budget(), &v, &r, err, sizeof err) && v.kind == SPV_CURVE, "enc=knots");
    printf("fit options: auto -> curve, enc=cosine8, tol=50 abs=1, enc=knots behave\n");
}

int main(int argc, char **argv) {
    t_curve_properties();
    t_parse_options();
    t_synthetic();
    if (argc > 1) t_patches(argv[1]);
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
