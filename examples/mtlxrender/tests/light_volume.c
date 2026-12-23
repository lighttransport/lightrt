/* The volume kernel (light_volume.h) against closed forms on small hand-made
 * brick trees: absorption, scattering, emission, two lanes that differ
 * strongly, overlapping volumes, soot, the phase function and the white
 * furnace. Needs no tinyvdb library, only its device header. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "light_volume.h"

static int fails;
static void near_(const char *what, double got, double want, double se, double floor_) {
    const double tol = 4.5 * se + floor_;
    const int ok = fabs(got - want) <= tol;
    if (!ok) fails++;
    printf("%-46s %.5f want %.5f +- %.5f %s\n", what, got, want, tol, ok ? "ok" : "FAIL");
}

/* a brick tree of one node; f gives the value of each voxel, 0 outside 1..n-1 */
typedef float (*Fill)(int x, int y, int z, int n);
static float flat(int x, int y, int z, int n) { (void)x; (void)y; (void)z; (void)n; return 1.0f; }
static float ramp(int x, int y, int z, int n) { (void)y; (void)z; return (float)x / (float)n; }
static float spots(int x, int y, int z, int n) { (void)n; return ((x * 7 + y * 13 + z * 29) % 11) == 0 ? 1.0f : 0.05f; }
static float core(int x, int y, int z, int n) { return x >= 8 && x <= 16 && y >= 8 && y <= 16 && z >= 8 && z <= 16 ? 1.0f : 0.3f * spots(x, y, z, n); }
static LvField field(int n, Fill f) {
    LvField r;
    memset(&r, 0, sizeof r);
    unsigned *top = malloc(4), *child = malloc(4096 * 4);
    float *tm = malloc(4), *cm = calloc(4096, 4), *data = malloc(4096 / 8 * 729 * 4);
    memset(child, 0xff, 4096 * 4);
    *top = 0; *tm = 0;
    unsigned nb = 0;
    for (int k = 0; k < 4096; k++) {
        const int b[3] = {8 * (k & 15), 8 * ((k >> 4) & 15), 8 * (k >> 8)};
        if (b[0] > n || b[1] > n || b[2] > n) continue;
        float *v = data + 729 * nb, m = 0;
        int same = 1;
        for (int i = 0; i < 729; i++) {
            const int x = b[0] + i % 9, y = b[1] + i / 9 % 9, z = b[2] + i / 81;
            v[i] = x > n || y > n || z > n ? 0.0f : f(x, y, z, n);
            m = fmaxf(m, v[i]);
            same &= v[i] == v[0];
        }
        if (same) { cm[k] = m; *tm = fmaxf(*tm, m); continue; } /* a constant has no brick */
        child[k] = nb++;
        cm[k] = m * (1.0f + 2e-6f);
        *tm = fmaxf(*tm, cm[k]);
    }
    r.g.dim[0] = r.g.dim[1] = r.g.dim[2] = 1;
    for (int a = 0; a < 3; a++) r.g.box_hi[a] = (float)n; /* the box ends at the last voxel: no ramp to 0 */
    r.g.bits = 32; r.g.top = top; r.g.top_max = tm; r.g.child = child; r.g.child_max = cm; r.g.data = data;
    for (int a = 0; a < 3; a++) r.w2i[5 * a] = (float)n; /* the unit cube of the world */
    return r;
}

typedef struct { double s, q; long n; } Mean;
static void put(Mean *m, double x) { m->s += x; m->q += x * x; m->n++; }
static double mean(const Mean *m) { return m->s / m->n; }
static double se(const Mean *m) { const double a = mean(m); return sqrt(fmax(m->q / m->n - a * a, 0) / m->n); }

int main(void) {
    const long N = 400000;
    LvRng r;
    lv_seed(&r, 1, 2);
    const float o[3] = {-0.5f, 0.43f, 0.61f}, d[3] = {1, 0, 0}, nm[3] = {450, 550, 650};
    LvScene s;
    memset(&s, 0, sizeof s);
    s.n = 1;
    s.v[0].soot_max = 1;
    Fill fills[3] = {flat, ramp, spots};
    const char *names[3] = {"flat", "ramp", "spots"};
    for (int f = 0; f < 3; f++) {
        s.v[0].rho = field(20, fills[f]);
        LvLanes L = {{0.3f, 2.0f, 6.0f}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
        float M[3];
        lv_march_transmittance(&s, &L, o, d, 1e30f, 1e-4f, M);
        if (f == 0) for (int j = 0; j < 3; j++) near_("marched exp(-s)", M[j], exp(-L.st[j]), 0, 2e-5);
        if (f == 1) for (int j = 0; j < 3; j++) near_("marched exp(-s/2)", M[j], exp(-L.st[j] / 2), 0, 2e-5);
        Mean a[3] = {{0}}, b[3] = {{0}}, c[3] = {{0}}, e[3] = {{0}};
        for (long i = 0; i < N; i++) {
            float T[3], add[3] = {0, 0, 0}, t; int v;
            lv_transmittance(&s, &L, o, d, 1e30f, T, &r);
            for (int j = 0; j < 3; j++) put(&a[j], T[j]);
            T[0] = T[1] = T[2] = 1;
            if (lv_track(&s, &L, nm, o, d, 1e30f, 0.0f, T, add, &r, &t, &v) == LV_END) T[0] = T[1] = T[2] = 0;
            for (int j = 0; j < 3; j++) put(&b[j], T[j]);
        }
        /* scattering and emission: light scattered at x and let out along the ray both sum to
         * (scattering / extinction) (1 - transmittance) when emission is s_a */
        LvLanes K = {{0.5f, 2.0f, 6.0f}, {0.2f, 1.9f, 0.6f}, {0.3f, 0.1f, 5.4f}, {0, 0, 0}};
        for (int j = 0; j < 3; j++) M[j] = 1;
        lv_march_transmittance(&s, &K, o, d, 1e30f, 1e-4f, M);
        for (long i = 0; i < N; i++) {
            float T[3] = {1, 1, 1}, add[3] = {0, 0, 0}, t; int v;
            const int k = lv_track(&s, &K, nm, o, d, 1e30f, 0.0f, T, add, &r, &t, &v);
            for (int j = 0; j < 3; j++) { put(&c[j], k == LV_SCATTER ? T[j] : 0); put(&e[j], add[j]); }
        }
        for (int j = 0; j < 3; j++) {
            char w[64];
            float A[3];
            lv_march_transmittance(&s, &L, o, d, 1e30f, 1e-4f, A);
            snprintf(w, 64, "%s lane %d ratio tracking", names[f], j); near_(w, mean(&a[j]), A[j], se(&a[j]), 2e-4);
            snprintf(w, 64, "%s lane %d tracked absorption", names[f], j); near_(w, mean(&b[j]), A[j], se(&b[j]), 2e-4);
            snprintf(w, 64, "%s lane %d scattered", names[f], j); near_(w, mean(&c[j]), K.ss[j] / K.st[j] * (1 - M[j]), se(&c[j]), 2e-4);
            snprintf(w, 64, "%s lane %d emitted", names[f], j); near_(w, mean(&e[j]), K.em[j] / K.st[j] * (1 - M[j]), se(&e[j]), 2e-4);
        }
    }
    /* dense, with bounds well above the values: weights fall through roulette */
    s.v[0].rho = field(20, ramp);
    LvLanes G = {{8, 8, 8}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
    Mean ga = {0}, gb = {0};
    for (long i = 0; i < 4 * N; i++) {
        float T[3], add[3] = {0, 0, 0}, t; int v;
        lv_transmittance(&s, &G, o, d, 1e30f, T, &r);
        put(&ga, T[1]);
        T[0] = T[1] = T[2] = 1;
        put(&gb, lv_track(&s, &G, nm, o, d, 1e30f, 0.0f, T, add, &r, &t, &v) == LV_PASS ? T[1] : 0);
    }
    near_("dense: ratio tracking", mean(&ga), exp(-4), se(&ga), 2e-5);
    near_("dense: tracked absorption", mean(&gb), exp(-4), se(&gb), 2e-5);
    /* two volumes and soot in the same place */
    s.n = 2;
    s.v[1] = s.v[0];
    s.v[0].rho = field(20, flat);
    s.v[1].rho = field(20, ramp);
    s.v[1].soot = s.v[0].rho;
    s.v[1].temp_is_soot = 1;
    s.v[1].t_scale = 1800;
    s.v[1].bb = 1;
    s.bb_norm = 1.0f / lv_planck(560, 1800);
    LvLanes L2[2] = {{{1, 1.5f, 2}, {0.5f, 1.5f, 0.2f}, {0, 0, 0}, {0, 0, 0}}, {{2, 1, 0.5f}, {1, 0.5f, 0.5f}, {0, 0, 0}, {0.8f, 0.4f, 0.2f}}};
    Mean T2[3] = {{0}}, S2[2][3] = {{{0}}}, E2[3] = {{0}};
    for (long i = 0; i < N; i++) {
        float T[3] = {1, 1, 1}, add[3] = {0, 0, 0}, t; int v = 0;
        const int k = lv_track(&s, L2, nm, o, d, 1e30f, 0.0f, T, add, &r, &t, &v);
        for (int j = 0; j < 3; j++) {
            put(&T2[j], k == LV_PASS ? T[j] : 0); put(&E2[j], add[j]);
            put(&S2[0][j], k == LV_SCATTER && v == 0 ? T[j] : 0); put(&S2[1][j], k == LV_SCATTER && v == 1 ? T[j] : 0);
        }
    }
    for (int j = 0; j < 3; j++) {
        double tr = 1, s0 = 0, s1 = 0, em = 0;
        float B[3];
        lv_blackbody(&s, nm, 1800, B);
        const int n = 20000;
        for (int i = 0; i < n; i++) {
            const double x = (i + 0.5) / n, st = L2[0].st[j] + x * L2[1].st[j] + L2[1].ks[j], q = tr * exp(-0.5 * st / n) / n;
            s0 += q * L2[0].ss[j]; s1 += q * x * L2[1].ss[j]; em += q * L2[1].ks[j] * B[j];
            tr *= exp(-st / n);
        }
        near_("two volumes and soot: through", mean(&T2[j]), tr, se(&T2[j]), 2e-4);
        near_("  scattered in the first", mean(&S2[0][j]), s0, se(&S2[0][j]), 2e-4);
        near_("  scattered in the second", mean(&S2[1][j]), s1, se(&S2[1][j]), 2e-4);
        near_("  soot emission", mean(&E2[j]), em, se(&E2[j]), 2e-4 * (1 + em));
    }
    /* flame samples and what rays collect, by their weights, are together the light that arrives at a
     * point, for a direction density that has little to do with the flames, inside and outside them */
    {
        static float dens[2][4096 + 4096 / 8 * 64];
        static LvFlame cells[2 * 4096 / 8 * 64];
        uint32_t n = 0;
        s.n = 1;
        s.v[0].rho = field(20, ramp);
        s.v[0].soot = field(20, core); /* one child is a constant */
        for (int q = 0; q < 2; q++) { /* a deliberately poor table: probability ~ 1 + index mod 5 */
            LvField *f = q ? &s.v[0].soot : &s.v[0].rho;
            for (int j = 0; j < 12; j++) f->i2w[j] = j % 5 ? 0.0f : 0.05f;
            f->dens = dens[q];
            f->cells = 4;
            for (int z = 0; z < 20; z += 2) for (int y = 0; y < 20; y += 2) for (int x = 0; x < 20; x += 2) {
                const LvFlame c = {1.0f + (float)(n % 5), {x, y, z}, (uint32_t)q};
                cells[n++] = c;
            }
        }
        double tot = 0, sum = 0;
        for (uint32_t i = 0; i < n; i++) tot += cells[i].cdf;
        for (uint32_t i = 0; i < n; i++) {
            LvField *f = cells[i].src ? &s.v[0].soot : &s.v[0].rho;
            const int j[3] = {(cells[i].lo[0] & 7) / 2, (cells[i].lo[1] & 7) / 2, (cells[i].lo[2] & 7) / 2};
            float *d = dens[cells[i].src];
            const uint32_t k = lv_group(f, cells[i].lo);
            if (!(d[k] > 0.0f)) d[k] = (float)(64u + k % 16u + k / 16u % 16u * 3u + k / 256u * 9u); /* 27 children after 64 groups of numbers */
            d[(((uint32_t)d[k] * 4u + (uint32_t)j[2]) * 4u + (uint32_t)j[1]) * 4u + (uint32_t)j[0]] = (float)(cells[i].cdf / tot / (0.1 * 0.1 * 0.1));
            sum += cells[i].cdf;
            cells[i].cdf = i + 1 < n ? (float)(sum / tot) : 1.0f;
        }
        s.flame = cells;
        s.nflame = n;
        const LvLanes E = {{1, 2, 4}, {0, 0, 0}, {3, 1, 0.5f}, {0.8f, 2, 3}};
        const float at[3][3] = {{-0.4f, 0.3f, 0.5f}, {0.52f, 0.43f, 0.61f}, {1.05f, 0.5f, 0.02f}};
        for (int q = 0; q < 3; q++) for (int share = 0; share < 2; share++) {
            const float P = share ? 0.7f : 0.0f; /* 0: rays alone, the reference */
            static double ref[3], rse[3];
            Mean m[3] = {{0}}, lamp = {0};
            for (long i = 0; i < 4 * N; i++) {
                float w[3], add[3] = {0, 0, 0}, T[3] = {1, 1, 1}, got[3] = {0, 0, 0}, t; int v;
                const float g0 = 0.5f, axis[3] = {0.6f, 0, 0.8f}, u0 = lv_rnd(&r), u1 = lv_rnd(&r);
                LvVolume ph; ph.g0 = ph.g1 = g0; ph.gw = 0;
                const float pdf = lv_phase_sample(&ph, axis, 0.5f, u0, u1, w);
                lv_track(&s, &E, nm, at[q], w, 1e30f, P / pdf, T, add, &r, &t, &v);
                for (int j = 0; j < 3; j++) got[j] = add[j] / pdf;
                if (share && lv_rnd(&r) < P) {
                    const float u[4] = {lv_rnd(&r), lv_rnd(&r), lv_rnd(&r), lv_rnd(&r)};
                    float wi[3], dist, e[3], pl;
                    if (lv_flame_sample(&s, &E, nm, at[q], u, wi, &dist, e, &pl)) {
                        const float pb = lv_phase(&ph, wi[0] * axis[0] + wi[2] * axis[2]);
                        pl *= P;
                        lv_transmittance(&s, &E, at[q], wi, dist, T, &r);
                        for (int j = 0; j < 3; j++) got[j] += e[j] * T[j] * pl / (pl * pl + pb * pb);
                        put(&lamp, e[0] * T[0] * pl / (pl * pl + pb * pb));
                    } else put(&lamp, 0);
                }
                for (int j = 0; j < 3; j++) put(&m[j], got[j]);
            }
            for (int j = 0; j < 3; j++) {
                char w[64];
                if (!share) { ref[j] = mean(&m[j]); rse[j] = se(&m[j]); continue; }
                snprintf(w, 64, "light of flames at point %d, lane %d", q, j);
                near_(w, mean(&m[j]) / ref[j], 1, sqrt(se(&m[j]) * se(&m[j]) + rse[j] * rse[j]) / ref[j], 1e-4);
            }
            if (share) printf("  %.0f %% of it by flame samples\n", 100 * mean(&lamp) * P / ref[0]);
        }
        s.nflame = 0;
    }
    /* phase function: unit mass, sampling density, mean cosine */
    s.v[0].g0 = 0.8f; s.v[0].g1 = -0.4f; s.v[0].gw = 0.3f;
    double mass = 0;
    for (int i = 0; i < 200000; i++) mass += lv_phase(&s.v[0], -1 + (i + 0.5f) / 100000) * 2 * 3.14159265358979 / 100000;
    near_("phase function mass", mass, 1, 0, 1e-4);
    Mean g = {0}, inv = {0};
    for (long i = 0; i < N; i++) {
        const float w0[3] = {0.48f, -0.6f, 0.64f};
        float w[3];
        const float p = lv_phase_sample(&s.v[0], w0, lv_rnd(&r), lv_rnd(&r), lv_rnd(&r), w);
        put(&g, w[0] * w0[0] + w[1] * w0[1] + w[2] * w0[2]);
        put(&inv, 1 / (4 * 3.14159265358979 * p));
    }
    near_("mean cosine", mean(&g), 0.7 * 0.8 - 0.3 * 0.4, se(&g), 1e-4);
    near_("1 / density", mean(&inv), 1, se(&inv), 1e-3);
    /* white furnace: albedo 1 under a sky of 1 returns 1 in every lane */
    s.n = 1;
    s.v[0].rho = field(20, spots);
    LvLanes W = {{4, 12, 30}, {4, 12, 30}, {0, 0, 0}, {0, 0, 0}};
    Mean F[3] = {{0}};
    for (long i = 0; i < N / 4; i++) {
        float p[3] = {o[0], o[1], o[2]}, dir[3] = {1, 0, 0}, T[3] = {1, 1, 1}, add[3] = {0, 0, 0}, t; int v;
        for (int k = 0; k < 100000; k++) {
            const int e = lv_track(&s, &W, nm, p, dir, 1e30f, 0.0f, T, add, &r, &t, &v);
            if (e == LV_END) T[0] = T[1] = T[2] = 0;
            if (e != LV_SCATTER) break;
            float w[3];
            for (int a = 0; a < 3; a++) p[a] += t * dir[a];
            lv_phase_sample(&s.v[0], dir, lv_rnd(&r), lv_rnd(&r), lv_rnd(&r), w);
            for (int a = 0; a < 3; a++) dir[a] = w[a];
        }
        for (int j = 0; j < 3; j++) put(&F[j], T[j]);
    }
    for (int j = 0; j < 3; j++) near_("white furnace", mean(&F[j]), 1, se(&F[j]), 1e-3);
    printf(fails ? "light_volume: %d FAILED\n" : "light_volume: all passed\n", fails);
    return fails != 0;
}
