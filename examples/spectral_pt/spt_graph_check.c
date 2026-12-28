/* spt_graph_check.c - compiled graphs against their references, on a backend.
 *
 * --check-nodes: the node vectors of materialx-conformance's Lean model that
 * mtlxrender's evaluator is tested with (../mtlxrender/tests/generated), each
 * compiled as a one-node material.
 * --check-graph: every parameter of a scene's materials at random surface
 * points against mtlx_eval_surface. */
#define SPT_HOST_TABLES
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mtlxrender/dispersion.h"
#include "../mtlxrender/mtlx_eval.h"
#include "spt_graph_build.h"
#include "spt_mtlx.h"

static SptRenderer *renderer(const char *backend, const SptScene *s) {
    if (!strcmp(backend, "cuda")) return spt_renderer_cuda(s);
    if (!strcmp(backend, "vk")) return spt_renderer_vk(s);
    return spt_renderer_host(spt_tracer_cpu(s));
}
/* The graph pass at n hits; 1 on success. */
static int run_graph(const char *backend, const SptScene *s, uint32_t n, const SptPath *P, const SptRay *rays,
                     const SptHit *hits, float *rec) {
    const SptCamera cam = {{0, 0, 3}, {0, 0, 0}, {0, 1, 0}, 40.0f};
    SptKHost kh;
    SptRenderer *r = renderer(backend, s);
    int ok = r && r->graph && spt_khost_build(s, &cam, n, 1u, 1u, &kh);
    if (!ok) { fprintf(stderr, "backend '%s' unavailable\n", backend); if (r) r->destroy(r); return 0; }
    ok = r->graph(r, &kh, n, P, rays, hits, rec);
    spt_khost_free(&kh);
    r->destroy(r);
    return ok;
}

/* ---- node vectors ------------------------------------------------------------ */
typedef struct { int id, defined; const char *body, *node, *kind, *payload; double tol; } Vec;
static const Vec vecs[] = {
#define MTLX_EVAL(id, body, node, defined, kind, payload) {id, defined, body, node, kind, payload, 1e-5},
#include "../mtlxrender/tests/generated/mtlx-eval.inc"
#undef MTLX_EVAL
#define MTLX_EVAL_APPROX(id, body, node, payload) {100000 + id, 1, body, node, "", payload, 1e-4},
#include "../mtlxrender/tests/generated/mtlx-eval-approx.inc"
#undef MTLX_EVAL_APPROX
};
enum { NVEC = sizeof vecs / sizeof vecs[0] };

static int payload(const Vec *v, double *want) {
    if (!strcmp(v->payload, "true") || !strcmp(v->payload, "false")) { want[0] = v->payload[0] == 't'; return 1; }
    int n = 0;
    for (const char *s = v->payload; *s && n < 16;) {
        char *e;
        double x = strtod(s, &e), d = 1.0;
        if (e == s) break;
        if (*e == '/') d = strtod(e + 1, &e);
        want[n++] = x / d;
        s = *e == ',' ? e + 1 : e;
    }
    return n;
}

int spt_check_nodes(const char *backend, const char *dump) {
    SptScene s;
    memset(&s, 0, sizeof s);
    TextureCache *tc = texcache_create(".");
    SptGraph *g = spt_graph_new(&s, tc);
    spt_graph_no_folding(g);
    int *idx = (int *)malloc(NVEC * sizeof(int)), n = 0, skipped = 0, novalue = 0;
    char (*why)[64] = calloc(NVEC, sizeof *why); /* unsupported categories, with counts */
    int *cnt = (int *)calloc(NVEC, sizeof(int)), nwhy = 0;
    FILE *df = dump ? fopen(dump, "w") : NULL;
    s.mats = (SptMaterial *)calloc(NVEC, sizeof(SptMaterial));
    for (int i = 0; i < NVEC; i++) {
        const Vec *v = &vecs[i];
        if (!v->defined) { novalue++; continue; }
        size_t len = strlen(v->body) + 160;
        char *buf = (char *)malloc(len), err[420] = "";
        snprintf(buf, len, "<?xml version=\"1.0\"?>\n<materialx version=\"1.39\">\n<nodegraph name=\"t\">\n%s\n"
                 "</nodegraph>\n</materialx>\n", v->body);
        MtlxDoc *d = mtlx_load_string(buf);
        free(buf);
        int node = d ? mtlx_find_node(d, 0, v->node) : -1;
        SptMaterial *m = &s.mats[n];
        spt_graph_begin(g, d);
        if (node >= 0 && spt_graph_node(g, node, m, err, sizeof err)) {
            char name[32];
            snprintf(name, sizeof name, "vector%d", v->id);
            if (df) spt_graph_dump(g, name, df);
            m->kd.w = m->kd.h = 1;
            m->kd.data = (float *)calloc(SPT_NB, sizeof(float));
            idx[n++] = i;
        } else {
            const char *a = strchr(err, '('), *b = a ? strstr(a, "): ") : NULL;
            char key[64];
            if (strstr(err, "matrices")) snprintf(key, sizeof key, "matrix types");
            else snprintf(key, sizeof key, "%.*s", b ? (int)(b - a - 1) : 40, b ? a + 1 : err);
            int k = 0;
            while (k < nwhy && strcmp(why[k], key)) k++;
            if (k == nwhy) snprintf(why[nwhy++], sizeof why[0], "%s", key);
            cnt[k]++;
            skipped++;
        }
        if (d) mtlx_free(d);
    }
    if (df) fclose(df);
    spt_graph_free(g);
    /* one triangle per vector, hit at its first corner: P = 0, uv = 0, N = +y, dP/du = +x */
    s.nmats = s.ntris = (size_t)n;
    s.verts = (float *)calloc((size_t)n * 9, 4);
    s.uvs = (float *)calloc((size_t)n * 6, 4);
    s.nrm = (float *)calloc((size_t)n * 9, 4);
    s.mat = (uint32_t *)malloc((size_t)n * 4);
    SptPath *P = (SptPath *)calloc((size_t)n, sizeof(SptPath));
    SptRay *rays = (SptRay *)calloc((size_t)n, sizeof(SptRay));
    SptHit *hits = (SptHit *)calloc((size_t)n, sizeof(SptHit));
    float *rec = (float *)calloc((size_t)n * SPT_GR_N, sizeof(float));
    for (int i = 0; i < n; i++) {
        float *v = s.verts + 9 * i;
        v[3] = 1.0f; v[8] = -1.0f;
        s.uvs[6 * i + 2] = 1.0f; s.uvs[6 * i + 5] = 1.0f;
        for (int k = 0; k < 3; k++) s.nrm[9 * i + 3 * k + 1] = 1.0f;
        s.mat[i] = (uint32_t)i;
        P[i].alive = 1u;
        hits[i].prim_id = (uint32_t)i;
    }
    char err[256] = "";
    int bad = 0, ok = spt_scene_finish(&s, err, sizeof err) && run_graph(backend, &s, (uint32_t)n, P, rays, hits, rec);
    double worst = 0.0;
    for (int i = 0; ok && i < n; i++) {
        const Vec *v = &vecs[idx[i]];
        double want[16];
        int nw = payload(v, want);
        for (int c = 0; c < nw; c++) {
            double got = rec[i * SPT_GR_N + c], e = fabs(got - want[c]) / fmax(1.0, fabs(want[c]));
            if (e <= v->tol) { worst = fmax(worst, e / v->tol); continue; }
            if (bad++ < 20) printf("FAIL %d channel %d: got %.7g want %.7g\n     %s\n", v->id, c, got, want[c], v->body);
            break;
        }
    }
    printf("check-nodes (%s): %d of %d vectors run, %d failures, worst %.2g of its tolerance; "
           "%d without a value; not supported (%d):", backend, n, NVEC, bad, worst, novalue, skipped);
    for (int k = 0; k < nwhy; k++) printf("%s %s %d", k ? "," : "", why[k], cnt[k]);
    printf("\n");
    texcache_free(tc);
    spt_scene_free(&s);
    free(idx); free(why); free(cnt); free(P); free(rays); free(hits); free(rec);
    return ok && !bad && n > 0 ? 0 : 1;
}

/* ---- whole graphs -------------------------------------------------------------- */
int spt_check_graph(const char *geom, const char *mtlx, const char *backend, const char *dump) {
    static const char *const name[SPT_GR_N] = {
        [SPT_LB_METAL] = "metalness", [SPT_LB_ROUGH] = "roughness", [SPT_LB_SPEC] = "specular", [SPT_LB_IOR] = "ior",
        [SPT_LB_COAT] = "coat", [SPT_LB_COAT_ROUGH] = "coat_roughness", [SPT_LB_COAT_IOR] = "coat_ior",
        [SPT_GR_BASEW] = "base_weight", [SPT_GR_SSW] = "subsurface_weight",
        [SPT_GR_BASE] = "base_color", [SPT_GR_BASE + 1] = "base_color", [SPT_GR_BASE + 2] = "base_color",
        [SPT_GR_COATC] = "coat_color", [SPT_GR_COATC + 1] = "coat_color", [SPT_GR_COATC + 2] = "coat_color",
        [SPT_GR_SSC] = "subsurface_color", [SPT_GR_SSC + 1] = "subsurface_color", [SPT_GR_SSC + 2] = "subsurface_color",
        [SPT_LB_FILM] = "film_weight", [SPT_LB_FILM + 1] = "film_ior", [SPT_LB_FILM + 2] = "film_thickness",
        [SPT_LB_B] = "sellmeier", [SPT_LB_C] = "sellmeier", [SPT_GR_TRANS] = "transmission", [SPT_GR_TDEPTH] = "transmission_depth",
        [SPT_GR_TSCAT] = "absorption_shift",
        [SPT_GR_SCATC] = "transmission_scatter", [SPT_GR_SCATC + 1] = "transmission_scatter", [SPT_GR_SCATC + 2] = "transmission_scatter", [SPT_GR_TRANSC] = "transmission_color",
        [SPT_GR_TRANSC + 1] = "transmission_color", [SPT_GR_TRANSC + 2] = "transmission_color",
        [SPT_GR_EMIT] = "emission", [SPT_GR_EMIT + 1] = "emission", [SPT_GR_EMIT + 2] = "emission", [SPT_GR_EMITS] = "emission strength",
        [SPT_GR_NORMAL] = "normal", [SPT_GR_NORMAL + 1] = "normal", [SPT_GR_NORMAL + 2] = "normal"};
    enum { N = 1 << 17 };
    const double tol = !strcmp(backend, "cpu") ? 1e-5 : 1e-3;
    SptScene s;
    SptMtlx x;
    char err[512] = "";
    if (!spt_mtlx_open(geom, mtlx, &s, &x, err, sizeof err)) { fprintf(stderr, "error: %s\n", err); return 1; }
    texcache_preload(x.images, x.doc);
    if (dump) { /* compile again, for the value graphs */
        FILE *df = fopen(dump, "w");
        SptScene t;
        memset(&t, 0, sizeof t);
        SptGraph *g = spt_graph_new(&t, x.images);
        for (size_t i = 0; df && i < s.nmats; i++) {
            SptMaterial m;
            memset(&m, 0, sizeof m);
            snprintf(m.name, sizeof m.name, "%s", s.mats[i].name);
            spt_graph_begin(g, x.doc);
            if (spt_graph_surface(g, x.surface[i], ".", &m, err, sizeof err)) spt_graph_dump(g, m.name, df);
            free(m.code); free(m.consts); free(m.tabs); free(m.ke.data);
        }
        if (df) fclose(df);
        spt_graph_free(g);
        free(t.texels);
    }
    SptPath *P = (SptPath *)calloc(N, sizeof(SptPath));
    SptRay *rays = (SptRay *)calloc(N, sizeof(SptRay));
    SptHit *hits = (SptHit *)calloc(N, sizeof(SptHit));
    float *rec = (float *)malloc((size_t)N * SPT_GR_N * sizeof(float));
    for (uint32_t i = 0; i < N; i++) {
        float u = spt_rnd(i, 0u, 0u, 0u, 7u), v = spt_rnd(i, 0u, 0u, 1u, 7u), d[3];
        if (u + v > 1.0f) { u = 1.0f - u; v = 1.0f - v; }
        hits[i].prim_id = (uint32_t)(spt_rnd(i, 0u, 0u, 2u, 7u) * (float)s.ntris);
        hits[i].u = u;
        hits[i].v = v;
        for (int c = 0; c < 3; c++) d[c] = spt_rnd(i, 0u, 0u, 3u + (uint32_t)c, 7u) - 0.5f;
        spt_normalize(d);
        memcpy(rays[i].dir, d, sizeof d);
        P[i].alive = 1u;
        for (int k = 0; k < 4; k++) P[i].lam[k] = 380.0f + 400.0f * spt_rnd(i, 0u, 0u, 6u + (uint32_t)k, 7u);
    }
    int ok = run_graph(backend, &s, N, P, rays, hits, rec);
    double worst[SPT_GR_N] = {0};
    long over = 0, seen = 0, hair = 0;
    #pragma omp parallel reduction(+ : over, seen)
    {
        ShadeContext ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.doc = x.doc;
        ctx.tex = x.images;
        ctx.memo = (MtlxValue *)malloc(sizeof(MtlxValue) * (size_t)(x.doc->nnode + 1));
        ctx.memo_done = (char *)calloc((size_t)x.doc->nnode + 1, 1);
        double w[SPT_GR_N] = {0};
        OpenPBRParams *p = (OpenPBRParams *)malloc(sizeof *p);
        #pragma omp for schedule(dynamic, 256)
        for (long i = 0; i < (ok ? N : 0); i++) {
            const uint32_t t = hits[i].prim_id;
            const int node = x.surface[s.mat[t]];
            if (node >= 0 && !strncmp(x.doc->nodes[node].category, "lightbsdf_spectral", 18)) continue;
            if (node >= 0 && !strncmp(x.doc->nodes[node].category, "lightbsdf_wave", 14)) continue;
            SptGHit h;
            spt_g_hit(s.verts, s.uvs, s.nrm, t, hits[i].u, hits[i].v, rays[i].dir, &h);
            memcpy(ctx.uv, h.uv, sizeof h.uv);
            ctx.P = v3_make(h.p[0], h.p[1], h.p[2]);
            ctx.Ns = ctx.Ng = v3_make(h.n[0], h.n[1], h.n[2]);
            ctx.dpdu = v3_make(h.t[0], h.t[1], h.t[2]);
            ctx.dpdv = v3_cross(ctx.Ns, ctx.dpdu);
            ctx.V = v3_make(h.v[0], h.v[1], h.v[2]);
            if (rec[i * SPT_GR_N + SPT_GR_LOBE] == SPT_LOBE_HAIR) { hair++; continue; } /* sheen and transmission there */
            if (mtlx_eval_surface(&ctx, node, p) && node >= 0) { over++; continue; }
            float want[SPT_GR_N] = {0};
            want[SPT_LB_METAL] = p->metalness; want[SPT_LB_ROUGH] = p->specular_roughness;
            want[SPT_LB_SPEC] = p->specular_weight; want[SPT_LB_IOR] = p->specular_ior;
            want[SPT_LB_COAT] = p->coat_weight; want[SPT_LB_COAT_ROUGH] = p->coat_roughness;
            want[SPT_LB_COAT_IOR] = p->coat_ior;
            want[SPT_GR_BASEW] = p->base_weight; want[SPT_GR_SSW] = p->subsurface;
            want[SPT_GR_TRANS] = p->transmission;
            if (p->transmission != 0.0f) {
                want[SPT_GR_TDEPTH] = p->transmission_depth;
                const float sc[3] = {p->transmission_scatter.x, p->transmission_scatter.y, p->transmission_scatter.z};
                const float tc[3] = {p->transmission_color.x, p->transmission_color.y, p->transmission_color.z};
                float c[3], s8[8], shift = 0.0f;
                for (int k = 0; k < 3; k++) c[k] = fminf(fmaxf(sc[k], 0.0f), 1.0f);
                if (p->transmission_depth > 0.0f && c[0] + c[1] + c[2] > 0.0f) {
                    for (int k = 0; k < 3; k++) shift = fmaxf(shift, c[k] + logf(fminf(fmaxf(tc[k], 1e-3f), 1.0f)));
                    sp_s8_from_rgb(c, s8);
                    for (int k = 0; k < 3; k++) want[SPT_GR_SCATC + (uint32_t)k] = sp_s8_eval(s8, P[i].lam[k], 0.0f, 1.0f);
                }
                want[SPT_GR_TSCAT] = shift;
                if (p->abbe > 0.0f) lb_sellmeier_from_abbe(lb_ior(p->specular_ior), p->abbe, want + SPT_LB_B, want + SPT_LB_C);
            }
            const v3 col[4] = {p->base_color, p->coat_color, p->subsurface_color, p->transmission_color};
            /* a film is kept on glass only, and one that is off in both has no other parameters */
            const float *f = rec + i * SPT_GR_N + SPT_LB_FILM;
            const int here = p->transmission > 0.0f && p->thin_film_weight > 0.0f && p->thin_film_thickness > 0.0f;
            want[SPT_LB_FILM] = here ? p->thin_film_weight : (f[2] > 0.0f ? 0.0f : f[0]);
            want[SPT_LB_FILM + 1] = here ? p->thin_film_ior : f[1];
            want[SPT_LB_FILM + 2] = here ? p->thin_film_thickness : f[2];
            const uint32_t cat[4] = {SPT_GR_BASE, SPT_GR_COATC, SPT_GR_SSC, SPT_GR_TRANSC};
            for (int q = 0; q < 4; q++) {
                float c[3] = {col[q].x, col[q].y, col[q].z}, s8[8];
                for (int k = 0; k < 3; k++) c[k] = c[k] < 0.0f ? 0.0f : c[k] > 1.0f ? 1.0f : c[k];
                sp_s8_from_rgb(c, s8);
                for (int k = 0; k < 3; k++)
                    want[cat[q] + (uint32_t)k] = sp_s8_eval(s8, P[i].lam[k], 0.0f, 1.0f);
            }
            const float *got = rec + i * SPT_GR_N;
            if (s.mats[s.mat[t]].g_flags & SPT_GF_EMIT) {
                float c[3] = {p->emission_color.x, p->emission_color.y, p->emission_color.z}, s8[8], peak = 0.0f;
                for (int k = 0; k < 3; k++) { c[k] = fmaxf(c[k] * p->emission, 0.0f); peak = fmaxf(peak, c[k]); }
                for (int k = 0; k < 3; k++) c[k] = peak > 0.0f ? c[k] / peak : 0.0f;
                sp_s8_from_rgb(c, s8);
                want[SPT_GR_EMITS] = peak;
                for (int k = 0; k < 3; k++) want[SPT_GR_EMIT + (uint32_t)k] = sp_s8_eval(s8, P[i].lam[k], 0.0f, 1.0f);
            }
            const int nrm = s.mats[s.mat[t]].g_flags & SPT_GF_NORMAL;
            float a[3] = {p->normal.x, p->normal.y, p->normal.z};
            /* up to the side, which the pass turns to the viewer's */
            float side = nrm && spt_dot(a, got + SPT_GR_NORMAL) < 0.0f ? -1.0f : 1.0f;
            for (int c = 0; nrm && c < 3; c++) want[SPT_GR_NORMAL + c] = side * a[c];
            for (int c = 0; c < 3; c++) { /* the colour of an absent layer is not used */
                if (got[SPT_GR_SSW] == 0.0f && p->subsurface == 0.0f) want[SPT_GR_SSC + c] = got[SPT_GR_SSC + c];
                if (got[SPT_GR_TRANS] == 0.0f && p->transmission == 0.0f) want[SPT_GR_TRANSC + c] = got[SPT_GR_TRANSC + c];
                if (got[SPT_LB_COAT] == 0.0f && p->coat_weight == 0.0f) want[SPT_GR_COATC + c] = got[SPT_GR_COATC + c];
            }
            int hit = 0;
            for (int k = 0; k < (int)SPT_GR_N; k++) {
                double e = fabs((double)got[k] - want[k]) / fmax(1.0, fabs((double)want[k]));
                if (!(e <= tol)) hit = 1;
                if (!(e <= w[k])) w[k] = isnan(e) ? 1e30 : e;
            }
            over += hit;
            seen++;
        }
        #pragma omp critical
        for (int k = 0; k < (int)SPT_GR_N; k++) worst[k] = fmax(worst[k], w[k]);
        free(p); free(ctx.memo); free(ctx.memo_done);
    }
    double top = 0.0;
    int at = 0;
    for (int k = 0; k < (int)SPT_GR_N; k++) if (worst[k] > top) { top = worst[k]; at = k; }
    if (hair) printf("check-graph (%s): %ld points of hair not compared: mtlx_eval approximates it\n", backend, hair);
    size_t most = 0;
    for (size_t i = 0; i < s.nmats; i++) most = s.mats[i].ncode > most ? s.mats[i].ncode : most;
    printf("check-graph (%s): %ld points on %zu materials, programs up to %zu instructions; largest error %.3g "
           "(%s), %ld points over %g\n", backend, seen, s.nmats, most, top, name[at] ? name[at] : "?", over, tol);
    free(P); free(rays); free(hits); free(rec);
    spt_scene_free(&s);
    spt_mtlx_close(&x);
    return ok && seen + hair > 0 && !over ? 0 : 1;
}
