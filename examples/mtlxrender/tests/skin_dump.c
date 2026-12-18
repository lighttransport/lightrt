/* Prints random skin parameter sets with tau, v and the albedo as computed by skin.h (hex floats),
 * for lightusd-assets/skin/scripts/check_lean_skin.py. usage: skin_dump [n] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include "skin.h"
static unsigned long long st;
static float rnd(void) { st = st * 6364136223846793005ULL + 1442695040888963407ULL; return (float)(st >> 40) * 0x1p-24f; }
int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 1000; st = argc > 2 ? strtoull(argv[2], 0, 10) : 1;
    for (int i = 0; i < n; ++i) {
        LbsSkin s; lbs_skin_defaults(&s);
        s.weight = 1; s.melanin = 0.002f + 0.398f * rnd(); s.eumelanin = rnd(); s.epidermis = 10.0f + 140.0f * rnd();
        s.blood = 0.002f + 0.078f * rnd(); s.oxygen = 0.5f + 0.5f * rnd();
        float nm = 380.0f + 400.0f * rnd(), tau, v;
        lbs_skin_tv(&s, nm, &tau, &v);
        printf("%a %a %a %a %a %a %a %a %a\n", s.melanin, s.eumelanin, s.epidermis, s.blood, s.oxygen, nm, tau, v,
               lbs_skin_albedo(&s, nm));
    }
    return 0;
}
