/* spt_volume.h - volumes (../mtlxrender/light_volume.h, vdb_volume.h) in the wavefront loop, CPU
 * and CUDA; vk/spt_volume.glsl is the GLSL port. spt_k_volume runs after the closest hits are known
 * and before anything is shaded: it follows each path through the volumes, adds their emission, and
 * where the path scatters it samples a light and the phase function and marks the hit SPT_VOL_HIT,
 * which the graph and shading passes skip. spt_k_volume_shadow then weights the light samples of
 * all vertices, those of surfaces too, by the transmittance. Included by spt_kernel.h. */
#ifndef SPECTRAL_PT_VOLUME_H_
#define SPECTRAL_PT_VOLUME_H_

#define SPT_VOL_HIT 0xfffffffeu

/* Random dimensions 17-20 of a vertex seed two sequences: the way through the volumes and the
 * light sample's transmittance. */
SPT_FN void spt_vol_rng(const SptKScene *s, uint32_t i, uint32_t pass, uint32_t d1, uint32_t dim, LvRng *r) {
    lv_seed(r, spt_hash4(i, pass ^ (s->seed << 16), d1, dim), spt_hash4(i, pass ^ (s->seed << 16), d1, dim + 1u));
}

/* One light sample for light scattered at o into the path, which travels along d. */
SPT_FN void spt_vol_light(const SptKScene *s, const SptPath *p, const LvLanes *L, const LvVolume *v, const float *o, const float *d,
                          LvRng *g, SptRay *sr, SptShadow *sh) {
    const float sel = lv_rnd(g), u0 = lv_rnd(g), u1 = lv_rnd(g), u2 = lv_rnd(g);
    float wi[3], pl, tmax = 1e30f;
    if (s->has_sun && sel < s->p_sun) {
        const float t = u1 * s->sun_omc, ct = 1.0f - t, st = sqrtf(t * (2.0f - t)), ph = 2.0f * SPT_PI * u2;
        float sx[3], sy[3];
        spt_frame(s->sun_dir, sx, sy);
        for (int c = 0; c < 3; c++) wi[c] = st * cosf(ph) * sx[c] + st * sinf(ph) * sy[c] + ct * s->sun_dir[c];
        const float w = lv_phase(v, spt_dot(d, wi)) * 2.0f * SPT_PI * s->sun_omc / s->p_sun;
        for (int j = 0; j < SPT_NLAMBDA; j++)
            sh->L[j] = w * p->T[j] * spt_tex(s->tex, s->sun_off, 1u, 1u, 0.0f, 0.0f, p->lam[j]);
    } else if (s->env_n && s->p_env > 0.0f && sel < s->p_sun + s->p_env) {
        if (!spt_env_sample(s, u0, u1, u2, wi, &pl)) return;
        pl *= s->p_env;
        if (!(pl > 0.0f)) return;
        const float f = lv_phase(v, spt_dot(d, wi)), w = f * pl / (pl * pl + f * f); /* power heuristic / pl */
        for (int j = 0; j < SPT_NLAMBDA; j++) sh->L[j] = w * p->T[j] * spt_env(s, wi, p->lam[j]);
    } else if (s->p_fire > 0.0f && sel < s->p_sun + s->p_env + s->p_fire) {
        const float u[4] = {(sel - s->p_sun - s->p_env) / s->p_fire, u0, u1, u2};
        float e[3];
        if (!lv_flame_sample(&s->vol->lv, L, p->lam, o, u, wi, &tmax, e, &pl)) return;
        pl *= s->p_fire;
        const float f = lv_phase(v, spt_dot(d, wi)), w = f * pl / (pl * pl + f * f);
        for (int j = 0; j < 3; j++) sh->L[j] = w * p->T[j] * e[j];
        sh->L[3] = 0.0f;
    } else if (s->nlights > 0u) {
        uint32_t lo = 0u, hi = s->nlights - 1u;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2u;
            if (s->light_cdf[mid] < u0) lo = mid + 1u; else hi = mid;
        }
        const uint32_t lt = s->light_tris[lo];
        const float su = sqrtf(u1), b1 = u2 * su, b2 = 1.0f - su;
        SptSurf lp;
        spt_surf(s, lt, b1, b2, &lp);
        for (int c = 0; c < 3; c++) wi[c] = lp.p[c] - o[c];
        const float d2 = spt_dot(wi, wi), dist = sqrtf(d2);
        float n[3] = {lp.ng[0], lp.ng[1], lp.ng[2]};
        spt_normalize(n);
        for (int c = 0; c < 3; c++) wi[c] /= dist;
        const float cl = -spt_dot(n, wi);
        if (!(cl > 0.0f)) return;
        const SptMatK *lm = &s->mats[s->mat[lt]];
        pl = s->p_light * s->light_pmf[lo] / lp.area * d2 / cl;
        const float f = lv_phase(v, spt_dot(d, wi)), w = f * pl / (pl * pl + f * f);
        for (int j = 0; j < SPT_NLAMBDA; j++)
            sh->L[j] = w * p->T[j] * spt_tex(s->tex, lm->ke_off, lm->ke_w, lm->ke_h, lp.uv[0], lp.uv[1], p->lam[j]);
        if (lm->g_flags & SPT_GF_EMIT) {
            sh->light = lt + 1u;
            memcpy(&sh->b1, &b1, 4);
            memcpy(&sh->b2, &b2, 4);
        }
        tmax = dist * (1.0f - 1e-4f);
    } else return;
    sh->valid = 1u;
    spt_set_ray(sr, o, wi, tmax);
}

SPT_FN void spt_k_volume(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptHit *hits, SptRay *srays,
                         SptShadow *S, float *xyz, float *bands) {
    SptPath *p = &P[i];
    SptRay *r = &rays[i];
    SptHit *h = &hits[i];
    if (!p->alive || p->medium) return; /* skin has its own medium */
    const int any = h->prim_id != SPT_NO_HIT;
    if (any) { /* leaving thick glass: a volume does not reach into it */
        const SptMatK *m = &s->mats[s->mat[h->prim_id]];
        if ((m->g_flags & (SPT_GF_GLASS | SPT_GF_THIN)) == SPT_GF_GLASS) {
            SptSurf sp;
            spt_surf(s, h->prim_id, h->u, h->v, &sp);
            if (spt_dot(sp.ng, r->dir) > 0.0f) return;
        }
    }
    LvRng g;
    LvLanes L[LV_MAX];
    spt_vol_rng(s, i, p->sample, p->depth + 1u, 17u, &g);
    vdb_lanes(s->vol, p->lam, L);
    float add[SPT_NLAMBDA] = {0.0f}, t = 0.0f;
    int k = 0;
    const int e = lv_track(&s->vol->lv, L, p->lam, r->org, r->dir, any ? h->t : 1e30f,
                           p->pdf_bsdf > 0.0f ? s->p_fire / p->pdf_bsdf : 0.0f, p->T, add, &g, &t, &k);
    if (add[0] + add[1] + add[2] > 0.0f)
        spt_accum(s->cmf, xyz + i * 3u, bands + i * (uint32_t)SPT_NBANDS, p->lam, add);
    if (e == LV_PASS) return;
    h->prim_id = SPT_VOL_HIT;
    SptShadow *sh = &S[i];
    sh->valid = 0u;
    sh->light = 0u;
    spt_inert(&srays[i]);
    if (e == LV_END) { p->alive = 0u; spt_inert(r); return; }
    float o[3], w[3];
    const float d[3] = {r->dir[0], r->dir[1], r->dir[2]};
    const LvVolume *v = &s->vol->lv.v[k];
    for (int c = 0; c < 3; c++) o[c] = r->org[c] + t * d[c];
    spt_vol_light(s, p, L, v, o, d, &g, &srays[i], sh);
    const float u0 = lv_rnd(&g), u1 = lv_rnd(&g), u2 = lv_rnd(&g);
    if (s->cone_px > 0.0f) p->cone += spt_cone(s, p) * t; /* the ray that led here */
    p->pdf_bsdf = lv_phase_sample(v, d, u0, u1, u2, w);
    p->mirror = 0u;
    p->depth++;
    spt_normalize(w);
    spt_set_ray(r, o, w, 1e30f);
    const float m = lv_max3(p->T);
    if (m < 0.5f) { /* roulette; white media keep their paths */
        if (!(lv_rnd(&g) < 2.0f * m)) { p->alive = 0u; spt_inert(r); return; }
        const float q = rr_grid_probability(2.0f * m);
        for (int j = 0; j < 3; j++) p->T[j] /= q;
    }
}

/* Between the occlusion test and spt_k_resolve. */
SPT_FN void spt_k_volume_shadow(const SptKScene *s, uint32_t i, const SptPath *P, const SptRay *srays, SptShadow *S,
                                uint32_t blocked) {
    if (!S[i].valid || blocked) return;
    LvRng g;
    LvLanes L[LV_MAX];
    float T[3];
    spt_vol_rng(s, i, P[i].sample, P[i].depth, 19u, &g);
    vdb_lanes(s->vol, P[i].lam, L);
    lv_transmittance(&s->vol->lv, L, srays[i].org, srays[i].dir, srays[i].tmax, T, &g);
    for (int j = 0; j < 3; j++) S[i].L[j] *= T[j];
}

#endif
