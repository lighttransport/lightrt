/*
 * Adaptive spectra and hero wavelength sets on the GPU against the host: spv_curve_eval over
 * random curves (linear / held / Hermite segments, 2 to 64 knots), wl_hero on an importance
 * table, and the spectral LightBSDF with curve colours and fluorescence (spec_eval_local,
 * spec_sample_local, spec_fluor_phi). The sources are shared (SP_FN), so the results agree up to float rounding of the same
 * operations; --fmad=false (nvcc) / -ffp-contract=off (hipcc) keeps the expression order.
 * Uses 8 blocks (a quarter of the SMs of a 46-SM GPU).
 * Build CUDA: nvcc -O2 --fmad=false -DSP_NO_TABLES spectrum_var_kernel_test.cu
 * Build HIP:  hipcc -O2 -ffp-contract=off -DSP_NO_TABLES spectrum_var_kernel_test.cu
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifdef __HIPCC__
#include <hip/hip_runtime.h>
#define gpuMalloc hipMalloc
#define gpuFree hipFree
#define gpuMemcpy hipMemcpy
#define gpuH2D hipMemcpyHostToDevice
#define gpuD2H hipMemcpyDeviceToHost
#define gpuSync hipDeviceSynchronize
#define gpuGetLastError hipGetLastError
#define gpuStr hipGetErrorString
#define gpuName "HIP"
#else
#define gpuMalloc cudaMalloc
#define gpuFree cudaFree
#define gpuMemcpy cudaMemcpy
#define gpuH2D cudaMemcpyHostToDevice
#define gpuD2H cudaMemcpyDeviceToHost
#define gpuSync cudaDeviceSynchronize
#define gpuGetLastError cudaGetLastError
#define gpuStr cudaGetErrorString
#define gpuName "CUDA"
#endif
#define LB_FN static inline __host__ __device__
#define SP_FN static inline __host__ __device__
#ifndef SP_NO_TABLES
#define SP_NO_TABLES
#endif
#include "../lightbsdf_spectral_var.h"
#include "../wavelength_sampler.h"

#define NC 512
#define NW 64
#define NH 4096

struct Out {
    float v[NC][NW];
    float hero[NH][3], hpdf[NH][3];
};

__global__ void kernel(const SpCurve *curves, const WlSampler *wl, Out *out) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < NC * NW; i += gridDim.x * blockDim.x) {
        int c = i / NW, k = i % NW;
        out->v[c][k] = spv_curve_eval(&curves[c], 370.0f + 420.0f * (float)k / (float)(NW - 1));
    }
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < NH; i += gridDim.x * blockDim.x)
        wl_hero(wl, ((float)i + 0.5f) / (float)NH, out->hero[i], out->hpdf[i]);
}

#define NS 384
struct SRes { float eval[3], pdf, w[3], spdf, wi[3], phi; int ok; };
struct SRow { LbV wo, wi; float nm[3], r[4]; uint32_t seed; };

__host__ __device__ static void run_surface(const SpecSurface *s, const SRow *r, const float *light, SRes *o) {
    o->pdf = spec_eval_local(s, r->wo, r->wi, r->nm, o->eval);
    LbSample ls;
    o->ok = spec_sample_local(s, r->wo, r->r[0], r->r[1], r->r[2], r->r[3], r->seed, r->nm, &ls);
    if (o->ok) {
        for (int i = 0; i < 3; ++i) o->w[i] = ls.weight[i];
        o->spdf = ls.pdf; o->wi[0] = ls.wi.x; o->wi[1] = ls.wi.y; o->wi[2] = ls.wi.z;
    }
    o->phi = spec_fluor_phi(&s->lp, r->wo, r->wi, light);
}

__global__ void surface_kernel(const SpecSurface *surf, const SRow *rows, const float *light, SRes *out) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < NS; i += gridDim.x * blockDim.x) {
        memset(&out[i], 0, sizeof out[i]);
        run_surface(&surf[i], &rows[i], light, &out[i]);
    }
}

static uint64_t g_state = 0x853c49e6748fea9bULL;
static float rnd(void) {
    g_state = g_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (float)(uint32_t)(g_state >> 40) * 0x1p-24f;
}

#define CK(x) do { if ((x) != 0) { printf("%s error line %d: %s\n", gpuName, __LINE__, gpuStr((decltype(gpuGetLastError()))(x))); return 1; } } while (0)

int main(void) {
    static SpCurve curves[NC];
    static WlSampler wl;
    for (int c = 0; c < NC; ++c) {
        SpCurve *s = &curves[c];
        s->n = 2 + (int)(rnd() * 62.0f);
        float x = 380.0f + 10.0f * rnd();
        for (int i = 0; i < s->n; ++i) {
            s->lam[i] = x;
            s->val[i] = rnd();
            float r = rnd();
            s->mode[i] = r < 0.34f ? SPV_LINEAR : r < 0.67f ? SPV_HELD : SPV_HERMITE;
            x += 0.5f + (380.0f - 0.0f) / (float)s->n * rnd();
            if (x > 779.0f) { s->n = i + 1; break; }
        }
        if (s->n < 2) { s->n = 2; s->lam[1] = s->lam[0] + 1.0f; }
        spv_curve_finish(s);
    }
    wl.cdf[0] = 0.0f;
    double acc = 0.0, tot = 0.0, q[400];
    for (int i = 0; i < 400; ++i) { q[i] = 0.1 + (i % 50 < 5 ? 3.0 : 0.0); tot += q[i]; }
    for (int i = 0; i < 400; ++i) {
        double p = 0.8 * q[i] / tot + 0.2 / 400.0;
        wl.pdf[i] = (float)p; acc += p; wl.cdf[i + 1] = (float)acc;
    }
    wl.cdf[400] = 1.0f;

    SpCurve *dc; WlSampler *dw; Out *dout;
    CK(gpuMalloc((void **)&dc, sizeof curves));
    CK(gpuMalloc((void **)&dw, sizeof wl));
    CK(gpuMalloc((void **)&dout, sizeof(Out)));
    CK(gpuMemcpy(dc, curves, sizeof curves, gpuH2D));
    CK(gpuMemcpy(dw, &wl, sizeof wl, gpuH2D));
    kernel<<<8, 128>>>(dc, dw, dout);
    CK(gpuGetLastError());
    CK(gpuSync());
    static Out gout;
    CK(gpuMemcpy(&gout, dout, sizeof gout, gpuD2H));
    gpuFree(dc); gpuFree(dw); gpuFree(dout);

    double worst = 0.0, worst_h = 0.0;
    int bad_pdf = 0;
    for (int c = 0; c < NC; ++c)
        for (int k = 0; k < NW; ++k) {
            float h = spv_curve_eval(&curves[c], 370.0f + 420.0f * (float)k / (float)(NW - 1));
            worst = fmax(worst, fabs((double)h - gout.v[c][k]));
        }
    for (int i = 0; i < NH; ++i) {
        float nm[3], pdf[3];
        wl_hero(&wl, ((float)i + 0.5f) / (float)NH, nm, pdf);
        for (int j = 0; j < 3; ++j) {
            worst_h = fmax(worst_h, fabs((double)nm[j] - gout.hero[i][j]));
            if (pdf[j] != gout.hpdf[i][j]) ++bad_pdf;
        }
    }
    printf("%s: %d curves x %d wavelengths, largest |device - host| %.3e; %d hero sets, nm diff %.3e, pdf mismatches %d\n",
           gpuName, NC, NW, worst, NH, worst_h, bad_pdf);
    /* spectral LightBSDF rows */
    static SpecSurface surfs[NS];
    static SRow rows[NS];
    static float light[400];
    for (int i = 0; i < 400; ++i) light[i] = 0.5f + rnd();
    for (int i = 0; i < NS; ++i) {
        SpecSurface *sf = &surfs[i];
        memset(sf, 0, sizeof *sf);
        LbsParams *l = &sf->lp;
        l->base_weight = 0.5f + 0.5f * rnd(); l->base_metalness = rnd() < 0.3f ? rnd() : 0.0f;
        l->specular_weight = rnd(); l->specular_roughness = 0.05f + 0.9f * rnd();
        l->specular_ior = 1.2f + rnd(); l->coat_ior = 1.3f + rnd();
        l->transmission_weight = rnd() < 0.3f ? rnd() : 0.0f; l->subsurface_weight = rnd() < 0.2f ? rnd() : 0.0f;
        l->coat_weight = rnd() < 0.3f ? rnd() : 0.0f; l->coat_roughness = rnd(); l->transmission_depth = 0.0f;
        l->thin_walled = rnd() < 0.2f;
        float *cols[4] = {l->base_color, l->transmission_color, l->subsurface_color, l->coat_color};
        for (int k = 0; k < 4; ++k) { cols[k][0] = 0.3f + 0.4f * rnd(); for (int j = 1; j < 8; ++j) cols[k][j] = (rnd() - 0.5f) * 0.2f / (float)j; }
        if (rnd() < 0.4f) { /* dispersive */ l->specular_b[0] = 1.03961212f; l->specular_b[1] = 0.231792344f; l->specular_b[2] = 1.01046945f;
                            l->specular_c[0] = 0.00600069867f; l->specular_c[1] = 0.0200179144f; l->specular_c[2] = 103.560653f; }
        if (rnd() < 0.4f) { /* fluorescent */
            l->fluor_yield = rnd();
            l->fluor_excitation[0] = 0.3f; l->fluor_emission[0] = 1.0f; l->fluor_emission[1] = 0.5f * (rnd() - 0.5f);
        }
        lbs_prepare(l);
        for (int k = 0; k < 4; ++k) { /* a curve in some slots */
            if (rnd() < 0.5f) continue;
            SpVar *v = &sf->var[k];
            v->kind = SPV_CURVE;
            v->curve = curves[(int)(rnd() * (NC - 1))];
            sf->use_var[k] = 1;
            sf->any_var = 1;
        }
        SRow *r = &rows[i];
        float a = 6.2831853f * rnd(), c = 0.1f + 0.89f * rnd(), sn = sqrtf(1.0f - c * c);
        r->wo = lb_v(sn * cosf(a), sn * sinf(a), c);
        a = 6.2831853f * rnd(); c = (rnd() < 0.8f ? 1.0f : -1.0f) * (0.1f + 0.89f * rnd()); sn = sqrtf(1.0f - c * c);
        r->wi = lb_v(sn * cosf(a), sn * sinf(a), c);
        float hn = 380.0f + 400.0f * rnd();
        r->nm[0] = hn; r->nm[1] = 380.0f + 400.0f * rnd(); r->nm[2] = 380.0f + 400.0f * rnd();
        for (int k = 0; k < 4; ++k) r->r[k] = rnd();
        r->seed = (uint32_t)(rnd() * 16777216.0f);
    }
    SpecSurface *dsf; SRow *dro; float *dli; SRes *dsr;
    CK(gpuMalloc((void **)&dsf, sizeof surfs));
    CK(gpuMalloc((void **)&dro, sizeof rows));
    CK(gpuMalloc((void **)&dli, sizeof light));
    CK(gpuMalloc((void **)&dsr, sizeof(SRes) * NS));
    CK(gpuMemcpy(dsf, surfs, sizeof surfs, gpuH2D));
    CK(gpuMemcpy(dro, rows, sizeof rows, gpuH2D));
    CK(gpuMemcpy(dli, light, sizeof light, gpuH2D));
    surface_kernel<<<8, 64>>>(dsf, dro, dli, dsr);
    CK(gpuGetLastError());
    CK(gpuSync());
    static SRes gres[NS];
    CK(gpuMemcpy(gres, dsr, sizeof gres, gpuD2H));
    gpuFree(dsf); gpuFree(dro); gpuFree(dli); gpuFree(dsr);
    double sworst = 0.0;
    int sbad = 0, nfluor = 0, ncurve = 0, ndisp = 0;
    for (int i = 0; i < NS; ++i) {
        SRes h;
        memset(&h, 0, sizeof h);
        run_surface(&surfs[i], &rows[i], light, &h);
        nfluor += surfs[i].lp.fluor_yield > 0.0f; ncurve += surfs[i].any_var; ndisp += lbs_dispersive(&surfs[i].lp);
        if (h.ok != gres[i].ok) { ++sbad; continue; }
        auto d = [&](float a, float b) { return fabs((double)a - b) / (1e-3 + fabs((double)a)); };
        for (int k = 0; k < 3; ++k) {
            sworst = fmax(sworst, d(h.eval[k], gres[i].eval[k]));
            if (h.ok) sworst = fmax(sworst, d(h.w[k], gres[i].w[k]) ), sworst = fmax(sworst, d(h.wi[k], gres[i].wi[k]));
        }
        sworst = fmax(sworst, fmax(d(h.pdf, gres[i].pdf), d(h.phi, gres[i].phi)));
    }
    printf("%s: %d spectral surfaces (%d with curves, %d dispersive, %d fluorescent): worst relative diff %.3e, status mismatches %d\n",
           gpuName, NS, ncurve, ndisp, nfluor, sworst, sbad);
    int fail = sbad || !(sworst < 2e-4) || !(worst < 1e-5) || !(worst_h < 1e-3) || bad_pdf;
    printf("%s\n", fail ? "FAILED" : "ok");
    return fail;
}
