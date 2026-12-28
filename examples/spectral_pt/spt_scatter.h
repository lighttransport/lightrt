/* spt_scatter.h - scattering inside thick glass (transmission_scatter): honey, juice, opal.
 *
 * Runs after the trace, before the graphs and the shading, for camera paths, view paths and
 * particles. In a medium with a scattering coefficient ss the path draws a distance from ss at one
 * of its wavelengths. If the surface is nearer it goes on to it; else it scatters there and the hit
 * becomes SPT_VOL_HIT, which nothing shades. Either way its weight is the balance heuristic over
 * the wavelengths, at most three. The distance knows nothing of absorption: that takes the
 * whole stretch as before (spt_med_flight), here if the path scatters, at the surface if not.
 *
 * Lights are not sampled at a scattering: glass is around it, so only lamps in the same glass could be
 * seen, and rays find them. For spt_light.h a scattering is a vertex like any other that is no
 * caster. With gather it is a view point; without, a camera path that scatters before its first
 * ordinary surface stays with the camera. A particle that scatters before it meets a caster is dropped.
 *
 * SptMatK.ss_off, g: the spectrum of ss, 0 if the glass does not scatter, and the phase function
 * (Henyey-Greenstein). If a texture drives ss, its mean over the surface (host_glass_tables).
 * Random numbers: 21 and 22, which no surface or volume (17 to 20) event uses.
 * Included at the end of spt_kernel.h; vk/spt_shade.comp has the GLSL port. */
#ifndef SPT_SCATTER_H_
#define SPT_SCATTER_H_

/* The weight of a stretch of length t that ended in a scattering (1) or at a surface (0), drawn
 * from the first n of the coefficients ss with equal chance; materialx-conformance's ScatterFlight.lean. */
SPT_FN void spt_scatter_weight(float *T, const float *ss, int n, float t, int scatter) {
    float w[3], pdf = 0.0f;
    for (int j = 0; j < 3; j++) w[j] = expf(-ss[j] * t) * (scatter ? ss[j] : 1.0f);
    for (int j = 0; j < n; j++) pdf += w[j] / (float)n;
    for (int j = 0; j < 3; j++) T[j] = pdf > 0.0f ? T[j] * (w[j] / pdf) : 0.0f;
}

/* A view path that scatters ends in a view point there (gather > 0), and a particle that scatters
 * gives its light to those around it, over the part of a ball that is inside the glass. The glow
 * is smooth on the scale light goes between two scatterings, so the radius is a share of that,
 * unless the blur at a surface asks for much less. */
#define SPT_VIEW_WIDER 6.0f
#define SPT_VIEW_MFP 0.2f
/* The share of a ball of radius r on the inner side of a plane at distance h inside. */
SPT_FN float spt_ball_inside(float h, float r) {
    const float x = fminf(h / r, 1.0f);
    return 0.25f * (2.0f + x * (3.0f - x * x));
}
/* The particle travels along dir, and its weight T is that of the flight to pos. */
SPT_FN void spt_scatter_gather(const SptKScene *s, const SptPath *q, const float *T, uint32_t mat, const float *pos, const float *dir,
                               uint32_t d1, float *xyz, float *bands) {
    const float rmax = spt_uint_float(s->grid[0]), cell = 2.0f * rmax, g = s->mats[mat - 1u].g;
    const float scale = (float)s->spp / (s->perpix * (float)(s->w * s->h));
    int32_t b[3], c[3], a[3];
    if (!(rmax > 0.0f)) return;
    for (int k = 0; k < 3; k++) b[k] = (int32_t)floorf(pos[k] / cell - 0.5f);
    for (int n = 0; n < 8; n++) {
        for (int k = 0; k < 3; k++) c[k] = b[k] + (n >> k & 1);
        for (uint32_t i = s->grid[spt_grid_slot(s, c)]; i != SPT_NO_HIT; i = s->views[i].next) {
            const SptView *v = &s->views[i];
            float d[3], L[SPT_NLAMBDA];
            for (int k = 0; k < 3; k++) { d[k] = pos[k] - v->p[k]; a[k] = (int32_t)floorf(v->p[k] / cell); }
            if (!(v->info & SPT_VIEW_INSIDE) || v->ng[0] != (float)mat || !(spt_dot(d, d) < v->r * v->r)) continue;
            if (a[0] != c[0] || a[1] != c[1] || a[2] != c[2] || SPT_VIEW_DEPTH(v->info) + d1 >= s->max_depth) continue;
            const float e = 1.0f + g * g + 2.0f * g * spt_dot(dir, v->dir);
            const float phase = (1.0f - g * g) / (4.0f * SPT_PI * e * sqrtf(e));
            const float w = scale * phase / (4.0f / 3.0f * SPT_PI * v->r * v->r * v->r) / ((v->info & 1u) && q->mono ? 3.0f : 1.0f);
            for (int j = 0; j < SPT_NLAMBDA; j++) L[j] = j < 3 ? T[j] * v->T[j] * w : 0.0f;
            spt_splat(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, q->lam, L);
            spt_aim_learn(s, q, L);
        }
    }
}

SPT_FN void spt_k_scatter(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptHit *hits, SptRay *srays, SptShadow *S,
                          float *xyz, float *bands) {
    SptPath *p = &P[i];
    SptHit *h = &hits[i];
    SptRay *r = &rays[i];
    float ss[3];
    const float *md = spt_med(s, i);
    if (!md || !p->alive || p->medium || h->prim_id == SPT_VOL_HIT) return;
    const uint32_t mat = spt_med_scatter(s, md, p->lam, ss);
    if (!mat) return;
    const uint32_t d = p->depth;
    const int n = p->mono ? 1 : 3; /* the other lanes are empty */
    int k = (int)(spt_rnd(i, p->sample, d, 21u, s->seed) * (float)n);
    if (k > n - 1) k = n - 1;
    const float u = spt_rnd(i, p->sample, d, 22u, s->seed);
    float t = ss[k] > 0.0f ? -logf(1.0f - u) / ss[k] : 1e30f;
    const int scatter = h->prim_id == SPT_NO_HIT ? ss[k] > 0.0f : t < h->t;
    if (!scatter) t = h->prim_id == SPT_NO_HIT ? 1e30f : h->t;
    spt_scatter_weight(p->T, ss, n, t, scatter);
    if (!scatter) return;
    float pos[3], o[3];
    const int light = (p->sample & SPT_LIGHT_PASS) != 0u, view = !light && (p->sample & SPT_VIEW_PASS) != 0u;
    const int end = view || (light && (d == 0u || d + 3u > s->max_depth));
    const int gather = s->caustics && s->gather > 0.0f;
    const float rest = h->t - t;
    spt_med_flight(p->T, p->sigma, 0, t); /* what it absorbs, held or estimated */
    for (int c = 0; c < 3; c++) pos[c] = r->org[c] + r->dir[c] * t;
    if (view) {
        SptView *q = &s->views[i];
        const float to_camera = spt_light_camera(s);
        p->dist += t;
        for (int c = 0; c < 3; c++) { q->p[c] = pos[c]; q->dir[c] = r->dir[c]; q->ng[c] = 0.0f; q->T[c] = p->T[c] * to_camera; }
        q->ng[0] = (float)mat;
        const float mfp = 1.0f / fmaxf(fmaxf(ss[0], ss[1]), ss[2]);
        /* a camera in the glass scatters next to itself, where a radius by distance would vanish */
        q->r = fminf(SPT_VIEW_WIDER * s->gather * (p->dist + (d ? 0.0f : mfp)), SPT_VIEW_MFP * mfp);
        /* the surfaces the ray came through and goes to, as planes */
        float share = d ? spt_ball_inside(t * p->pdf_bsdf, q->r) : 1.0f;
        if (h->prim_id != SPT_NO_HIT) {
            SptSurf sf;
            spt_surf(s, h->prim_id, h->u, h->v, &sf);
            spt_normalize(sf.ng);
            share *= spt_ball_inside(rest * fabsf(spt_dot(sf.ng, r->dir)), q->r);
        }
        for (int c = 0; c < 3; c++) q->T[c] /= share;
        q->info = SPT_VIEW_VALID | SPT_VIEW_INSIDE | d << 1 | p->mono;
        spt_umax(&s->grid[0], spt_float_uint(q->r));
    }
    if (light && d && gather) { /* its weight has the coefficient that the view point has too */
        float T[3];
        for (int j = 0; j < 3; j++) T[j] = ss[j] > 0.0f ? p->T[j] / ss[j] : 0.0f;
        spt_scatter_gather(s, p, T, mat, pos, r->dir, d + 1u, xyz, bands);
    }
    h->prim_id = SPT_VOL_HIT;
    S[i].valid = 0u;
    S[i].light = 0u;
    spt_inert(&srays[i]);
    p->depth = d + 1u;
    p->pdf_bsdf = 0.0f; /* rays alone find the lights */
    /* the first vertex but casters: with gather the particles light it, as a surface */
    const uint32_t open = gather && (d == 0u || (p->mirror & SPT_VIA_PEND)) ? SPT_VIA_OPEN : p->mirror & SPT_VIA_OPEN;
    p->mirror = open | SPT_VIA_MIRROR;
    if (end || !spt_roulette(p, spt_rnd(i, p->sample, d + 1u, 10u, s->seed), 1.0f)) {
        p->alive = 0u;
        spt_inert(r);
        return;
    }
    spt_hg(s->mats[mat - 1u].g, r->dir, spt_rnd(i, p->sample, d + 1u, 3u, s->seed), spt_rnd(i, p->sample, d + 1u, 4u, s->seed), o);
    spt_set_ray(r, pos, o, 1e30f);
}

#endif /* SPT_SCATTER_H_ */
