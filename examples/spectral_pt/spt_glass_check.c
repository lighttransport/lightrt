/* spt_glass_check.c - glass in the shading kernels against closed forms:
 *   furnace   lossless closed glass under a constant sky returns the sky
 *   plate     a coloured slab against the interreflection series, per band
 *   prism     mean exit direction per wavelength against Snell's law
 *   vertex    one vertex under a varying sky: light sampling plus bounce
 *             against bounce rays alone, and thin glass, both sides, against
 *             direct integration
 *   media     the nested-glass media stack against the Lean model's sequences
 * Furnace and plate run on any backend, media on CPU and CUDA; the others call
 * the kernel on the CPU. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mtlxrender/dispersion.h"
#include "spt_graph_build.h"
#include "spt_kernel.h"
#include "spt_media_check.h"
#include "spt_mtlx.h"

#define PI_D 3.14159265358979323846

typedef struct { float rough, ior, depth, coat; const char *colour; int thin; const float *sellmeier; } Glass;

static void tri(SptScene *s, const double p[3][3], const double (*n)[3]) {
    size_t t = s->ntris++;
    s->verts = (float *)realloc(s->verts, s->ntris * 9 * sizeof(float));
    s->nrm = (float *)realloc(s->nrm, s->ntris * 9 * sizeof(float));
    for (int k = 0; k < 9; k++) {
        s->verts[9 * t + (size_t)k] = (float)p[k / 3][k % 3];
        s->nrm[9 * t + (size_t)k] = n ? (float)n[k / 3][k % 3] : 0.0f;
    }
}
static void quad(SptScene *s, const double a[3], const double b[3], const double c[3], const double d[3]) {
    double p[2][3][3];
    for (int k = 0; k < 3; k++) {
        p[0][0][k] = p[1][0][k] = a[k];
        p[0][1][k] = b[k]; p[0][2][k] = p[1][1][k] = c[k];
        p[1][2][k] = d[k];
    }
    tri(s, (const double (*)[3])p[0], NULL);
    tri(s, (const double (*)[3])p[1], NULL);
}
/* a cross-section in xy, counterclockwise, extruded over |z| <= h, wound outwards */
static void extrude(SptScene *s, const double (*xy)[2], int n, double h) {
    double lo[8][3], hi[8][3];
    for (int i = 0; i < n; i++) {
        lo[i][0] = hi[i][0] = xy[i][0]; lo[i][1] = hi[i][1] = xy[i][1];
        lo[i][2] = -h; hi[i][2] = h;
    }
    for (int i = 0; i < n; i++) quad(s, lo[i], lo[(i + 1) % n], hi[(i + 1) % n], hi[i]);
    for (int i = 1; i + 1 < n; i++) {
        double a[3][3], b[3][3];
        memcpy(a[0], hi[0], 24); memcpy(a[1], hi[i], 24); memcpy(a[2], hi[i + 1], 24);
        memcpy(b[0], lo[0], 24); memcpy(b[1], lo[i + 1], 24); memcpy(b[2], lo[i], 24);
        tri(s, (const double (*)[3])a, NULL);
        tri(s, (const double (*)[3])b, NULL);
    }
}
static void sphere(SptScene *s, int lat, int lon, int smooth) {
    for (int i = 0; i < lat; i++)
        for (int j = 0; j < lon; j++) {
            double c[4][3];
            for (int k = 0; k < 4; k++) {
                double th = PI_D * (i + (k == 1 || k == 2)) / lat, ph = 2 * PI_D * (j + (k >= 2)) / lon;
                c[k][0] = sin(th) * cos(ph); c[k][1] = cos(th); c[k][2] = sin(th) * sin(ph);
            }
            const double a[3][3] = {{c[0][0], c[0][1], c[0][2]}, {c[2][0], c[2][1], c[2][2]}, {c[1][0], c[1][1], c[1][2]}};
            const double b[3][3] = {{c[0][0], c[0][1], c[0][2]}, {c[3][0], c[3][1], c[3][2]}, {c[2][0], c[2][1], c[2][2]}};
            if (i < lat - 1) tri(s, a, smooth ? a : NULL);
            if (i > 0) tri(s, b, smooth ? b : NULL);
        }
}

static int finish(SptScene *s, const Glass *g) {
    char err[400] = "";
    s->nmats = 1;
    s->mats = (SptMaterial *)calloc(1, sizeof(SptMaterial));
    s->uvs = (float *)calloc(s->ntris * 6, sizeof(float));
    s->mat = (uint32_t *)calloc(s->ntris, sizeof(uint32_t));
    SptMaterial *m = s->mats;
    snprintf(m->name, sizeof m->name, "glass");
    float *kd = (float *)calloc(SPT_NB, sizeof(float)), *sky = (float *)malloc(SPT_NB * sizeof(float));
    for (int b = 0; b < SPT_NB; b++) sky[b] = 1.0f;
    m->kd.w = m->kd.h = s->env.w = s->env.h = 1;
    m->kd.data = kd;
    s->env.data = sky;
    SptGraph *gr = spt_graph_new(s, NULL);
    spt_graph_begin(gr, NULL);
    float *r = m->rec0;
    r[SPT_GR_BASEW] = r[SPT_LB_SPEC] = r[SPT_GR_TRANS] = 1.0f;
    for (int c = 0; c < 3; c++) r[SPT_GR_COATC + c] = 1.0f;
    r[SPT_LB_IOR] = g->ior; r[SPT_LB_ROUGH] = g->rough; r[SPT_LB_COAT_IOR] = 1.6f; r[SPT_GR_TDEPTH] = g->depth;
    r[SPT_LB_COAT] = g->coat;
    if (g->sellmeier) memcpy(r + SPT_LB_B, g->sellmeier, 6 * sizeof(float));
    int ok = spt_graph_glass(gr, g->colour, g->thin, err, sizeof err) && spt_graph_finish(gr, m, err, sizeof err);
    m->g_flags |= SPT_GF_KD;
    spt_graph_free(gr);
    ok = ok && spt_scene_finish(s, err, sizeof err);
    if (!ok) fprintf(stderr, "check-glass: %s\n", err);
    return ok;
}

/* mean band radiance over the pixels that see the glass */
static int render(const char *backend, const SptScene *s, const SptCamera *cam, int w, int spp, int depth,
                  double mean[SPT_NBANDS]) {
    SptRenderer *r = !strcmp(backend, "cpu") ? spt_renderer_host(spt_tracer_cpu(s))
                     : !strcmp(backend, "cuda") ? spt_renderer_cuda(s) : spt_renderer_vk(s);
    SptKHost kh;
    if (!r || !spt_khost_build(s, cam, (uint32_t)w, (uint32_t)w, 1u, &kh)) {
        fprintf(stderr, "backend '%s' unavailable\n", backend);
        if (r) r->destroy(r);
        return 0;
    }
    size_t n = (size_t)w * (size_t)w, cnt = 0;
    float *xyz = (float *)calloc(n * 3, sizeof(float)), *bands = (float *)calloc(n * SPT_NBANDS, sizeof(float));
    int32_t *pm = (int32_t *)malloc(n * sizeof(int32_t));
    for (size_t i = 0; i < n; i++) pm[i] = -1;
    int ok = r->render(r, &kh, spp, depth, xyz, bands, pm);
    memset(mean, 0, SPT_NBANDS * sizeof(double));
    for (size_t i = 0; ok && i < n; i++) {
        size_t x = i % (size_t)w, y = i / (size_t)w; /* pixels wholly on the object */
        if (!x || !y || x + 1 == (size_t)w || y + 1 == (size_t)w) continue;
        if (pm[i] < 0 || pm[i - 1] < 0 || pm[i + 1] < 0 || pm[i - (size_t)w] < 0 || pm[i + (size_t)w] < 0) continue;
        for (int b = 0; b < SPT_NBANDS; b++) mean[b] += bands[i * SPT_NBANDS + (size_t)b];
        cnt++;
    }
    for (int b = 0; b < SPT_NBANDS; b++) mean[b] /= (double)(cnt ? cnt : 1) * spp;
    r->destroy(r);
    spt_khost_free(&kh);
    free(xyz); free(bands); free(pm);
    return ok && cnt > 0;
}

static const double box[4][2] = {{-.7, -.6}, {.7, -.6}, {.7, .6}, {-.7, .6}};

static int furnace(const char *backend) {
    static const struct { const char *name; int shape; Glass g; double tol; } C[] = {
        {"sphere, facets, smooth", 0, {0, 1.5f, 0, 0, "1", 0, 0}, .005}, {"sphere, facets, rough", 0, {.5f, 1.5f, 0, 0, "1", 0, 0}, .005},
        {"sphere, normals, smooth", 1, {0, 1.5f, 0, 0, "1", 0, 0}, .005}, {"sphere, normals, rough", 1, {.5f, 1.5f, 0, 0, "1", 0, 0}, .005},
        {"cube, smooth", 2, {0, 1.5f, 0, 0, "1", 0, 0}, .005}, {"cube, rough, ior 2", 2, {.8f, 2.0f, 0, 0, "1", 0, 0}, .005},
        {"cube, clear at a depth", 2, {.2f, 1.5f, .3f, 0, "1", 0, 0}, .005},
        {"thin sphere, smooth", 0, {0, 1.5f, 0, 0, "1", 1, 0}, .005}, {"thin cube, smooth", 2, {0, 1.5f, 0, 0, "1", 1, 0}, .005}};
    const SptCamera cam = {{1.5f, 1.8f, 3.2f}, {0, 0, 0}, {0, 1, 0}, 30.0f};
    int ok = 1;
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
        SptScene s;
        memset(&s, 0, sizeof s);
        if (C[i].shape < 2) sphere(&s, 24, 48, C[i].shape);
        else extrude(&s, box, 4, .5);
        double m[SPT_NBANDS], y = 0.0;
        if (!finish(&s, &C[i].g) || !render(backend, &s, &cam, 32, 128, 64, m)) { spt_scene_free(&s); return 0; }
        for (int b = 0; b < SPT_NBANDS; b++) y += m[b] / SPT_NBANDS;
        int pass = fabs(y - 1.0) < C[i].tol;
        printf("    furnace, %-26s %.4f%s\n", C[i].name, y, pass ? "" : "  FAIL");
        ok &= pass;
        spt_scene_free(&s);
    }
    return ok;
}

static int plate(const char *backend) {
    static const double slab[4][2] = {{-30, -.25}, {30, -.25}, {30, .25}, {-30, .25}};
    const SptCamera cam = {{0, 10, 0}, {0, 0, 0}, {0, 0, 1}, 2.0f};
    const Glass g = {0, 1.5f, 1.0f, 0, "380:0.01, 780:1", 0, 0};
    SptScene s;
    memset(&s, 0, sizeof s);
    extrude(&s, slab, 4, 30);
    double m[SPT_NBANDS], worst = 0.0;
    int ok = finish(&s, &g) && render(backend, &s, &cam, 32, 1024, 32, m);
    for (int b = 0; ok && b + 5 <= SPT_NBANDS; b += 5) { /* 25 nm */
        double want = 0.0, got = 0.0;
        for (int k = 0; k < 50; k++) {
            double x = (b + (k + .5) / 10) * 5 / 400, t = pow(.01 + .99 * x, .5), F = .04;
            want += (F + (1 - F) * (1 - F) * t * (1 + F * t) / (1 - F * F * t * t)) / 50;
        }
        for (int k = 0; k < 5; k++) got += m[b + k] / 5;
        worst = fmax(worst, fabs(got / want - 1));
    }
    printf("    plate, transmittance 0.10 to 1.00, 25 nm bands: largest error %.2f %%\n", 100 * worst);
    spt_scene_free(&s);
    return ok && worst < .01;
}

static int prism(void) {
    enum { N = 200000 };
    const double apex = 30.0 * PI_D / 180.0; /* right face tilted by the apex angle */
    const double xy[3][2] = {{0, -1}, {2 * tan(apex), -1}, {0, 1}};
    float bc[6] = {0};
    if (!lb_sellmeier_from_abbe(1.6, 25.0, bc, bc + 3)) return 0;
    const Glass g = {0, 1.5f, 0, 0, "1", 0, bc};
    SptScene s;
    SptKHost kh;
    const SptCamera cam = {{-3, 0, 0}, {0, 0, 0}, {0, 1, 0}, 10.0f};
    memset(&s, 0, sizeof s);
    extrude(&s, xy, 3, 1);
    if (!finish(&s, &g) || !spt_khost_build(&s, &cam, 1u, 1u, 3u, &kh)) return 0;
    kh.k.spp = 1u; kh.k.max_depth = 64u;
    int ok = 1;
    double dev[3];
    for (int w = 0; w < 3; w++) {
        const float nm = w == 0 ? 420.0f : w == 1 ? 550.0f : 700.0f;
        double sum[3] = {0, 0, 0};
        long cnt = 0;
        #pragma omp parallel for reduction(+ : sum[:3], cnt)
        for (int i = 0; i < N; i++) {
            SptPath p;
            memset(&p, 0, sizeof p);
            for (int j = 0; j < 4; j++) { p.T[j] = j < 3 ? 1.0f : 0.0f; p.lam[j] = nm; }
            p.alive = 1u; p.sample = (uint32_t)i;
            SptRay r = {{-3, 0, 0}, 0, {1, 0, 0}, 1e30f}, sr;
            SptShadow sh;
            float xyz[3], bands[SPT_NBANDS], rec[SPT_GR_N + SPT_MED_N] = {0}; /* and the media stack */
            SptKScene k = kh.k;
            k.rec = rec;
            int v = 0;
            for (; v < 3 && p.alive; v++) {
                lrt_ray q; lrt_hit lh; SptHit h = {0, 0, 0, SPT_NO_HIT};
                memcpy(&q, &r, sizeof q);
                if (lrt_tri_intersect1(s.bvh, &q, &lh)) memcpy(&h, &lh, sizeof h);
                if (h.prim_id == SPT_NO_HIT) break;
                spt_k_graph(&k, 0u, &p, &r, &h);
                spt_k_shade(&k, 0u, &p, &r, &h, &sr, &sh, xyz, bands, NULL);
            }
            if (v == 2 && p.alive && r.dir[0] > 0) { for (int c = 0; c < 3; c++) sum[c] += r.dir[c]; cnt++; }
        }
        double l2 = (double)nm * nm * 1e-6, n = sqrt(1 + bc[0] * l2 / (l2 - bc[3]));
        double want = asin(n * sin(apex)) - apex, got = atan2(-sum[1], sum[0]); /* towards the base */
        dev[w] = want;
        int pass = cnt > N / 2 && fabs(got - want) < .1 * PI_D / 180;
        printf("    prism, %.0f nm: index %.4f, deviation %.3f deg, Snell %.3f deg%s\n", nm, n, got * 180 / PI_D,
               want * 180 / PI_D, pass ? "" : "  FAIL");
        ok &= pass;
    }
    ok &= dev[0] - dev[2] > PI_D / 180;
    spt_khost_free(&kh);
    spt_scene_free(&s);
    return ok;
}

static int vertex(void) {
    enum { N = 1 << 18, EW = 8, EH = 4, NR = 900, NA = 360, NQ = NR * NA };
    static const struct { const char *name; Glass g; } C[] = {
        {"thin, rough", {.5f, 1.5f, 0, 0, "0.9 0.6 0.3", 1, 0}}, {"thin, polished", {.1f, 1.5f, 0, 0, "0.9 0.6 0.3", 1, 0}},
        {"thin, coated", {.4f, 1.5f, 0, 1, "0.9 0.6 0.3", 1, 0}},
        {"thick, rough", {.5f, 1.5f, 0, 0, "0.9 0.6 0.3", 0, 0}}, {"thick, polished", {.15f, 1.5f, 0, 0, "1", 0, 0}},
        {"thick, coated", {.4f, 1.5f, 0, 1, "1", 0, 0}}};
    int ok = 1;
    for (size_t ic = 0; ic < sizeof C / sizeof C[0]; ic++)
        for (int iv = 0; iv < 4; iv++) {
            const int thin = C[ic].g.thin, inside = iv >= 2;
            const double cv = iv % 2 ? .3 : .85, sv = sqrt(1 - cv * cv);
            SptScene s;
            SptKHost kh;
            memset(&s, 0, sizeof s);
            const double p[3][3] = {{-1, 0, -1}, {-1, 0, 3}, {3, 0, -1}}; /* normal +y */
            tri(&s, p, NULL);
            const SptCamera cam = {{0, 1, 0}, {0, 0, 0}, {0, 0, 1}, 10.0f};
            if (!finish(&s, &C[ic].g)) return 0;
            free(s.env.data);
            s.env.w = EW; s.env.h = EH;
            s.env.data = (float *)malloc(EW * EH * SPT_NB * sizeof(float));
            for (int i = 0; i < EW * EH; i++)
                for (int b = 0; b < SPT_NB; b++) s.env.data[i * SPT_NB + b] = .3f + (float)((i * 7) % 11) * .15f;
            if (!spt_khost_build(&s, &cam, 1u, 1u, 5u, &kh)) return 0;
            kh.k.spp = 1u; kh.k.max_depth = 8u;
            const float dir[3] = {(float)(sv * .8), (float)(inside ? cv : -cv), (float)(sv * .6)};
            const float lam[4] = {452, 551, 648, 452};
            double e[2][2][3] = {{{0}}}, e2[2][3] = {{0}}; /* [light sampling on][light, bounce] */
            for (int on = 0; on < 2; on++) {
                SptKScene k0 = kh.k;
                if (!on) { k0.env_n = 0u; k0.p_env = 0.0f; }
                double a[2][3] = {{0}}, sq[3] = {0};
                #pragma omp parallel for reduction(+ : a[:2][:3], sq[:3])
                for (int i = 0; i < N; i++) {
                    SptPath q;
                    memset(&q, 0, sizeof q);
                    for (int j = 0; j < 4; j++) { q.T[j] = j < 3 ? 1.0f : 0.0f; q.lam[j] = lam[j]; }
                    q.alive = 1u; q.sample = (uint32_t)i;
                    SptRay r = {{0, inside ? -1.0f : 1.0f, 0}, 0, {dir[0], dir[1], dir[2]}, 1e30f}, sr;
                    SptHit h = {1, .25f, .25f, 0u}, miss = {0, 0, 0, SPT_NO_HIT};
                    SptShadow sh, sh2;
                    float xyz[3] = {0}, bands[SPT_NBANDS] = {0}, rec[SPT_GR_N + SPT_MED_N] = {0};
                    SptKScene k = k0;
                    k.rec = rec;
                    spt_k_graph(&k, 0u, &q, &r, &h);
                    spt_k_shade(&k, 0u, &q, &r, &h, &sr, &sh, xyz, bands, NULL);
                    q.sigma[0] = q.sigma[1] = q.sigma[2] = 0.0f;
                    if (q.alive) spt_k_shade(&k, 0u, &q, &r, &miss, &sr, &sh2, xyz, bands, NULL);
                    for (int j = 0; j < 3; j++) {
                        double x = sh.valid ? sh.L[j] : 0.0;
                        double y = bands[(int)((lam[j] - SPT_LAMBDA0) / 5.0f)] * 5.0 / (400.0 / SPT_NLAMBDA);
                        a[0][j] += x; a[1][j] += y; sq[j] += (x + y) * (x + y);
                    }
                }
                for (int j = 0; j < 3; j++) {
                    e[on][0][j] = a[0][j] / N; e[on][1][j] = a[1][j] / N;
                    double t = e[on][0][j] + e[on][1][j];
                    e2[on][j] = fmax(0.0, sq[j] / N - t * t) / N;
                }
            }
            double z = 0.0, rel = 0.0, q[2][3] = {{0}}, qrel = 0.0;
            for (int j = 0; j < 3; j++) {
                double a = e[0][0][j] + e[0][1][j], b = e[1][0][j] + e[1][1][j], d = fabs(a - b);
                z = fmax(z, d / (5 * sqrt(e2[0][j] + e2[1][j]) + 1e-3 * a));
                rel = fmax(rel, d / a);
            }
            if (thin) {
                float rec[SPT_GR_N + SPT_MED_N] = {0};
                SptPath pt;
                memset(&pt, 0, sizeof pt);
                pt.alive = 1u;
                for (int j = 0; j < 4; j++) pt.lam[j] = lam[j];
                SptRay r = {{0, 1, 0}, 0, {dir[0], dir[1], dir[2]}, 1e30f};
                SptHit h = {1, .25f, .25f, 0u};
                SptKScene k = kh.k;
                k.rec = rec;
                spt_k_graph(&k, 0u, &pt, &r, &h);
                const float ns[3] = {0, inside ? -1.0f : 1.0f, 0}, kd[3] = {0, 0, 0};
                SptLb lb;
                spt_lb_init(rec, rec, 0, kd, lam, ns, dir, NULL, &lb);
                spt_lb_glass(&lb, rec, 0, 1);
                const double x0 = -lb.v.x, y0 = -lb.v.y;
                #pragma omp parallel for schedule(static, 4000) reduction(+ : q[:2][:3])
                for (int m = 0; m < 2 * NQ; m++) {
                    int kk = m / 2;
                    double a = (kk % NA + .5) / NA * 2 * PI_D, b = x0 * cos(a) + y0 * sin(a);
                    double rmax = -b + sqrt(fmax(0.0, b * b + 1 - x0 * x0 - y0 * y0));
                    double t = (kk / NA + .5) / NR, u = t * t * (3 - 2 * t);
                    double rr = rmax * u * u, dr = rmax * 2 * u * 6 * t * (1 - t) / NR;
                    double x = x0 + rr * cos(a), y = y0 + rr * sin(a), z2 = 1 - x * x - y * y;
                    if (!(z2 > 1e-10)) continue;
                    double zz = sqrt(z2) * (m & 1 ? -1 : 1), dw = rr * dr * 2 * PI_D / NA / fabs(zz);
                    float wi[3], f[3];
                    for (int j = 0; j < 3; j++) wi[j] = (float)(x * lb.tx[j] + y * lb.ty[j] + zz * ns[j]);
                    double pb = spt_lb_glass_eval(&lb, 0, lb_v((float)x, (float)y, (float)zz), f);
                    double pl = kh.k.p_env * spt_env_pdf(&k, wi), w = pl * pl / (pl * pl + pb * pb);
                    double Le = spt_env(&k, wi, 551.0f);
                    for (int j = 0; j < 3; j++) { q[0][j] += w * Le * f[j] * dw; q[1][j] += (1 - w) * Le * f[j] * dw; }
                }
                for (int j = 0; j < 3; j++)
                    for (int part = 0; part < 2; part++) {
                        double tot = q[0][j] + q[1][j], d = fabs(e[1][part][j] - q[part][j]);
                        qrel = fmax(qrel, d / tot);
                        z = fmax(z, d / (5 * sqrt(e2[1][j]) + 2e-3 * tot));
                    }
            }
            int pass = z < 1 && rel < .01 && qrel < .005;
            printf("    vertex, %-15s cos %.2f %-7s light %.4f + bounce %.4f, bounce alone %.4f, differs %.2f %%",
                   C[ic].name, cv, inside ? "inside:" : "above:", e[1][0][0], e[1][1][0], e[0][1][0],
                   100 * rel);
            if (thin) printf(", from integration %.2f %%", 100 * qrel);
            printf("%s\n", pass ? "" : "  FAIL");
            ok &= pass;
            spt_khost_free(&kh);
            spt_scene_free(&s);
        }
    return ok;
}

/* part: furnace, plate, prism or vertex; NULL for all */
static const SptMedEv med_ev[] = {
#define MED_EV(mat, inside, sent, left, outer, through, crossed, stack, top) \
    {mat, inside, sent, left, outer, through, crossed, stack, top},
#include "generated/nested_media.inc"
#undef MED_EV
};
static const SptMedSeq med_seq[] = {
#define MED_SEQ(first, count, p0, p1, p2) {first, count, {p0, p1, p2}},
#include "generated/nested_media.inc"
#undef MED_SEQ
};
static const SptAbsorbEv absorb_ev[] = {
#define MEDA_EV(p0, p1, p2, n, e0, e1, e2, e3, hit, inside, colour, total, a0, a1, a2, a3) \
    {{p0, p1, p2}, n, {e0, e1, e2, e3}, hit, inside, colour, total, {a0, a1, a2, a3}},
#include "generated/media_absorb.inc"
#undef MEDA_EV
};
#ifdef SPT_HAVE_CUDA
int spt_cuda_check_media(const SptMedSeq *seq, int nseq, const SptMedEv *ev, int nev);
int spt_cuda_check_absorb(const SptAbsorbEv *ev, int nev);
#endif

#ifdef SPT_HAVE_VK
int spt_vk_check_media(const int32_t *seq, int n, const int32_t *ev, int nev, int mode);
/* The events as words, for vk/spt_media_check.comp. */
static int media_vk(int mode) {
    const int nseq = (int)(sizeof med_seq / sizeof med_seq[0]), nev = (int)(sizeof med_ev / sizeof med_ev[0]);
    const int na = (int)(sizeof absorb_ev / sizeof absorb_ev[0]), n = mode ? na : nseq;
    int32_t *s = (int32_t *)malloc((size_t)n * 16 * 4), *e = (int32_t *)malloc((size_t)nev * 9 * 4);
    int bad = -1;
    if (s && e) {
        for (int i = 0; i < nev; i++) {
            const SptMedEv *v = &med_ev[i];
            const int32_t w[9] = {v->mat, v->inside, v->sent, v->left, v->outer, v->through, v->crossed, v->stack, v->top};
            memcpy(e + 9 * i, w, sizeof w);
        }
        for (int i = 0; !mode && i < n; i++) {
            const SptMedSeq *q = &med_seq[i];
            const int32_t w[5] = {q->first, q->count, q->prio[0], q->prio[1], q->prio[2]};
            memcpy(s + 5 * i, w, sizeof w);
        }
        for (int i = 0; mode && i < n; i++)
            for (int k = 0; k < 16; k++) s[16 * i + k] = ((const unsigned char *)&absorb_ev[i])[k];
        bad = spt_vk_check_media(s, n, e, nev, mode);
    }
    free(s);
    free(e);
    return bad;
}
#endif

static int media(const char *backend) {
    const int nseq = (int)(sizeof med_seq / sizeof med_seq[0]), nev = (int)(sizeof med_ev / sizeof med_ev[0]);
    int bad = 0;
    if (!strcmp(backend, "cpu"))
        for (int i = 0; i < nseq; i++) bad += spt_med_replay(&med_seq[i], med_ev);
#ifdef SPT_HAVE_CUDA
    else if (!strcmp(backend, "cuda"))
        bad = spt_cuda_check_media(med_seq, nseq, med_ev, nev);
#endif
#ifdef SPT_HAVE_VK
    else if (!strcmp(backend, "vk"))
        bad = media_vk(0);
#endif
    else
        return 0;
    printf("media (%s): %d of %d events differ from the model\n", backend, bad, nev);
    const int na = (int)(sizeof absorb_ev / sizeof absorb_ev[0]);
    int off = 0;
    if (!strcmp(backend, "cpu"))
        for (int i = 0; i < na; i++) off += spt_absorb_replay(&absorb_ev[i]);
#ifdef SPT_HAVE_VK
    else if (!strcmp(backend, "vk"))
        off = media_vk(1);
#endif
#ifdef SPT_HAVE_CUDA
    else
        off = spt_cuda_check_absorb(absorb_ev, na);
#endif
    printf("absorb (%s): %d of %d stretches differ from the model\n", backend, off, na);
    return bad == 0 && off == 0;
}

/* Both path directions use the same transition, including at a second
 * coated boundary after an earlier film or Sellmeier event. */
static int film_lanes(void) {
    const float nm[3] = {410, 540, 670};
    for (unsigned flags = 0; flags < 32; ++flags) {
        float t[SPT_GR_N] = {0};
        t[SPT_GR_TRANS] = flags & 1 ? 0.5f : 0;
        t[SPT_LB_FILM] = flags & 2 ? 1 : 0;
        t[SPT_LB_FILM + 2] = flags & 4 ? 250 : 0;
        t[SPT_LB_B] = flags & 8 ? 1.25f : 0;
        t[SPT_LB_COAT_B] = flags & 16 ? 1.25f : 0;
        int one = (flags & 7) == 7 || (flags & 24) != 0;
        SptPath p = {0};
        p.T[0] = 2; p.T[1] = 3; p.T[2] = 4;
        if (spt_collapse_lb(&p, t, t) != one || spt_collapse_lb(&p, t, t) ||
            p.mono != (unsigned)one || p.T[0] != (one ? 6 : 2) ||
            p.T[1] != (one ? 0 : 3) || p.T[2] != (one ? 0 : 4)) return 0;
        LbsParams b = {0};
        b.transmission_weight = t[SPT_GR_TRANS];
        b.film_weight = t[SPT_LB_FILM];
        b.film_thickness = t[SPT_LB_FILM + 2];
        b.specular_b[0] = t[SPT_LB_B];
        b.coat_b[0] = t[SPT_LB_COAT_B];
        LbParams q;
        lbs_lane_params(&b, nm, &q);
        if (!!lbs_dispersive(&b) != one) return 0;
        for (int j = 0; j < 3; ++j)
            if (q.film_nm[j] != nm[one ? 0 : j]) return 0;
        b.skin.weight = 1;
        lbs_lane_params(&b, nm, &q);
        if (lb_film_opaque(&q)) return 0;
    }
    puts("film lanes: 32 glass, film and dispersion combinations passed");
    return 1;
}

#ifdef SPT_HAVE_CUDA
int spt_cuda_check_phase(const SptPhase *ev, int nev);
#endif

static int phase_bad(const char *backend, const SptPhase *ev, int n) {
#ifdef SPT_HAVE_CUDA
    if (!strcmp(backend, "cuda")) return spt_cuda_check_phase(ev, n);
#endif
#ifdef SPT_HAVE_VK
    if (!strcmp(backend, "vk")) {
        int32_t empty[9] = {0};
        return spt_vk_check_media((const int32_t *)ev, n, empty, 1, 2);
    }
#endif
    if (strcmp(backend, "cpu")) return -1;
    int bad = 0;
    for (int i = 0; i < n; ++i) bad += spt_phase_bad(ev+i);
    return bad;
}

static int phase_check(const char *backend) {
    const float depth[] = {0, 0.001f, 250, 430, 550, 1000, 99999, 100000};
    const int n = 81 * 5 * 33 * 8;
    SptPhase *ev = (SptPhase *)calloc(n, sizeof *ev);
    if (!ev) return 0;
    int i = 0;
    for (int nm = 380; nm <= 780; nm += 5)
    for (int j = 0; j <= 4; ++j)
    for (int k = 0; k <= 32; ++k)
    for (int l = 0; l < 8; ++l) {
        float *f = ev[i++].f;
        f[0] = 1 + 0.5f*j; f[1] = depth[l]; f[2] = k/32.0f; f[3] = (float)nm;
        double t = (double)f[0]*f[1]*f[2]/nm;
        f[4] = (float)t;
        f[5] = (float)sin(6.283185307179586*t);
        f[6] = (float)cos(6.283185307179586*t);
    }
    int bad = phase_bad(backend, ev, n);
    ev[0].f[6] = -1;
    int control = phase_bad(backend, ev, 1);
    free(ev);
    printf("film phase: %d/%d outside bounds, negative control %d\n", bad, n, control);
    return bad == 0 && control == 1;
}

int spt_check_glass(const char *backend, const char *part) {
    if (!part || !strcmp(part, "phase")) {
        int passed = phase_check(backend);
        if (!passed || part) return !passed;
    }
    const int cpu = !strcmp(backend, "cpu"), all = !part;
    int ok = 1;
    if (cpu && (all || !strcmp(part, "film"))) ok &= film_lanes();
    if (all || !strcmp(part, "furnace")) ok &= furnace(backend);
    if (all || !strcmp(part, "plate")) ok &= plate(backend);
    if (all || !strcmp(part, "media")) ok &= media(backend);
    if (cpu && (all || !strcmp(part, "prism"))) ok &= prism();
    if (cpu && (all || !strcmp(part, "vertex"))) ok &= vertex();
    printf("check-glass (%s): %s\n", backend, ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}
