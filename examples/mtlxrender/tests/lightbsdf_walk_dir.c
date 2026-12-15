/*
 * Direction test of the LightBSDF random walk (manual, not a ctest).
 *
 *   gcc -O3 -march=native -ffp-contract=off -fopenmp -I.. lightbsdf_walk_dir.c -lm
 *       walk against the separately written Smith tracer, and reciprocity
 *   ... -DWALK_BROKEN      control: both checks must fail
 *   ... -DWALK_BECKMANN    walk against rays on a Gaussian height field (report)
 *   nvcc -O3 --fmad=false -Xcompiler -ffp-contract=off,-fopenmp -I.. \
 *        lightbsdf_walk_dir.cu -lgomp
 *       CUDA: per-sample agreement with the CPU, then the same checks on the GPU
 *
 * Optional argument: samples per histogram (default 4000000).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lightbsdf_walk_ref.h"

enum { WALK, REF, FIELD, RECIP };
#define RPHI 4
#define RBINS (2 * WR_CT * RPHI + 1)
#define HBINS WR_BINS /* >= RBINS */

/* Exit bin of sample i when the incident cosine is spread over bin ci with
 * density proportional to the cosine; relative azimuth folded to [0, pi]. */
LB_FN int recip_sample(const WrCase *c, int ci, uint64_t i) {
    uint64_t s = wr_mix(wr_mix(c->seed + 0x7ec1ULL + (uint64_t)ci * 1000003u) + i);
    double c0 = (double)ci / WR_CT, c1 = (double)(ci + 1) / WR_CT;
    double ct = sqrt(c0 * c0 + wr_rnd(&s) * (c1 * c1 - c0 * c0));
    if (ct < 1e-4) ct = 1e-4;
    float d[3];
    if (!wr_walk_dir(c, (float)ct, (float)sqrt(1.0 - ct * ct), s, d)) return RBINS - 1;
    int b = wr_bin(d[0], d[1], d[2]);
    int p = b % WR_PHI;
    if (p >= WR_PHI / 2) p = WR_PHI - 1 - p;
    return b / WR_PHI * RPHI + p / (WR_PHI / 2 / RPHI);
}

LB_FN int sample_bin(int kind, const WrCase *c, const WrField *f, int ci, uint64_t i) {
    if (kind == WALK) return wr_walk_sample(c, i);
    if (kind == REF) return wr_ref_sample(c, i);
    if (kind == RECIP) return recip_sample(c, ci, i);
    return wr_field_sample(c, f, i);
}

static void cpu_hist(int kind, WrCase c, const WrField *f, int ci, long n, double *h) {
    memset(h, 0, HBINS * sizeof *h);
#pragma omp parallel
    {
        double local[HBINS] = {0};
#pragma omp for schedule(dynamic, 4096)
        for (long i = 0; i < n; ++i) local[sample_bin(kind, &c, f, ci, (uint64_t)i)] += 1.0;
#pragma omp critical
        for (int b = 0; b < HBINS; ++b) h[b] += local[b];
    }
}

#ifdef __CUDACC__
#define BATCH (1 << 18)
__global__ void hist_kernel(int kind, WrCase c, int ci, unsigned long long first, int n,
                            unsigned *hist, int *bins) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    int b = sample_bin(kind, &c, 0, ci, first + i);
    if (hist) atomicAdd(&hist[b], 1u);
    if (bins) bins[i] = b;
}
static void cuda_check(cudaError_t e) {
    if (e != cudaSuccess) { fprintf(stderr, "CUDA: %s\n", cudaGetErrorString(e)); exit(2); }
}
static void launch(int kind, WrCase c, int ci, unsigned long long first, int n, unsigned *hist,
                   int *bins) {
    hist_kernel<<<(n + 127) / 128, 128>>>(kind, c, ci, first, n, hist, bins);
    cuda_check(cudaGetLastError());
    cuda_check(cudaDeviceSynchronize());
}
static void hist(int kind, WrCase c, const WrField *f, int ci, long n, double *h) {
    (void)f;
    static unsigned *d;
    if (!d) cuda_check(cudaMalloc(&d, HBINS * sizeof *d));
    cuda_check(cudaMemset(d, 0, HBINS * sizeof *d));
    for (long first = 0; first < n; first += BATCH)
        launch(kind, c, ci, first, n - first < BATCH ? (int)(n - first) : BATCH, d, 0);
    unsigned host[HBINS];
    cuda_check(cudaMemcpy(host, d, sizeof host, cudaMemcpyDeviceToHost));
    for (int b = 0; b < HBINS; ++b) h[b] = host[b];
}
#else
#define hist cpu_hist
#endif

/* Poisson counts a and b with wa E[a] = wb E[b] = m under the null: estimate m
 * from both, and take the variance from it, so that an empty bin with a small
 * expectation is not evidence. Bins expecting under 10 counts are skipped. */
typedef struct { double chi2, worst; int dof; } Stat;
static double score(double a, double wa, double b, double wb) {
    double m = (a + b) / (1.0 / wa + 1.0 / wb);
    if (m / wa < 10.0 || m / wb < 10.0) return 0.0 / 0.0;
    return (wa * a - wb * b) / sqrt(m * (wa + wb));
}
static void add(Stat *s, double a, double wa, double b, double wb) {
    double z = score(a, wa, b, wb);
    if (z != z) return;
    s->chi2 += z * z;
    if (fabs(z) > s->worst) s->worst = fabs(z);
    ++s->dof;
}
static int verdict(const Stat *s) {
    return s->chi2 <= s->dof * (1.0 + 5.0 * sqrt(2.0 / s->dof)) && s->worst <= 5.5;
}

static const float ALPHA_R[3] = {0.2f, 0.5f, 1.0f}; /* roughness */
static const float IOR[2] = {1.5f, 2.4f};
static const double DEG[3] = {0.0, 60.0, 80.0};

static WrCase make(int r, int e, int inside, int a) {
    WrCase c;
    c.alpha = lb_alpha(ALPHA_R[r]);
    c.ior = IOR[e];
    c.inside = inside;
    c.ct = (float)cos(DEG[a] * 3.14159265358979323846 / 180.0);
    c.st = (float)sin(DEG[a] * 3.14159265358979323846 / 180.0);
    c.seed = (uint32_t)(1 + r * 1000 + e * 100 + inside * 10 + a);
    return c;
}

static double reflected(const double *h) {
    double s = 0.0;
    for (int b = 0; b < WR_CT * WR_PHI; ++b) s += h[b];
    return s;
}

#ifndef WALK_BECKMANN
static int check_reference(long n) {
    int fails = 0;
    double worst = 0.0, ratio = 0.0;
    printf("rough ior side  deg | refl walk  refl ref | lost walk  lost ref |  chi2/dof  max|z|\n");
    for (int r = 0; r < 3; ++r) for (int e = 0; e < 2; ++e)
    for (int in = 0; in < 2; ++in) for (int a = 0; a < 3; ++a) {
        double h1[HBINS], h2[HBINS];
        WrCase c = make(r, e, in, a);
        hist(WALK, c, 0, 0, n, h1);
        hist(REF, c, 0, 0, n, h2);
        Stat s = {0, 0, 0};
        for (int b = 0; b < WR_BINS; ++b) add(&s, h1[b], 1.0, h2[b], 1.0);
        int ok = verdict(&s);
        fails += !ok;
        if (s.worst > worst) worst = s.worst;
        if (s.chi2 / s.dof > ratio) ratio = s.chi2 / s.dof;
        printf("%4.1f %4.1f %-4s %3.0f | %9.5f %9.5f | %9.2e %9.2e | %8.3f %7.2f %s\n",
               ALPHA_R[r], IOR[e], in ? "in" : "out", DEG[a], reflected(h1) / n,
               reflected(h2) / n, h1[WR_LOST] / n, h2[WR_LOST] / n, s.chi2 / s.dof, s.worst,
               ok ? "" : "FAIL");
    }
    printf("reference: %d of 36 cases fail, largest chi2/dof %.3f, max|z| %.2f\n", fails, ratio,
           worst);
    return fails;
}

/* n_a^2 Omega_a P(a->b) = n_b^2 Omega_b P(b->a), Omega the projected solid
 * angle of a cosine bin. Side 0 is outside (index 1), side 1 inside. */
static int check_reciprocity(long n) {
    int fails = 0;
    static double h[2][WR_CT][HBINS];
    for (int r = 0; r < 3; ++r) for (int e = 0; e < 2; ++e) {
        for (int side = 0; side < 2; ++side)
            for (int ci = 0; ci < WR_CT; ++ci) {
                WrCase c = make(r, e, side, 0);
                c.seed += 50000;
                hist(RECIP, c, 0, ci, n, h[side][ci]);
            }
        Stat refl = {0, 0, 0}, trans = {0, 0, 0};
        for (int sa = 0; sa < 2; ++sa) for (int a = 0; a < WR_CT; ++a)
        for (int sb = 0; sb < 2; ++sb) for (int b = 0; b < WR_CT; ++b) {
            if (sa == sb && b <= a) continue;
            if (sa == 1 && sb == 0) continue; /* the same pairs as 0 -> 1 */
            double na = sa ? IOR[e] : 1.0, nb = sb ? IOR[e] : 1.0;
            double wa = na * na * (2 * a + 1), wb = nb * nb * (2 * b + 1);
            for (int p = 0; p < RPHI; ++p) {
                /* exit "side" in a histogram is relative: 1 means crossed */
                int ab = ((sa != sb) * WR_CT + b) * RPHI + p;
                int ba = ((sa != sb) * WR_CT + a) * RPHI + p;
                double x = h[sa][a][ab], y = h[sb][b][ba];
                add(sa == sb ? &refl : &trans, x, wa, y, wb);
                if (fabs(score(x, wa, y, wb)) > 5.0)
                    printf("  side %d bin %d -> side %d bin %d phi %d: counts %.0f %.0f, ratio %.4f\n",
                           sa, a, sb, b, p, x, y, wa * x / (wb * y));
            }
        }
        int ok = verdict(&refl) && verdict(&trans);
        fails += !ok;
        printf("reciprocity rough %.1f ior %.1f: reflection chi2/dof %.3f max|z| %.2f (%d), "
               "transmission %.3f %.2f (%d) %s\n", ALPHA_R[r], IOR[e], refl.chi2 / refl.dof,
               refl.worst, refl.dof, trans.chi2 / trans.dof, trans.worst, trans.dof,
               ok ? "" : "FAIL");
    }
    printf("reciprocity: %d of 6 cases fail\n", fails);
    return fails;
}
#endif

#ifndef WALK_BECKMANN
/* The height step of lb_walk against LightBsdfWalkStep.lean: an upward ray at height u with
 * Smith lambda L escapes with probability u^L and otherwise collides at or below x with
 * probability 1 - (u/x)^L; a downward ray (signed lambda -k) collides below x with probability
 * (x/u)^k, never above u. Binomial z-scores over many draws. */
static int check_step(long n) {
    static const double LAM[] = {0.02, 0.3, 1.0, 4.0, 30.0};
    static const double HT[] = {0.05, 0.3, 0.7, 1.0};
    static const double FR[] = {0.1, 0.5, 0.9};
    int fails = 0, checks = 0;
    double worst = 0.0;
    uint32_t seed = 12345u;
#define STEP_Z(count, p, what) do { \
        double sd = sqrt((double)n * (p) * (1.0 - (p))); \
        double z = sd > 0.0 ? ((double)(count) - (double)n * (p)) / sd : 0.0; \
        /* probability 0 or 1: the 24-bit draw may hit the endpoint (probability 2^-24 each) */ \
        if (sd == 0.0 && fabs((double)(count) - (double)n * (p)) > 2.0 + (double)n * 0x1p-23) z = 1e9; \
        ++checks; if (fabs(z) > worst) worst = fabs(z); \
        if (fabs(z) > 5.0) { ++fails; printf("FAIL step %s: z %.2f\n", what, z); } } while (0)
    for (int a = 0; a < 5; ++a) for (int b = 0; b < 4; ++b) {
        double L = LAM[a], u = HT[b];
        long esc = 0, below[4] = {0, 0, 0, 0}, bad = 0;
        double x[4] = {u + (1.0 - u) * 0.25, u + (1.0 - u) * 0.5, u + (1.0 - u) * 0.9, 1.0};
        for (long i = 0; i < n; ++i) {
            float r = lb_rng(&seed);
            if (r > 1.0f - powf((float)u, (float)L)) { ++esc; continue; }
            float h = lb_collide((float)L, (float)u, r);
            double raw = u * pow(fmax(1.0 - r, 0x1p-24), -1.0 / L);
            /* The escape threshold 1 - u^L is rounded in binary32 (absolute error under 1.2e-7), so a
             * draw next to it can exceed one by about 1.2e-7 / (L u^L): the cap is what absorbs it. */
            if (raw > 1.0 + 1e-5 + 3e-7 / (L * pow(u, L)) || h < u * (1.0 - 1e-6)) ++bad;
            for (int k = 0; k < 4; ++k) below[k] += h <= x[k];
        }
        STEP_Z(esc, pow(u, L), "escape");
        for (int k = 0; k < 4; ++k) STEP_Z(below[k], 1.0 - pow(u / x[k], L), "up cdf");
        if (bad) { ++fails; printf("FAIL step: %ld draws left [u, 1] (L %.2f, u %.2f)\n", bad, L, u); }
    }
    for (int a = 0; a < 5; ++a) for (int b = 0; b < 3; ++b) {
        double k = LAM[a] + 0.5, u = HT[b + 1];
        long below[3] = {0, 0, 0}, bad = 0;
        for (long i = 0; i < n; ++i) {
            float r = lb_rng(&seed);
            float h = lb_collide((float)-k, (float)u, r);
            if (!(h >= 0.0f && h <= (float)u)) ++bad;
            for (int j = 0; j < 3; ++j) below[j] += h <= (float)(u * FR[j]);
        }
        for (int j = 0; j < 3; ++j) STEP_Z(below[j], pow(FR[j], k), "down cdf");
        if (bad) { ++fails; printf("FAIL step: %ld downward draws left [0, u]\n", bad); }
    }
    printf("height step: %d checks, %d fail, max|z| %.2f\n", checks, fails, worst);
    return fails;
}
#endif

#ifdef WALK_BECKMANN
#define FN 4096
#define FL 16 /* filter deviation in cells */
static WrField make_field(void) {
    float *noise = (float *)malloc(sizeof(float) * FN * FN);
    float *tmp = (float *)malloc(sizeof(float) * FN * FN);
    float *z = (float *)malloc(sizeof(float) * FN * FN);
    uint64_t s = 12345;
    for (long i = 0; i < (long)FN * FN; ++i) {
        double a = 1.0 - wr_rnd(&s), b = wr_rnd(&s);
        noise[i] = (float)(sqrt(-2.0 * log(a)) * cos(6.28318530717958647692 * b));
    }
    float k[8 * FL + 1];
    for (int i = -4 * FL; i <= 4 * FL; ++i) k[i + 4 * FL] = expf(-0.5f * i * i / (float)(FL * FL));
    for (int pass = 0; pass < 2; ++pass) {
        const float *src = pass ? tmp : noise;
        float *dst = pass ? z : tmp;
#pragma omp parallel for
        for (int y = 0; y < FN; ++y)
            for (int x = 0; x < FN; ++x) {
                float v = 0.0f;
                for (int i = -4 * FL; i <= 4 * FL; ++i) {
                    int xx = pass ? x : (x + i) & (FN - 1), yy = pass ? (y + i) & (FN - 1) : y;
                    v += k[i + 4 * FL] * src[(size_t)yy * FN + xx];
                }
                dst[(size_t)y * FN + x] = v;
            }
    }
    free(noise);
    free(tmp);
    WrField f = {z, FN, 1.0, 0.0, 0.0};
    double s2 = 0.0, mean = 0.0;
    for (long i = 0; i < (long)FN * FN; ++i) mean += z[i];
    mean /= (double)FN * FN;
    for (long i = 0; i < (long)FN * FN; ++i) z[i] -= (float)mean;
    for (int y = 0; y < FN; ++y)
        for (int x = 0; x < FN; ++x) {
            double z00 = wr_height(&f, x, y, 1.0), z10 = wr_height(&f, x + 1, y, 1.0);
            double z01 = wr_height(&f, x, y + 1, 1.0), z11 = wr_height(&f, x + 1, y + 1, 1.0);
            s2 += (z10 - z00) * (z10 - z00) + (z11 - z01) * (z11 - z01) +
                  (z11 - z10) * (z11 - z10) + (z01 - z00) * (z01 - z00);
            if (z00 < f.zmin) f.zmin = z00;
            if (z00 > f.zmax) f.zmax = z00;
        }
    /* two faces per cell, so this is the mean square of one slope component */
    s2 /= 4.0 * FN * FN;
    f.slope_scale = sqrt(0.5 / s2);
    return f;
}

static double distance(const double *a, const double *b, long n) {
    double s = 0.0;
    for (int i = 0; i < WR_BINS; ++i) s += fabs(a[i] - b[i]);
    return 0.5 * s / n;
}

static void check_field(long n) {
    WrField f = make_field();
    printf("rough ior side  deg | refl walk refl field | lost field | distance  (noise)\n");
    for (int r = 0; r < 3; ++r) for (int e = 0; e < 2; ++e)
    for (int in = 0; in < 2; ++in) for (int a = 0; a < 3; ++a) {
        double h1[HBINS], h2[HBINS], h3[HBINS];
        WrCase c = make(r, e, in, a), c2 = c;
        c2.seed += 77777;
        cpu_hist(WALK, c, 0, 0, n, h1);
        cpu_hist(FIELD, c, &f, 0, n, h2);
        cpu_hist(WALK, c2, 0, 0, n, h3);
        printf("%4.1f %4.1f %-4s %3.0f | %9.5f %9.5f | %10.2e | %8.4f (%.4f)\n", ALPHA_R[r],
               IOR[e], in ? "in" : "out", DEG[a], reflected(h1) / n, reflected(h2) / n,
               h2[WR_LOST] / n, distance(h1, h2, n), distance(h1, h3, n));
        fflush(stdout);
    }
}
#endif

#ifdef __CUDACC__
/* Same seeds on both: count samples whose bin differs (libm differs by ulps). */
static void check_gpu_against_cpu(void) {
    const long n = BATCH;
    int *d, *host = (int *)malloc(n * sizeof *host), *cpu = (int *)malloc(n * sizeof *cpu);
    cuda_check(cudaMalloc(&d, n * sizeof *d));
    for (int kind = 0; kind < 4; ++kind) {
        if (kind == FIELD) continue;
        long differ = 0, total = 0;
        for (int r = 0; r < 3; ++r) for (int e = 0; e < 2; ++e)
        for (int in = 0; in < 2; ++in) for (int a = 0; a < 3; ++a) {
            WrCase c = make(r, e, in, a);
            launch(kind, c, a * 3, 0, (int)n, 0, d);
            cuda_check(cudaMemcpy(host, d, n * sizeof *d, cudaMemcpyDeviceToHost));
#pragma omp parallel for
            for (long i = 0; i < n; ++i) cpu[i] = sample_bin(kind, &c, 0, a * 3, (uint64_t)i);
            for (long i = 0; i < n; ++i) differ += cpu[i] != host[i];
            total += n;
        }
        printf("GPU/CPU %s: %ld of %ld samples in another bin (%.2e)\n",
               kind == WALK ? "walk" : kind == REF ? "reference" : "reciprocity", differ, total,
               (double)differ / total);
    }
    cuda_check(cudaFree(d));
    free(host);
    free(cpu);
}
#endif

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 4000000;
    setvbuf(stdout, 0, _IOLBF, 0);
#ifdef WALK_BECKMANN
    check_field(n);
    return 0;
#else
#ifdef __CUDACC__
    check_gpu_against_cpu();
#endif
    int fails = check_step(n);
    fails += check_reference(n);
    fails += check_reciprocity(n);
    return fails != 0;
#endif
}
