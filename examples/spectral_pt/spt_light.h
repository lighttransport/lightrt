/* spt_light.h - caustics: paths from the lamps and the sun through glass (--caustics K).
 *
 * A camera path finds a small lamp behind thick glass only by chance. With
 * SptKScene.caustics = K > 0 those paths are drawn from the other end: K particles per
 * pixel leave the lamps and the sun for a point of a thick glass surface, are traced on, and
 * every later vertex that can be evaluated is connected to the camera. Which end draws a
 * path depends only on the path, so nothing is counted twice and nothing is blurred:
 *
 *   light end:  the vertex next to the lamp is thick glass, the vertex next to the camera is
 *               neither thick glass, skin nor left by a mirror lobe, and no vertex is skin;
 *   camera:     everything else, i.e. spt_k_shade_mode drops exactly the paths above.
 *
 * Caustics seen in or through glass, and lamps whose emission is a graph, stay with the
 * camera. Included at the end of spt_kernel.h; vk/spt_shade.comp has the GLSL port. */
#ifndef SPT_LIGHT_H_
#define SPT_LIGHT_H_

#define SPT_LIGHT_PASS 0x80000000u /* on SptPath.sample: random numbers no camera path uses */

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
SPT_FN void spt_light_start(const SptKScene *s, uint32_t i, SptPath *p, SptRay *r, SptShadow *sh) {
    const uint32_t pass = p->sample;
    p->alive = 1u;
    p->depth = p->medium = p->mirror = p->mono = 0u;
    p->pdf_bsdf = p->cone = 0.0f;
    p->sigma[0] = p->sigma[1] = p->sigma[2] = 0.0f;
    sh->valid = 0u;
    float hero = spt_rnd(i, pass, 0u, 0u, s->seed);
    for (int j = 0; j < SPT_NLAMBDA; j++) {
        float x = hero + (float)(j % 3) / 3.0f;
        p->T[j] = j < 3 ? (float)SPT_NLAMBDA / 3.0f : 0.0f;
        p->lam[j] = SPT_LAMBDA0 + (SPT_LAMBDA1 - SPT_LAMBDA0) * (x - floorf(x));
    }
    const uint32_t q = spt_cdf_find(s->light_cdf + s->nlights, s->ncast, spt_rnd(i, pass, 0u, 4u, s->seed));
    float su = sqrtf(spt_rnd(i, pass, 0u, 5u, s->seed)), sv = spt_rnd(i, pass, 0u, 6u, s->seed);
    SptSurf y;
    sh->light = s->light_tris[s->nlights + q];
    spt_surf(s, sh->light, sv * su, 1.0f - su, &y);
    spt_normalize(y.ng);
    float u1 = spt_rnd(i, pass, 0u, 2u, s->seed), u2 = spt_rnd(i, pass, 0u, 3u, s->seed);
    const float ps = s->has_sun ? s->p_sun / (s->p_sun + s->p_light) : 0.0f;
    float d[3], o[3], w = s->cast_area;
    if (spt_rnd(i, pass, 0u, 1u, s->seed) < ps) {
        float t = u1 * s->sun_omc, ct = 1.0f - t, st = sqrtf(t * (2.0f - t)), ph = 2.0f * SPT_PI * u2;
        float sx[3], sy[3];
        spt_frame(s->sun_dir, sx, sy);
        for (int c = 0; c < 3; c++) {
            d[c] = -(st * cosf(ph) * sx[c] + st * sinf(ph) * sy[c] + ct * s->sun_dir[c]);
            o[c] = y.p[c] - d[c] * s->far;
        }
        w *= 2.0f * SPT_PI * s->sun_omc / ps * fabsf(spt_dot(y.ng, d));
        for (int j = 0; j < 3; j++) p->T[j] *= w * spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]);
    } else {
        /* the lamp's number picks the triangle, its remainder a point's first coordinate */
        const uint32_t li = spt_cdf_find(s->light_cdf, s->nlights, u1);
        const uint32_t lt = s->light_tris[li];
        const SptMatK *lm = &s->mats[s->mat[lt]];
        SptSurf x;
        float b = sqrtf(spt_rnd(i, pass, 0u, 7u, s->seed)), cx;
        const int by_dir = spt_rnd(i, pass, 0u, 8u, s->seed) < SPT_LIGHT_FREE;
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
    }
    spt_set_ray(r, o, d, 1e30f);
    if (!(p->T[0] + p->T[1] + p->T[2] > 0.0f)) { p->alive = 0u; spt_inert(r); }
}

SPT_FN void spt_k_light_start(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptShadow *S) {
    P[i].sample = SPT_LIGHT_PASS;
    spt_light_start(s, i, &P[i], &rays[i], &S[i]);
}

/* The surface at a particle's hit; n and ns face where the particle came from. */
typedef struct SptLHit {
    const SptMatK *m;
    const float *t, *g, *lobe;
    uint32_t tri;
    float n[3], ns[3], kd[SPT_NLAMBDA];
    int thin;
} SptLHit;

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
    if (h->lobe && h->lobe[SPT_GR_LOBE] >= SPT_LOBE_ANISO) {
        spt_tri_du(s, h->tri, du);
        spt_lb_brush(ns, du, 0.0f, b->tx, b->ty);
        b->v = lb_normalize(lb_v(-spt_dot(dir, b->tx), -spt_dot(dir, b->ty), -spt_dot(dir, ns)));
    }
}

/* f |cos| for light from wi and a viewer along dir, exactly as a camera path evaluates it. */
SPT_FN int spt_light_eval(const SptKScene *s, const SptPath *p, const SptLHit *h, const float *dir, const float *wi, float *f) {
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
    float pdf = h->lobe ? spt_lobe_eval(&b, h->lobe, s->tex + h->m->e_off, l, f)
              : h->thin ? spt_lb_glass_eval(&b, 0, l, f) : spt_lb_eval_local(&b, l, f);
    return pdf > 0.0f;
}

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
    if (!p->alive) return;
    const uint32_t depth = p->depth++, d1 = depth + 1u;
    p->alive = 0u; /* until the end */
    float wi[3];
    for (int c = 0; c < 3; c++) wi[c] = -r->dir[c];
    spt_inert(r);
    if (tri == SPT_NO_HIT || (depth == 0u && target != SPT_NO_HIT && tri != target)) return;
    const SptMatK *m = &s->mats[s->mat[tri]];
    if (m->sss) return;
    float before = 0.0f;
    for (int j = 0; j < 3; j++) {
        if (p->sigma[j] > 0.0f) p->T[j] *= expf(-p->sigma[j] * hits[i].t);
        before = fmaxf(before, p->T[j]);
    }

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
    if (m->g_flags & SPT_GF_SCALE)
        for (int j = 0; j < 3; j++) p->T[j] *= h.g[SPT_GR_SCALE + j] * h.g[SPT_GR_SCALES];
    h.lobe = (m->g_flags & SPT_GF_LOBE) && h.g[SPT_GR_LOBE] > 0.0f ? h.g : (const float *)0;
    h.thin = h.lobe ? h.lobe[SPT_GR_LOBE] == SPT_LOBE_TRANSLUCENT || h.lobe[SPT_GR_LOBE] == SPT_LOBE_HAIR
                    : (m->g_flags & SPT_GF_GLASS) && (m->g_flags & SPT_GF_THIN);
    const int thick = !h.lobe && !h.thin && (m->g_flags & SPT_GF_GLASS) != 0;
    if (depth == 0u && !thick) return;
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
    if (depth == 0u && p->pdf_bsdf > 0.0f) { /* a lamp's particle: both densities per solid angle */
        const float mix = SPT_LIGHT_FREE * p->pdf_bsdf + (1.0f - SPT_LIGHT_FREE) * hits[i].t * hits[i].t / (cg * s->cast_area);
        for (int j = 0; j < 3; j++) p->T[j] /= mix;
    }

    if (!thick && d1 < s->max_depth) { /* a camera path of d1 vertices would need one more to see the lamp */
        float e[3];
        for (int c = 0; c < 3; c++) e[c] = s->cam.eye[c] - sp.p[c];
        const float side = spt_dot(h.n, e) > 0.0f ? 1.0f : -1.0f;
        for (int c = 0; c < 3; c++) { sr->org[c] = sp.p[c] + side * s->eps * h.n[c]; e[c] = s->cam.eye[c] - sr->org[c]; }
        const float d2 = spt_dot(e, e), dist = sqrtf(d2);
        for (int c = 0; c < 3; c++) { sr->dir[c] = e[c] / dist; o[c] = -sr->dir[c]; }
        const float z = spt_dot(o, s->cam.fwd);
        const float x = 0.5f * (1.0f + spt_dot(o, s->cam.right) / (z * s->cam.tan_w)) * (float)s->w;
        const float y = 0.5f * (1.0f - spt_dot(o, s->cam.up) / (z * s->cam.tan_h)) * (float)s->h;
        if (z > 0.0f && x >= 0.0f && y >= 0.0f && x < (float)s->w && y < (float)s->h && spt_light_eval(s, p, &h, o, wi, f)) {
            /* pixel average = flux over the pixel's solid angle; spp undoes the division of the image */
            const float w = fabsf(spt_dot(sp.ng, o)) / cg / d2 / (4.0f * s->cam.tan_w * s->cam.tan_h * z * z * z) *
                            (float)s->spp / (float)s->caustics;
            for (int j = 0; j < SPT_NLAMBDA; j++) {
                sh->L[j] = p->T[j] * f[j] * w;
                if (j < 3 && p->sigma[j] > 0.0f) sh->L[j] *= expf(-p->sigma[j] * dist);
            }
            sh->valid = 1u;
            sh->light = (uint32_t)y * s->w + (uint32_t)x;
            sr->tmax = dist * (1.0f - 1e-4f);
        }
    }
    if (d1 + 2u > s->max_depth) return;

    float n[3], ns[3], w = 1.0f, side;
    SptLb b;
    LbSample q;
    const float u = spt_rnd(i, pass, d1, 13u, s->seed), x = spt_rnd(i, pass, d1, 3u, s->seed), y = spt_rnd(i, pass, d1, 4u, s->seed);
    const float v = spt_rnd(i, pass, d1, 14u, s->seed);
    if (thick) {
        /* The walk cannot be evaluated, so it is turned round by its symmetry instead:
         * |cos_v| p(v -> l) / n_l^2 is symmetric. A camera path uses the shading normal, or the
         * geometric one if the shading normal faces away from the viewer - here the direction still
         * to be drawn, so one of the two is tried, and the draw is dropped if it was the wrong one. */
        SptLHit k = h;
        const int smooth = spt_dot(h.n, h.ns) < 0.999999f;
        const int flat = smooth && spt_rnd(i, pass, d1, 11u, s->seed) < 0.1f;
        if (smooth) w = flat ? 10.0f : 1.0f / 0.9f;
        if (flat) for (int c = 0; c < 3; c++) k.ns[c] = h.n[c];
        else if (!(spt_dot(h.ns, wi) > 0.0f)) return;
        for (int c = 0; c < 3; c++) o[c] = -wi[c];
        spt_light_view(s, p, &k, o, n, ns, &b);
        if (!spt_lb_glass_draw(&b, back, u, x, y, v, spt_rnd(i, pass, d1, 15u, s->seed), &q)) return;
        for (int c = 0; c < 3; c++) o[c] = q.wi.x * b.tx[c] + q.wi.y * b.ty[c] + q.wi.z * ns[c];
        spt_normalize(o);
        const float on = spt_dot(o, n), os = spt_dot(o, h.ns);
        if (smooth && (on * os > 0.0f) == flat) return;
        if (!(on * q.wi.z > 0.0f)) return;
        w *= fabsf(spt_dot(ns, wi) * on) / (cg * fabsf(q.wi.z));
        if (q.wi.z < 0.0f) {
            /* n^2 of the two sides, and the coat as the camera path crosses it */
            LbState si, so;
            LbV a = b.v, e = q.wi;
            if (back) { a.z = -a.z; e.z = -e.z; }
            if (!lb_prepare(&b.q, a, &si) || !lb_prepare(&b.q, e, &so)) return;
            w *= si.eta * si.eta;
            for (int j = 0; j < 3; j++) {
                p->T[j] *= si.w.coat_through[j] > 0.0f ? so.w.coat_through[j] / si.w.coat_through[j] : 0.0f;
                p->sigma[j] = back ? 0.0f : spt_glass_sigma(b.q.transmission_color[j], h.g[SPT_GR_TDEPTH], h.g[SPT_GR_TSCAT]);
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
        } else {
            kind = spt_lb_draw(&b, u, x, y, v, &q.wi, weight);
            if (kind == 1) pdf = spt_lb_eval_local(&b, q.wi, f);
        }
        if (!kind || (kind == 1 && !(pdf > 0.0f))) return;
        for (int c = 0; c < 3; c++) o[c] = q.wi.x * b.tx[c] + q.wi.y * b.ty[c] + q.wi.z * ns[c];
        spt_normalize(o);
        side = spt_dot(o, n);
        w = fabsf(side) / cg;
        if (kind == 2) { /* a mirror: the same both ways */
            if (!(side > 0.0f)) return;
            for (int j = 0; j < 3; j++) p->T[j] *= w * weight[j];
        } else {
            float d[3];
            for (int c = 0; c < 3; c++) d[c] = -o[c];
            if (!spt_light_eval(s, p, &h, d, wi, f)) return;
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
    p->alive = 1u;
}

SPT_FN uint32_t spt_k_light_resolve(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptShadow *S,
                                    uint32_t blocked, float *xyz, float *bands) {
    SptPath *p = &P[i];
    if (S[i].valid && !blocked)
        spt_splat(s->cmf, xyz + S[i].light * 3u, bands + S[i].light * (uint32_t)SPT_NBANDS, p->lam, S[i].L);
    if (p->alive) return 1u;
    S[i].valid = 0u;
    if ((p->sample & ~SPT_LIGHT_PASS) + 1u >= s->caustics) return 0u;
    p->sample++;
    spt_light_start(s, i, p, &rays[i], &S[i]);
    return 1u;
}

#endif /* SPT_LIGHT_H_ */
