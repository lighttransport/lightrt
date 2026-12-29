/*
 * spectral_pt - spectral wavefront path tracer for OBJ/MTL/EXR scenes.
 *
 *   spectral_pt scene.obj [--cam scene.cam] [--backend cpu|cuda|vk]
 *               [--spp N] [--w W] [--h H] [--depth D] [--seed S]
 *               [--exposure E] [--clamp V] [--mipmaps] [--out prefix] [--check-uniform]
 *   spectral_pt --diff a.exr b.exr [tol]
 *
 * Integrator: hero-wavelength sampling (SPT_NLAMBDA wavelengths per path,
 * uniform on 380-780 nm), Lambertian BSDF, next-event estimation on emissive
 * triangles with power-heuristic MIS, Russian roulette from depth 3. No
 * environment. Shading runs on the host; ray queries go to the selected
 * backend (spt_tracer.c), so backends share every random number.
 *
 * Outputs <prefix>.exr (emissive spectral EXR, 80 bands of 5 nm centred at
 * 382.5..777.5 nm, mean spectral radiance in W sr^-1 m^-2 nm^-1) and
 * <prefix>.ppm (CIE 1931 2 deg -> linear sRGB, exposure, sRGB OETF).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "exr.h"
#include "spt.h"
#include "spt_graph_build.h"
#include "spt_mtlx.h"

#define SP_YBAR_INTEGRAL 106.856639f /* integral of ybar over 380-780 nm */
#define NBANDS SPT_NBANDS
#define PI_D 3.14159265358979323846

typedef struct {
    int w, h, spp, depth;
    uint32_t seed;
    float exposure;
    float clamp;
    SptCamera cam;
} Opts;

/* ---- output -------------------------------------------------------------- */
static unsigned char to8(float v) {
    v = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    return (unsigned char)(v * 255.0f + 0.5f);
}

static int write_ppm(const char *path, const float *xyz, int w, int h, int spp,
                     float exposure) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        /* XYZ normalized so that a flat spectral radiance of 1 has Y = 1 */
        float X = (float)(xyz[i * 3] / spp / SP_YBAR_INTEGRAL) * exposure;
        float Y = (float)(xyz[i * 3 + 1] / spp / SP_YBAR_INTEGRAL) * exposure;
        float Z = (float)(xyz[i * 3 + 2] / spp / SP_YBAR_INTEGRAL) * exposure;
        unsigned char c[3] = {to8(3.2404542f * X - 1.5371385f * Y - 0.4985314f * Z),
                              to8(-0.9692660f * X + 1.8760108f * Y + 0.0415560f * Z),
                              to8(0.0556434f * X - 0.2040259f * Y + 1.0572252f * Z)};
        fwrite(c, 1, 3, f);
    }
    fclose(f);
    return 1;
}

static int write_exr(const char *path, const float *bands, int w, int h, int spp) {
    size_t npix = (size_t)w * (size_t)h;
    float wl[NBANDS];
    float *planes = (float *)malloc(npix * NBANDS * sizeof(float));
    if (!planes) return 0;
    for (int b = 0; b < NBANDS; b++) {
        wl[b] = 382.5f + 5.0f * (float)b;
        for (size_t p = 0; p < npix; p++)
            planes[(size_t)b * npix + p] = (float)(bands[p * NBANDS + (size_t)b] / spp);
    }
    exr_image img;
    memset(&img, 0, sizeof img);
    exr_result r = exr_spectral_setup_emissive(NULL, w, h, NBANDS, wl, planes,
                                               "W.m^-2.sr^-1.nm^-1", &img);
    free(planes);
    if (r != EXR_SUCCESS) return 0;
    r = exr_save_to_file(path, &img, EXR_COMPRESSION_ZIP);
    exr_image_free(&img);
    return r == EXR_SUCCESS;
}

/* ---- validation ---------------------------------------------------------- */

/* Under a uniform emitter covering the hemisphere, a Lambertian patch reflects
 * L_o(lambda) = rho(lambda) L_e(lambda). Compares the mean rendered band
 * radiance over each patch's pixels with that prediction. */
static int check_uniform(const SptScene *s, const float *bands, const int32_t *pm,
                         int w, int h, int spp) {
    const SptMaterial *lamp = NULL;
    for (size_t i = 0; i < s->nmats; i++)
        if (s->mats[i].emissive) lamp = &s->mats[i];
    if (!lamp) { fprintf(stderr, "check-uniform: no emitter\n"); return 0; }
    double worst = 0.0;
    int npatch = 0;
    for (size_t mi = 0; mi < s->nmats; mi++) {
        const SptMaterial *m = &s->mats[mi];
        if (strncmp(m->name, "patch_", 6) != 0) continue;
        double acc[NBANDS] = {0};
        size_t cnt = 0;
        for (int i = 0; i < w * h; i++) {
            if (pm[i] != (int32_t)mi) continue;
            /* keep interior pixels: all 4-neighbours on the same patch */
            int x = i % w, y = i / w;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1) continue;
            if (pm[i - 1] != pm[i] || pm[i + 1] != pm[i] || pm[i - w] != pm[i] ||
                pm[i + w] != pm[i])
                continue;
            for (int b = 0; b < NBANDS; b++) acc[b] += bands[(size_t)i * NBANDS + (size_t)b];
            cnt++;
        }
        if (!cnt) continue;
        double num = 0.0, den = 0.0, maxrel = 0.0;
        for (int b = 0; b < NBANDS; b++) {
            /* band mean of rho * Le over [380 + 5b, 385 + 5b] */
            double ref = 0.0;
            for (int k = 0; k < 8; k++) {
                float nm = SPT_LAMBDA0 + 5.0f * (float)b + 5.0f * ((float)k + 0.5f) / 8.0f;
                ref += spt_tex_eval(&m->kd, 0.5f, 0.5f, nm) * spt_tex_eval(&lamp->ke, 0.5f, 0.5f, nm);
            }
            ref /= 8.0;
            double got = acc[b] / (double)cnt / spp;
            num += (got - ref) * (got - ref);
            den += ref * ref;
            float c = 382.5f + 5.0f * (float)b;
            if (c >= 420.0f && c <= 700.0f && ref > 1e-3)
                maxrel = fmax(maxrel, fabs(got - ref) / ref);
        }
        double rel = sqrt(num / (den > 0 ? den : 1));
        printf("  %-16s px %5zu  rel RMS %.4f  max rel (420-700 nm) %.4f\n", m->name,
               cnt, rel, maxrel);
        worst = fmax(worst, rel);
        npatch++;
    }
    printf("check-uniform: %d patches, worst rel RMS %.4f\n", npatch, worst);
    return npatch == 24 && worst < 0.02;
}

/* With an environment and sun and no occluders, a Lambertian ground of
 * reflectance a reflects L = a/pi (E_sky + E_sun). E_sky: cosine integral of
 * the lat-long texels above the horizon, exact for the renderer's nearest-
 * texel lookup (per row, int cos sin dtheta = (sin^2 t1 - sin^2 t0)/2).
 * E_sun: L_sun * pi sin^2(alpha) * cos(theta_s), the projected solid angle
 * of the disc. Compares the mean band radiance over the "ground" pixels. */
static int check_sunsky(const SptScene *s, const float *bands, const int32_t *pm, int w,
                        int h, int spp) {
    const SptMaterial *g = NULL;
    int32_t gid = -1;
    for (size_t i = 0; i < s->nmats; i++)
        if (!strcmp(s->mats[i].name, "ground")) { g = &s->mats[i]; gid = (int32_t)i; }
    if (!g || (!s->env.data && !s->sun.data)) {
        fprintf(stderr, "check-sunsky: needs a 'ground' material and a sky or sun\n");
        return 0;
    }
    double E[SPT_NB] = {0};
    const int ew = s->env.w, eh = s->env.h;
    for (int y = 0; s->env.data && y < eh; y++) {
        double t0 = SPT_PI * y / eh, t1 = SPT_PI * (y + 1) / eh;
        if (t0 >= 0.5 * SPT_PI) break;
        if (t1 > 0.5 * SPT_PI) t1 = 0.5 * SPT_PI;
        double wrow = 0.5 * (sin(t1) * sin(t1) - sin(t0) * sin(t0)) * (2.0 * SPT_PI / ew);
        for (int x = 0; x < ew; x++)
            for (int b = 0; b < SPT_NB; b++)
                E[b] += wrow * s->env.data[((size_t)y * ew + x) * SPT_NB + b];
    }
    double sa = sin(s->sun_half_angle), cs = s->sun_dir[1];
    for (int b = 0; s->sun.data && b < SPT_NB; b++) E[b] += s->sun.data[b] * SPT_PI * sa * sa * cs;
    double acc[NBANDS] = {0};
    size_t cnt = 0;
    for (int i = 0; i < w * h; i++) {
        if (pm[i] != gid) continue;
        for (int b = 0; b < NBANDS; b++) acc[b] += bands[(size_t)i * NBANDS + (size_t)b];
        cnt++;
    }
    if (!cnt) { fprintf(stderr, "check-sunsky: no ground pixels\n"); return 0; }
    double num = 0, den = 0, maxrel = 0;
    for (int b = 0; b < NBANDS; b++) {
        double a = 0.5 * (g->kd.data[b] + g->kd.data[b + 1]);
        /* kd and E are linear in lambda over the band: mean of the product */
        double ref = a / SPT_PI * 0.5 * (E[b] + E[b + 1]);
        double got = acc[b] / (double)cnt / spp;
        num += (got - ref) * (got - ref);
        den += ref * ref;
        if (ref > 0) maxrel = fmax(maxrel, fabs(got - ref) / ref);
        if (b % 16 == 0)
            printf("  %5.1f nm  rendered %.5g  expected %.5g\n", 382.5 + 5.0 * b, got, ref);
    }
    double rel = sqrt(num / (den > 0 ? den : 1));
    printf("check-sunsky: %zu ground pixels, rel RMS %.4f, max rel %.4f\n", cnt, rel, maxrel);
    return rel < 0.01;
}

/* A Lambertian sphere ("sphere" material, reflectance a) lit by the sun alone
 * reflects L = a/pi * L_sun pi sin^2(alpha) * cos(theta), theta between the
 * true sphere normal and the sun. The sphere is a tessellated mesh: with the
 * OBJ vn shading normals the image follows the cosine closely, with flat
 * facets it does not. Pixel-centre camera rays are intersected with the
 * analytic sphere (centre and radius from the mesh) to get the true normal;
 * only interior pixels with cos(theta) > 0.3 count (away from the
 * terminator, where the geometric facet's own shadow dominates). */
static int check_normals(const SptScene *s, const SptCamera *cam, const float *bands,
                         const int32_t *pm, int w, int h, int spp) {
    const SptMaterial *m = NULL;
    int32_t sid = -1;
    for (size_t i = 0; i < s->nmats; i++)
        if (!strcmp(s->mats[i].name, "sphere")) { m = &s->mats[i]; sid = (int32_t)i; }
    if (!m || !s->sun.data || s->env.data) {
        fprintf(stderr, "check-normals: needs a 'sphere' material and a sun without sky\n");
        return 0;
    }
    double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
    for (size_t t = 0; t < s->ntris; t++) {
        if (s->mat[t] != (uint32_t)sid) continue;
        for (int k = 0; k < 9; k++) {
            double v = s->verts[t * 9 + (size_t)k];
            lo[k % 3] = fmin(lo[k % 3], v);
            hi[k % 3] = fmax(hi[k % 3], v);
        }
    }
    double ctr[3], rad = 0.0;
    for (int c = 0; c < 3; c++) ctr[c] = 0.5 * (lo[c] + hi[c]);
    for (size_t t = 0; t < s->ntris; t++) {
        if (s->mat[t] != (uint32_t)sid) continue;
        for (int k = 0; k < 3; k++) {
            const float *v = &s->verts[t * 9 + (size_t)k * 3];
            double d2 = 0.0;
            for (int c = 0; c < 3; c++) d2 += (v[c] - ctr[c]) * (v[c] - ctr[c]);
            rad = fmax(rad, sqrt(d2));
        }
    }
    double fwd[3], up[3], right[3], l;
    for (int c = 0; c < 3; c++) fwd[c] = cam->target[c] - cam->eye[c];
    l = sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (int c = 0; c < 3; c++) fwd[c] /= l;
    right[0] = fwd[1] * cam->up[2] - fwd[2] * cam->up[1];
    right[1] = fwd[2] * cam->up[0] - fwd[0] * cam->up[2];
    right[2] = fwd[0] * cam->up[1] - fwd[1] * cam->up[0];
    l = sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    for (int c = 0; c < 3; c++) right[c] /= l;
    up[0] = right[1] * fwd[2] - right[2] * fwd[1];
    up[1] = right[2] * fwd[0] - right[0] * fwd[2];
    up[2] = right[0] * fwd[1] - right[1] * fwd[0];
    double th = tan(cam->fov_deg * SPT_PI / 360.0), tw = th * w / h;
    double sa = sin(s->sun_half_angle);
    double num = 0.0, den = 0.0, maxrel = 0.0;
    size_t cnt = 0;
    for (int i = 0; i < w * h; i++) {
        int x = i % w, y = i / w;
        if (pm[i] != sid || x == 0 || y == 0 || x == w - 1 || y == h - 1) continue;
        if (pm[i - 1] != sid || pm[i + 1] != sid || pm[i - w] != sid || pm[i + w] != sid)
            continue;
        double a = (2.0 * (x + 0.5) / w - 1.0) * tw, b = (1.0 - 2.0 * (y + 0.5) / h) * th;
        double d[3], oc[3], bb = 0.0, cc = 0.0, dd = 0.0;
        for (int c = 0; c < 3; c++) {
            d[c] = fwd[c] + a * right[c] + b * up[c];
            oc[c] = cam->eye[c] - ctr[c];
            dd += d[c] * d[c];
            bb += oc[c] * d[c];
            cc += oc[c] * oc[c];
        }
        double disc = bb * bb - dd * (cc - rad * rad);
        if (disc <= 0.0) continue;
        double t = (-bb - sqrt(disc)) / dd, cs = 0.0;
        for (int c = 0; c < 3; c++) cs += (oc[c] + t * d[c]) / rad * s->sun_dir[c];
        if (cs < 0.3) continue;
        double got = 0.0, ref = 0.0;
        for (int bd = 0; bd < NBANDS; bd++) {
            double kd = 0.5 * (m->kd.data[bd] + m->kd.data[bd + 1]);
            double ls = 0.5 * (s->sun.data[bd] + s->sun.data[bd + 1]);
            ref += kd * ls * sa * sa * cs;
            got += bands[(size_t)i * NBANDS + (size_t)bd] / spp;
        }
        num += (got - ref) * (got - ref);
        den += ref * ref;
        maxrel = fmax(maxrel, fabs(got - ref) / ref);
        cnt++;
    }
    if (!cnt) { fprintf(stderr, "check-normals: no lit sphere pixels\n"); return 0; }
    double rel = sqrt(num / den);
    printf("check-normals: %zu sphere pixels, rel RMS %.4f, max rel %.4f (tolerance 0.010)\n",
           cnt, rel, maxrel);
    return rel < 0.01;
}

/* Chandrasekhar's H-function of isotropic scattering at mu, single-scattering
 * albedo a: 1/H(mu) = sqrt(1 - a) + a/2 int_0^1 mu' H(mu') / (mu + mu') dmu',
 * iterated on 64-point Gauss-Legendre nodes. */
static double h_function(double a, double mu) {
    enum { NG = 64 };
    static double x[NG], wt[NG];
    if (wt[0] == 0.0) {
        for (int i = 0; i < NG; i++) { /* Legendre roots on [0, 1] by Newton */
            double z = cos(SPT_PI * (i + 0.75) / (NG + 0.5)), dp = 1.0;
            for (int it = 0; it < 100; it++) {
                double p0 = 1.0, p1 = z;
                for (int k = 2; k <= NG; k++) {
                    double p2 = ((2.0 * k - 1.0) * z * p1 - (k - 1.0) * p0) / k;
                    p0 = p1; p1 = p2;
                }
                dp = NG * (z * p1 - p0) / (z * z - 1.0);
                double dz = p1 / dp;
                z -= dz;
                if (fabs(dz) < 1e-15) break;
            }
            x[i] = 0.5 * (z + 1.0);
            wt[i] = 1.0 / ((1.0 - z * z) * dp * dp);
        }
    }
    double H[NG], sq = sqrt(1.0 - a);
    for (int i = 0; i < NG; i++) H[i] = 1.0;
    for (int it = 0; it < 2000; it++) {
        double md = 0.0;
        for (int i = 0; i < NG; i++) {
            double sacc = 0.0;
            for (int j = 0; j < NG; j++) sacc += wt[j] * x[j] * H[j] / (x[i] + x[j]);
            double hn = 1.0 / (sq + 0.5 * a * sacc);
            md = fmax(md, fabs(hn - H[i]));
            H[i] = hn;
        }
        if (md < 1e-13) break;
    }
    double sacc = 0.0;
    for (int j = 0; j < NG; j++) sacc += wt[j] * x[j] * H[j] / (mu + x[j]);
    return 1.0 / (sq + 0.5 * a * sacc);
}

/* Directional albedo at normal incidence of the GGX reflection lobe of
 * spt_ggx_eval (separable Smith G, Fresnel at the half vector): with wv = n
 * the lobe is isotropic, 2 pi int f cos sin(theta) dtheta. */
static double ggx_albedo_normal(double a, double eta) {
    enum { N = 20000 };
    double acc = 0.0, a2 = a * a;
    for (int k = 0; k < N; k++) {
        double th = 0.5 * SPT_PI * (k + 0.5) / N, cl = cos(th), ch = cos(0.5 * th);
        double kk = ch * ch * (a2 - 1.0) + 1.0, d = a2 / (SPT_PI * kk * kk);
        double t2 = (1.0 - cl * cl) / (cl * cl);
        double g1l = 1.0 / (1.0 + 0.5 * (-1.0 + sqrt(1.0 + a2 * t2)));
        double ct = sqrt(fmax(0.0, 1.0 - (1.0 - ch * ch) / (eta * eta)));
        double rs = (ch - eta * ct) / (ch + eta * ct), rp = (eta * ch - ct) / (eta * ch + ct);
        double f = 0.5 * (rs * rs + rp * rp);
        acc += d * g1l * f / 4.0 * sin(th);
    }
    return 2.0 * SPT_PI * acc * (0.5 * SPT_PI / N);
}

/* With a constant sky L_e and a thick, wide slab of a medium seen straight
 * down, the slab returns L_e times its directional albedo at normal incidence:
 *   exact   index-matched (Ni 1), isotropic, no boundary layer: 1 - H(1)
 *           sqrt(1 - a), a = sigma_s / sigma_t (Chandrasekhar)
 *   absorbing  sigma_s = 0, no boundary layer: only the outer reflection
 *           returns, F(0) if smooth, else its GGX albedo (alpha = Pr^2)
 *   skin    otherwise F(0) + A with F(0) = ((eta - 1) / (eta + 1))^2 and A the
 *           material's Kd_spectral (skin_mtl writes the skin model's closed
 *           form there, a fit to Monte Carlo with other optics: a looser
 *           tolerance)
 * Mean band radiance over the pixels of the medium material. */
static int check_sss(const SptScene *s, const float *bands, const int32_t *pm, int w, int h,
                     int spp) {
    int32_t mid = -1;
    for (size_t i = 0; i < s->nmats; i++)
        if (s->mats[i].sss) mid = (int32_t)i;
    if (mid < 0 || !s->env.data || s->env.w != 1 || s->env.h != 1) {
        fprintf(stderr, "check-sss: needs a medium and an env_constant sky\n");
        return 0;
    }
    const SptMaterial *m = &s->mats[mid];
    double f0 = (m->eta - 1.0) / (m->eta + 1.0);
    f0 *= f0;
    double alpha = (double)m->rough * m->rough;
    if (alpha > 0.0) f0 = ggx_albedo_normal(alpha, m->eta);
    int layer0 = 1, absorbing = 1, lossless = 1;
    for (int b = 0; b < SPT_NB; b++) {
        layer0 = layer0 && m->boundary_t.data[b] == 1.0f && m->boundary_r.data[b] == 0.0f;
        absorbing = absorbing && m->sigma_s.data[b] == 0.0f;
        lossless = lossless && m->sigma_a.data[b] == 0.0f;
    }
    /* furnace: nothing absorbs, the boundary layer is clear and the sky is
     * the same in every direction, so every path returns the sky */
    int furnace = lossless && layer0;
    absorbing = absorbing && layer0;
    int exact = !absorbing && layer0 && fabsf(m->eta - 1.0f) < 1e-6f && fabsf(m->g) < 1e-3f;
    double tol = exact || absorbing || furnace ? 0.01 : 0.10;
    double acc[NBANDS] = {0};
    size_t cnt = 0;
    for (int i = 0; i < w * h; i++) {
        if (pm[i] != mid) continue;
        for (int b = 0; b < NBANDS; b++) acc[b] += bands[(size_t)i * NBANDS + (size_t)b];
        cnt++;
    }
    if (!cnt) { fprintf(stderr, "check-sss: no medium pixels\n"); return 0; }
    double num = 0, den = 0, maxrel = 0;
    for (int b = 0; b < NBANDS; b++) {
        double le = 0.5 * (s->env.data[b] + s->env.data[b + 1]);
        double a;
        if (exact) { /* mean of the two band edges, as for the other references */
            a = 0.0;
            for (int e = b; e <= b + 1; e++) {
                double st = (double)m->sigma_a.data[e] + m->sigma_s.data[e];
                double al = st > 0.0 ? m->sigma_s.data[e] / st : 0.0;
                a += 0.5 * (1.0 - h_function(al, 1.0) * sqrt(1.0 - al));
            }
        } else if (absorbing)
            a = 0.0;
        else if (furnace)
            a = 1.0 - f0; /* f0 + a = 1 */
        else
            a = 0.5 * (m->kd.data[b] + m->kd.data[b + 1]);
        double ref = le * (f0 + a), got = acc[b] / (double)cnt / spp;
        num += (got - ref) * (got - ref);
        den += ref * ref;
        if (ref > 0) maxrel = fmax(maxrel, fabs(got - ref) / ref);
        if (b % 8 == 0)
            printf("  %5.1f nm  rendered %.5f  expected %.5f (%s %.4f + %s %.5f)\n",
                   382.5 + 5.0 * b, got / le, ref / le, alpha > 0.0 ? "GGX" : "F0", f0,
                   exact ? "1 - H sqrt(1-a)" : "albedo", a);
    }
    double rel = sqrt(num / (den > 0 ? den : 1));
    printf("check-sss (%s): %zu pixels, rel RMS %.4f, max rel %.4f (tolerance %.3f)\n",
           furnace     ? "furnace, returns the sky"
           : exact     ? "exact, Chandrasekhar H"
           : absorbing ? (alpha > 0.0 ? "exact, GGX reflection" : "exact, Fresnel F(0)")
                       : "skin closed form",
           cnt, rel, maxrel, tol);
    return rel < tol;
}

/* --check-btdf: the rough transmission sampler against the analytic lobe.
 * For a GGX interface (index 1 into eta) seen from wv, Walter et al. 2007:
 *   f_t |cos t| = |wv.h| |wt.h| / cos v * eta^2 (1 - F(wv.h)) D(h) G1(v) G1(t)
 *                 / (wv.h + eta wt.h)^2,   h = -(wv + eta wt) / |.|
 * Each case bins spt_ggx_refract's weight over 1024^2 stratified samples into
 * 18 theta_t x 16 phi_t cells and compares with the formula integrated over
 * each cell (32^2 midpoints, d omega = sin theta d theta d phi): the L1
 * distance over the lobe must stay under 2 % and the totals within 0.5 %.
 * The direction-only sampler (refraction about a visible normal, constant
 * weight) is shown for comparison. */
static double btdf_ref(double a, double eta, double cv, double th, double ph) {
    double sv = sqrt(fmax(0.0, 1.0 - cv * cv)), st = sin(th), ct = cos(th);
    double wv[3] = {sv, 0.0, cv}, wt[3] = {st * cos(ph), st * sin(ph), -ct};
    double h[3] = {-(wv[0] + eta * wt[0]), -(wv[1] + eta * wt[1]), -(wv[2] + eta * wt[2])};
    double hl = sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
    if (!(hl > 0.0)) return 0.0;
    for (int c = 0; c < 3; c++) h[c] /= hl;
    if (h[2] < 0.0) for (int c = 0; c < 3; c++) h[c] = -h[c];
    double vh = wv[0] * h[0] + wv[1] * h[1] + wv[2] * h[2];
    double tht = wt[0] * h[0] + wt[1] * h[1] + wt[2] * h[2];
    if (!(vh > 0.0) || !(tht < 0.0)) return 0.0;
    double a2 = a * a, k = h[2] * h[2] * (a2 - 1.0) + 1.0, d = a2 / (SPT_PI * k * k);
    double lv = 0.5 * (-1.0 + sqrt(1.0 + a2 * (1.0 - cv * cv) / (cv * cv)));
    double lt = 0.5 * (-1.0 + sqrt(1.0 + a2 * (1.0 - ct * ct) / (ct * ct)));
    double e = 1.0 / eta, s2 = e * e * (1.0 - vh * vh);
    double f = 1.0;
    if (s2 < 1.0) {
        double c2 = sqrt(1.0 - s2);
        double rs = (vh - eta * c2) / (vh + eta * c2), rp = (eta * vh - c2) / (eta * vh + c2);
        f = 0.5 * (rs * rs + rp * rp);
    }
    double den = vh + eta * tht;
    return vh * -tht / cv * eta * eta * (1.0 - f) * d / ((1.0 + lv) * (1.0 + lt)) / (den * den);
}

/* Walter et al. 2007 reflection, f cos_l, with Fresnel at relative index eta
 * (eta < 1 is the inside of a medium: total internal reflection) */
static double brdf_ref(double a, double eta, double cv, double th, double ph) {
    double sv = sqrt(fmax(0.0, 1.0 - cv * cv)), st = sin(th), cl = cos(th);
    double wv[3] = {sv, 0.0, cv}, wl[3] = {st * cos(ph), st * sin(ph), cl};
    double h[3] = {wv[0] + wl[0], wv[1] + wl[1], wv[2] + wl[2]};
    double hl = sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
    if (!(hl > 0.0) || !(cl > 0.0)) return 0.0;
    for (int c = 0; c < 3; c++) h[c] /= hl;
    double vh = wv[0] * h[0] + wv[1] * h[1] + wv[2] * h[2];
    if (!(vh > 0.0)) return 0.0;
    double a2 = a * a, k = h[2] * h[2] * (a2 - 1.0) + 1.0, d = a2 / (SPT_PI * k * k);
    double lv = 0.5 * (-1.0 + sqrt(1.0 + a2 * (1.0 - cv * cv) / (cv * cv)));
    double ll = 0.5 * (-1.0 + sqrt(1.0 + a2 * (1.0 - cl * cl) / (cl * cl)));
    double e = 1.0 / eta, s2 = e * e * (1.0 - vh * vh), f = 1.0;
    if (s2 < 1.0) {
        double c2 = sqrt(1.0 - s2);
        double rs = (vh - eta * c2) / (vh + eta * c2), rp = (eta * vh - c2) / (eta * vh + c2);
        f = 0.5 * (rs * rs + rp * rp);
    }
    return f * d / ((1.0 + lv) * (1.0 + ll)) / (4.0 * cv);
}

static int check_btdf(void) {
    enum { NT = 18, NP = 16, NS = 1024, NQ = 32 };
    const double alphas[3] = {0.1, 0.3, 0.6}, cvs[3] = {1.0, 0.7, 0.3};
    int ok = 1;
    static double mc[NT * NP], mo[NT * NP], ref[NT * NP];
    /* mode 0: transmission entering eta 1.4; mode 1: reflection from inside
     * it (relative index 1 / 1.4); the direction-only column is meaningful
     * for mode 0 only */
    for (int mode = 0; mode < 2; mode++) {
    const double eta = mode ? 1.0 / 1.4 : 1.4;
    printf("  %s:\n", mode ? "reflection from inside (eta 1/1.4)" : "transmission (eta 1.4)");
    for (int ia = 0; ia < 3; ia++)
        for (int ic = 0; ic < 3; ic++) {
            double a = alphas[ia], cv = cvs[ic];
            memset(mc, 0, sizeof mc);
            memset(mo, 0, sizeof mo);
            float ns[3] = {0.0f, 0.0f, 1.0f};
            float wv[3] = {(float)sqrt(fmax(0.0, 1.0 - cv * cv)), 0.0f, (float)cv};
            double tot_mc = 0.0;
            size_t nvalid = 0;
            for (int x = 0; x < NS; x++)
                for (int y = 0; y < NS; y++) {
                    float wt[3];
                    float u1 = (x + 0.5f) / NS, u2 = (y + 0.5f) / NS;
                    float g = mode ? spt_ggx_sample((float)a, (float)eta, ns, wv, u1, u2, wt)
                                   : spt_ggx_refract((float)a, (float)eta, ns, wv, u1, u2, wt);
                    if (!(g > 0.0f)) continue;
                    double th = acos(fmin(1.0, fmax(-1.0, (mode ? 1.0 : -1.0) * (double)wt[2])));
                    double ph = atan2((double)wt[1], (double)wt[0]);
                    if (ph < 0.0) ph += 2.0 * SPT_PI;
                    int bt = (int)(th / (0.5 * SPT_PI) * NT), bp = (int)(ph / (2.0 * SPT_PI) * NP);
                    if (bt >= NT) bt = NT - 1;
                    if (bp >= NP) bp = NP - 1;
                    mc[bt * NP + bp] += g;
                    mo[bt * NP + bp] += 1.0;
                    tot_mc += g;
                    nvalid++;
                }
            for (int b = 0; b < NT * NP; b++) {
                mc[b] /= (double)NS * NS;
                mo[b] *= tot_mc / (double)NS / NS / (double)(nvalid ? nvalid : 1);
            }
            tot_mc /= (double)NS * NS;
            double tot_ref = 0.0;
            for (int bt = 0; bt < NT; bt++)
                for (int bp = 0; bp < NP; bp++) {
                    double acc = 0.0, dt = 0.5 * SPT_PI / NT / NQ, dp = 2.0 * SPT_PI / NP / NQ;
                    for (int qt = 0; qt < NQ; qt++)
                        for (int qp = 0; qp < NQ; qp++) {
                            double th = (bt * NQ + qt + 0.5) * dt, ph = (bp * NQ + qp + 0.5) * dp;
                            acc += (mode ? brdf_ref(a, eta, cv, th, ph)
                                         : btdf_ref(a, eta, cv, th, ph)) * sin(th) * dt * dp;
                        }
                    ref[bt * NP + bp] = acc;
                    tot_ref += acc;
                }
            double l1 = 0.0, l1o = 0.0;
            for (int b = 0; b < NT * NP; b++) {
                l1 += fabs(mc[b] - ref[b]);
                l1o += fabs(mo[b] - ref[b]);
            }
            l1 /= tot_ref;
            l1o /= tot_ref;
            double dtot = tot_mc / tot_ref - 1.0;
            int pass = l1 < 0.02 && fabs(dtot) < 0.005;
            ok = ok && pass;
            printf("    alpha %.1f cos_v %.1f: %s %.4f (formula %.4f, %+.2f %%), L1 %.4f",
                   a, cv, mode ? "E_in" : "T", tot_mc, tot_ref, 100.0 * dtot, l1);
            if (!mode) printf(" (direction-only sampler %.4f)", l1o);
            printf("%s\n", pass ? "" : "  FAIL");
        }
    }
    printf("check-btdf: %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

/* --check-swap: the boundary is reciprocal. Runs spt_k_shade on camera hits of
 * a boundary layer that only scatters back (br 0.9), lit by a tiny sun, and
 * compares f(v, w) with f(w, v): entry factor, exit lobe and the rough
 * reflection. Tolerance 5 standard errors plus 0.2 %. */
static double swap_eval(const SptKScene *s0, const double *v, const double *w, int n, double *se) {
    SptKScene s = *s0;
    for (int c = 0; c < 3; c++) s.sun_dir[c] = (float)w[c];
    double sum = 0.0, sq = 0.0;
    #pragma omp parallel for reduction(+ : sum, sq)
    for (int i = 0; i < n; i++) {
        SptPath p;
        memset(&p, 0, sizeof p);
        for (int j = 0; j < SPT_NLAMBDA; j++) { p.T[j] = 1.0f; p.lam[j] = 550.0f; }
        p.alive = 1u;
        p.sample = (uint32_t)i;
        SptRay r = {{0, 0, 1}, 0, {(float)-v[0], (float)-v[1], (float)-v[2]}, 1e30f}, sr;
        SptHit h = {1.0f, 0.25f, 0.25f, 0u};
        SptShadow sh;
        spt_k_shade(&s, 0u, &p, &r, &h, &sr, &sh, NULL, NULL, NULL);
        double x = sh.valid ? sh.L[0] / (w[2] * 2.0 * SPT_PI * s.sun_omc) : 0.0;
        sum += x;
        sq += x * x;
    }
    sum /= n;
    *se = sqrt(fmax(0.0, sq / n - sum * sum) / n);
    return sum;
}
static int check_swap(void) {
    static float verts[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0}, uvs[6], nrm[9];
    static float tex[4 * SPT_NB + 2 * SPT_GGX_NE], tri_light[1] = {-1.0f};
    static uint32_t mat[1];
    for (int i = 0; i < SPT_NB; i++) { tex[SPT_NB + i] = 0.9f; tex[2 * SPT_NB + i] = 1.0f; }
    const double cs[4] = {0.98, 0.6, 0.3, 0.12}, alphas[3] = {0.0, 0.1, 0.3};
    int ok = 1;
    for (int ia = 0; ia < 3; ia++) {
        SptMatK m;
        memset(&m, 0, sizeof m);
        m.sss = 1u;
        m.eta = 1.4f;
        m.alpha = (float)alphas[ia];
        m.br_off = SPT_NB;
        m.bt_wh = m.br_wh = 1u | 1u << 16;
        m.e_off = 4u * SPT_NB;
        spt_mat_boundary(&m, tex);
        SptKScene s;
        memset(&s, 0, sizeof s);
        s.verts = verts; s.uvs = uvs; s.nrm = nrm; s.mat = mat; s.mats = &m;
        s.tex = tex; s.tri_light = tri_light; s.eps = 1e-4f;
        s.spp = 1u; s.max_depth = 8u;
        s.has_sun = 1u; s.p_sun = 1.0f; s.sun_off = 2u * SPT_NB; s.sun_omc = 1e-7f;
        for (int a = 0; a < 4; a++)
            for (int b = a + 1; b < 4; b++) {
                double v[3] = {sqrt(1.0 - cs[a] * cs[a]), 0.0, cs[a]}, sw = sqrt(1.0 - cs[b] * cs[b]);
                double w[3] = {0.6 * sw, 0.8 * sw, cs[b]}, e1, e2;
                double f1 = swap_eval(&s, v, w, 1 << 20, &e1), f2 = swap_eval(&s, w, v, 1 << 20, &e2);
                int pass = fabs(f1 - f2) < 5.0 * hypot(e1, e2) + 2e-3 * f1;
                ok = ok && pass;
                printf("    alpha %.1f cos %.2f %.2f: f(v,w) %.5f f(w,v) %.5f (%+.2f %%)%s\n", alphas[ia],
                       cs[a], cs[b], f1, f2, 100.0 * (f1 / f2 - 1.0), pass ? "" : "  FAIL");
            }
    }
    printf("check-swap: %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

/* --check-exit: the direction in which light leaves a rough medium. Runs the
 * shading kernel itself (spt_k_shade) on paths that hit the boundary of a
 * lossless medium from inside, and bins the next ray of those that leave into
 * 10 equal-probability cosine cells x 8 azimuths of the lobe its pdf_bsdf
 * claims (cosine). The internal microfacet sample decides whether a path
 * leaves, so any random number it shares with the exit bounce shows up here;
 * a furnace cannot see it. Chi^2 must stay within 5 sigma of its mean, and the
 * mean weight, the exit lobe over the cosine pdf, within 2e-3 of 1. */
static int check_exit(void) {
    enum { N = 1 << 21, NC = 10, NP = 8 };
    static float verts[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0}, uvs[6], nrm[9];
    static float tex[2 * SPT_NB + 2 * SPT_GGX_NE];
    static uint32_t mat[1];
    static float tri_light[1] = {-1.0f};
    for (int i = 0; i < SPT_NB; i++) tex[SPT_NB + i] = 1.0f; /* sigma 0, then boundary 1 */
    const double alphas[3] = {0.1, 0.3, 0.6}, cvs[4] = {0.95, 0.7, 0.5, 0.2};
    int ok = 1;
    for (int ia = 0; ia < 3; ia++)
        for (int ic = 0; ic < 4; ic++) {
            SptMatK m;
            memset(&m, 0, sizeof m);
            m.sss = 1u;
            m.eta = 1.4f;
            m.alpha = (float)alphas[ia];
            m.bt_off = SPT_NB;
            m.bt_wh = m.br_wh = 1u | 1u << 16;
            m.e_off = 2u * SPT_NB;
            spt_mat_boundary(&m, tex);
            SptKScene s;
            memset(&s, 0, sizeof s);
            s.verts = verts; s.uvs = uvs; s.nrm = nrm; s.mat = mat; s.mats = &m;
            s.tex = tex; s.tri_light = tri_light; s.eps = 1e-4f; s.seed = 0u;
            s.spp = 1u; s.max_depth = 8u;
            double cv = cvs[ic], sv = sqrt(1.0 - cv * cv);
            static double cell[NC * NP];
            memset(cell, 0, sizeof cell);
            double nout = 0.0, mu = 0.0, tw = 0.0;
            #pragma omp parallel for reduction(+ : nout, mu, tw, cell[:NC * NP])
            for (int i = 0; i < N; i++) {
                SptPath p;
                memset(&p, 0, sizeof p);
                for (int j = 0; j < SPT_NLAMBDA; j++) { p.T[j] = 1.0f; p.lam[j] = 550.0f; }
                p.alive = 1u;
                p.medium = 1u;
                SptRay r = {{0, 0, -1}, 0, {(float)sv, 0, (float)cv}, 1e30f}, sr;
                SptHit h = {1.0f, 0.25f, 0.25f, 0u};
                SptShadow sh;
                p.sample = (uint32_t)i; /* pixel 0, one sample each */
                spt_k_shade(&s, 0u, &p, &r, &h, &sr, &sh, NULL, NULL, NULL);
                if (p.medium || !p.alive) continue; /* reflected back in */
                double c = r.dir[2], ph = atan2((double)r.dir[1], (double)r.dir[0]);
                if (ph < 0.0) ph += 2.0 * SPT_PI;
                int bc = (int)(c * c * NC), bp = (int)(ph / (2.0 * SPT_PI) * NP);
                if (bc >= NC) bc = NC - 1;
                if (bp >= NP) bp = NP - 1;
                cell[bc * NP + bp] += 1.0;
                nout += 1.0;
                mu += c;
                tw += p.T[0]; /* exit lobe over the cosine pdf: mean 1 */
            }
            double chi = 0.0, e = nout / (NC * NP);
            for (int b = 0; b < NC * NP; b++) chi += (cell[b] - e) * (cell[b] - e) / e;
            int dof = NC * NP - 1, pass = nout > 0.0 && chi < dof + 5.0 * sqrt(2.0 * dof) &&
                                             fabs(tw / nout - 1.0) < 2e-3;
            ok = ok && pass;
            printf("    alpha %.1f cos_i %.2f: exits %.4f, mean cos %.4f (lobe 0.6667), "
                   "chi2/dof %.2f, mean weight %.4f%s\n", alphas[ia], cv, nout / N, mu / nout, chi / dof, tw / nout,
                   pass ? "" : "  FAIL");
        }
    printf("check-exit: %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

/* LightBSDF surfaces: one vertex under a varying sky, through spt_k_shade. The
 * light-sampled part (with its MIS weight) and the bounce part (continuous and
 * mirror) must each match direct integration of the BSDF, and the albedo must
 * not exceed 1. The sun seen in a mirror is checked against its radiance. */
typedef struct { const char *name; float p[SPT_LB_N], kd; } LbCase;
static const LbCase lb_cases[] = {
    /* metal rough spec ior  B            C            coat rough ior  B            C            wave: metal, coat, orders */
    {"rough metal", {1, .5f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 0,20,1000, 0}, .8f},
    {"polished metal", {1, .1f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 0,20,1000, 0}, .8f},
    {"plastic", {0, .4f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 0,20,1000, 0}, .6f},
    {"coated diffuse", {0, .5f, 1, 1.5f, 0,0,0, 0,0,0, 1, .2f, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 0,20,1000, 0}, .6f},
    {"dispersive coat", {0, .5f, 1, 1.5f, 0,0,0, 0,0,0, 1, .3f, 1.6f,
        1.03961212f,.231792344f,1.01046945f, .00600069867f,.0200179144f,103.560653f, 0,27,1000, 0,20,1000, 0}, .6f},
    {"wave metal", {1, .3f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 1,27,2000, 0,20,1000, 0}, .9f},
    {"wave metal, all orders", {1, .3f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 1,100,2000, 0,20,1000, 1}, .9f},
    {"half wave metal", {1, .3f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, .5f,60,1500, 0,20,1000, 1}, .9f},
    {"wave coat", {0, .5f, 1, 1.5f, 0,0,0, 0,0,0, 1, .2f, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 1,30,2000, 0}, .6f},
    {"wave coat, all orders", {0, .5f, 1, 1.5f, 0,0,0, 0,0,0, 1, .2f, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 1,100,2000, 1}, .6f},
    {"brushed metal", {1, .3f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 1,27,4000, 0,20,1000, 0, 800}, .9f},
    {"brushed metal, all orders", {1, .3f, 1, 1.5f, 0,0,0, 0,0,0, 0, 0, 1.6f, 0,0,0, 0,0,0, 1,100,4000, 0,20,1000, 1, 800}, .9f},
    {"brushed coat, all orders", {0, .5f, 1, 1.5f, 0,0,0, 0,0,0, 1, .2f, 1.6f, 0,0,0, 0,0,0, 0,27,1000, 1,100,4000, 1, 0, 800}, .6f}};

static int check_lb(void) {
    enum { N = 1 << 20, EW = 8, EH = 4, OFF_ENV = 2 * SPT_NB, NR = 900, NA = 360, NQ = NR * NA };
    static float verts[9] = {-1, 0, -1, -1, 0, 3, 3, 0, -1}, uvs[6], nrm[9], cmf[SPT_NB * 3]; /* normal +y */
    static float tex[(2 + EW * EH) * SPT_NB + SPT_LB_N], cdf[EW * EH + 1];
    static uint32_t mat[1];
    static float tri_light[1] = {-1.0f};
    const int lb_off = (2 + EW * EH) * SPT_NB;
    double tot = 0.0, pre[EW * EH + 1] = {0.0};
    for (int i = 0; i < EW * EH; i++) {
        float v = 0.5f + (float)((i * 7) % 11) * 0.1f;
        for (int b = 0; b < SPT_NB; b++) tex[OFF_ENV + i * SPT_NB + b] = v;
        int y = i / EW;
        tot += v * (cos(PI_D * y / EH) - cos(PI_D * (y + 1) / EH));
        pre[i + 1] = tot;
    }
    for (int i = 0; i <= EW * EH; i++) cdf[i] = (float)(pre[i] / tot);
    for (int b = 0; b < SPT_NB; b++) tex[SPT_NB + b] = 1000.0f; /* sun */
    const double cvs[3] = {0.95, 0.5, 0.15};
    const float lam[4] = {452.0f, 551.0f, 648.0f, 452.0f};
    int ok = 1;
    for (size_t ic = 0; ic < sizeof lb_cases / sizeof lb_cases[0]; ic++)
        for (int iv = 0; iv < 3; iv++) {
            const LbCase *c = &lb_cases[ic];
            for (int b = 0; b < SPT_NB; b++) tex[b] = c->kd;
            memcpy(tex + lb_off, c->p, sizeof c->p);
            SptMatK m;
            memset(&m, 0, sizeof m);
            m.kd_w = m.kd_h = 1u;
            m.lb = (uint32_t)lb_off;
            SptKScene s;
            memset(&s, 0, sizeof s);
            s.verts = verts; s.uvs = uvs; s.nrm = nrm; s.mat = mat; s.mats = &m; s.tex = tex;
            s.tri_light = tri_light; s.eps = 1e-4f; s.spp = 1u; s.max_depth = 8u; s.lb = 1u; s.cmf = cmf;
            s.env_off = OFF_ENV; s.env_w = EW; s.env_h = EH; s.env_n = EW * EH; s.env_cdf = cdf;
            s.p_env = 1.0f;
            const int disp = c->p[SPT_LB_COAT_B] != 0.0f, nl = disp ? 1 : 3;
            const float scale = disp ? 3.0f : 1.0f;
            const double cv = cvs[iv], sv = sqrt(1.0 - cv * cv);
            const float dir[3] = {(float)(sv * 0.8), (float)-cv, (float)(sv * 0.6)};
            float l3[3] = {lam[0], disp ? lam[0] : lam[1], disp ? lam[0] : lam[2]}, k3[3] = {c->kd, c->kd, c->kd};
            const float ns[3] = {0, 1, 0};
            SptLb lb0;
            spt_lb_init(c->p, NULL, disp, k3, l3, ns, dir, NULL, &lb0);
            /* quadrature in the tangent plane, polar around the mirror direction */
            double q[2][3] = {{0}}, alb[3] = {0};
            const double x0 = -lb0.v.x, y0 = -lb0.v.y;
            #pragma omp parallel for schedule(static, 4000) reduction(+ : q[:2][:3], alb[:3])
            for (int k = 0; k < NQ; k++) {
                double a = (k % NA + 0.5) / NA * 2.0 * PI_D, b = x0 * cos(a) + y0 * sin(a);
                double rmax = -b + sqrt(fmax(0.0, b * b + 1.0 - x0 * x0 - y0 * y0)); /* to the horizon */
                double t = (k / NA + 0.5) / NR, u = t * t * (3 - 2 * t);
                double r = rmax * u * u, dr = rmax * 2 * u * 6 * t * (1 - t) / NR; /* dense at both ends */
                double x = x0 + r * cos(a), y = y0 + r * sin(a), z2 = 1.0 - x * x - y * y;
                if (!(z2 > 1e-10)) continue;
                double z = sqrt(z2), dw = r * dr * 2.0 * PI_D / NA / z;
                float wi[3], f[3];
                for (int j = 0; j < 3; j++) wi[j] = (float)(x * lb0.tx[j] + y * lb0.ty[j] + z * ns[j]);
                SptLb lb = lb0;
                double pb = spt_lb_eval_local(&lb, lb_v((float)x, (float)y, (float)z), f);
                double pl = spt_env_pdf(&s, wi), w = pl * pl / (pl * pl + pb * pb), Le = spt_env(&s, wi, 551.0f);
                for (int j = 0; j < 3; j++) {
                    q[0][j] += w * Le * f[j] * dw;
                    q[1][j] += (1.0 - w) * Le * f[j] * dw;
                    alb[j] += f[j] * dw;
                }
            }
            float mw[3] = {0}, mwi[3] = {dir[0], -dir[1], dir[2]};
            if (lbs_wave_mix(&lb0.p, lb0.w, lb0.v) > 0.0f)
                lbs_wave_terms_prepared(&lb0.p, lb0.w, lb0.v, lb_v(-lb0.v.x, -lb0.v.y, lb0.v.z), lb0.nm, 0, mw, 0,
                                        &lb0.q, &lb0.cache);
            for (int j = 0; j < 3; j++) { alb[j] += mw[j]; q[1][j] += mw[j] * spt_env(&s, mwi, 551.0f); }
            double e[2][3] = {{0}}, e2[2][3] = {{0}};
            #pragma omp parallel for reduction(+ : e[:2][:3], e2[:2][:3])
            for (int i = 0; i < N; i++) {
                SptPath p;
                memset(&p, 0, sizeof p);
                for (int j = 0; j < 4; j++) { p.T[j] = j < 3 ? 1.0f : 0.0f; p.lam[j] = lam[j]; }
                p.alive = 1u;
                p.sample = (uint32_t)i;
                SptRay r = {{0, 1, 0}, 0, {dir[0], dir[1], dir[2]}, 1e30f}, sr;
                SptHit h = {1.0f, 0.25f, 0.25f, 0u}, miss = {0, 0, 0, SPT_NO_HIT};
                SptShadow sh, sh2;
                float xyz[3] = {0}, bands[SPT_NBANDS] = {0};
                spt_k_shade(&s, 0u, &p, &r, &h, &sr, &sh, xyz, bands, NULL);
                if (p.alive) spt_k_shade(&s, 0u, &p, &r, &miss, &sr, &sh2, xyz, bands, NULL);
                for (int j = 0; j < 3; j++) {
                    double a = sh.valid ? sh.L[j] : 0.0;
                    double b = bands[(int)((lam[j] - SPT_LAMBDA0) / 5.0f)] * 5.0 / (400.0 / SPT_NLAMBDA);
                    e[0][j] += a; e2[0][j] += a * a;
                    e[1][j] += b; e2[1][j] += b * b;
                }
            }
            double worst = 0.0, amax = 0.0, rel = 0.0;
            for (int j = 0; j < nl; j++) {
                amax = fmax(amax, alb[j]);
                for (int k = 0; k < 2; k++) {
                    double mean = e[k][j] / N, se = sqrt(fmax(0.0, e2[k][j] / N - mean * mean) / N);
                    double want = scale * q[k][j], d = fabs(mean - want);
                    worst = fmax(worst, d / (5.0 * se + 2e-3 * scale * (q[0][j] + q[1][j])));
                    rel = fmax(rel, d / (scale * (q[0][j] + q[1][j])));
                }
            }
            int pass = worst < 1.0 && amax < 1.001;
            /* the sun at the mirror direction: seen by the delta bounce alone */
            if (mw[0] > 0.0f) {
                s.has_sun = 1u; s.sun_off = SPT_NB; s.sun_omc = 1e-5f; s.env_w = s.env_n = 0u; s.p_env = 0.0f;
                memcpy(s.sun_dir, mwi, sizeof mwi);
                double acc = 0.0;
                #pragma omp parallel for reduction(+ : acc)
                for (int i = 0; i < N; i++) {
                    SptPath p;
                    memset(&p, 0, sizeof p);
                    for (int j = 0; j < 4; j++) { p.T[j] = j < 3 ? 1.0f : 0.0f; p.lam[j] = lam[j]; }
                    p.alive = 1u; p.sample = (uint32_t)i;
                    SptRay r = {{0, 1, 0}, 0, {dir[0], dir[1], dir[2]}, 1e30f}, sr;
                    SptHit h = {1.0f, 0.25f, 0.25f, 0u}, miss = {0, 0, 0, SPT_NO_HIT};
                    SptShadow sh;
                    float xyz[3] = {0}, bands[SPT_NBANDS] = {0};
                    spt_k_shade(&s, 0u, &p, &r, &h, &sr, &sh, xyz, bands, NULL);
                    if (p.alive && p.mirror) spt_k_shade(&s, 0u, &p, &r, &miss, &sr, &sh, xyz, bands, NULL);
                    acc += bands[(int)((lam[0] - SPT_LAMBDA0) / 5.0f)] * 5.0 / (400.0 / SPT_NLAMBDA);
                }
                double got = acc / N / (1000.0 * mw[0]);
                if (fabs(got - 1.0) > 0.02) { pass = 0; printf("    sun in the mirror: %.4f of expected\n", got); }
            }
            ok = ok && pass;
            printf("    %-24s cos %.2f: albedo %.4f (mirror %.4f), light + bounce %.4f + %.4f, worst error %.2f %%%s\n",
                   c->name, cv, amax, mw[0], e[0][0] / N, e[1][0] / N, 100.0 * rel, pass ? "" : "  FAIL");
        }
    printf("check-lb: %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

/* The lobes of BSDF graphs (SPT_GR_LOBE): one vertex under a sky that varies over the whole sphere,
 * through spt_k_shade. The light-sampled and the bounced part against direct integration, the density
 * against 1, and the albedo. */
void spt_aniso_table(float *e); /* spt_host.c */
static int check_lobes(void) {
    enum { N = 1 << 20, EW = 8, EH = 4, NT = 1500, NP = 720 };
    static const struct { const char *name; float lobe, rough, ax, ay, lo, hi; } cases[] = {
        /* the albedo for white must lie in lo..hi */
        {"translucent", SPT_LOBE_TRANSLUCENT, .5f, 1, 1, .999f, 1.001f},
        {"sheen, Conty-Kulla", SPT_LOBE_CONTY, .3f, 1, 1, .9f, 1.1f},
        {"sheen, Conty-Kulla, rough", SPT_LOBE_CONTY, .9f, 1, 1, .9f, 1.1f},
        {"sheen, Zeltner", SPT_LOBE_ZELTNER, .3f, 1, 1, .999f, 1.001f},
        {"sheen, Zeltner, rough", SPT_LOBE_ZELTNER, .9f, 1, 1, .999f, 1.001f},
        {"anisotropic metal", SPT_LOBE_ANISO, .3f, .4f, .1f, .97f, 1.001f},
        {"anisotropic metal, equal", SPT_LOBE_ANISO, .3f, .2f, .2f, .97f, 1.001f},
        {"anisotropic metal, rough", SPT_LOBE_ANISO, .3f, .15f, .9f, .97f, 1.001f},
        {"anisotropic metal, both", SPT_LOBE_ANISO, .3f, .7f, 1.0f, .97f, 1.001f},
        {"hair", SPT_LOBE_HAIR, .05f, .1f, .1f, .995f, 1.005f},
        {"hair, rough", SPT_LOBE_HAIR, .3f, .6f, .5f, .995f, 1.005f},
        {"hair, tilted cuticle", SPT_LOBE_HAIR, .05f, .1f, .1f, .8f, 1.2f}};
    static float verts[9] = {-1, 0, -1, -1, 0, 3, 3, 0, -1}, uvs[6] = {0, 0, 1, 2, 2, -1}, nrm[9], cmf[SPT_NB * 3];
    enum { TAB = EW * EH * SPT_NB };
    static float tex[TAB + SPT_AE_N + SPT_AE_A * SPT_AE_A], cdf[EW * EH + 1], tri_light[1] = {-1.0f};
    static uint32_t mat[1];
    double tot = 0.0, pre[EW * EH + 1] = {0.0};
    for (int i = 0; i < EW * EH; i++) {
        float v = 0.5f + (float)((i * 7) % 11) * 0.1f;
        for (int b = 0; b < SPT_NB; b++) tex[i * SPT_NB + b] = v;
        tot += v * (cos(PI_D * (i / EW) / EH) - cos(PI_D * (i / EW + 1) / EH));
        pre[i + 1] = tot;
    }
    for (int i = 0; i <= EW * EH; i++) cdf[i] = (float)(pre[i] / tot);
    spt_aniso_table(tex + TAB);
    const double cvs[3] = {0.95, 0.5, 0.15};
    const float lam[4] = {452.0f, 551.0f, 648.0f, 452.0f};
    int ok = 1;
    for (size_t ic = 0; ic < sizeof cases / sizeof cases[0]; ic++)
        for (int iv = 0; iv < 3; iv++) {
            float rec[SPT_GR_N] = {0};
            rec[SPT_LB_ROUGH] = cases[ic].rough;
            rec[SPT_LB_IOR] = rec[SPT_LB_COAT_IOR] = 1.5f;
            for (int c = 0; c < 3; c++) rec[SPT_GR_BASE + c] = 1.0f;
            rec[SPT_GR_LOBE] = cases[ic].lobe;
            rec[SPT_GR_AX] = cases[ic].ax;
            rec[SPT_GR_AY] = cases[ic].ay;
            if (cases[ic].lobe == SPT_LOBE_HAIR) {
                for (int c = 0; c < 3; c++) rec[SPT_GR_HAIR_TT + c] = rec[SPT_GR_HAIR_TRT + c] = rec[SPT_GR_HAIR_T + c] = 1.0f;
                rec[SPT_LB_COAT_ROUGH] = rec[SPT_GR_AY];
                rec[SPT_GR_TDEPTH] = 2.0f * rec[SPT_GR_AX];
                rec[SPT_GR_TSCAT] = 1.5f * rec[SPT_GR_AY];
                rec[SPT_GR_HAIR_TILT] = strstr(cases[ic].name, "tilted") ? 0.52f : 0.5f;
            }
            SptMatK m;
            memset(&m, 0, sizeof m);
            m.kd_w = m.kd_h = m.g_n = 1u;
            m.lb = 1u;
            m.g_flags = SPT_GF_LOBE | SPT_GF_ANISO;
            m.e_off = TAB;
            SptKScene s;
            memset(&s, 0, sizeof s);
            s.verts = verts; s.uvs = uvs; s.nrm = nrm; s.mat = mat; s.mats = &m; s.tex = tex; s.rec = rec;
            s.tri_light = tri_light; s.eps = 1e-4f; s.spp = 1u; s.max_depth = 8u; s.lb = 1u; s.glass = 1u; s.cmf = cmf;
            s.env_w = EW; s.env_h = EH; s.env_n = EW * EH; s.env_cdf = cdf; s.p_env = 1.0f;
            const double cv = cvs[iv], sv = sqrt(1.0 - cv * cv);
            const float dir[3] = {(float)(sv * 0.8), (float)-cv, (float)(sv * 0.6)}, ns[3] = {0, 1, 0};
            const float l3[3] = {lam[0], lam[1], lam[2]}, k3[3] = {1, 1, 1};
            float du[3];
            SptLb lb;
            spt_lb_init(rec, NULL, 0, k3, l3, ns, dir, NULL, &lb);
            spt_lb_glass(&lb, rec, 0, 0);
            if (cases[ic].lobe >= SPT_LOBE_ANISO) {
                spt_tri_du(&s, 0u, du);
                spt_lb_brush(ns, du, 0.0f, lb.tx, lb.ty);
                lb.v = lb_normalize(lb_v(-spt_dot(dir, lb.tx), -spt_dot(dir, lb.ty), -spt_dot(dir, ns)));
            }
            double q0 = 0.0, q1 = 0.0, alb = 0.0, mass = 0.0;
            #pragma omp parallel for reduction(+ : q0, q1, alb, mass)
            for (int k = 0; k < 2 * NT * NP; k++) {
                double t = (k / NP + 0.5) / NT - 1.0, z = t * fabs(t), r = sqrt(1.0 - z * z); /* dense at the horizon */
                double a = (k % NP + 0.5) / NP * 2.0 * PI_D, dw = 2.0 * fabs(t) / NT * 2.0 * PI_D / NP;
                LbV l = lb_v((float)(r * cos(a)), (float)(r * sin(a)), (float)z);
                float wi[3], f[3];
                for (int j = 0; j < 3; j++) wi[j] = l.x * lb.tx[j] + l.y * lb.ty[j] + l.z * ns[j];
                double pb = spt_lobe_eval(&lb, rec, tex + TAB, l, f), pl = spt_env_pdf(&s, wi), Le = spt_env(&s, wi, 551.0f);
                double w = pl * pl / (pl * pl + pb * pb);
                q0 += w * Le * f[1] * dw;
                q1 += (1.0 - w) * Le * f[1] * dw;
                alb += f[1] * dw;
                mass += pb * dw;
            }
            double e0 = 0.0, e1 = 0.0, v0 = 0.0, v1 = 0.0;
            #pragma omp parallel for reduction(+ : e0, e1, v0, v1)
            for (int i = 0; i < N; i++) {
                SptPath p;
                memset(&p, 0, sizeof p);
                for (int j = 0; j < 4; j++) { p.T[j] = j < 3 ? 1.0f : 0.0f; p.lam[j] = lam[j]; }
                p.alive = 1u;
                p.sample = (uint32_t)i;
                SptRay r = {{0, 1, 0}, 0, {dir[0], dir[1], dir[2]}, 1e30f}, sr;
                SptHit h = {1.0f, 0.25f, 0.25f, 0u}, miss = {0, 0, 0, SPT_NO_HIT};
                SptShadow sh, sh2;
                float xyz[3] = {0}, bands[SPT_NBANDS] = {0};
                spt_k_shade(&s, 0u, &p, &r, &h, &sr, &sh, xyz, bands, NULL);
                if (p.alive) spt_k_shade(&s, 0u, &p, &r, &miss, &sr, &sh2, xyz, bands, NULL);
                double a = sh.valid ? sh.L[1] : 0.0;
                double b = bands[(int)((lam[1] - SPT_LAMBDA0) / 5.0f)] * 5.0 / (400.0 / SPT_NLAMBDA);
                e0 += a; v0 += a * a; e1 += b; v1 += b * b;
            }
            e0 /= N; e1 /= N;
            double s0 = sqrt(fmax(0.0, v0 / N - e0 * e0) / N), s1 = sqrt(fmax(0.0, v1 / N - e1 * e1) / N), tol = 2e-3 * (q0 + q1);
            double d0 = fabs(e0 - q0), d1 = fabs(e1 - q1);
            int pass = d0 < 5.0 * s0 + tol && d1 < 5.0 * s1 + tol && mass < 1.002 && mass > (cases[ic].lobe == SPT_LOBE_ANISO ? 0.5 : 0.998) &&
                       alb > cases[ic].lo && alb < cases[ic].hi;
            ok = ok && pass;
            printf("    %-26s cos %.2f: albedo %.4f, density %.4f, light + bounce %.4f + %.4f, worst error %.2f %%%s\n",
                   cases[ic].name, cv, alb, mass, e0, e1, 100.0 * fmax(d0, d1) / (q0 + q1), pass ? "" : "  FAIL");
        }
    printf("check-lobes: %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}

/* The image as linear sRGB against an RGB EXR of the same size, on 16x16 blocks:
 * RMS difference over the mean below 1 %. */
static int check_rgb(const float *xyz, int w, int h, int spp, const char *path) {
    exr_image img;
    memset(&img, 0, sizeof img);
    if (exr_load_from_file(path, NULL, &img) != EXR_SUCCESS || img.num_parts < 1 ||
        img.parts[0].width != w || img.parts[0].height != h || img.parts[0].header.num_channels != 3) {
        fprintf(stderr, "check-rgb: cannot use %s\n", path);
        return 0;
    }
    static const float M[3][3] = {{3.2404542f, -1.5371385f, -0.4985314f}, {-0.9692660f, 1.8760108f, 0.0415560f},
                                  {0.0556434f, -0.2040259f, 1.0572252f}};
    double se = 0.0, sum = 0.0, d1 = 0.0, worst = 0.0;
    int n = 0;
    for (int by = 0; by + 16 <= h; by += 16)
        for (int bx = 0; bx + 16 <= w; bx += 16, n++)
            for (int c = 0; c < 3; c++) {
                const float *ref = NULL;
                for (int k = 0; k < 3; k++)
                    if (img.parts[0].header.channels[k].name[0] == "RGB"[c]) ref = (const float *)img.parts[0].images[k];
                double a = 0.0, b = 0.0;
                for (int y = by; ref && y < by + 16; y++)
                    for (int x = bx; x < bx + 16; x++) {
                        size_t p = (size_t)y * (size_t)w + (size_t)x;
                        for (int k = 0; k < 3; k++) a += M[c][k] * xyz[p * 3 + (size_t)k] / spp / SP_YBAR_INTEGRAL / 256.0;
                        b += ref[p] / 256.0;
                    }
                se += (a - b) * (a - b);
                d1 += a - b;
                sum += b;
                worst = fmax(worst, fabs(a - b));
            }
    double mean = sum / (3 * n), rms = sqrt(se / (3 * n)) / mean;
    printf("check-rgb: block RMS %.3f %%, worst block %.3f %%, mean %+.3f %% of the mean %.4f\n", 100.0 * rms,
           100.0 * worst / mean, 100.0 * d1 / (3 * n) / mean, mean);
    exr_image_free(&img);
    return rms < 0.01;
}

static int diff_exr(const char *a, const char *b, double tol) {
    exr_spectral_image A, B;
    memset(&A, 0, sizeof A);
    memset(&B, 0, sizeof B);
    if (exr_spectral_load_from_file(a, NULL, &A) != EXR_SUCCESS ||
        exr_spectral_load_from_file(b, NULL, &B) != EXR_SUCCESS) {
        fprintf(stderr, "diff: cannot load inputs\n");
        return 2;
    }
    int ok = A.width == B.width && A.height == B.height &&
             A.num_wavelengths == B.num_wavelengths;
    if (!ok) { fprintf(stderr, "diff: size mismatch\n"); return 2; }
    size_t n = (size_t)A.width * (size_t)A.height * (size_t)A.num_wavelengths;
    size_t npix = (size_t)A.width * (size_t)A.height, badpix = 0;
    double se = 0.0, ref = 0.0, sa = 0.0, sb = 0.0;
    for (size_t i = 0; i < n; i++) {
        sa += A.stokes[0][i];
        sb += B.stokes[0][i];
        double d = (double)A.stokes[0][i] - (double)B.stokes[0][i];
        se += d * d;
        ref += (double)A.stokes[0][i] * (double)A.stokes[0][i];
    }
    for (size_t p = 0; p < npix; p++) {
        double pd = 0.0, pr = 0.0;
        for (int b = 0; b < A.num_wavelengths; b++) {
            double x = A.stokes[0][(size_t)b * npix + p], y = B.stokes[0][(size_t)b * npix + p];
            pd += (x - y) * (x - y);
            pr += x * x;
        }
        if (pd > 1e-6 * (pr + 1e-12)) badpix++;
    }
    double rel = sqrt(se / (ref > 0 ? ref : 1));
    printf("diff: rel RMSE %.3e, pixels differing (>1e-3 rel) %zu / %zu (%.3f%%), "
           "mean ratio %.5f\n", rel, badpix, npix, 100.0 * (double)badpix / (double)npix,
           sb > 0.0 ? sa / sb : 0.0);
    exr_spectral_image_free(&A);
    exr_spectral_image_free(&B);
    return rel < tol ? 0 : 1;
}

int main(int argc, char **argv) {
    int mipmaps = 0;
    if (argc == 2 && strcmp(argv[1], "--check-btdf") == 0) return check_btdf();
    if (argc == 2 && strcmp(argv[1], "--check-exit") == 0) return check_exit();
    if (argc == 2 && strcmp(argv[1], "--check-swap") == 0) return check_swap();
    if (argc == 2 && strcmp(argv[1], "--check-lb") == 0) return check_lb();
    if (argc == 2 && strcmp(argv[1], "--check-lobes") == 0) return check_lobes();
    if (argc >= 2 && strcmp(argv[1], "--check-nodes") == 0)
        return spt_check_nodes(argc > 2 ? argv[2] : "cpu", argc > 3 ? argv[3] : NULL);
    if (argc >= 2 && strcmp(argv[1], "--check-glass") == 0)
        return spt_check_glass(argc > 2 ? argv[2] : "cpu", argc > 3 ? argv[3] : NULL);
    if (argc >= 4 && strcmp(argv[1], "--check-graph") == 0)
        return spt_check_graph(argv[2], argv[3], argc > 4 ? argv[4] : "cpu", argc > 5 ? argv[5] : NULL);
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "--diff") == 0) {
        double tol = 1e-2;
        if (argc == 5) {
            char *end = NULL;
            tol = strtod(argv[4], &end);
            if (end == argv[4] || *end != '\0' || !(tol > 0.0)) {
                fprintf(stderr, "diff: invalid tolerance %s\n", argv[4]);
                return 2;
            }
        }
        return diff_exr(argv[2], argv[3], tol);
    }
    const char *obj = NULL, *camfile = NULL, *backend = "cpu", *outp = "spectral_pt";
    int check = 0, auto_exp = 0, caustics = 0;
    const char *prio[64];
    int nprio = 0;
    float gather = 2.0f;
    const char *mtlx = NULL, *envfile = NULL, *rgbref = NULL;
    VdbSpec vdb[LV_MAX];
    VdbVolumes vol;
    int nvdb = 0, depth_set = 0;
    float vram_mb = 0.0f;
    memset(&vol, 0, sizeof vol);
    Opts o = {640, 400, 16, 8, 1u, 1.0f, 0.0f, {{0, 0, 9}, {0, 0, 0}, {0, 1, 0}, 32.0f}};
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (!strcmp(a, "--cam") && more) camfile = argv[++i];
        else if (!strcmp(a, "--mtlx") && more) mtlx = argv[++i];
        else if (!strcmp(a, "--backend") && more) backend = argv[++i];
        else if (!strcmp(a, "--spp") && more) o.spp = atoi(argv[++i]);
        else if (!strcmp(a, "--w") && more) o.w = atoi(argv[++i]);
        else if (!strcmp(a, "--h") && more) o.h = atoi(argv[++i]);
        else if (!strcmp(a, "--depth") && more) { o.depth = atoi(argv[++i]); depth_set = 1; }
        else if (!strcmp(a, "--seed") && more) o.seed = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(a, "--exposure") && more) o.exposure = (float)atof(argv[++i]);
        else if (!strcmp(a, "--mipmaps")) mipmaps = 1;
        else if (!strcmp(a, "--priority") && more) {
            if (nprio < 64) prio[nprio++] = argv[++i];
            else ++i;
        }
        else if (!strcmp(a, "--clamp") && more) o.clamp = (float)atof(argv[++i]);
        else if (!strcmp(a, "--caustics") && more) caustics = atoi(argv[++i]);
        else if (!strcmp(a, "--caustic-blur") && more) gather = (float)atof(argv[++i]);
        else if (!strcmp(a, "--out") && more) outp = argv[++i];
        else if (!strcmp(a, "--check-uniform")) check = 1;
        else if (!strcmp(a, "--check-sunsky")) check = 2;
        else if (!strcmp(a, "--check-sss")) check = 3;
        else if (!strcmp(a, "--check-normals")) check = 4;
        else if (!strcmp(a, "--check-rgb") && more) rgbref = argv[++i];
        else if (!strcmp(a, "--env") && more) envfile = argv[++i];
        else if (!strcmp(a, "--auto-exposure")) auto_exp = 1;
        else if (!strcmp(a, "--vram-mb") && more) vram_mb = (float)atof(argv[++i]);
        else if (!strncmp(a, "--vdb", 5)) {
            const int k = vdb_option(argc, argv, i, vdb, &nvdb);
            if (k <= 0) { if (!k) fprintf(stderr, "unknown argument %s\n", a); return 2; }
            i += k - 1;
        }
        else if (a[0] != '-' && !obj) obj = a;
        else { fprintf(stderr, "unknown argument %s\n", a); return 2; }
    }
    if (nvdb && !depth_set) o.depth = 64;
    if ((!obj && !nvdb) || o.w <= 0 || o.h <= 0 || o.spp <= 0 || o.depth <= 0) {
        fprintf(stderr,
                "usage: spectral_pt scene.obj [--cam f] [--spp N]\n"
                "       spectral_pt scene.glb|.gltf|.obj --mtlx materials.mtlx ...\n"
                "       spectral_pt [scene] --vdb volume.vdb ... [--vram-mb MB]\n"
                "       [--backend cpu|cuda|vk|cuda-trace|vk-trace]\n"
                "       [--w W] [--h H] [--depth D] [--seed S] [--exposure E]\n"
                "       [--clamp V] [--priority material=N] [--caustics K] [--caustic-blur PIXELS] [--mipmaps] [--out prefix] [--check-uniform|--check-sunsky|--check-sss|--check-normals]\n"
                "       [--env file.env] [--auto-exposure] [--check-rgb ref.exr]\n"
                "       spectral_pt --diff a.exr b.exr [tol]\n"
                "       spectral_pt --check-btdf|--check-exit|--check-swap|--check-lb|--check-lobes\n"
                "       spectral_pt --check-glass [backend [furnace|plate|media|prism|vertex|film|phase]]\n"
                "       spectral_pt --check-nodes [backend [dump]]\n"
                "       spectral_pt --check-graph geometry materials.mtlx [backend [dump]]\n");
        fputs(vdb_usage, stderr);
        fputs("  --vram-mb <MB>         memory for the render (default 1536 with --backend cuda); grids that do not\n"
              "                         fit are stored in 16 or 8 bits, then at half the resolution\n", stderr);
        return 2;
    }
    char cambuf[4096];
    if (!camfile) {
        /* default: <scene>.cam next to the OBJ */
        snprintf(cambuf, sizeof cambuf, "%s", obj ? obj : "");
        char *dot = strrchr(cambuf, '.');
        if (dot && (size_t)(dot - cambuf) + 5 < sizeof cambuf) strcpy(dot, ".cam");
        camfile = cambuf;
        if (!spt_camera_load(camfile, &o.cam)) camfile = NULL;
    } else if (!spt_camera_load(camfile, &o.cam)) {
        fprintf(stderr, "%s: cannot read camera\n", camfile);
        return 1;
    }

    SptScene scene;
    char err[512] = "";
    spt_graph_mipmaps(mipmaps);
    if (nvdb) {
        const int cuda = !strcmp(backend, "cuda"), gpu = cuda || !strcmp(backend, "vk");
        if (strcmp(backend, "cpu") && !gpu) { fprintf(stderr, "--vdb: only --backend cpu, cuda and vk\n"); return 2; }
        if (caustics > 0) { fprintf(stderr, "--caustics does not go through volumes: ignored\n"); caustics = 0; }
        if (gpu && !(vram_mb > 0.0f)) vram_mb = 1536.0f;
        /* the rest of the render: per pixel paths, rays, hits, records and results; 200 MB for a CUDA context */
        const double fixed = (double)o.w * o.h * (sizeof(SptPath) + sizeof(SptShadow) + 2 * sizeof(SptRay) + sizeof(SptHit) + 1 +
                             (3 + SPT_NBANDS + 1 + (mtlx ? SPT_GR_N : 0)) * 4) / 1048576.0 + (cuda ? 200.0 : 0.0);
        if (vram_mb > 0.0f && fixed + 1.0 > vram_mb) {
            fprintf(stderr, "--vram-mb: a %dx%d image alone takes %.0f MB\n", o.w, o.h, fixed);
            return 1;
        }
        if (vdb_volumes_load(&vol, vdb, nvdb, vram_mb > 0.0f ? (size_t)((vram_mb - fixed) * 1048576.0) : 0)) return 1;
        vol.lv.bb = NULL; /* the spectrum, not its colour */
        if (!camfile) { /* from the front, the whole volume in view */
            float r = 0.0f;
            for (int c = 0; c < 3; c++) {
                o.cam.target[c] = o.cam.eye[c] = 0.5f * (vol.bmin[c] + vol.bmax[c]);
                r += (vol.bmax[c] - vol.bmin[c]) * (vol.bmax[c] - vol.bmin[c]);
            }
            o.cam.eye[2] += 0.5f * sqrtf(r) / sinf(o.cam.fov_deg * SPT_PI / 360.0f);
        }
        printf("volumes: %.1f MB of grids, %.0f MB with the image\n", (double)vol.bytes / 1048576.0, fixed + (double)vol.bytes / 1048576.0);
    }
    if (!(!obj ? spt_scene_empty(vol.bmin, &scene, err, sizeof err) : mtlx ? spt_scene_load_mtlx(obj, mtlx, &scene, err, sizeof err)
               : spt_scene_load(obj, &scene, err, sizeof err))) {
        fprintf(stderr, "error: %s\n", err);
        return 1;
    }
    {   /* environment: --env, else <scene>.env next to the OBJ if present */
        char envbuf[4096];
        const char *ep = envfile;
        if (!ep) {
            snprintf(envbuf, sizeof envbuf, "%s", obj ? obj : "");
            char *dot = strrchr(envbuf, '.');
            if (dot && (size_t)(dot - envbuf) + 5 < sizeof envbuf) strcpy(dot, ".env");
            FILE *t = fopen(envbuf, "r");
            if (t) { fclose(t); ep = envbuf; }
        }
        if (ep && !spt_env_load(ep, &scene, err, sizeof err)) {
            fprintf(stderr, "error: %s\n", err);
            spt_scene_free(&scene);
            return 1;
        }
        if (ep) printf("environment: %s (sky %dx%d%s)\n", ep, scene.env.w, scene.env.h,
                       scene.sun.data ? ", sun" : "");
    }
    scene.caustics = caustics;
    scene.volumes = nvdb;
    scene.gather = gather > 0.0f ? gather : 0.0f;
    SptRenderer *rr = NULL;
    if (!strcmp(backend, "cpu")) rr = spt_renderer_host(spt_tracer_cpu(&scene));
    else if (!strcmp(backend, "cuda")) rr = spt_renderer_cuda(&scene);
    else if (!strcmp(backend, "vk")) rr = spt_renderer_vk(&scene);
    else if (!strcmp(backend, "cuda-trace")) rr = spt_renderer_host(spt_tracer_cuda(&scene));
    else if (!strcmp(backend, "vk-trace")) rr = spt_renderer_host(spt_tracer_vk(&scene));
    SptKHost kh;
    for (int i = 0; i < nprio; i++) { /* --priority material=N */
        const char *eq = strrchr(prio[i], '=');
        int found = 0, v = eq ? atoi(eq + 1) : -1;
        for (size_t k = 0; eq && v >= 0 && v <= 255 && k < scene.nmats; k++)
            if (strlen(scene.mats[k].name) == (size_t)(eq - prio[i]) &&
                !strncmp(scene.mats[k].name, prio[i], (size_t)(eq - prio[i]))) {
                scene.mats[k].priority = v;
                found = 1;
            }
        if (!found) fprintf(stderr, "warning: --priority %s: no such material, or not 0..255\n", prio[i]);
    }
    if (!rr || !spt_khost_build(&scene, &o.cam, (uint32_t)o.w, (uint32_t)o.h, o.seed, &kh)) {
        fprintf(stderr, "backend '%s' unavailable (not built or no device)\n", backend);
        if (rr) rr->destroy(rr);
        spt_scene_free(&scene);
        return 1;
    }
    if (nvdb) spt_khost_volumes(&kh, &vol);
    kh.k.clamp = o.clamp > 0.0f ? o.clamp : 0.0f;
    if (mipmaps) {
        kh.k.cone_b = 1.0f / sqrtf((float)o.spp);
        kh.k.cone_px = 2.0f * kh.k.cam.tan_h / (float)o.h * kh.k.cone_b;
    }
    if (caustics > 0 && !kh.k.caustics) printf("--caustics: no thick glass or mirror, or no lamp or sun: nothing to do\n");
    printf("scene: %zu triangles, %zu materials, %zu emissive triangles; backend %s (%s)\n",
           scene.ntris, scene.nmats, scene.nlights, backend, rr->name);

    size_t npix = (size_t)o.w * (size_t)o.h;
    float *xyz = (float *)calloc(npix * 3, sizeof(float));
    float *bands = (float *)calloc(npix * NBANDS, sizeof(float));
    int32_t *pm = (int32_t *)malloc(npix * sizeof(int32_t));
    for (size_t i = 0; i < npix; i++) pm[i] = -1;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!rr->render(rr, &kh, o.spp, o.depth, xyz, bands, pm)) {
        fprintf(stderr, "render failed on backend %s\n", backend);
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (double)(t1.tv_nsec - t0.tv_nsec);
    printf("rendered %dx%d, %d spp, depth %d in %.2f s\n", o.w, o.h, o.spp, o.depth, secs);

    char path[4096];
    snprintf(path, sizeof path, "%s.exr", outp);
    int ok = write_exr(path, bands, o.w, o.h, o.spp);
    printf("%s %s\n", ok ? "wrote" : "FAILED to write", path);
    if (auto_exp) {   /* mean Y of the image -> 0.18, emitters seen directly excluded */
        double ysum = 0.0;
        size_t ny = 0;
        for (size_t i = 0; i < npix; i++) {
            if (pm[i] >= 0 && scene.mats[pm[i]].emissive) continue;
            ysum += xyz[i * 3 + 1];
            ny++;
        }
        double ymean = ny ? ysum / (double)ny / o.spp / SP_YBAR_INTEGRAL : 0.0;
        if (ymean > 0.0) o.exposure = (float)(0.18 / ymean);
        printf("auto exposure: %.4g\n", o.exposure);
    }
    if (rr->notes[0])
        fprintf(stderr, "note: %u pixels had paths inside more than %d media at once; the rest were left out\n", rr->notes[0], SPT_MED_MAX);
    if (rr->notes[1])
        fprintf(stderr, "note: a thin film was left out where its glass meets other glass (%u pixels)\n", rr->notes[1]);
    if (rr->notes[2])
        fprintf(stderr, "note: glass meshes of the same priority cross (%u pixels); give one a higher --priority\n",
                rr->notes[2]);
    snprintf(path, sizeof path, "%s.ppm", outp);
    ok = write_ppm(path, xyz, o.w, o.h, o.spp, o.exposure) && ok;
    printf("%s %s\n", ok ? "wrote" : "FAILED to write", path);
    int rc = ok ? 0 : 1;
    if (check == 1 && !check_uniform(&scene, bands, pm, o.w, o.h, o.spp)) rc = 1;
    if (check == 2 && !check_sunsky(&scene, bands, pm, o.w, o.h, o.spp)) rc = 1;
    if (check == 3 && !check_sss(&scene, bands, pm, o.w, o.h, o.spp)) rc = 1;
    if (check == 4 && !check_normals(&scene, &o.cam, bands, pm, o.w, o.h, o.spp)) rc = 1;
    if (rgbref && !check_rgb(xyz, o.w, o.h, o.spp, rgbref)) rc = 1;
    rr->destroy(rr);
    spt_khost_free(&kh);
    spt_scene_free(&scene);
    if (nvdb) vdb_volumes_free(&vol);
    free(xyz); free(bands); free(pm);
    return rc;
}
