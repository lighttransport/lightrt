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
 * caster: a camera path that scatters before its first ordinary surface stays with the camera, and
 * a particle that scatters before it meets a caster is dropped.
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

SPT_FN void spt_k_scatter(const SptKScene *s, uint32_t i, SptPath *P, SptRay *rays, SptHit *hits, SptRay *srays, SptShadow *S) {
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
    spt_med_flight(p->T, p->sigma, 0, t); /* what it absorbs, held or estimated */
    h->prim_id = SPT_VOL_HIT;
    S[i].valid = 0u;
    S[i].light = 0u;
    spt_inert(&srays[i]);
    p->depth = d + 1u;
    p->pdf_bsdf = 0.0f; /* rays alone find the lights */
    p->mirror = (p->mirror & SPT_VIA_OPEN) | SPT_VIA_MIRROR;
    if (end || !spt_roulette(p, spt_rnd(i, p->sample, d + 1u, 10u, s->seed), 1.0f)) {
        p->alive = 0u;
        spt_inert(r);
        return;
    }
    for (int c = 0; c < 3; c++) pos[c] = r->org[c] + r->dir[c] * t;
    spt_hg(s->mats[mat - 1u].g, r->dir, spt_rnd(i, p->sample, d + 1u, 3u, s->seed), spt_rnd(i, p->sample, d + 1u, 4u, s->seed), o);
    spt_set_ray(r, pos, o, 1e30f);
}

#endif /* SPT_SCATTER_H_ */
