/*
 * skin_mtl - writes the .mtl lines of a skin medium (doc/spectral-mtl.md in
 * tinyobjloader, "Subsurface medium") from the biophysical skin model of
 * ../mtlxrender/skin.h (lightusd-assets/skin, calibrated on the NIST skin
 * reflectance set):
 *
 *   sss_sigma_a_spectral                 dermal absorption mu_a, m^-1
 *   sss_sigma_s_spectral                 dermal reduced scattering mu_s', m^-1 (g = 0)
 *   sss_boundary_transmittance_spectral  epidermis, one crossing: Te(tau),
 *                                        Te = 1 / (1 + tau + tau^2/2 + tau^3/6)
 *   sss_boundary_reflectance_spectral    epidermal backscatter, the closed
 *                                        form's B (1 - Te^2) (1 - v)^2 term
 *   Kd_spectral                          the model's closed-form albedo (fallback)
 *
 * The model's v = sqrt(mu_a / (mu_a + mu_s')) and ext = mu_a + mu_s' give
 * mu_a = ext v^2 and mu_s' = ext (1 - v^2).
 *
 * usage: skin_mtl [--melanin f] [--eumelanin f] [--epidermis um] [--blood f]
 *                 [--oxygen f] [--unit-m m]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "skin.h"

int main(int argc, char **argv) {
    LbsSkin s;
    lbs_skin_defaults(&s);
    s.weight = 1.0f;
    double unit = 1.0;
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *a = argv[i];
        float v = (float)atof(argv[i + 1]);
        if (!strcmp(a, "--melanin")) s.melanin = v;
        else if (!strcmp(a, "--eumelanin")) s.eumelanin = v;
        else if (!strcmp(a, "--epidermis")) s.epidermis = v;
        else if (!strcmp(a, "--blood")) s.blood = v;
        else if (!strcmp(a, "--oxygen")) s.oxygen = v;
        else if (!strcmp(a, "--unit-m")) unit = atof(argv[i + 1]);
        else { fprintf(stderr, "skin_mtl: unknown option %s\n", a); return 2; }
    }
    double sa[81], ss[81], te[81], re[81], kd[81];
    for (int k = 0; k < 81; k++) {
        float nm = 380.0f + 5.0f * (float)k, tau, v, ext;
        lbs_skin_tve(&s, nm, &tau, &v, &ext);
        double mua = (double)ext * v * v, musp = (double)ext - mua; /* cm^-1 */
        sa[k] = 100.0 * mua;
        ss[k] = 100.0 * musp;
        te[k] = 1.0 / (1.0 + tau + 0.5 * tau * tau + tau * tau * tau / 6.0);
        re[k] = LBS_SKIN_COEF[4] * (1.0 - te[k] * te[k]) * (1.0 - v) * (1.0 - v);
        kd[k] = lbs_skin_albedo(&s, nm);
    }
    printf("# skin: melanin %g, eumelanin %g, epidermis %g um, blood %g, oxygen %g\n",
           s.melanin, s.eumelanin, s.epidermis, s.blood, s.oxygen);
    const char *key[5] = {"sss_sigma_a_spectral", "sss_sigma_s_spectral",
                          "sss_boundary_transmittance_spectral",
                          "sss_boundary_reflectance_spectral", "Kd_spectral"};
    const double *val[5] = {sa, ss, te, re, kd};
    for (int q = 0; q < 5; q++) {
        printf("%s 380 5", key[q]);
        for (int k = 0; k < 81; k++) printf(" %.6g", val[q][k]);
        printf("\n");
    }
    printf("Kd %.4f %.4f %.4f\n", kd[(610 - 380) / 5], kd[(550 - 380) / 5], kd[(465 - 380) / 5]);
    printf("Ni 1.4\nsss_g 0\nsss_unit_m %.9g\n", unit);
    return 0;
}
