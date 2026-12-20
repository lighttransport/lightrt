/* Prints inputs and outputs (hex floats) of the compiled skin profile anchoring (lbs_skin_basis),
 * the whole lbs_skin_profile, lbs_strip_pass, lbs_coat_skin_through and lbs_skin_f0 at random floats, for
 * lightusd-assets/skin/scripts/check_lean_compiled.py, which replays them through the Lean
 * binary32 evaluators of LightBsdfSkinCompiled. usage: skin_compiled_dump [n] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "skin.h"
#include "lightbsdf_spectral.h"
static unsigned long long st;
static float rnd(void) { st = st * 6364136223846793005ULL + 1442695040888963407ULL; return (float)(st >> 40) * 0x1p-24f; }
int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 256; st = argc > 2 ? strtoull(argv[2], 0, 10) : 1;
    for (int i = 0; i < n; ++i) {   /* anchoring at the clamped coefficient range; cosine edges 0 and 1 */
        float b = 0.01f + 3.49f * rnd(), c = 0.01f + 3.49f * rnd(), g = 0.01f + 3.49f * rnd();
        float mi = i % 8 == 0 ? 0.0f : rnd(), mo = i % 8 == 1 ? 1.0f : rnd();
        float nrm = 5.0f/6.0f + b/10.0f + c*(17.0f/330.0f) + g/66.0f;   /* as lbs_skin_profile */
        float an = lbs_skin_basis(b, c, g, mi) * lbs_skin_basis(b, c, g, mo) * (nrm * LBS_SKIN_NORMAL_GAIN);
        printf("A %a %a %a %a %a %a\n", b, c, g, mi, mo, an);
    }
    static const float edge[] = {1.0f/16384.0f, 1.0f/64.0f, 1.0f/32.0f, 11.0f/128.0f, 0.0f};
    for (int i = 0; i < n; ++i) {   /* strip: all branches, the extension box and its edges */
        float a = i % 4 == 3 ? 1.0f/64.0f + 4.0f/64.0f * rnd() : 1.0f/64.0f + 63.0f/64.0f * rnd();
        float f0 = rnd(), pass = rnd();
        float mu = i % 4 == 0 ? rnd() : i % 4 == 1 ? 11.0f/128.0f * rnd() : i % 4 == 2 ? rnd() / 32.0f : rnd() / 64.0f;
        if (i % 16 == 5) mu = edge[(i / 16) % 5];
        if (i % 32 == 7) a = 5.0f/64.0f;
        printf("S %a %a %a %a %a\n", a, f0, mu, pass, lbs_strip_pass(a, f0, mu, pass));
    }
    for (int i = 0; i < n; ++i) {   /* coat: early and strip branches */
        LbState s; memset(&s, 0, sizeof s);
        s.p.coat_weight = i % 8 == 0 ? 1.0f : rnd(); s.p.coat_color[0] = rnd();
        s.ac = i % 4 == 0 ? 1.0f/64.0f + 4.0f/64.0f * rnd() : 1.0f/64.0f + 63.0f/64.0f * rnd();
        s.f0c = lb_f0(1.05f + 1.95f * rnd());
        float mu = i % 3 == 0 ? rnd() : 11.0f/128.0f * rnd();
        if (i % 16 == 5) mu = edge[(i / 16) % 5];
        float u = lb_albedo_upper(s.ac, s.f0c, mu);
        printf("C %a %a %a %a %a %a %a\n", lb_clamp01(s.p.coat_weight), lb_clamp01(s.p.coat_color[0]), u, s.ac,
               s.f0c, mu, lbs_coat_skin_through(&s, mu, 0));
    }
    for (int i = 0; i < n; ++i) {   /* interface F0 with and without a coat */
        LbParams p; memset(&p, 0, sizeof p);
        p.specular_weight = rnd(); p.specular_ior = 1.0f + 2.2f * rnd();
        p.coat_weight = i % 4 == 0 ? 0.0f : rnd(); p.coat_ior = 1.0f + 2.2f * rnd();
        printf("F %a %a %a %a %a\n", lb_ior(p.specular_ior), lb_ior(p.coat_ior), lb_clamp01(p.specular_weight),
               lb_clamp01(p.coat_weight), lbs_skin_f0(&p));
    }
    static const float rk[] = {0.0f, 0.2f, 0.4f, 1.0f};
    for (int i = 0; i < n; ++i) {   /* whole profile: regression, knot intervals and their edges */
        float tau = i % 4 == 0 ? 1000.0f * rnd() : 4.0f * rnd(), v = rnd();
        float rho = i % 8 == 0 ? 1e-6f + rnd() * 1e-3f : 1e-3f + rnd();
        float r = i % 5 == 4 ? rk[(i / 5) % 4] : rnd();
        float mi = i % 8 == 0 ? 0.0f : rnd(), mo = i % 8 == 1 ? 1.0f : rnd();
        printf("P %a %a %a %a %a %a %a\n", tau, v, rho, r, mi, mo, lbs_skin_profile(tau, v, rho, r, mi, mo));
    }
    return 0;
}
