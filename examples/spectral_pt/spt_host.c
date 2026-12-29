/* spt_host.c - flattened kernel scene + the host-shading renderer. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spt.h"

/* SP_CMF[81][3] (380..780 nm, 5 nm), from mtlxrender. */
#include "../mtlxrender/spectral_tables.inc"

/* The interface of medium d as light crosses it: with alpha > 0 the tables E, T
 * at tex[e_off], and the exit lobe's normalization 1 / A, A = 2 int (1 - R(c)) c dc.
 * R is the entering side's reflectance as the kernel evaluates it (Fresnel, or E
 * interpolated linearly), so the exit lobe has unit mass. */
void spt_mat_boundary(SptMatK *d, float *tex) {
    if (d->alpha > 0.0f) {
        /* E(cos), T(cos): mean VNDF weights over 128^2 strata, with
         * u1 = 1 - v^2 (weight 2 v): the weights have a square-root
         * edge at u1 = 1 (grazing microfacets), where plain midpoints
         * overestimate T by 4e-4; this converges to 1e-5 */
        for (int k = 0; k < SPT_GGX_NE; k++) {
            float c = fmaxf((float)k / (float)(SPT_GGX_NE - 1), 1e-3f);
            float ns[3] = {0.0f, 0.0f, 1.0f}, wv[3] = {sqrtf(1.0f - c * c), 0.0f, c};
            double acc = 0.0, acct = 0.0;
            for (int a = 0; a < 128; a++)
                for (int b = 0; b < 128; b++) {
                    float v = (a + 0.5f) / 128.0f, wl[3];
                    float u1 = 1.0f - v * v, u2 = (b + 0.5f) / 128.0f;
                    float gw = spt_ggx_sample(d->alpha, d->eta, ns, wv, u1, u2, wl);
                    if (gw > 0.0f) acc += 2.0 * v * gw;
                    float gt = spt_ggx_refract(d->alpha, d->eta, ns, wv, u1, u2, wl);
                    if (gt > 0.0f) acct += 2.0 * v * gt;
                }
            tex[d->e_off + k] = (float)(acc / (128.0 * 128.0));
            tex[d->e_off + SPT_GGX_NE + k] = (float)(acct / (128.0 * 128.0));
        }
    }
    enum { NQ = 64 * (SPT_GGX_NE - 1) }; /* Simpson, exact on the table's cubic segments */
    double acc = 0.0;
    for (int i = 0; i <= 2 * NQ; i++) {
        double c = i / (2.0 * NQ);
        double r = d->alpha > 0.0f ? (double)spt_ggx_albedo(tex, d->e_off, (float)c)
                                   : (double)spt_fresnel((float)c, 1.0f, d->eta);
        acc += (i == 0 || i == 2 * NQ ? 1.0 : i & 1 ? 4.0 : 2.0) * (1.0 - r) * c;
    }
    d->exit_norm = (float)(1.0 / (2.0 * acc / (6.0 * NQ)));
}

/* spt_aniso_albedo's table: E by sampling visible normals over a Fibonacci lattice. */
void spt_aniso_table(float *e) {
    enum { N = 1024 };
#ifdef _OPENMP
#pragma omp parallel for
#endif
    for (int i = 0; i < SPT_AE_N; i++) {
        const double ax = fmax((i / SPT_AE_A % SPT_AE_A) / (SPT_AE_A - 1.0), 1e-3);
        const double ay = fmax((i % SPT_AE_A) / (SPT_AE_A - 1.0), 1e-3);
        const double t = (i / (SPT_AE_A * SPT_AE_A) % SPT_AE_P) * 0.5 * SPT_PI / (SPT_AE_P - 1.0);
        const double c = (i / (SPT_AE_A * SPT_AE_A * SPT_AE_P)) / (SPT_AE_Z - 1.0), r = sqrt(1.0 - c * c);
        double sx = r * cos(t), sy = r * sin(t), sum = 0.0; /* stretched view */
        double vx = sx / ax, vy = sy / ay, vz = fmax(c, 1e-6), l = sqrt(vx * vx + vy * vy + vz * vz);
        vx /= l; vy /= l; vz /= l;
        const double lv = sqrt(ax * ax * vx * vx + ay * ay * vy * vy + vz * vz);
        for (int k = 0; k < N; k++) {
            double x = (k + 0.5) / N, y = fmod(k * 0.6180339887498949, 1.0), z = (1.0 - x) * (1.0 + c) - c;
            double q = sqrt(fmax(0.0, 1.0 - z * z)), p = 2.0 * SPT_PI * y;
            double hx = ax * (q * cos(p) + sx), hy = ay * (q * sin(p) + sy), hz = fmax(z + c, 0.0);
            double d = 2.0 * (vx * hx + vy * hy + vz * hz) / fmax(hx * hx + hy * hy + hz * hz, 1e-30);
            double lx = d * hx - vx, ly = d * hy - vy, lz = d * hz - vz; /* weight: G2 / G1(v) */
            if (lz > 0.0) sum += lz * (lv + vz) / (vz * sqrt(ax * ax * lx * lx + ay * ay * ly * ly + lz * lz) + lz * lv);
        }
        e[i] = (float)fmin(sum / N + 0.011, 1.0);
    }
    for (int i = 0; i < SPT_AE_A * SPT_AE_A; i++) {
        double sum = 0.0;
        for (int k = 0; k < 64 * 32; k++) {
            float c = sqrtf(((float)(k / 32) + 0.5f) / 64.0f), r = sqrtf(1.0f - c * c), p = ((float)(k % 32) + 0.5f) / 64.0f * SPT_PI;
            float ax = fmaxf((float)(i / SPT_AE_A) / (SPT_AE_A - 1.0f), 1e-3f), ay = fmaxf((float)(i % SPT_AE_A) / (SPT_AE_A - 1.0f), 1e-3f);
            sum += spt_aniso_albedo(e, ax, ay, lb_v(r * cosf(p), r * sinf(p), c));
        }
        e[SPT_AE_N + i] = (float)(sum / (64.0 * 32.0));
    }
}

/* The surface parameters of a graph at n points of a triangle, one after the other: what they are at point i. */
static void graph_at(const SptScene *s, size_t tri, int i, int n, float *rec) {
    const SptMaterial *m = &s->mats[s->mat[tri]];
    const float lam[4] = {450.0f, 540.0f, 610.0f, 450.0f}, *p = s->verts + tri * 9;
    float u = sqrtf(((float)i + 0.5f) / (float)n), v = (float)i * 0.61803399f, dir[3], e1[3], e2[3];
    v -= floorf(v);
    memcpy(rec, m->rec0, SPT_GR_N * sizeof(float));
    for (int c = 0; c < 3; c++) { e1[c] = p[3 + c] - p[c]; e2[c] = p[6 + c] - p[c]; }
    spt_cross(dir, e2, e1);
    spt_normalize(dir);
    SptGHit g;
    spt_g_hit(s->verts, s->uvs, s->nrm, (uint32_t)tri, u * (1.0f - v), u * v, dir, &g);
    spt_g_run(m->code, (uint32_t)m->ncode, m->consts, s->texels, m->tabs, lam, &g, rec);
}
static int written(const SptMaterial *m, uint32_t slot) {
    for (size_t q = 0; m->code && q < 4 * m->ncode; q += 4) {
        const uint32_t *c = m->code + q;
        if ((c[0] & 255u) == SPT_G_OUT && slot >= c[3] && slot < c[3] + (c[0] >> 16)) return 1;
    }
    return 0;
}
static int sharp(const float *t) {
    return (t[SPT_LB_ROUGH] < SPT_POLISH_ROUGH && (t[SPT_LB_METAL] > 0.0f || t[SPT_LB_SPEC] > 0.0f)) ||
           (t[SPT_LB_COAT] > 0.0f && t[SPT_LB_COAT_ROUGH] < SPT_POLISH_ROUGH);
}
/* SPT_GF_MIRROR if the parameters that decide are the same all over material mi, SPT_GF_POLISH if
 * a sharp lobe was found somewhere: a surface that has one only between the points tried is as noisy
 * as before, but not wrong. 0: neither. */
static uint32_t caster_kind(const SptScene *s, size_t mi) {
    const SptMaterial *m = &s->mats[mi];
    if (!m->has_lb || m->sss || (m->g_flags & SPT_GF_LOBE)) return 0u;
    const float *t = m->code ? m->rec0 : m->lb;
    const int glass = m->code && (m->g_flags & SPT_GF_GLASS), thin = glass && (m->g_flags & SPT_GF_THIN);
    const uint32_t slot[6] = {SPT_LB_METAL, SPT_LB_ROUGH, SPT_LB_COAT, SPT_LB_COAT_ROUGH, SPT_LB_SPEC, SPT_GR_TRANS};
    int varies[6], any = 0;
    for (int j = 0; j < 6; j++) any |= varies[j] = written(m, slot[j]);
    if (!varies[0] && !varies[1] && !varies[2] && !varies[3] && !varies[5] &&
        (t[SPT_LB_METAL] >= 1.0f || (thin && t[SPT_GR_TRANS] >= 1.0f)) && t[SPT_LB_ROUGH] < 0.15f &&
        (!(t[SPT_LB_COAT] > 0.0f) || t[SPT_LB_COAT_ROUGH] < 0.15f)) return SPT_GF_MIRROR;
    if (glass || t[SPT_LB_WAVE] > 0.0f || t[SPT_LB_WAVE + 3] > 0.0f || written(m, SPT_LB_WAVE) || written(m, SPT_LB_WAVE + 3)) return 0u;
    if (!any) return sharp(t) ? SPT_GF_POLISH : 0u;
    size_t nt = 0, k = 0;
    for (size_t q = 0; q < s->ntris; q++) nt += s->mat[q] == mi;
    const size_t step = nt / 1024 + 1; /* some 1000 to 2000 points */
    const int n = nt < 64 ? 64 : nt < 1024 ? 16 : 1;
    for (size_t q = 0; q < s->ntris; q++) {
        if (s->mat[q] != mi || k++ % step) continue;
        for (int i = 0; i < n; i++) {
            float rec[SPT_GR_N];
            graph_at(s, q, i, n, rec);
            if (sharp(rec)) return SPT_GF_POLISH;
        }
    }
    return 0u;
}

/* spt_light.h: list the triangles of thick glass and of mirrors, if a lamp or the sun can light them. 0: out of memory. */
static int host_caustics(SptKHost *o, const SptScene *s) {
    SptKScene *k = &o->k;
    size_t nc = 0;
    int lamps = s->sun.data != NULL;
    for (size_t i = 0; i < s->nlights; i++) lamps |= !(s->mats[s->mat[s->light_tris[i]]].g_flags & SPT_GF_EMIT);
    if (!lamps || s->caustics <= 0) return 1;
    if (s->gather > 0.0f)
        for (size_t i = 0; i < s->nmats; i++) o->mats[i].g_flags |= caster_kind(s, i);
#define CASTS(t) ((o->mats[s->mat[t]].g_flags & (SPT_GF_MIRROR | SPT_GF_POLISH)) || \
                  (s->mats[s->mat[t]].code && (s->mats[s->mat[t]].g_flags & (SPT_GF_GLASS | SPT_GF_THIN)) == SPT_GF_GLASS))
    for (size_t t = 0; t < s->ntris; t++) nc += CASTS(t);
    if (!nc) return 1;
    o->cast_tris = (uint32_t *)malloc((s->nlights + nc) * sizeof(uint32_t));
    o->cast_cdf = (float *)malloc((s->nlights + 2 * nc) * sizeof(float)); /* the sun has its own: host_sun_cdf */
    if (!o->cast_tris || !o->cast_cdf) return 0;
    if (s->nlights) {
        memcpy(o->cast_tris, s->light_tris, s->nlights * sizeof(uint32_t));
        memcpy(o->cast_cdf, s->light_cdf, s->nlights * sizeof(float));
    }
    uint32_t *ct = o->cast_tris + s->nlights;
    float *cc = o->cast_cdf + s->nlights;
    double sum = 0.0, total = 0.0, part[2] = {0.0, 0.0};
    k->cast_polish = 1.0f;
    for (int pass = 0; pass < 3; pass++) {
        size_t j = 0;
        /* a polished floor may be far larger than all glass and reflects less: at most a quarter for it */
        if (pass == 1 && part[0] > 0.0 && part[0] < 3.0 * part[1]) k->cast_polish = (float)(part[0] / (3.0 * part[1]));
        total = sum;
        sum = 0.0;
        for (size_t t = 0; t < s->ntris; t++) {
            if (!CASTS(t)) continue;
            SptSurf sp;
            spt_surf(k, (uint32_t)t, 0.0f, 0.0f, &sp);
            const int polish = (o->mats[s->mat[t]].g_flags & SPT_GF_POLISH) != 0;
            if (!pass) part[polish] += sp.area;
            sum += polish ? sp.area * k->cast_polish : sp.area;
            ct[j] = (uint32_t)t;
            if (pass == 2) cc[j] = (float)(sum / total);
            j++;
        }
    }
#undef CASTS
    if (!(total > 0.0)) return 1;
    cc[nc - 1] = 1.0f;
    k->light_tris = o->cast_tris;
    k->light_cdf = o->cast_cdf;
    k->ncast = (uint32_t)nc;
    k->cast_area = (float)total;
    k->far = 4e5f * k->eps; /* eps is 1e-5 of the largest coordinate */
    k->caustics = (uint32_t)s->caustics;
    /* the radius shrinks with the particles, so that the blur goes to zero */
    k->gather = s->gather * 2.0f * k->cam.tan_h / (float)k->h * powf(16.0f / (float)k->caustics, 1.0f / 6.0f);
    for (k->gridn = 1u; k->gridn <= k->w * k->h / 2u;) k->gridn *= 2u;
    return 1;
}

static int host_thick(const SptMatK *m) { return (m->g_flags & (SPT_GF_GLASS | SPT_GF_THIN)) == SPT_GF_GLASS && m->g_n; }

/* Where the sun's particles aim, after the casters' areas: a triangle by the area it shows the
 * sun. From the outside of closed glass the sun meets front faces only; a mirror, a thin wall or
 * a mesh that is not closed it may meet from either side. The sun is a disc, so a face nearly
 * edge-on to its centre keeps the weight of the disc's radius. */
static void host_sun_cdf(SptKHost *o) {
    SptKScene *k = &o->k;
    if (!k->has_sun || !k->ncast) return;
    const uint32_t *ct = o->cast_tris + k->nlights;
    float *cc = o->cast_cdf + k->nlights + k->ncast;
    const double st = sqrt(fmax(0.0, (double)k->sun_omc * (2.0 - (double)k->sun_omc)));
    double sum = 0.0, total = 0.0;
    for (int pass = 0; pass < 2; pass++) {
        total = sum;
        sum = 0.0;
        for (uint32_t i = 0; i < k->ncast; i++) {
            const SptMatK *m = &k->mats[k->mat[ct[i]]];
            SptSurf sp;
            spt_surf(k, ct[i], 0.0f, 0.0f, &sp);
            float ng[3] = {sp.ng[0], sp.ng[1], sp.ng[2]};
            spt_normalize(ng);
            double c = spt_dot(ng, k->sun_dir), w = 0.0;
            if (!(o->glass_closed && host_thick(m))) c = fabs(c);
            if (c > -st) w = sp.area * fmax(fmax(c, st), 1e-3);
            if (m->g_flags & SPT_GF_POLISH) w *= k->cast_polish;
            sum += w;
            if (pass) cc[i] = total > 0.0 ? (float)(sum / total) : (float)(i + 1u) / (float)k->ncast;
        }
    }
    cc[k->ncast - 1u] = 1.0f;
}

/* Each kind of light gets the same share of the light samples. */
static void light_shares(SptKScene *k) {
    const int ns = k->has_sun != 0, nl = k->nlights > 0, ne = k->env_n > 0, nf = k->vol && k->vol->lv.nflame > 0;
    const int nstrat = ns + nl + ne + nf;
    const float p = nstrat ? 1.0f / (float)nstrat : 0.0f;
    k->p_sun = ns ? p : 0.0f;
    k->p_env = ne ? p : 0.0f;
    k->p_fire = nf ? p : 0.0f;
    k->p_light = nl ? p : 0.0f;
}

void spt_khost_volumes(SptKHost *o, const VdbVolumes *v) {
    o->k.vol = v;
    o->k.lb = 1u; /* three wavelengths per path */
    light_shares(&o->k);
}


/* The thick glass a point is inside, as a media record md: a ray from it meets such a medium's
 * surface from within before it has met it from outside (a closed mesh). The nearest exit is the
 * innermost. tris: the ntris triangles of thick glass. */
static void host_media(const SptKHost *o, const uint32_t *tris, size_t ntris, const float *from, float *md) {
    const SptKScene *k = &o->k;
    const double dir[3] = {0.5377, 0.7071, 0.4589}; /* along no likely face */
    struct { double t; uint32_t mat; int back; } *hit = NULL;
    size_t n = 0, cap = 0;
    for (size_t q_ = 0; q_ < ntris; q_++) {
        const uint32_t mat = k->mat[tris[q_]];
        const float *v = k->verts + 9 * (size_t)tris[q_];
        double e1[3], e2[3], p[3], q[3], d[3], det = 0.0, u = 0.0, w = 0.0, at = 0.0;
        for (int c = 0; c < 3; c++) { e1[c] = v[3 + c] - v[c]; e2[c] = v[6 + c] - v[c]; d[c] = (double)from[c] - v[c]; }
        for (int c = 0; c < 3; c++) p[c] = dir[(c + 1) % 3] * e2[(c + 2) % 3] - dir[(c + 2) % 3] * e2[(c + 1) % 3];
        for (int c = 0; c < 3; c++) q[c] = d[(c + 1) % 3] * e1[(c + 2) % 3] - d[(c + 2) % 3] * e1[(c + 1) % 3];
        for (int c = 0; c < 3; c++) { det += e1[c] * p[c]; u += d[c] * p[c]; w += dir[c] * q[c]; at += e2[c] * q[c]; }
        if (det == 0.0) continue;
        u /= det; w /= det; at /= det;
        if (u < 0.0 || w < 0.0 || u + w > 1.0 || !(at > 0.0)) continue;
        if (n == cap) {
            void *more = realloc(hit, (cap = cap ? 2 * cap : 64) * sizeof *hit);
            if (!more) break;
            hit = more;
        }
        hit[n].t = at; hit[n].mat = mat;
        hit[n++].back = det < 0.0; /* det = -dir . (e1 x e2) */
    }
    uint32_t in[SPT_MED_MAX];
    int nin = 0;
    for (size_t done = 0; done < n; done++) {
        size_t a = done;
        for (size_t b = done + 1; b < n; b++) if (hit[b].t < hit[a].t) a = b;
        const double t = hit[a].t;
        const uint32_t mat = hit[a].mat;
        const int back = hit[a].back;
        hit[a] = hit[done];
        hit[done].t = t; hit[done].mat = mat; hit[done].back = back;
        if (!back) continue;
        int open = 0; /* front faces of this material met before and not yet left */
        for (size_t b = 0; b < done; b++) if (hit[b].mat == mat) open += hit[b].back ? -1 : 1;
        if (open > 0) continue;
        int have = 0;
        for (int b = 0; b < nin; b++) have |= in[b] == mat;
        if (!have && nin < SPT_MED_MAX) in[nin++] = mat;
    }
    free(hit);
    md[0] = 0.0f;
    while (nin > 0) { /* the outermost first */
        const uint32_t mat = in[--nin];
        const float ior = o->tex[k->mats[mat].lb + SPT_LB_IOR], unknown[3] = {-1.0f, -1.0f, -1.0f};
        spt_med_cross(md, -1, mat, fmaxf(1.0f, fminf(3.0f, ior)), unknown);
    }
}

/* Per band, what material m absorbs (which 0) or scatters (1) at the hit g; sum: added to what it holds. */
static void host_glass_at(const SptKHost *o, const SptMatK *m, const SptGHit *g, int which, float *sum) {
    const SptKScene *k = &o->k;
    for (int b = 0; b < SPT_NB; b += 3) {
        float lam[SPT_NLAMBDA], rec[SPT_GR_N];
        for (int j = 0; j < SPT_NLAMBDA; j++) lam[j] = SPT_LAMBDA0 + 5.0f * (float)(b + j < SPT_NB ? b + j : SPT_NB - 1);
        memcpy(rec, o->tex + m->lb, sizeof rec);
        spt_g_run(k->prog + m->g_off, m->g_n, o->tex + m->g_const, k->texels, o->tex, lam, g, rec);
        for (int j = 0; j < 3 && b + j < SPT_NB; j++) {
            const float ss = rec[SPT_GR_SCATC + j], depth = rec[SPT_GR_TDEPTH];
            if (which) sum[b + j] += depth > 0.0f ? fmaxf(ss, 0.0f) / depth : 0.0f;
            else sum[b + j] += spt_glass_sigma(rec[SPT_GR_TRANSC + j], depth, ss, rec[SPT_GR_TSCAT]);
        }
    }
}

/* The mean over the surface of material mat, of this area among the n triangles tris: from its program, run here. */
#define HOST_TINT_POINTS 64
static void host_glass_mean(const SptKHost *o, const uint32_t *tris, size_t n, size_t mat, double area, int which, float *mean) {
    const SptKScene *k = &o->k;
    const SptMatK *m = &k->mats[mat];
    const int points = (m->g_flags & SPT_GF_VARY) ? HOST_TINT_POINTS : 1;
    const float dir[3] = {0.0f, 0.0f, 1.0f};
    double before = 0.0;
    int at = 0;
    SptGHit g;
    memset(&g, 0, sizeof g);
    for (int b = 0; b < SPT_NB; b++) mean[b] = 0.0f;
    if (points == 1) { host_glass_at(o, m, &g, which, mean); return; } /* the same everywhere */
    for (size_t t = 0; t < n && at < points; t++) { /* at points spread evenly */
        if (k->mat[tris[t]] != mat) continue;
        SptSurf sp;
        spt_surf(k, tris[t], 0.0f, 0.0f, &sp);
        before += sp.area;
        for (; at < points && ((double)at + 0.5) / points * area <= before; at++) {
            float u = sqrtf(((float)at + 0.5f) / (float)points), v = (float)at * 0.61803399f;
            v -= floorf(v);
            spt_g_hit(k->verts, k->uvs, k->nrm, tris[t], u * (1.0f - v), u * v, dir, &g);
            host_glass_at(o, m, &g, which, mean);
        }
    }
    for (int b = 0; b < SPT_NB; b++) mean[b] /= (float)points;
}

/* The tables of thick glass. What spt_med_begin reads, if a path may start inside (start): what
 * each material absorbs. One that varies over its surface (SPT_GF_VARY) is stored as -1 - its mean
 * there, an estimate until the path meets it; a material without a row has -1, no absorption as
 * far as is known. And what each scatters (spt_scatter.h), if any does. */
static int host_glass_tables(SptKHost *o, const uint32_t *tris, size_t n, int start) {
    SptKScene *k = &o->k;
    size_t nmats = 0;
    for (size_t t = 0; t < n; t++)
        if (k->mat[tris[t]] >= nmats) nmats = k->mat[tris[t]] + 1u;
    float *tex = (float *)realloc(o->tex, (o->ntex + 2 * nmats * SPT_NB) * sizeof(float));
    double *area = (double *)calloc(nmats, sizeof *area);
    if (tex) { o->tex = tex; k->tex = tex; }
    if (!tex || !area) { free(area); return 0; }
    for (size_t t = 0; t < n; t++) {
        SptSurf sp;
        spt_surf(k, tris[t], 0.0f, 0.0f, &sp);
        area[k->mat[tris[t]]] += sp.area;
    }
    for (size_t mat = 0; mat < nmats; mat++) {
        SptMatK *m = &o->mats[mat];
        float *row = tex + o->ntex, most = 0.0f;
        if (!(area[mat] > 0.0) || !m->g_n) continue;
        host_glass_mean(o, tris, n, mat, area[mat], 1, row);
        for (int b = 0; b < SPT_NB; b++) most = fmaxf(most, row[b]);
        if (!(most > 0.0f)) continue;
        /* Decide from the whole spectrum, independently of the sampled wavelengths.
         * Repeated mixture weights can otherwise have very high variance. */
        if (tex[m->lb + SPT_GR_TSCAT] == SPT_DIRECT_SIGMA)
            for (int b = 0; b < SPT_NB; b++)
                if (4.0f * row[b] < most) m->g_flags |= SPT_GF_HERO_SCATTER;
        m->ss_off = (uint32_t)o->ntex;
        k->scatter = 1u;
        o->ntex += SPT_NB;
    }
    if (start) {
        float *tab = tex + o->ntex;
        for (size_t i = 0; i < nmats * SPT_NB; i++) tab[i] = -1.0f;
        for (size_t mat = 0; mat < nmats; mat++) {
            const SptMatK *m = &k->mats[mat];
            float mean[SPT_NB];
            if (!(area[mat] > 0.0) || !m->g_n) continue;
            host_glass_mean(o, tris, n, mat, area[mat], 0, mean);
            for (int b = 0; b < SPT_NB; b++)
                tab[mat * SPT_NB + b] = (m->g_flags & SPT_GF_VARY) ? -1.0f - mean[b] : mean[b];
        }
        k->med_sig = (uint32_t)o->ntex;
        o->ntex += nmats * SPT_NB;
    }
    free(area);
    return 1;
}
/* The media of the camera and lamps are found by casting a ray (host_media), and particles and
 * camera paths agree only on closed meshes with the normals out. Says so otherwise. Vertices are
 * welded by position, over all thick glass at once: a surface split between materials is closed. */
typedef struct HostVert { float p[3]; uint32_t at; } HostVert;
static int host_vert_cmp(const void *a, const void *b) {
    const float *p = ((const HostVert *)a)->p, *q = ((const HostVert *)b)->p;
    for (int c = 0; c < 3; c++) if (p[c] != q[c]) return p[c] < q[c] ? -1 : 1;
    return 0;
}
static int host_edge_cmp(const void *a, const void *b) {
    const uint64_t p = *(const uint64_t *)a >> 1, q = *(const uint64_t *)b >> 1;
    return p < q ? -1 : p > q;
}
static uint32_t host_root(uint32_t *up, uint32_t a) {
    while (up[a] != a) a = up[a] = up[up[a]];
    return a;
}
typedef struct HostPart { double volume; float lo[3], hi[3]; } HostPart;
/* Returns 1 if the glass is closed with the normals out. */
static int host_check_glass(const SptKScene *k, const uint32_t *tris, size_t n) {
    int good = 0;
    HostVert *v = (HostVert *)malloc(3 * n * sizeof *v);
    uint32_t *id = (uint32_t *)malloc(3 * n * sizeof *id), *up = (uint32_t *)malloc(3 * n * sizeof *up);
    uint64_t *edge = (uint64_t *)malloc(3 * n * sizeof *edge);
    HostPart *part = (HostPart *)calloc(3 * n, sizeof *part);
    if (!v || !id || !up || !edge || !part) goto done; /* only a warning is lost */
    for (size_t i = 0; i < 3 * n; i++) {
        const float *p = k->verts + 9 * (size_t)tris[i / 3] + 3 * (i % 3);
        for (int c = 0; c < 3; c++) v[i].p[c] = p[c] + 0.0f; /* -0 is 0 */
        v[i].at = (uint32_t)i;
    }
    qsort(v, 3 * n, sizeof *v, host_vert_cmp);
    for (size_t i = 0, first = 0; i < 3 * n; i++) {
        if (host_vert_cmp(&v[first], &v[i])) first = i;
        id[v[i].at] = (uint32_t)first;
        up[i] = (uint32_t)i;
    }
    size_t ne = 0;
    for (size_t t = 0; t < n; t++) {
        const uint32_t *a = id + 3 * t;
        if (a[0] == a[1] || a[1] == a[2] || a[2] == a[0]) continue; /* no area */
        for (int e = 0; e < 3; e++) { /* the edge's two ends, and which way round */
            const uint32_t p = a[e], q = a[(e + 1) % 3];
            edge[ne++] = (((uint64_t)(p < q ? p : q) << 31 | (p < q ? q : p)) << 1) | (uint64_t)(p > q);
            up[host_root(up, p)] = host_root(up, q);
        }
    }
    qsort(edge, ne, sizeof *edge, host_edge_cmp);
    size_t open = 0;
    for (size_t i = 0, j; i < ne; i = j) {
        long way = 0;
        for (j = i; j < ne && edge[j] >> 1 == edge[i] >> 1; j++) way += (edge[j] & 1u) ? -1 : 1;
        open += way != 0;
    }
    if (open) {
        fprintf(stderr, "warning: thick glass is not a closed, consistently wound mesh (%zu edges): what is "
                        "inside it is ambiguous, and caustics will disagree with camera paths\n", open);
        goto done;
    }
    for (size_t i = 0; i < 3 * n; i++)
        for (int c = 0; c < 3; c++) { part[i].lo[c] = INFINITY; part[i].hi[c] = -INFINITY; }
    for (size_t t = 0; t < n; t++) {
        const float *p = k->verts + 9 * (size_t)tris[t];
        HostPart *h = &part[host_root(up, id[3 * t])];
        double a[3], b[3], c[3];
        for (int x = 0; x < 3; x++) { /* about the first vertex of the part, for precision */
            const float o = v[host_root(up, id[3 * t])].p[x];
            a[x] = (double)p[x] - o; b[x] = (double)p[3 + x] - o; c[x] = (double)p[6 + x] - o;
            for (int j = 0; j < 3; j++) { h->lo[x] = fminf(h->lo[x], p[3 * j + x]); h->hi[x] = fmaxf(h->hi[x], p[3 * j + x]); }
        }
        h->volume += a[0] * (b[1] * c[2] - b[2] * c[1]) + a[1] * (b[2] * c[0] - b[0] * c[2]) +
                     a[2] * (b[0] * c[1] - b[1] * c[0]);
    }
    for (size_t i = 0; i < 3 * n; i++) {
        if (!(part[i].volume < 0.0)) continue;
        int cavity = 0; /* a part with normals in is a hollow of one around it */
        for (size_t j = 0; !cavity && j < 3 * n; j++) {
            if (!(part[j].volume > 0.0)) continue;
            cavity = 1;
            for (int c = 0; c < 3; c++) cavity &= part[j].lo[c] <= part[i].lo[c] && part[j].hi[c] >= part[i].hi[c];
        }
        if (!cavity) {
            fprintf(stderr, "warning: thick glass is inside out (normals point in): the camera and lamps are "
                            "taken to be inside it, and caustics will disagree with camera paths\n");
            goto done;
        }
    }
    good = 1;
done:
    free(v); free(id); free(up); free(edge); free(part);
    return good;
}

static int host_nested(SptKHost *o) {
    SptKScene *k = &o->k;
    size_t n = 0;
    for (size_t t = 0; t < o->ntris; t++) n += host_thick(&k->mats[k->mat[t]]);
    if (!n) return 1;
    uint32_t *tris = (uint32_t *)malloc(n * sizeof *tris);
    if (!tris) return 0;
    for (size_t t = 0, at = 0; t < o->ntris; t++)
        if (host_thick(&k->mats[k->mat[t]])) tris[at++] = (uint32_t)t;
    o->glass_closed = host_check_glass(k, tris, n);
    host_media(o, tris, n, k->cam.eye, k->cam_med);
    float *lamps = k->caustics && k->nlights ? (float *)calloc(k->nlights, SPT_MED_N * sizeof(float)) : NULL;
    int any = 0, ok = 1;
    for (uint32_t i = 0; lamps && i < k->nlights; i++) {
        const float *v = k->verts + 9 * (size_t)k->light_tris[i];
        float e1[3], e2[3], at[3], ng[3] = {0.0f, 0.0f, 0.0f};
        for (int c = 0; c < 3; c++) { e1[c] = v[3 + c] - v[c]; e2[c] = v[6 + c] - v[c]; at[c] = (v[c] + v[3 + c] + v[6 + c]) / 3.0f; }
        spt_cross(e1, e2, ng);
        spt_normalize(ng);
        for (int c = 0; c < 3; c++) at[c] += k->eps * ng[c]; /* the side that emits */
        host_media(o, tris, n, at, lamps + (size_t)i * SPT_MED_N);
        any |= lamps[(size_t)i * SPT_MED_N] > 0.0f;
    }
    if (any) {
        const size_t add = (size_t)k->nlights * SPT_MED_N;
        float *tex = (float *)realloc(o->tex, (o->ntex + add) * sizeof(float));
        if (tex) {
            memcpy(tex + o->ntex, lamps, add * sizeof(float));
            k->lamp_med = (uint32_t)o->ntex;
            o->tex = tex;
            k->tex = tex;
            o->ntex += add;
        } else
            ok = 0;
    }
    if (ok) ok = host_glass_tables(o, tris, n, k->cam_med[0] > 0.0f || any);
    free(lamps);
    free(tris);
    return ok;
}

void spt_med_notes(const float *med, size_t n, uint32_t notes[3]) {
    notes[0] = notes[1] = notes[2] = 0u;
    for (size_t i = 0; med && i < n; i++) {
        const uint32_t bits = (uint32_t)med[i * SPT_MED_N + SPT_MED_NOTE];
        notes[0] += (bits & SPT_NOTE_DEEP) != 0u;
        notes[2] += (bits & SPT_NOTE_CROSS) != 0u;
    }
}

int spt_khost_build(const SptScene *s, const SptCamera *cam, uint32_t w,
                    uint32_t h, uint32_t seed, SptKHost *o) {
    memset(o, 0, sizeof *o);
    o->ntris = s->ntris;
    o->nmats = s->nmats;
    o->nlights = s->nlights;
    size_t ntex = 0;
    for (size_t i = 0; i < s->nmats; i++) {
        const SptMaterial *m = &s->mats[i];
        if (m->kd.data) ntex += (size_t)m->kd.w * (size_t)m->kd.h * SPT_NB;
        if (m->ke.data) ntex += (size_t)m->ke.w * (size_t)m->ke.h * SPT_NB;
        if (m->has_lb) ntex += m->code ? SPT_GR_N + 4 * m->nconst + m->ntab : SPT_LB_N;
        o->nprog += 4 * m->ncode;
        if (m->sss) {
            if (m->rough > 0.0f) ntex += 2 * SPT_GGX_NE;
            ntex += (2 + (size_t)m->boundary_t.w * (size_t)m->boundary_t.h +
                     (size_t)m->boundary_r.w * (size_t)m->boundary_r.h) * SPT_NB;
        }
    }
    if (s->env.data) ntex += (size_t)s->env.w * (size_t)s->env.h * SPT_NB;
    if (s->sun.data) ntex += SPT_NB;
    int aniso = 0;
    for (size_t i = 0; i < s->nmats; i++) aniso |= (s->mats[i].g_flags & SPT_GF_ANISO) != 0;
    if (aniso) ntex += SPT_AE_N + SPT_AE_A * SPT_AE_A;
    o->ntex = ntex ? ntex : 1;
    o->mats = (SptMatK *)calloc(s->nmats, sizeof(SptMatK));
    o->tex = (float *)calloc(o->ntex, sizeof(float));
    if (o->nprog) o->prog = (uint32_t *)malloc(o->nprog * sizeof(uint32_t));
    if (!o->mats || !o->tex || (o->nprog && !o->prog)) { spt_khost_free(o); return 0; }
    size_t pc = 0;
    size_t off = 0;
    const uint32_t aniso_off = (uint32_t)(o->ntex - (SPT_AE_N + SPT_AE_A * SPT_AE_A)); /* last */
    if (aniso) spt_aniso_table(o->tex + aniso_off);
    for (size_t i = 0; i < s->nmats; i++) {
        const SptMaterial *m = &s->mats[i];
        SptMatK *d = &o->mats[i];
        if (m->kd.data) {
            size_t n = (size_t)m->kd.w * (size_t)m->kd.h * SPT_NB;
            memcpy(o->tex + off, m->kd.data, n * sizeof(float));
            d->kd_off = (uint32_t)off; d->kd_w = (uint32_t)m->kd.w; d->kd_h = (uint32_t)m->kd.h;
            off += n;
        }
        if (m->ke.data) {
            size_t n = (size_t)m->ke.w * (size_t)m->ke.h * SPT_NB;
            memcpy(o->tex + off, m->ke.data, n * sizeof(float));
            d->ke_off = (uint32_t)off; d->ke_w = (uint32_t)m->ke.w; d->ke_h = (uint32_t)m->ke.h;
            off += n;
        }
        d->emissive = (uint32_t)m->emissive;
        if (m->has_lb) { /* off > 0: every material has a kd */
            d->lb = (uint32_t)off;
            o->k.lb = 1u;
            if (m->code) {
                memcpy(o->tex + off, m->rec0, sizeof m->rec0);
                off += SPT_GR_N;
                memcpy(o->tex + off, m->consts, 4 * m->nconst * sizeof(float));
                d->g_const = (uint32_t)off;
                off += 4 * m->nconst;
                memcpy(o->tex + off, m->tabs, m->ntab * sizeof(float));
                memcpy(o->prog + pc, m->code, 16 * m->ncode);
                for (size_t q = pc; q < pc + 4 * m->ncode; q += 4) /* spectra are tab-relative */
                    if ((o->prog[q] & 255u) == SPT_G_OUTTAB) o->prog[q + 3] += (uint32_t)off;
                off += m->ntab;
                d->g_off = (uint32_t)pc;
                d->g_n = (uint32_t)m->ncode;
                d->g_flags = m->g_flags | (uint32_t)m->priority << 16; /* above the SPT_GF_* */
                if (m->g_flags & SPT_GF_ANISO) d->e_off = aniso_off;
                d->g = m->g; /* of the glass's scattering */
                if (m->g_flags & (SPT_GF_GLASS | SPT_GF_LOBE)) o->k.glass = 1u;
                pc += 4 * m->ncode;
            } else {
                memcpy(o->tex + off, m->lb, sizeof m->lb);
                off += SPT_LB_N;
            }
        }
        if (m->sss) {
            const SptTexture *t3[4] = {&m->sigma_a, &m->sigma_s, &m->boundary_t,
                                       &m->boundary_r};
            uint32_t *o3[4] = {&d->sa_off, &d->ss_off, &d->bt_off, &d->br_off};
            for (int q = 0; q < 4; q++) {
                size_t n = (size_t)t3[q]->w * (size_t)t3[q]->h * SPT_NB;
                memcpy(o->tex + off, t3[q]->data, n * sizeof(float));
                *o3[q] = (uint32_t)off;
                off += n;
            }
            d->bt_wh = (uint32_t)m->boundary_t.w | (uint32_t)m->boundary_t.h << 16;
            d->br_wh = (uint32_t)m->boundary_r.w | (uint32_t)m->boundary_r.h << 16;
            d->sss = 1u;
            d->eta = m->eta;
            d->g = m->g;
            d->alpha = m->rough * m->rough;
            d->e_off = (uint32_t)off;
            spt_mat_boundary(d, o->tex);
            if (d->alpha > 0.0f) off += 2 * SPT_GGX_NE;
        }
    }
    SptKScene *k = &o->k;
    if (s->env.data) {
        size_t n = (size_t)s->env.w * (size_t)s->env.h * SPT_NB;
        memcpy(o->tex + off, s->env.data, n * sizeof(float));
        k->env_off = (uint32_t)off; k->env_w = (uint32_t)s->env.w; k->env_h = (uint32_t)s->env.h;
        off += n;
    }
    /* Importance table for sky NEE: texels weighted by mean radiance times
     * solid angle. 1x1 (constant) skies stay on the BSDF-sampling path. */
    if (s->env.data && (s->env.w > 1 || s->env.h > 1)) {
        int ew = s->env.w, eh = s->env.h;
        size_t n = (size_t)ew * (size_t)eh;
        double *pref = (double *)malloc((n + 1) * sizeof(double));
        float *cdf = (float *)malloc((n + 1) * sizeof(float));
        double total = 0.0;
        if (!pref || !cdf) { free(pref); free(cdf); spt_khost_free(o); return 0; }
        pref[0] = 0.0;
        double dphi = 2.0 * SPT_PI / (double)ew;
        for (int y = 0; y < eh; y++) {
            double c0 = cos(SPT_PI * (double)y / (double)eh);
            double c1 = cos(SPT_PI * (double)(y + 1) / (double)eh);
            double sa = dphi * (c0 - c1);
            for (int x = 0; x < ew; x++) {
                size_t p = (size_t)y * (size_t)ew + (size_t)x;
                double mean = 0.0;
                for (int b = 0; b < SPT_NB; b++) mean += s->env.data[p * SPT_NB + (size_t)b];
                mean /= (double)SPT_NB;
                if (mean > 0.0) total += mean * sa;
                pref[p + 1] = total;
            }
        }
        if (total > 0.0) {
            for (size_t p = 0; p <= n; p++) cdf[p] = (float)(pref[p] / total);
            cdf[n] = 1.0f;
            o->env_cdf = cdf;
            o->env_n = n;
            k->env_cdf = cdf;
            k->env_n = (uint32_t)n;
        } else
            free(cdf);
        free(pref);
    }
    if (s->sun.data) {
        memcpy(o->tex + off, s->sun.data, SPT_NB * sizeof(float));
        k->sun_off = (uint32_t)off;
        k->has_sun = 1u;
        off += SPT_NB;
        memcpy(k->sun_dir, s->sun_dir, sizeof k->sun_dir);
        double sh = sin(0.5 * (double)s->sun_half_angle);
        k->sun_omc = (float)(2.0 * sh * sh);
    }
    for (int i = 0; i < SPT_NB; i++)
        for (int c = 0; c < 3; c++) o->cmf[i * 3 + c] = SP_CMF[i][c];

    k->verts = s->verts;
    k->uvs = s->uvs;
    k->nrm = s->nrm;
    k->mat = s->mat;
    k->mats = o->mats;
    k->tex = o->tex;
    k->prog = o->prog;
    k->texels = s->texels;
    o->ntexels = s->ntexels;
    k->light_tris = s->light_tris;
    k->light_cdf = s->light_cdf;
    k->light_pmf = s->light_pmf;
    k->tri_light = s->tri_light_index;
    k->cmf = o->cmf;
    k->nlights = (uint32_t)s->nlights;
    for (size_t i = 0; i < s->nlights; i++) k->emit |= s->mats[s->mat[s->light_tris[i]]].g_flags & SPT_GF_EMIT;
    light_shares(k);
    k->w = w;
    k->h = h;
    k->seed = seed;
    float scale = 0.0f;
    for (size_t i = 0; i < s->ntris * 9; i++) scale = fmaxf(scale, fabsf(s->verts[i]));
    k->eps = 1e-5f * (scale > 1.0f ? scale : 1.0f);

    SptCamK *c = &k->cam;
    memcpy(c->eye, cam->eye, sizeof c->eye);
    for (int i = 0; i < 3; i++) c->fwd[i] = cam->target[i] - cam->eye[i];
    spt_normalize(c->fwd);
    spt_cross(c->right, c->fwd, cam->up);
    spt_normalize(c->right);
    spt_cross(c->up, c->right, c->fwd);
    c->tan_h = tanf(cam->fov_deg * SPT_PI / 360.0f);
    c->tan_w = c->tan_h * (float)w / (float)h;
    if (!host_caustics(o, s)) { spt_khost_free(o); return 0; }
    if (!host_nested(o)) { spt_khost_free(o); return 0; }
    host_sun_cdf(o);
    return 1;
}

/* Mean strength of the graph's emission over a triangle, at n points and three wavelengths,
 * seen head on. It only sets how often the triangle is sampled as a light. */
float spt_emit_mean(const SptScene *s, size_t tri, int n) {
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        float rec[SPT_GR_N];
        graph_at(s, tri, i, n, rec);
        for (int j = 0; j < 3; j++) {
            float x = rec[SPT_GR_EMIT + j] * rec[SPT_GR_EMITS];
            if (x > 0.0f && x < 1e30f) sum += x;
        }
    }
    return (float)(sum / (3.0 * n));
}

void spt_khost_free(SptKHost *k) {
    free(k->mats);
    free(k->tex);
    free(k->env_cdf);
    free(k->prog);
    free(k->cast_tris);
    free(k->cast_cdf);
    memset(k, 0, sizeof *k);
}

/* ---- host shading over a tracer ------------------------------------------ */
typedef struct {
    SptRenderer base;
    SptTracer *tr;
} HostRenderer;

_Static_assert(sizeof(SptRay) == sizeof(lrt_ray), "SptRay must match lrt_ray");
_Static_assert(sizeof(SptHit) == sizeof(lrt_hit), "SptHit must match lrt_hit");
_Static_assert(sizeof(SptMatK) == 96, "SptMatK is 24 words: vk/spt_shade.comp mats(i) stride");

/* Puts the views in the order of the grid's lists, so that a search reads memory in a row. */
static void host_views_pack(SptKScene *k, SptView **spare) {
    enum { PART = 1024 };
    const long parts = (long)((k->gridn + PART - 1u) / PART);
    uint32_t *at = (uint32_t *)calloc((size_t)parts + 1u, sizeof *at);
    SptView *from = k->views, *to = *spare;
    if (!at) return; /* only slower */
#pragma omp parallel for schedule(static)
    for (long q = 0; q < parts; q++)
        for (uint32_t c = (uint32_t)q * PART; c < k->gridn && c < (uint32_t)(q + 1) * PART; c++)
            for (uint32_t i = k->grid[1u + c]; i != SPT_NO_HIT; i = from[i].next) at[q + 1]++;
    for (long q = 0; q < parts; q++) at[q + 1] += at[q];
#pragma omp parallel for schedule(static)
    for (long q = 0; q < parts; q++) {
        uint32_t n = at[q];
        for (uint32_t c = (uint32_t)q * PART; c < k->gridn && c < (uint32_t)(q + 1) * PART; c++) {
            uint32_t i = k->grid[1u + c];
            if (i != SPT_NO_HIT) k->grid[1u + c] = n;
            for (; i != SPT_NO_HIT; n++) {
                to[n] = from[i];
                i = from[i].next;
                if (i != SPT_NO_HIT) to[n].next = n + 1u;
            }
        }
    }
    for (uint32_t n = at[parts]; n < k->w * k->h; n++) to[n].info = 0u; /* the rest are none */
    free(at);
    k->views = to;
    *spare = from;
}

static int host_render(SptRenderer *rr, const SptKHost *kh, int spp, int depth,
                       float *xyz, float *bands, int32_t *prim_mat) {
    SptTracer *tr = ((HostRenderer *)rr)->tr;
    const SptKScene *k = &kh->k;
    const uint32_t N = k->w * k->h;
    SptPath *P = (SptPath *)calloc(N, sizeof(SptPath));
    SptShadow *S = (SptShadow *)calloc(N, sizeof(SptShadow));
    SptRay *rays = (SptRay *)malloc(N * sizeof(SptRay));
    SptRay *srays = (SptRay *)malloc(N * sizeof(SptRay));
    SptHit *hits = (SptHit *)malloc(N * sizeof(SptHit));
    uint8_t *occ = (uint8_t *)malloc(N);
    int ok = P && S && rays && srays && hits && occ;
    SptKScene kk = *k;
    kk.spp = (uint32_t)spp;
    kk.max_depth = (uint32_t)depth;
    kk.rec = kk.prog ? (float *)calloc((size_t)N * (SPT_GR_N + SPT_MED_N), sizeof(float)) : NULL;
    ok = ok && (!kk.prog || kk.rec);
    if (ok) {
#pragma omp parallel for
        for (long i = 0; i < (long)N; i++) spt_k_raygen(&kk, (uint32_t)i, P, rays);
    }
    /* iterate until every pixel has traced all its samples (path regeneration) */
    for (long alive = 1; ok && alive;) {
        tr->closest(tr, (const lrt_ray *)rays, (lrt_hit *)hits, N);
        if (kk.vol) {
#pragma omp parallel for schedule(dynamic, 256)
            for (long i = 0; i < (long)N; i++) spt_k_volume(&kk, (uint32_t)i, P, rays, hits, srays, S, xyz, bands);
        }
        if (kk.scatter) {
#pragma omp parallel for schedule(dynamic, 1024)
            for (long i = 0; i < (long)N; i++) spt_k_scatter(&kk, (uint32_t)i, P, rays, hits, srays, S);
        }
        if (kk.prog) {
#pragma omp parallel for schedule(dynamic, 1024)
            for (long i = 0; i < (long)N; i++)
                if (hits[i].prim_id != SPT_VOL_HIT) spt_k_graph(&kk, (uint32_t)i, P, rays, hits);
        }
#pragma omp parallel for
        for (long i = 0; i < (long)N; i++)
            if (hits[i].prim_id != SPT_VOL_HIT) spt_k_shade(&kk, (uint32_t)i, P, rays, hits, srays, S, xyz, bands, prim_mat);
        if (kk.emit) {
#pragma omp parallel for schedule(dynamic, 1024)
            for (long i = 0; i < (long)N; i++) spt_k_emit(&kk, (uint32_t)i, P, srays, S);
        }
        tr->occluded(tr, (const lrt_ray *)srays, occ, N);
        if (kk.vol) {
#pragma omp parallel for schedule(dynamic, 256)
            for (long i = 0; i < (long)N; i++) spt_k_volume_shadow(&kk, (uint32_t)i, P, srays, S, occ[i]);
        }
        alive = 0;
#pragma omp parallel for reduction(+ : alive)
        for (long i = 0; i < (long)N; i++)
            alive += spt_k_resolve(&kk, (uint32_t)i, P, rays, S, occ[i], xyz, bands);
    }
    SptView *spare = NULL;
    if (ok && kk.caustics) { /* spt_light.h */
        kk.cone_px = 0.0f; /* a particle has no footprint */
        spt_light_iteration(&kk, 0u);
        kk.aim = (float *)malloc(6u * SPT_AIM_MAX * SPT_AIM_MAX * sizeof(float));
        ok = kk.aim != NULL;
        if (ok && kk.gather > 0.0f) {
            kk.views = (SptView *)malloc((size_t)N * sizeof(SptView));
            kk.grid = (uint32_t *)malloc(((size_t)kk.gridn + 1u) * sizeof(uint32_t));
            spare = (SptView *)malloc((size_t)N * sizeof(SptView));
            ok = kk.views && kk.grid && spare;
        }
    }
    /* each iteration: view paths, if any, then particles */
    for (uint32_t step = kk.gather > 0.0f ? 0u : 1u; ok && kk.caustics && step < 2u * kk.iters; step++) {
      if (!(step & 1u) && !(kk.gather > 0.0f)) continue; /* no view paths */
      spt_light_iteration(&kk, step / 2u);
      if (step & 1u) spt_k_aim_build(&kk);
#pragma omp parallel for
      for (long i = 0; i < (long)N; i++)
          if (step & 1u) spt_k_light_start(&kk, (uint32_t)i, P, rays, S);
          else spt_k_view_start(&kk, (uint32_t)i, P, rays, S);
      for (long alive = 1; alive;) {
        tr->closest(tr, (const lrt_ray *)rays, (lrt_hit *)hits, N);
#pragma omp parallel for schedule(dynamic, 1024)
        for (long i = 0; i < (long)N; i++) {
            if (kk.scatter) spt_k_scatter(&kk, (uint32_t)i, P, rays, hits, srays, S);
            if (kk.prog && hits[i].prim_id != SPT_VOL_HIT) spt_k_graph(&kk, (uint32_t)i, P, rays, hits);
            spt_k_light_shade(&kk, (uint32_t)i, P, rays, hits, srays, S);
        }
        tr->occluded(tr, (const lrt_ray *)srays, occ, N);
        alive = 0;
#pragma omp parallel for reduction(+ : alive)
        for (long i = 0; i < (long)N; i++)
            alive += spt_k_light_resolve(&kk, (uint32_t)i, P, rays, S, occ[i], xyz, bands);
      }
      if (step & 1u) {
          if (!(kk.gather > 0.0f)) continue;
#pragma omp parallel for
          for (long i = 0; i < (long)N; i++) spt_k_view_flush(&kk, (uint32_t)i, xyz, bands);
          continue;
      }
#pragma omp parallel for
      for (long i = 0; i < (long)N; i++) spt_k_view_insert(&kk, (uint32_t)i);
      host_views_pack(&kk, &spare);
    }
    if (ok && kk.glass && kk.rec) spt_med_notes(kk.rec + (size_t)N * SPT_GR_N, N, rr->notes);
    free(P); free(S); free(rays); free(srays); free(hits); free(occ); free(kk.rec); free(kk.views); free(spare); free(kk.grid); free(kk.aim);
    return ok;
}

static int host_graph(SptRenderer *r, const SptKHost *kh, uint32_t n, const SptPath *P, const SptRay *rays,
                      const SptHit *hits, float *rec) {
    SptKScene k = kh->k;
    (void)r;
    k.rec = rec;
#pragma omp parallel for schedule(dynamic, 1024)
    for (long i = 0; i < (long)n; i++) spt_k_graph(&k, (uint32_t)i, P, rays, hits);
    return 1;
}

static void host_destroy(SptRenderer *r) {
    HostRenderer *h = (HostRenderer *)r;
    if (h->tr) h->tr->destroy(h->tr);
    free(h);
}

SptRenderer *spt_renderer_host(SptTracer *tr) {
    if (!tr) return NULL;
    HostRenderer *h = (HostRenderer *)calloc(1, sizeof *h);
    if (!h) { tr->destroy(tr); return NULL; }
    h->base.render = host_render;
    h->base.destroy = host_destroy;
    h->base.graph = host_graph;
    h->base.name = tr->name;
    h->tr = tr;
    return &h->base;
}

#ifndef SPT_HAVE_CUDA
SptRenderer *spt_renderer_cuda(const SptScene *s) { (void)s; return NULL; }
#endif
#ifndef SPT_HAVE_VK
SptRenderer *spt_renderer_vk(const SptScene *s) { (void)s; return NULL; }
#endif
