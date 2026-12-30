#include "roulette_grid.h"
#include "pathtrace.h"
#include "pathtrace_internal.h"
#include "bsdf.h"
#include "mtlx_eval.h"
#include "volume_path.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define TILE 16

v3 pt_ray_point(const lrt_ray *r, float t) {
    return v3_make(r->org[0] + r->dir[0] * t, r->org[1] + r->dir[1] * t, r->org[2] + r->dir[2] * t);
}

void pt_fill_hit(const Scene *s, const MaterialBinding *bind, const lrt_ray *ray,
                     const lrt_hit *hit, HitInfo *hi) {
    uint32_t pid = hit->prim_id;
    float u = hit->u, v = hit->v, w = 1.0f - u - v;

    const float *N = &s->tri_n[pid * 9];
    v3 n0 = v3_make(N[0], N[1], N[2]), n1 = v3_make(N[3], N[4], N[5]), n2 = v3_make(N[6], N[7], N[8]);
    hi->Ns = v3_normalize(v3_add(v3_add(v3_scale(n0, w), v3_scale(n1, u)), v3_scale(n2, v)));

    const float *UV = &s->tri_uv[pid * 6];
    hi->uv[0] = w * UV[0] + u * UV[2] + v * UV[4];
    hi->uv[1] = w * UV[1] + u * UV[3] + v * UV[5];

    const float *P = &s->verts[pid * 9];
    v3 p0 = v3_make(P[0], P[1], P[2]), p1 = v3_make(P[3], P[4], P[5]), p2 = v3_make(P[6], P[7], P[8]);
    v3 e1 = v3_sub(p1, p0), e2 = v3_sub(p2, p0);
    hi->Ng = v3_normalize(v3_cross(e1, e2));
    hi->P = pt_ray_point(ray, hit->t);

    /* UV tangent (Lengyel) for normal mapping */
    float du1 = UV[2] - UV[0], dv1 = UV[3] - UV[1];
    float du2 = UV[4] - UV[0], dv2 = UV[5] - UV[1];
    float det = du1 * dv2 - dv1 * du2;
    if (fabsf(det) > 1e-12f) {
        float inv = 1.0f / det;
        hi->dpdu = v3_scale(v3_sub(v3_scale(e1, dv2), v3_scale(e2, dv1)), inv);
    } else {
        v3 t, b; onb(hi->Ns, &t, &b); hi->dpdu = t;
    }

    int geom = s->tri_geom[pid];
    hi->surface_node = (geom >= 0 && geom < bind->ngeom) ? bind->geom_to_surface[geom] : -1;
}

lrt_ray pt_make_ray(v3 org, v3 dir, v3 ng, float tmax) {
    lrt_ray r;
    float s = (v3_dot(dir, ng) < 0.0f) ? -1.0f : 1.0f;
    v3 o = v3_add(org, v3_scale(ng, s * 1e-4f));
    r.org[0] = o.x; r.org[1] = o.y; r.org[2] = o.z;
    r.dir[0] = dir.x; r.dir[1] = dir.y; r.dir[2] = dir.z;
    r.tmin = 1e-4f; r.tmax = tmax;
    return r;
}

float pt_mis_power(float a, float b) { float a2 = a * a; return a2 / (a2 + b * b); }

/* Optional random-walk subsurface scattering. Returns 1 if the walk exited the
 * medium (P/N updated, throughput scaled by albedo per scatter); 0 if absorbed. */
static int sss_walk(const Scene *s, v3 *P, v3 N, const OpenPBRParams *p, pcg32 *rng,
                    v3 *throughput) {
    v3 mfp = v3_scale(p->subsurface_radius, p->subsurface_scale);
    float mfp_avg = maxf((mfp.x + mfp.y + mfp.z) / 3.0f, 1e-5f);
    float sigma_t = 1.0f / mfp_avg;
    v3 albedo = p->subsurface_color;
    v3 cur = *P;
    v3 dir = v3_neg(v3_normalize(N)); /* enter the surface */
    for (int step = 0; step < 256; step++) {
        float dist = -logf(1.0f - pcg32_f(rng)) / sigma_t;
        lrt_ray r = pt_make_ray(cur, dir, v3_neg(dir), dist);
        lrt_hit h;
        if (pt_intersect(s, &r, &h)) {
            float tsurf = h.t;
            if (dist < tsurf) {
                cur = pt_ray_point(&r, dist);
                dir = sample_uniform_sphere(pcg32_f(rng), pcg32_f(rng));
                *throughput = v3_mul(*throughput, albedo);
            } else {
                *P = pt_ray_point(&r, tsurf);
                return 1; /* exited */
            }
        } else {
            *P = cur; return 1; /* no boundary found; treat as exit */
        }
    }
    return 1; /* step cap: exit where we are (approx) */
}

typedef struct { const Scene *s; const Env *env; const SunLight *sun; pcg32 *rng; VolumePath *vol; } LightCtx;
static void volume_light(void *c, v3 P, v3 d, const LvVolume *phase, int mis, float out[3]) {
    const LightCtx *k = (const LightCtx *)c;
    v3 wi; float pdf;
    v3 L = env_sample(k->env, pcg32_f(k->rng), pcg32_f(k->rng), &wi, &pdf);
    if (pdf > 0.0f && luminance(L) > 0.0f) {
        const lrt_ray r = {{P.x, P.y, P.z}, 0.0f, {wi.x, wi.y, wi.z}, 1e30f};
        if (!pt_occluded(k->s, &r)) {
            const float f = lv_phase(phase, v3_dot(d, wi));
            L = v3_scale(L, f * (mis ? pt_mis_power(pdf, f) : 1.0f) / pdf);
            float x[3] = {L.x, L.y, L.z};
            volume_shadow(k->vol, &r, x);
            for (int j = 0; j < 3; j++) out[j] += x[j];
        }
    }
    if (k->sun && k->sun->enabled) {
        wi = k->sun->dir;
        const lrt_ray r = {{P.x, P.y, P.z}, 0.0f, {wi.x, wi.y, wi.z}, 1e30f};
        if (!pt_occluded(k->s, &r)) {
            L = v3_scale(k->sun->radiance, lv_phase(phase, v3_dot(d, wi)));
            float x[3] = {L.x, L.y, L.z};
            volume_shadow(k->vol, &r, x);
            for (int j = 0; j < 3; j++) out[j] += x[j];
        }
    }
    if (mis && volume_flames(k->vol)) {
        lrt_ray r;
        float e[3], pl;
        if (volume_flame(k->vol, P, &r, e, &pl) && !pt_occluded(k->s, &r)) {
            const float f = lv_phase(phase, d.x * r.dir[0] + d.y * r.dir[1] + d.z * r.dir[2]), w = f * pt_mis_power(pl, f) / pl;
            volume_shadow(k->vol, &r, e);
            for (int i = 0; i < 3; i++) out[i] += w * e[i];
        }
    }
}

static v3 trace_path(const Scene *s, const MtlxDoc *doc, const MaterialBinding *bind,
                     TextureCache *tex, const Env *env, const SunLight *sun, lrt_ray ray,
                     const RenderConfig *cfg, pcg32 *rng,
                     MtlxValue *memo, char *memo_done) {
    const int max_bounces = cfg->max_bounces, sss_walk_enabled = cfg->sss_walk, hide_env_bg = cfg->hide_env_bg;
    v3 radiance = v3_splat(0.0f);
    v3 throughput = v3_splat(1.0f);
    int specular_bounce = 1;
    float prev_pdf = 0.0f, flame_pdf = 0.0f; /* flame_pdf: volume_step */
    int in_medium = 0;            /* inside a transmissive volume (after refraction) */
    VolumeMedium medium = { v3_splat(0.0f), v3_splat(0.0f), 0.0f };

    ShadeContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.doc = doc; ctx.tex = tex; ctx.memo = memo; ctx.memo_done = memo_done;

    VolumePath vol;
    volume_begin(&vol, cfg, NULL, rng);
    LightCtx lctx = {s, env, sun, rng, &vol};

    for (int depth = 0; depth < max_bounces; depth++) {
        lrt_hit hit;
        v3 dir = v3_make(ray.dir[0], ray.dir[1], ray.dir[2]);
        const int any = pt_intersect(s, &ray, &hit);
        if (vol.v && !in_medium) {
            float T[3] = {throughput.x, throughput.y, throughput.z}, R[3] = {radiance.x, radiance.y, radiance.z}, pdf;
            const int e = volume_step(&vol, &ray, any ? hit.t : 1e30f, flame_pdf, T, R, &pdf, volume_light, &lctx);
            throughput = v3_make(T[0], T[1], T[2]);
            radiance = v3_make(R[0], R[1], R[2]);
            if (e == LV_END) break;
            if (e == LV_SCATTER) { specular_bounce = 0; prev_pdf = pdf; flame_pdf = volume_flames(&vol) ? pdf : 0.0f; continue; }
        }
        if (!any) {
            /* Hide the env in the background (primary miss) but keep it as a
             * light for indirect rays -- matches MaterialXView's black bg. */
            if (!(depth == 0 && hide_env_bg)) {
                v3 Le = env_eval(env, dir);
                float w = 1.0f;
                if (!specular_bounce) { float pe = env_pdf(env, dir); w = pt_mis_power(prev_pdf, pe); }
                radiance = v3_add(radiance, v3_mul(throughput, v3_scale(Le, w)));
            }
            break;
        }

        /* Interior medium between the entry refraction and this surface hit.
         * Attenuate by the reduced (absorption-only) coefficient sigma_a =
         * sigma_t - sigma_s: the scattering fraction of the extinction
         * redistributes light forward rather than removing it, so a
         * similarity-theory reduced extinction approximates the total
         * transmittance through a scattering medium (e.g. honey) far better than
         * the full extinction -- and deterministically, without the variance of
         * stochastic volume sampling. */
        if (in_medium) {
            v3 sa = v3_sub(medium.sigma_t, medium.sigma_s);
            throughput = v3_mul(throughput, v3_make(expf(-maxf(sa.x, 0.0f) * hit.t),
                                                    expf(-maxf(sa.y, 0.0f) * hit.t),
                                                    expf(-maxf(sa.z, 0.0f) * hit.t)));
        }

        HitInfo hi;
        pt_fill_hit(s, bind, &ray, &hit, &hi);
        v3 wo = v3_neg(dir);
        ctx.V = wo; /* surface-to-view direction for MaterialX nodes and EDFs */

        ctx.uv[0] = hi.uv[0]; ctx.uv[1] = hi.uv[1];
        ctx.P = hi.P;
        ctx.Ns = hi.Ns; ctx.Ng = hi.Ng; ctx.dpdu = hi.dpdu; ctx.dpdv = v3_cross(hi.Ns, hi.dpdu);
        OpenPBRParams params;
        if (mtlx_eval_surface(&ctx, hi.surface_node, &params) != 0 && hi.surface_node >= 0) {
            static atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&reported))
                fprintf(stderr, "MaterialX surface evaluation failed (invalid node or closure lobe limit exceeded)\n");
            break;
        }

        if (params.emission > 0.0f)
            radiance = v3_add(radiance, v3_mul(throughput, v3_scale(params.emission_color, params.emission)));

        v3 Nsh = params.normal;

        /* ---- NEE against the environment ---- */
        {
            v3 wi_l; float pdf_l;
            v3 L = env_sample(env, pcg32_f(rng), pcg32_f(rng), &wi_l, &pdf_l);
            if (pdf_l > 0.0f && luminance(L) > 0.0f) {
                float pdf_b;
                v3 f = bsdf_eval(&params, Nsh, wo, wi_l, &pdf_b);
                float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_l));
                if (pdf_b > 0.0f && (f.x + f.y + f.z) > 0.0f) {
                    lrt_ray sr = pt_make_ray(hi.P, wi_l, hi.Ng, 1e30f);
                    if (!pt_occluded(s, &sr)) {
                        float w = pt_mis_power(pdf_l, pdf_b);
                        if (vol.v) { float x[3] = {L.x, L.y, L.z}; volume_shadow(&vol, &sr, x); L = v3_make(x[0], x[1], x[2]); }
                        radiance = v3_add(radiance, v3_mul(v3_mul(throughput, f),
                                                           v3_scale(L, ndl * w / pdf_l)));
                    }
                }
            }
        }

        /* ---- NEE for the directional sun (delta light, no MIS) ---- */
        if (sun && sun->enabled) {
            v3 wi_s = sun->dir;
            float pdf_b;
            v3 f = bsdf_eval(&params, Nsh, wo, wi_s, &pdf_b);
            float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_s));
            if ((f.x + f.y + f.z) > 0.0f && ndl > 0.0f) {
                lrt_ray sr = pt_make_ray(hi.P, wi_s, hi.Ng, 1e30f);
                if (!pt_occluded(s, &sr)) {
                    if (vol.v) { float x[3] = {f.x, f.y, f.z}; volume_shadow(&vol, &sr, x); f = v3_make(x[0], x[1], x[2]); }
                    radiance = v3_add(radiance, v3_mul(v3_mul(throughput, f),
                                                       v3_scale(sun->radiance, ndl)));
                }
            }
        }

        /* ---- NEE for the flames of the volumes, on the viewer's side ---- */
        const int flames = volume_flames(&vol) && !in_medium && !(sss_walk_enabled && params.subsurface > 0.0f);
        const float side = v3_dot(wo, hi.Ng);
        if (flames) {
            lrt_ray fr;
            float e[3], pl, pdf_b;
            if (volume_flame(&vol, hi.P, &fr, e, &pl)) {
                const v3 wi_l = v3_make(fr.dir[0], fr.dir[1], fr.dir[2]);
                const v3 f = v3_dot(wi_l, hi.Ng) * side > 0.0f ? bsdf_eval(&params, Nsh, wo, wi_l, &pdf_b) : v3_splat(0.0f);
                if (f.x + f.y + f.z > 0.0f) {
                    const lrt_ray sr = pt_make_ray(hi.P, wi_l, hi.Ng, fr.tmax);
                    if (!pt_occluded(s, &sr)) {
                        volume_shadow(&vol, &sr, e);
                        radiance = v3_add(radiance, v3_mul(v3_mul(throughput, f), v3_scale(v3_make(e[0], e[1], e[2]),
                                          fabsf(v3_dot(v3_normalize(Nsh), wi_l)) * pt_mis_power(pl, pdf_b) / pl)));
                    }
                }
            }
        }

        /* ---- BSDF sampling ---- */
        BsdfSample bs;
        if (!bsdf_sample(&params, Nsh, wo, rng, &bs)) break;
        if (bs.pdf <= 0.0f) break;

        if (bs.subsurface && sss_walk_enabled) {
            if (!sss_walk(s, &hi.P, Nsh, &params, rng, &throughput)) break;
            specular_bounce = 1; /* re-enter from a fresh diffuse exit */
        }

        throughput = v3_mul(throughput, bs.throughput);
        specular_bounce = bs.specular;
        prev_pdf = bs.pdf;
        flame_pdf = flames && !bs.specular && v3_dot(bs.wi, hi.Ng) * side > 0.0f ? bs.pdf : 0.0f;

        if (!v3_is_finite(throughput)) break;

        /* Russian roulette */
        if (depth >= 3) {
            float q = clampf(v3_maxc(throughput), 0.02f, 0.95f);
            if (pcg32_f(rng) >= q) break;
            throughput = v3_scale(throughput, 1.0f / rr_grid_probability(q));
        }

        /* A refraction crosses the interface: toggle in/out of the medium and,
         * on entry, capture that material's absorption coefficient. */
        if (bs.crossed) {
            if (!in_medium) { in_medium = 1; medium = transmission_medium(&params); }
            else            { in_medium = 0; }
        }

        ray = pt_make_ray(hi.P, bs.wi, hi.Ng, 1e30f);
    }
    return radiance;
}

/* ---- threading -------------------------------------------------------- */
typedef struct {
    const Scene *s; const MtlxDoc *doc; const MaterialBinding *bind;
    TextureCache *tex; const Env *env; const Camera *cam;
    const RenderConfig *cfg; Framebuffer *fb;
    int tiles_x, tiles_y, ntiles;
    atomic_int next_tile;
    atomic_int done_tiles;
} Job;

static void *worker(void *arg) {
    Job *j = (Job *)arg;
    int W = j->cfg->width, H = j->cfg->height;
    int nnode = j->doc->nnode;
    MtlxValue *memo = (MtlxValue *)malloc(sizeof(MtlxValue) * (size_t)(nnode > 0 ? nnode : 1));
    char *memo_done = (char *)malloc((size_t)(nnode > 0 ? nnode : 1));

    for (;;) {
        int tile = atomic_fetch_add(&j->next_tile, 1);
        if (tile >= j->ntiles) break;
        int tx = (tile % j->tiles_x) * TILE;
        int ty = (tile / j->tiles_x) * TILE;
        int x1 = tx + TILE < W ? tx + TILE : W;
        int y1 = ty + TILE < H ? ty + TILE : H;
        for (int y = ty; y < y1; y++) {
            for (int x = tx; x < x1; x++) {
                pcg32 rng;
                pcg32_seed(&rng, ((uint64_t)j->cfg->seed << 32) ^ ((uint64_t)y * W + x), 0x9e3779b9u);
                v3 sum = v3_splat(0.0f);
                for (int sp = 0; sp < j->cfg->spp; sp++) {
                    float px = (x + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / W;
                    float py = (y + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / H;
                    lrt_ray r = camera_ray(j->cam, px, py);
                    v3 L = trace_path(j->s, j->doc, j->bind, j->tex, j->env, &j->cfg->sun, r,
                                      j->cfg, &rng, memo, memo_done);
                    if (v3_is_finite(L)) sum = v3_add(sum, L);
                }
                int i = y * W + x;
                j->fb->accum[i] = sum;
                j->fb->nsamp[i] = j->cfg->spp;
            }
        }
        int d = atomic_fetch_add(&j->done_tiles, 1) + 1;
        if ((d % 16) == 0 || d == j->ntiles)
            fprintf(stderr, "\rrendering: %d/%d tiles", d, j->ntiles);
    }
    free(memo); free(memo_done);
    return NULL;
}

void render(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
            TextureCache *tex, const Env *env, const Camera *cam,
            const RenderConfig *cfg, Framebuffer *fb) {
    Job j;
    memset(&j, 0, sizeof(j));
    j.s = scene; j.doc = doc; j.bind = bind; j.tex = tex; j.env = env; j.cam = cam;
    j.cfg = cfg; j.fb = fb;
    j.tiles_x = (cfg->width + TILE - 1) / TILE;
    j.tiles_y = (cfg->height + TILE - 1) / TILE;
    j.ntiles = j.tiles_x * j.tiles_y;
    atomic_init(&j.next_tile, 0);
    atomic_init(&j.done_tiles, 0);

    int nt = cfg->nthreads > 0 ? cfg->nthreads : 1;
    pthread_t *threads = (pthread_t *)malloc(sizeof(pthread_t) * nt);
    for (int t = 0; t < nt; t++) pthread_create(&threads[t], NULL, worker, &j);
    for (int t = 0; t < nt; t++) pthread_join(threads[t], NULL);
    fprintf(stderr, "\n");
}
