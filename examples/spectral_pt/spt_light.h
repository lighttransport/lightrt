/* spt_light.h - caustics: paths from the lamps and the sun through glass (--caustics K).
 *
 * A camera path finds a small lamp behind thick glass only by chance. With
 * SptKScene.caustics = K > 0 those paths are drawn from the other end: K particles per
 * pixel leave the lamps and the sun for a point of a thick glass surface, are traced on, and
 * every later vertex that can be evaluated is connected to the camera. Which end draws a
 * path depends only on the path, so nothing is counted twice and nothing is blurred:
 *
 *   light end:  the vertex next to the lamp is thick glass or a mirror (*), the vertex next to the camera is
 *               neither thick glass, skin nor left by a mirror lobe, and no vertex is skin;
 *   camera:     everything else, i.e. spt_k_shade_mode drops exactly the paths above.
 *
 * Seen through thick glass or in a mirror a caustic cannot be connected to the camera. With
 * SptKScene.gather > 0 a view path of every pixel goes on through thick glass, mirror lobes and
 * mirrors (*) to the first other vertex, x, and particles that land within a
 * radius r of x add their light there: this blurs the caustic by r, about two pixels. "Next to the
 * camera" then means x. Particles and views run in iterations, each with three wavelengths for all
 * pixels, evenly spaced over the iterations: view paths, then a grid of them, then particles.
 * Without gather there are only particles, in eight iterations, so that they learn where to start.
 *
 * (*) SPT_GF_MIRROR: metal and clear thin walls with a constant roughness below 0.15. Only with
 * gather: such a surface can be connected, but so badly that it is as noisy as glass.
 *
 * On a polished surface (SPT_GF_POLISH: plastic, a coat, metal with a textured roughness) every
 * bounce is judged by itself: by the sharp lobe (spt_polished) it counts as one by a mirror, else as
 * one by an ordinary surface. A view path that arrives there does either, by a coin; a particle
 * that starts there takes the sharp lobe. Which end draws a path still depends only on the path.
 *
 * Lamps whose emission is a graph stay with the camera. Included at the end of spt_kernel.h; vk/spt_shade.comp has the GLSL port. */
#ifndef SPT_LIGHT_H_
#define SPT_LIGHT_H_

#define SPT_LIGHT_PASS 0x80000000u /* on SptPath.sample: random numbers no camera path uses */
#define SPT_VIEW_PASS 0x40000000u  /* the same for view paths; below 2^30 samples */
#define SPT_VIEW_VALID 0x80000000u
#define SPT_VIEW_INSIDE 0x40000000u /* in glass that scatters (spt_scatter.h): ng[0] is its material + 1 */
#define SPT_VIEW_DEPTH(info) (((info) & 0x3FFFFFFFu) >> 1)
#define SPT_VIEW_END 0.75f         /* of the view paths end at a polished surface, the others go on by its sharp lobe */

SPT_FN uint32_t spt_float_uint(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
SPT_FN float spt_uint_float(uint32_t u) { float x; memcpy(&x, &u, 4); return x; }
SPT_FN void spt_umax(uint32_t *a, uint32_t x) {
#ifdef __CUDA_ARCH__
    atomicMax(a, x);
#else
    for (uint32_t o = *(volatile uint32_t *)a; o < x && !__sync_bool_compare_and_swap(a, o, x);) o = *(volatile uint32_t *)a;
#endif
}
SPT_FN uint32_t spt_swap(uint32_t *a, uint32_t x) {
#ifdef __CUDA_ARCH__
    return atomicExch(a, x);
#else
    uint32_t o;
    do o = *(volatile uint32_t *)a; while (!__sync_bool_compare_and_swap(a, o, x));
    return o;
#endif
}

SPT_FN void spt_splat_add(float *a, float x) {
#ifdef __CUDA_ARCH__
    atomicAdd(a, x);
#else
#pragma omp atomic
    *a += x;
#endif
}
/* spt_accum for a pixel that other particles may write at the same time */
SPT_FN void spt_splat(const float *cmf, float *xyz, float *bands, const float *lam, const float *L) {
    const float w = (SPT_LAMBDA1 - SPT_LAMBDA0) / (float)SPT_NLAMBDA;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        if (!(L[j] > 0.0f)) continue;
        float c[3];
        spt_cmf(cmf, lam[j], c);
        for (int k = 0; k < 3; k++) spt_splat_add(&xyz[k], L[j] * c[k] * w);
        int b = (int)((lam[j] - SPT_LAMBDA0) / 5.0f);
        if (b >= 0 && b < SPT_NBANDS) spt_splat_add(&bands[b], L[j] * w / 5.0f);
    }
}

/* First index in cdf[0, n) not below u. */
SPT_FN uint32_t spt_cdf_find(const float *cdf, uint32_t n, float u) {
    uint32_t lo = 0u, hi = n - 1u;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2u;
        if (cdf[mid] < u) lo = mid + 1u; else hi = mid;
    }
    return lo;
}

/* A particle starts at a point of a lamp, picked as next-event estimation picks it, towards
 * a point y of the glass, uniform by area; the ray must arrive at y's triangle (sh->light)
 * first. Close to a lamp few such pairs carry most of the light, so a quarter of the
 * particles take a cosine-distributed direction instead, and spt_k_light_shade divides by
 * the mixture of the two densities, for which pdf_bsdf holds the second. The sun's rays are
 * parallel, so y and a direction in its disc are enough: pdf_bsdf = 0 and T is complete. */
#define SPT_LIGHT_FREE 0.25f

/* Most starts light nothing the camera sees, so the iterations learn which ones do. The random
 * numbers a particle starts from are cut into aimdir^2 cells for each of three ways to start: 0
 * the sun, 1 from a lamp to the glass (both over the casters, and aimsub^2 parts of their
 * triangles), 2 from a lamp in any direction. A cell is drawn by what its particles added to the
 * image in the iterations before, and the weight divided by how much more often that makes it.
 * This only changes the random numbers, so all densities stay as they are; and nothing is
 * biased, for the table is fixed before an iteration's numbers are drawn.
 * aim: 3 aimdir^2 sums of what was added, then as many running sums of the cells' probabilities. */
#define SPT_AIM_MAX 64u    /* of aimdir */
#define SPT_AIM_KEEP 0.25f /* the share of particles that start by chance, so that no weight grows more than fourfold */
SPT_FN float spt_aim_base(const SptKScene *s, uint32_t way) { /* by chance: the probability of a cell */
    const float ps = s->has_sun ? s->p_sun / (s->p_sun + s->p_light) : 0.0f;
    return (way == 0u ? ps : (1.0f - ps) * (way == 1u ? 1.0f - SPT_LIGHT_FREE : SPT_LIGHT_FREE)) / (float)(s->aimdir * s->aimdir);
}
/* Before the particles of an iteration, by one thread: the table from the sums so far, each
 * rounded down to a power of two, and only at iterations 0, 1, 2, 4, 8, ... That is as good, and
 * a path that turns at an edge on one backend only then seldom changes where all others start. */
SPT_FN float spt_aim_round(float x) { return spt_uint_float(spt_float_uint(x) & 0x7F800000u); }
SPT_FN void spt_k_aim_build(const SptKScene *s) {
    const uint32_t m = s->aimdir * s->aimdir, n = 3u * m;
    float sum = 0.0f, at = 0.0f;
    if (s->iter & (s->iter - 1u)) return;
    if (s->iter == 0u) for (uint32_t c = 0u; c < n; c++) s->aim[c] = 0.0f;
    for (uint32_t c = 0u; c < n; c++) sum += spt_aim_round(s->aim[c]);
    for (uint32_t c = 0u; c < n; c++) {
        const float base = spt_aim_base(s, c / m);
        at += sum > 0.0f ? SPT_AIM_KEEP * base + (1.0f - SPT_AIM_KEEP) * (spt_aim_round(s->aim[c]) / sum) : base;
        s->aim[n + c] = at;
    }
}
/* Particle p added L to the image. */
SPT_FN void spt_aim_learn(const SptKScene *s, const SptPath *p, const float *L) {
    const float sum = L[0] + L[1] + L[2];
    if (sum > 0.0f) spt_splat_add(&s->aim[(uint32_t)p->dist], fminf(sum, 1e30f));
}
SPT_FN void spt_light_start(const SptKScene *s, uint32_t i, SptPath *p, SptRay *r, SptShadow *sh) {
    const uint32_t pass = p->sample;
    p->alive = 1u;
    p->depth = p->medium = p->mirror = p->mono = 0u;
    p->pdf_bsdf = p->cone = 0.0f;
    p->sigma[0] = p->sigma[1] = p->sigma[2] = 0.0f;
    float *md = spt_med(s, i);
    if (md) md[0] = 0.0f; /* the sun is outside all glass; a lamp may not be, below */
    sh->valid = 0u;
    float hero = s->gather > 0.0f ? s->hero : spt_rnd(i, pass, 0u, 0u, s->seed);
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        float x = hero + (float)(j % 3) / 3.0f;
        p->T[j] = j < 3 ? (float)SPT_NLAMBDA / 3.0f : 0.0f;
        p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
    }
    const float ps = s->has_sun ? s->p_sun / (s->p_sun + s->p_light) : 0.0f;
    const uint32_t cells = s->aimdir * s->aimdir;
    const float *cdf = s->aim + 3u * cells;
    const float all = cdf[3u * cells - 1u];
    const uint32_t cell = spt_cdf_find(cdf, 3u * cells, spt_rnd(i, pass, 0u, 1u, s->seed) * all), way = cell / cells;
    const float more = (cdf[cell] - (cell ? cdf[cell - 1u] : 0.0f)) / all / spt_aim_base(s, way);
    if (!(more > 0.0f)) { p->alive = 0u; spt_inert(r); return; } /* a way there is not */
    p->dist = (float)cell;
    const uint32_t e = cell % cells, across = way == 2u ? s->aimdir : s->aimsub, parts = across * across;
    const float su = sqrtf(((float)(e % across) + spt_rnd(i, pass, 0u, 5u, s->seed)) / (float)across);
    const float sv = ((float)(e / across % across) + spt_rnd(i, pass, 0u, 6u, s->seed)) / (float)across;
    const float uq = ((float)(e / parts) + spt_rnd(i, pass, 0u, 4u, s->seed)) / (float)(cells / parts);
    const int from_sun = way == 0u;
    const float *cast = s->light_cdf + s->nlights + (from_sun ? s->ncast : 0u);
    const uint32_t q = spt_cdf_find(cast, s->ncast, uq);
    SptSurf y;
    sh->light = s->light_tris[s->nlights + q];
    spt_surf(s, sh->light, sv * su, 1.0f - su, &y);
    spt_normalize(y.ng);
    float u1 = spt_rnd(i, pass, 0u, 2u, s->seed), u2 = spt_rnd(i, pass, 0u, 3u, s->seed);
    float d[3], o[3], w = s->cast_area;
    if (s->mats[s->mat[sh->light]].g_flags & SPT_GF_POLISH) w /= s->cast_polish;
    if (from_sun) {
        float t = u1 * s->sun_omc, ct = 1.0f - t, st = sqrtf(t * (2.0f - t)), ph = 2.0f * SPT_PI * u2;
        float sx[3], sy[3];
        spt_frame(s->sun_dir, sx, sy);
        for (int c = 0; c < 3; c++) {
            d[c] = -(st * cosf(ph) * sx[c] + st * sinf(ph) * sy[c] + ct * s->sun_dir[c]);
            o[c] = y.p[c] - d[c] * s->far;
        }
        const float prob = cast[q] - (q ? cast[q - 1u] : 0.0f);
        w = prob > 0.0f ? y.area / prob * 2.0f * SPT_PI * s->sun_omc / ps * fabsf(spt_dot(y.ng, d)) : 0.0f;
        for (int j = 0; j < 3; j++) p->T[j] *= w * spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]);
    } else {
        /* the lamp's number picks the triangle, its remainder a point's first coordinate */
        const uint32_t li = spt_cdf_find(s->light_cdf, s->nlights, u1);
        const uint32_t lt = s->light_tris[li];
        const SptMatK *lm = &s->mats[s->mat[lt]];
        SptSurf x;
        float b = sqrtf(spt_rnd(i, pass, 0u, 7u, s->seed)), cx;
        const int by_dir = way == 2u;
        spt_surf(s, lt, u2 * b, 1.0f - b, &x);
        spt_normalize(x.ng);
        for (int c = 0; c < 3; c++) { o[c] = x.p[c] + x.ng[c] * s->eps; d[c] = y.p[c] - o[c]; }
        if (by_dir) {
            float tx[3], ty[3];
            const float ph = 2.0f * SPT_PI * sv, z = sqrtf(fmaxf(0.0f, 1.0f - su * su));
            spt_frame(x.ng, tx, ty);
            for (int c = 0; c < 3; c++) d[c] = su * cosf(ph) * tx[c] + su * sinf(ph) * ty[c] + z * x.ng[c];
            sh->light = SPT_NO_HIT;
        }
        spt_normalize(d);
        cx = spt_dot(d, x.ng);
        p->pdf_bsdf = cx / SPT_PI;
        w = !(cx > 0.0f) || (lm->g_flags & SPT_GF_EMIT) ? 0.0f : x.area / (s->light_pmf[li] * (1.0f - ps)) * cx;
        for (int j = 0; j < 3; j++)
            p->T[j] *= w * spt_tex(s->tex, lm->ke_off, lm->ke_w, lm->ke_h, x.uv[0], x.uv[1], p->lam[j]);
        if (s->lamp_med && md) { /* a lamp inside glass: its media, and its weight is flux over n^2 there */
            const float *in = s->tex + s->lamp_med + (size_t)li * SPT_MED_N;
            spt_med_begin(s, md, in, p->lam, p->sigma);
            const float n = spt_med_ior(md, spt_med_top(s, md, -1));
            for (int j = 0; j < 3; j++) p->T[j] /= n * n;
        }
    }
    for (int j = 0; j < 3; j++) p->T[j] /= more;
    spt_set_ray(r, o, d, 1e30f);
    if (!(p->T[0] + p->T[1] + p->T[2] > 0.0f)) { p->alive = 0u; spt_inert(r); }
}

SPT_FN void spt_k_light_start(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptShadow *S) {
    S[i].valid = P[i].alive = 0u;
    spt_inert(&rays[i]);
    if (i >= s->extra && !s->per) return;
    P[i].sample = SPT_LIGHT_PASS | s->iter * (s->per + 1u);
    spt_light_start(s, i, &P[i], &rays[i], &S[i]);
}

/* Iteration it of k->iters. With gather 16 to 64 of them: 48 wavelengths or more, at any number of
 * particles. Without, eight, only to learn. */
SPT_FN void spt_light_iteration(SptKScene *k, uint32_t it) {
    const uint32_t n = k->w * k->h;
    k->iter = it;
    k->iters = !(k->gather > 0.0f) ? 8u : k->caustics < 16u ? 16u : k->caustics < 64u ? k->caustics : 64u;
    k->per = k->caustics / k->iters;
    k->extra = (uint32_t)(((uint64_t)(k->caustics % k->iters) * n + k->iters - 1u) / k->iters);
    k->perpix = (float)k->iters * ((float)k->per + (float)k->extra / (float)n);
    /* some eight particles or more for each cell; parts of a triangle only if every triangle has a cell */
    const uint64_t np = (uint64_t)k->per * n + k->extra;
    for (k->aimdir = 4u; k->aimdir < SPT_AIM_MAX && 96u * k->aimdir * k->aimdir <= np;) k->aimdir *= 2u;
    for (k->aimsub = 1u; (uint64_t)k->aimsub * k->aimsub * 4u * k->ncast <= k->aimdir * k->aimdir;) k->aimsub *= 2u;
    if (k->gather > 0.0f) k->hero = ((float)it + spt_rnd(0u, SPT_VIEW_PASS, 0u, 0u, k->seed)) / (float)k->iters; /* evenly spaced */
}

/* ---- view paths (gather > 0) ---- */
SPT_FN void spt_k_view_start(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptShadow *S) {
    SptPath *p = &P[i];
    if (i < s->gridn) s->grid[1u + i] = SPT_NO_HIT;
    if (i == 0u) s->grid[0] = 0u;
    s->views[i].info = 0u;
    s->views[i].pixel = i;
    s->views[i].sum[0] = s->views[i].sum[1] = s->views[i].sum[2] = 0.0f;
    S[i].valid = 0u;
    p->sample = SPT_VIEW_PASS | s->iter;
    spt_start_path(s, i, p, &rays[i]);
    p->dist = 0.0f;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        float x = s->hero + (float)(j % 3) / 3.0f;
        p->T[j] = j < 3 ? 1.0f : 0.0f; /* the particle has the weight of its wavelengths */
        p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
    }
    float *md = spt_med(s, i);
    if (md) spt_med_begin(s, md, s->cam_med, p->lam, p->sigma); /* for these wavelengths */
}

SPT_FN uint32_t spt_grid_slot(const SptKScene *s, const int32_t *c) {
    return 1u + (spt_hash4((uint32_t)c[0], (uint32_t)c[1], (uint32_t)c[2], 0u) & (s->gridn - 1u));
}
/* A particle searches SPT_GRID_SIDE cells each way: with 2 a cell is twice as wide as the largest radius,
 * with 3 as wide. More of them hold fewer views that are too far away, which pays on a GPU. */
#ifndef SPT_GRID_SIDE
#ifdef __CUDA_ARCH__
#define SPT_GRID_SIDE 3
#else
#define SPT_GRID_SIDE 2
#endif
#endif
#define SPT_GRID_CELLS (SPT_GRID_SIDE * SPT_GRID_SIDE * SPT_GRID_SIDE)
SPT_FN float spt_grid_cell(const SptKScene *s) { return 2.0f / (float)(SPT_GRID_SIDE - 1) * spt_uint_float(s->grid[0]); }
/* The n-th cell c around p and its first view; none if the cell is farther than the largest radius. */
SPT_FN uint32_t spt_grid_first(const SptKScene *s, const float *p, float cell, int n, int32_t *c) {
    const float rmax = spt_uint_float(s->grid[0]);
    float d2 = 0.0f;
    for (int k = 0; k < 3; k++, n /= SPT_GRID_SIDE) {
        c[k] = (int32_t)floorf(p[k] / cell - 0.5f * (float)(SPT_GRID_SIDE - 1)) + n % SPT_GRID_SIDE;
        const float a = (float)c[k] * cell - p[k], d = fmaxf(fmaxf(a, -a - cell), 0.0f);
        d2 += d * d;
    }
    return d2 < 1.001f * rmax * rmax ? s->grid[spt_grid_slot(s, c)] : SPT_NO_HIT;
}
/* Is a view in cell c, or in another with the same slot? */
SPT_FN int spt_grid_in(const SptView *v, float cell, const int32_t *c) {
    for (int k = 0; k < 3; k++) if ((int32_t)floorf(v->p[k] / cell) != c[k]) return 0;
    return 1;
}
/* After all view paths. */
SPT_FN void spt_k_view_insert(const SptKScene *s, uint32_t i) {
    SptView *v = &s->views[i];
    if (!v->info) return;
    const float cell = spt_grid_cell(s);
    int32_t c[3];
    for (int k = 0; k < 3; k++) c[k] = (int32_t)floorf(v->p[k] / cell);
    v->next = spt_swap(&s->grid[spt_grid_slot(s, c)], i);
}

/* The surface at a particle's hit; n and ns face where the particle came from. */
typedef struct SptLHit {
    const SptMatK *m;
    const float *t, *g, *lobe;
    uint32_t tri;
    float n[3], ns[3], kd[SPT_NLAMBDA];
    int thin;
    float outer; /* nested glass: the index on the other side, 0 = air */
} SptLHit;

/* A particle's weight is flux over n^2 of where it is, from the squared index at each refraction:
 * the radiance it gives a camera inside glass needs that glass's n^2. */
SPT_FN float spt_light_camera(const SptKScene *s) {
    const float n = spt_med_ior(s->cam_med, spt_med_top(s, s->cam_med, -1));
    return n * n;
}

/* What spt_k_shade_mode sets up for a viewer along dir: normals (n, ns) that face it, and the BSDF. */
SPT_FN void spt_light_view(const SptKScene *s, const SptPath *p, const SptLHit *h, const float *dir, float *n, float *ns, SptLb *b) {
    const float side = spt_dot(h->n, dir) < 0.0f ? 1.0f : -1.0f;
    for (int c = 0; c < 3; c++) { n[c] = side * h->n[c]; ns[c] = side * h->ns[c]; }
    if (!(spt_dot(ns, dir) < 0.0f)) for (int c = 0; c < 3; c++) ns[c] = n[c];
    if (!h->m->lb) return;
    const int one = p->mono != 0u;
    float k3[3], l3[3], du[3] = {0.0f, 0.0f, 0.0f};
    for (int j = 0; j < 3; j++) { k3[j] = h->kd[one ? 0 : j]; l3[j] = p->lam[one ? 0 : j]; }
    if (h->t[SPT_LB_WAVE + 7] > 0.0f || h->t[SPT_LB_WAVE + 8] > 0.0f) spt_tri_du(s, h->tri, du);
    spt_lb_init(h->t, h->g, one, k3, l3, ns, dir, du, b);
    if (h->m->g_flags & (SPT_GF_GLASS | SPT_GF_LOBE)) spt_lb_glass(b, h->g, one, h->thin);
    if (h->outer > 0.0f) {
        b->q.outer_ior = h->outer;
        b->q.film.weight = 0.0f;
    }
    if (h->lobe && h->lobe[SPT_GR_LOBE] >= SPT_LOBE_ANISO) {
        spt_tri_du(s, h->tri, du);
        spt_lb_brush(ns, du, 0.0f, b->tx, b->ty);
        b->v = lb_normalize(lb_v(-spt_dot(dir, b->tx), -spt_dot(dir, b->ty), -spt_dot(dir, ns)));
    }
}

/* f |cos| for light from wi and a viewer along dir, exactly as a camera path evaluates it. */
/* sharp: at a polished surface only bounces that are (1) or are not (0) by its sharp lobe; -1: all */
SPT_FN int spt_light_eval(const SptKScene *s, const SptPath *p, const SptLHit *h, const float *dir, const float *wi, int sharp, float *f) {
    float n[3], ns[3];
    SptLb b;
    spt_light_view(s, p, h, dir, n, ns, &b);
    const float cn = spt_dot(n, wi), cs = spt_dot(ns, wi);
    f[3] = 0.0f;
    if (!(cn * cs > 0.0f) || (!h->thin && !(cs > 0.0f))) return 0;
    if (!h->m->lb) {
        for (int j = 0; j < SPT_NLAMBDA; j++) f[j] = h->kd[j] / SPT_PI * cs;
        return 1;
    }
    LbV l = lb_v(spt_dot(wi, b.tx), spt_dot(wi, b.ty), cs);
    if (sharp >= 0 && (h->m->g_flags & SPT_GF_POLISH) && spt_polished(&b, l) != sharp) return 0;
    float pdf = h->lobe ? spt_lobe_eval(&b, h->lobe, s->tex + h->m->e_off, l, f)
              : h->thin ? spt_lb_glass_eval(&b, 0, l, f) : spt_lb_eval_local(&b, l, f);
    return pdf > 0.0f;
}

/* A particle's light for a view point. */
SPT_FN void spt_view_add(const SptKScene *s, const SptPath *q, SptView *v, const float *L) {
    for (int j = 0; j < 3; j++) if (L[j] > 0.0f) spt_splat_add(&v->sum[j], L[j]);
    spt_aim_learn(s, q, L);
}
/* After the particles of an iteration: what the view point got is its pixel's. */
SPT_FN void spt_k_view_flush(const SptKScene *s, uint32_t i, float *xyz, float *bands) {
    const SptView *v = &s->views[i];
    float lam[SPT_NLAMBDA], L[SPT_NLAMBDA];
    if (!v->info) return;
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        const float x = s->hero + (float)(j % 3) / 3.0f; /* as spt_k_view_start */
        lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
        L[j] = j < 3 ? v->sum[j] : 0.0f;
    }
    spt_splat(s->cmf, xyz + v->pixel * 3u, bands + v->pixel * (uint32_t)SPT_NBANDS, lam, L);
}

/* Light of a particle from wi at p, d1 vertices from its lamp, for the view points around it; scale: for its power. */
SPT_FN void spt_light_gather(const SptKScene *s, const SptPath *q, const SptLHit *h, const float *p, const float *ng,
                             const float *wi, uint32_t d1, float scale) {
    const float cell = spt_grid_cell(s);
    int32_t c[3];
    if (!(cell > 0.0f)) return;
    for (int n = 0; n < SPT_GRID_CELLS; n++) {
        for (uint32_t i = spt_grid_first(s, p, cell, n, c); i != SPT_NO_HIT; i = s->views[i].next) {
            SptView *v = &s->views[i];
            float d[3], f[SPT_NLAMBDA], L[SPT_NLAMBDA];
            for (int k = 0; k < 3; k++) d[k] = p[k] - v->p[k];
            if (!(spt_dot(d, d) < v->r * v->r) || !(fabsf(spt_dot(d, v->ng)) < 0.2f * v->r) || !(spt_dot(ng, v->ng) > 0.9f)) continue;
            if (!spt_grid_in(v, cell, c)) continue;
            if ((v->info & SPT_VIEW_INSIDE) || SPT_VIEW_DEPTH(v->info) + d1 >= s->max_depth || !spt_light_eval(s, q, h, v->dir, wi, 0, f)) continue;
            /* lane 0 stands for all three once, though both paths were cut to it */
            const float w = scale / (SPT_PI * v->r * v->r) / ((v->info & 1u) && q->mono ? 3.0f : 1.0f);
            for (int j = 0; j < SPT_NLAMBDA; j++) L[j] = j < 3 ? q->T[j] * v->T[j] * f[j] * w : 0.0f;
            spt_view_add(s, q, v, L);
        }
    }
}

/* One vertex of a particle, or of a view path. */
SPT_FN void spt_k_light_shade(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, const SptHit *hits,
                              SptRay *srays, SptShadow *S) {
    SptPath *p = &P[i];
    SptShadow *sh = &S[i];
    SptRay *r = &rays[i], *sr = &srays[i];
    const uint32_t target = sh->light, pass = p->sample, tri = hits[i].prim_id;
    sh->valid = 0u;
    for (int c = 0; c < 3; c++) { sr->org[c] = 0.0f; sr->dir[c] = 0.0f; }
    sr->dir[2] = 1.0f;
    spt_inert(sr);
    if (!p->alive || tri == SPT_VOL_HIT) return; /* or it has scattered (spt_scatter.h) */
    const uint32_t depth = p->depth++, d1 = depth + 1u;
    const int view = !(pass & SPT_LIGHT_PASS);
    p->alive = 0u; /* until the end */
    float wi[3];
    for (int c = 0; c < 3; c++) wi[c] = -r->dir[c];
    spt_inert(r);
    if (tri == SPT_NO_HIT || (!view && depth == 0u && target != SPT_NO_HIT && tri != target)) return;
    const SptMatK *m = &s->mats[s->mat[tri]];
    if (m->sss) return;
    if (view) p->dist += hits[i].t;
    float before = 0.0f;
    const float *md0 = spt_med(s, i);
    const int leaving = md0 && spt_med_leaving(s, md0, tri, r->dir); /* before r is made inert */
    spt_med_flight(p->T, p->sigma, leaving, hits[i].t);
    for (int j = 0; j < 3; j++) before = fmaxf(before, p->T[j]);

    SptSurf sp;
    SptLHit h;
    spt_surf(s, tri, hits[i].u, hits[i].v, &sp);
    spt_normalize(sp.ng);
    const int back = !(spt_dot(sp.ng, wi) > 0.0f);
    h.m = m;
    h.tri = tri;
    h.g = m->g_n ? s->rec + i * SPT_GR_N : (const float *)0;
    h.t = h.g ? h.g : s->tex + m->lb;
    for (int c = 0; c < 3; c++) h.n[c] = back ? -sp.ng[c] : sp.ng[c];
    spt_shading_normal(s, tri, hits[i].u, hits[i].v, h.n, h.ns);
    if (h.g && (m->g_flags & SPT_GF_NORMAL)) for (int c = 0; c < 3; c++) h.ns[c] = h.g[SPT_GR_NORMAL + c];
    for (int j = 0; j < SPT_NLAMBDA; j++)
        h.kd[j] = fminf(fmaxf(spt_tex(s->tex, m->kd_off, m->kd_w, m->kd_h, sp.uv[0], sp.uv[1], p->lam[j]), 0.0f), 1.0f);
    if (h.g && !(m->g_flags & SPT_GF_KD)) for (int c = 0; c < 3; c++) h.kd[c] = h.g[SPT_GR_BASE + c];
    h.lobe = (m->g_flags & SPT_GF_LOBE) && h.g[SPT_GR_LOBE] > 0.0f ? h.g : (const float *)0;
    h.thin = h.lobe ? h.lobe[SPT_GR_LOBE] == SPT_LOBE_TRANSLUCENT || h.lobe[SPT_GR_LOBE] == SPT_LOBE_HAIR
                    : (m->g_flags & SPT_GF_GLASS) && (m->g_flags & SPT_GF_THIN);
    const int thick = !h.lobe && !h.thin && (m->g_flags & SPT_GF_GLASS) != 0;
    const int spec = thick || (m->g_flags & SPT_GF_MIRROR);
    /* nested glass, as spt_k_shade_mode: this material's entry when leaving, and the other side */
    float *md = thick ? spt_med(s, i) : (float *)0;
    int left = -1;
    h.outer = 0.0f;
    if (md) { /* the index does not bear on left and outer */
        const SptMedSurf f = spt_med_surface(s, md, s->mat[tri], back, 1.0f);
        left = f.left;
        h.outer = f.outer;
    }
    const int polish = (m->g_flags & SPT_GF_POLISH) != 0;
    int sharp = polish && depth == 0u; /* the bounce must be by the sharp lobe of a polished surface */
    if (!view && depth == 0u && !spec && !polish) return;
    if ((m->g_flags & SPT_GF_SCALE) && (!view || spec || sharp)) /* at a view point the particle brings it */
        for (int j = 0; j < 3; j++) p->T[j] *= h.g[SPT_GR_SCALE + j] * h.g[SPT_GR_SCALES];
    if (m->lb && !p->mono && (h.t[SPT_LB_B] != 0.0f || h.t[SPT_LB_B + 1] != 0.0f || h.t[SPT_LB_B + 2] != 0.0f ||
                              h.t[SPT_LB_COAT_B] != 0.0f || h.t[SPT_LB_COAT_B + 1] != 0.0f || h.t[SPT_LB_COAT_B + 2] != 0.0f)) {
        p->mono = 1u;
        p->T[0] *= 3.0f;
        p->T[1] = p->T[2] = 0.0f;
        before *= 3.0f;
    }
    const float cg = fabsf(spt_dot(sp.ng, wi)); /* T is power; f |cos| holds the shading normal's cosine */
    if (!(cg > 1e-7f)) return;
    float f[SPT_NLAMBDA], o[3];
    if (!view && depth == 0u && p->pdf_bsdf > 0.0f) { /* a lamp's particle: both densities per solid angle */
        const float mix = SPT_LIGHT_FREE * p->pdf_bsdf + (1.0f - SPT_LIGHT_FREE) * hits[i].t * hits[i].t * (polish ? s->cast_polish : 1.0f) / (cg * s->cast_area);
        for (int j = 0; j < 3; j++) p->T[j] /= mix;
    }

    if (view && !spec) {
        const int wave = m->lb && !h.lobe && !h.thin && (h.t[SPT_LB_WAVE] > 0.0f || h.t[SPT_LB_WAVE + 3] > 0.0f);
        /* a surface with a mirror or a sharp lobe: end here, or go on by that lobe */
        const float end = wave ? 0.5f : polish ? SPT_VIEW_END : 1.0f;
        const int here = depth && (end == 1.0f || spt_rnd(i, pass, d1, 11u, s->seed) < end);
        if (depth) for (int j = 0; j < 3; j++) p->T[j] /= here ? end : 1.0f - end;
        if (here) {
            SptView *q = &s->views[i];
            const float to_camera = spt_light_camera(s);
            for (int c = 0; c < 3; c++) { q->p[c] = sp.p[c]; q->dir[c] = -wi[c]; q->ng[c] = sp.ng[c]; q->T[c] = p->T[c] * to_camera; }
            q->r = s->gather * p->dist;
            q->info = SPT_VIEW_VALID | depth << 1 | p->mono;
            spt_umax(&s->grid[0], spt_float_uint(q->r));
            return;
        }
        if (!wave && !polish) return;
        sharp = polish;
        if (sharp && depth && (m->g_flags & SPT_GF_SCALE))
            for (int j = 0; j < 3; j++) p->T[j] *= h.g[SPT_GR_SCALE + j] * h.g[SPT_GR_SCALES];
    }
    if (!view && !spec && depth && s->gather > 0.0f)
        spt_light_gather(s, p, &h, sp.p, sp.ng, wi, d1, (float)s->spp / (s->perpix * (float)(s->w * s->h) * cg));
    if (!view && !spec && depth && d1 < s->max_depth) { /* a camera path of d1 vertices would need one more to see the lamp */
        float e[3];
        for (int c = 0; c < 3; c++) e[c] = s->cam.eye[c] - sp.p[c];
        const float side = spt_dot(h.n, e) > 0.0f ? 1.0f : -1.0f;
        for (int c = 0; c < 3; c++) { sr->org[c] = sp.p[c] + side * s->eps * h.n[c]; e[c] = s->cam.eye[c] - sr->org[c]; }
        const float d2 = spt_dot(e, e), dist = sqrtf(d2);
        for (int c = 0; c < 3; c++) { sr->dir[c] = e[c] / dist; o[c] = -sr->dir[c]; }
        const float z = spt_dot(o, s->cam.fwd);
        const float x = 0.5f * (1.0f + spt_dot(o, s->cam.right) / (z * s->cam.tan_w)) * (float)s->w;
        const float y = 0.5f * (1.0f - spt_dot(o, s->cam.up) / (z * s->cam.tan_h)) * (float)s->h;
        if (z > 0.0f && x >= 0.0f && y >= 0.0f && x < (float)s->w && y < (float)s->h && spt_light_eval(s, p, &h, o, wi, 0, f)) {
            /* pixel average = flux over the pixel's solid angle; spp undoes the division of the image */
            const float w = fabsf(spt_dot(sp.ng, o)) / cg / d2 / (4.0f * s->cam.tan_w * s->cam.tan_h * z * z * z) *
                            (float)s->spp / s->perpix;
            for (int j = 0; j < SPT_NLAMBDA; j++) {
                sh->L[j] = p->T[j] * f[j] * w * spt_light_camera(s);
                if (j < 3 && p->sigma[j] > 0.0f) sh->L[j] *= expf(-p->sigma[j] * dist);
            }
            float ss[3];
            if (spt_med_scatter(s, spt_med(s, i), p->lam, ss)) for (int j = 0; j < 3; j++) sh->L[j] *= expf(-ss[j] * dist);
            sh->valid = 1u;
            sh->light = (uint32_t)y * s->w + (uint32_t)x;
            sr->tmax = dist * (1.0f - 1e-4f);
        }
    }
    if (d1 + 2u > s->max_depth) return;

    float n[3], ns[3], w = 1.0f, side;
    SptLb b;
    LbSample q;
    float ior = 1.0f, sig[3] = {0.0f, 0.0f, 0.0f}; /* of this glass */
    if (thick) {
        float back_dir[3];
        for (int c = 0; c < 3; c++) back_dir[c] = -wi[c];
        spt_light_view(s, p, &h, back_dir, n, ns, &b);
        for (int j = 0; j < 3; j++)
            sig[j] = spt_glass_sigma(b.q.transmission_color[j], h.g[SPT_GR_TDEPTH], h.g[SPT_GR_SCATC + j], h.g[SPT_GR_TSCAT]);
        if (md) {
            spt_med_learn(md, left, leaving, sig, p->sigma, p->T, hits[i].t);
            ior = fmaxf(1.0f, fminf(3.0f, h.t[SPT_LB_IOR]));
            /* no step in the index, or inside a medium of higher priority: straight on */
            SptMedSurf mf = {-1, -1, 0, 0.0f, 0};
            if (md) mf = spt_med_surface(s, md, s->mat[tri], back, ior);
            if (mf.crossed) md[SPT_MED_NOTE] = (float)((uint32_t)md[SPT_MED_NOTE] | SPT_NOTE_CROSS);
            if (mf.through) {
                const float none[3] = {0.0f, 0.0f, 0.0f};
                spt_med_pass(md, back, left, s->mat[tri], ior, back ? none : sig);
                spt_med_sigma(s, md, p->sigma);
                float on[3], to[3];
                for (int c = 0; c < 3; c++) { on[c] = sp.p[c] - s->eps * h.n[c]; to[c] = -wi[c]; }
                spt_set_ray(r, on, to, 1e30f);
                p->alive = 1u;
                return;
            }
        }
    }
    const float u = spt_rnd(i, pass, d1, 13u, s->seed), x = spt_rnd(i, pass, d1, 3u, s->seed), y = spt_rnd(i, pass, d1, 4u, s->seed);
    const float v = spt_rnd(i, pass, d1, 14u, s->seed);
    if (thick) {
        /* The walk cannot be evaluated, so it is turned round by its symmetry instead:
         * |cos_v| p(v -> l) / n_l^2 is symmetric. A camera path uses the shading normal, or the
         * geometric one if the shading normal faces away from the viewer - here the direction still
         * to be drawn, so one of the two is tried, and the draw is dropped if it was the wrong one. */
        SptLHit k = h;
        const int smooth = !view && spt_dot(h.n, h.ns) < 0.999999f;
        const int flat = smooth && spt_rnd(i, pass, d1, 11u, s->seed) < 0.1f;
        if (smooth) w = flat ? 10.0f : 1.0f / 0.9f;
        if (flat) for (int c = 0; c < 3; c++) k.ns[c] = h.n[c];
        else if (!view && !(spt_dot(h.ns, wi) > 0.0f)) return;
        for (int c = 0; c < 3; c++) o[c] = -wi[c];
        spt_light_view(s, p, &k, o, n, ns, &b);
        if (!spt_lb_glass_draw(&b, back, u, x, y, v, spt_rnd(i, pass, d1, 15u, s->seed), &q)) return;
        for (int c = 0; c < 3; c++) o[c] = q.wi.x * b.tx[c] + q.wi.y * b.ty[c] + q.wi.z * ns[c];
        spt_normalize(o);
        const float on = spt_dot(o, n), os = spt_dot(o, h.ns);
        if (smooth && (on * os > 0.0f) == flat) return;
        if (!(on * q.wi.z > 0.0f)) return;
        if (!view) w *= fabsf(spt_dot(ns, wi) * on) / (cg * fabsf(q.wi.z));
        if (q.wi.z < 0.0f) {
            /* n^2 of the two sides, and the coat as the camera path crosses it */
            LbState si, so;
            LbV a = b.v, e = q.wi;
            if (back) { a.z = -a.z; e.z = -e.z; }
            if (!lb_prepare(&b.q, a, &si) || !lb_prepare(&b.q, e, &so)) return;
            if (!view) w *= si.eta * si.eta;
            for (int j = 0; j < 3; j++) {
                if (!view) p->T[j] *= si.w.coat_through[j] > 0.0f ? so.w.coat_through[j] / si.w.coat_through[j] : 0.0f;
                p->sigma[j] = back ? 0.0f : sig[j];
            }
            if (md && !(back && left < 0)) {
                spt_med_pass(md, back, left, s->mat[tri], ior, p->sigma);
                spt_med_sigma(s, md, p->sigma);
            }
        }
        for (int j = 0; j < 3; j++) p->T[j] *= w * q.weight[j];
        side = on;
    } else {
        int kind = 1;
        float pdf = 0.0f, weight[3] = {0.0f, 0.0f, 0.0f};
        for (int c = 0; c < 3; c++) o[c] = -wi[c];
        spt_light_view(s, p, &h, o, n, ns, &b);
        if (!m->lb) {
            const float rr = sqrtf(x), ph = 2.0f * SPT_PI * y;
            spt_frame(ns, b.tx, b.ty);
            q.wi = lb_v(rr * cosf(ph), rr * sinf(ph), sqrtf(fmaxf(0.0f, 1.0f - x)));
            pdf = q.wi.z / SPT_PI;
        } else if (h.lobe) {
            kind = spt_lobe_draw(&b, h.lobe, s->tex + m->e_off, u, x, y, v, &q);
            pdf = q.pdf;
        } else if (h.thin) {
            kind = spt_lb_glass_draw(&b, 0, u, x, y, v, spt_rnd(i, pass, d1, 15u, s->seed), &q);
            pdf = q.pdf;
        } else if (sharp) {
            pdf = spt_polish_draw(&b, u, x, y, &q.wi);
        } else {
            kind = spt_lb_draw(&b, u, x, y, v, &q.wi, weight);
            if (kind == 1) pdf = spt_lb_eval_local(&b, q.wi, f);
        }
        if (!kind || (kind == 1 && !(pdf > 0.0f)) || (view && !spec && !sharp && kind != 2)) return;
        for (int c = 0; c < 3; c++) o[c] = q.wi.x * b.tx[c] + q.wi.y * b.ty[c] + q.wi.z * ns[c];
        spt_normalize(o);
        side = spt_dot(o, n);
        w = view ? 1.0f : fabsf(side) / cg;
        if (kind == 2) { /* a mirror: the same both ways */
            if (!(side > 0.0f)) return;
            for (int j = 0; j < 3; j++) p->T[j] *= w * weight[j];
        } else {
            float d[3];
            for (int c = 0; c < 3; c++) d[c] = view ? -wi[c] : -o[c]; /* where the viewer looks */
            if (!spt_light_eval(s, p, &h, d, view ? o : wi, sharp ? 1 : -1, f)) return;
            for (int j = 0; j < 3; j++) p->T[j] *= w * f[j] / pdf;
        }
    }
    float after = fmaxf(fmaxf(p->T[0], p->T[1]), p->T[2]);
    if (!(after > 0.0f)) return;
    if (depth >= 2u) {
        const float a = fminf(after / before, 0.95f);
        if (spt_rnd(i, pass, d1, 5u, s->seed) >= a) return;
        for (int j = 0; j < 3; j++) p->T[j] /= a;
    }
    float org[3];
    for (int c = 0; c < 3; c++) org[c] = sp.p[c] + (side > 0.0f ? s->eps : -s->eps) * n[c];
    spt_set_ray(r, org, o, 1e30f);
    if (view) p->pdf_bsdf = fabsf(spt_dot(sp.ng, o)); /* for spt_scatter.h */
    p->alive = 1u;
}

SPT_FN uint32_t spt_k_light_resolve(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptShadow *S,
                                    uint32_t blocked, float *xyz, float *bands) {
    SptPath *p = &P[i];
    if (S[i].valid && !blocked) {
        spt_splat(s->cmf, xyz + S[i].light * 3u, bands + S[i].light * (uint32_t)SPT_NBANDS, p->lam, S[i].L);
        spt_aim_learn(s, p, S[i].L);
    }
    if (p->alive) return 1u;
    S[i].valid = 0u;
    if (!(p->sample & SPT_LIGHT_PASS)) return 0u;
    if ((p->sample & ~SPT_LIGHT_PASS) - s->iter * (s->per + 1u) + 1u >= s->per + (i < s->extra)) return 0u;
    p->sample++;
    spt_light_start(s, i, p, &rays[i], &S[i]);
    return 1u;
}

#endif /* SPT_LIGHT_H_ */
