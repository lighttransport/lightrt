/*
 * pathtrace_spec.c - spectral CPU path tracer (EXT-004).
 *
 * Each camera sample carries a hero set of three wavelengths (one per lane of lightbsdf.h),
 * drawn from the importance density of wavelength_sampler.h. Throughput is per lane. The RGB
 * environment and sun are lifted to spectra as L(l) = light(l) * uplift(rgb)(l), with
 * light(l) the chosen illuminant (D65 reproduces the RGB renderer). A dispersive surface
 * collapses the set to its hero wavelength (lane 0 x 3, the others 0), which keeps the
 * estimator unbiased. Each sample is converted to XYZ and then linear sRGB.
 *
 * Limits of this first version: no fluorescence term, subsurface random walk uses the
 * lane-0 albedo, interior medium absorption per lane, scattering treated as grey.
 */
#include "pathtrace.h"
#include "pathtrace_internal.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "bsdf.h"
#include "bsdf_spec.h"
#include "mtlx_eval.h"
#include "spectral_color.h"
#include "wavelength_sampler.h"

#define TILE 16

typedef struct {
    WlSampler wl;
    float env_tab[400];  /* illuminant of env and sun, white Y = 1 */
    float d65_tab[400];  /* D65, for emissive materials (their RGB is sRGB) */
} SpecShared;

int spectral_parse_light(const char *name, int *id, float *kelvin) {
    if (!strncmp(name, "blackbody:", 10)) {
        float k = (float)atof(name + 10);
        if (!(k >= 1000.0f && k <= 40000.0f)) return 1;
        *id = SC_BB; *kelvin = k;
        return 0;
    }
    for (int i = 0; i < SC_NILL; ++i)
        if (!strcmp(name, sc_ill_name[i])) { *id = i; *kelvin = 0.0f; return 0; }
    return 1;
}

static void build_table(float t[400], int id, float kelvin) {
    float s = sc_illum_scale(id, kelvin);
    for (int i = 0; i < 400; ++i) t[i] = sc_illum(id, kelvin, SP_LAMBDA_MIN + (float)i + 0.5f) * s;
}

static float tab_at(const float *t, float nm) {
    int c = (int)(nm - SP_LAMBDA_MIN);
    return t[c < 0 ? 0 : (c > 399 ? 399 : c)];
}

/* Radiance of the RGB colour under the table's illuminant at the three wavelengths. */
static void lift(const float *tab, v3 rgb, const float nm[3], float out[3]) {
    float m = fmaxf(rgb.x, fmaxf(rgb.y, rgb.z));
    if (!(m > 0.0f)) { out[0] = out[1] = out[2] = 0.0f; return; }
    float in[3] = {fmaxf(rgb.x, 0.0f) / m, fmaxf(rgb.y, 0.0f) / m, fmaxf(rgb.z, 0.0f) / m}, c[8];
    sp_s8_from_rgb(in, c);
    for (int i = 0; i < 3; ++i) out[i] = m * tab_at(tab, nm[i]) * sp_s8_eval(c, nm[i], 0.0f, 1.0f);
}

static v3 sample_rgb(const float nm[3], const float pdf[3], const float L[3]) {
    float xyz[3] = {0, 0, 0}, rgb[3];
    for (int i = 0; i < 3; ++i) {
        float c[3];
        sp_cmf(nm[i], c);
        float k = L[i] / (pdf[i] * SP_YBAR_INTEGRAL * 3.0f);
        for (int j = 0; j < 3; ++j) xyz[j] += c[j] * k;
    }
    sp_xyz_to_rgb(xyz, rgb);
    return v3_make(rgb[0], rgb[1], rgb[2]);
}

typedef struct {
    const Scene *s; const MtlxDoc *doc; const MaterialBinding *bind;
    TextureCache *tex; const Env *env; const Camera *cam;
    const RenderConfig *cfg; Framebuffer *fb; const SpecShared *sh;
    int tiles_x, tiles_y, ntiles;
    atomic_int next_tile, done_tiles;
    atomic_long collapsed;
} Job;

static v3 trace_spec(const Job *j, lrt_ray ray, const float nm[3], const float pdfw[3], pcg32 *rng,
                     MtlxValue *memo, char *memo_done, int *collapsed_out) {
    const RenderConfig *cfg = j->cfg;
    const Scene *s = j->s;
    const SpecShared *sh = j->sh;
    float radiance[3] = {0, 0, 0}, thr[3] = {1, 1, 1};
    int specular_bounce = 1, collapsed = 0, in_medium = 0;
    float prev_pdf = 0.0f, med_sigma[3] = {0, 0, 0};

    ShadeContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.doc = j->doc; ctx.tex = j->tex; ctx.memo = memo; ctx.memo_done = memo_done;

    for (int depth = 0; depth < cfg->max_bounces; depth++) {
        lrt_hit hit;
        v3 dir = v3_make(ray.dir[0], ray.dir[1], ray.dir[2]);
        if (!lrt_tri_intersect1(s->bvh, &ray, &hit)) {
            if (!(depth == 0 && cfg->hide_env_bg)) {
                float L[3], w = 1.0f;
                lift(sh->env_tab, env_eval(j->env, dir), nm, L);
                if (!specular_bounce) w = pt_mis_power(prev_pdf, env_pdf(j->env, dir));
                for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * L[i] * w;
            }
            break;
        }
        if (in_medium)
            for (int i = 0; i < 3; ++i) thr[i] *= expf(-med_sigma[i] * hit.t);

        HitInfo hi;
        pt_fill_hit(s, j->bind, &ray, &hit, &hi);
        v3 wo = v3_neg(dir);
        ctx.V = wo;
        ctx.uv[0] = hi.uv[0]; ctx.uv[1] = hi.uv[1];
        ctx.P = hi.P;
        ctx.Ns = hi.Ns; ctx.Ng = hi.Ng; ctx.dpdu = hi.dpdu; ctx.dpdv = v3_cross(hi.Ns, hi.dpdu);
        OpenPBRParams params;
        if (mtlx_eval_surface(&ctx, hi.surface_node, &params) != 0 && hi.surface_node >= 0) break;

        SpecSurface surf;
        spec_surface_from_rgb(&surf, &params);
        if (cfg->spectral.surface_hook)
            cfg->spectral.surface_hook(cfg->spectral.hook_user, hi.surface_node, &params, &surf);

        if (!collapsed && lbs_dispersive(&surf.lp)) { /* hero lane only, x3 */
            collapsed = 1;
            thr[0] *= 3.0f; thr[1] = thr[2] = 0.0f;
            radiance[1] = radiance[2] = 0.0f; radiance[0] *= 1.0f; /* earlier radiance stays per lane */
        }

        if (params.emission > 0.0f) {
            float E[3];
            lift(sh->d65_tab, v3_scale(params.emission_color, params.emission), nm, E);
            for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * E[i];
        }
        v3 Nsh = params.normal;

        /* ---- NEE against the environment ---- */
        {
            v3 wi_l; float pdf_l;
            v3 Lrgb = env_sample(j->env, pcg32_f(rng), pcg32_f(rng), &wi_l, &pdf_l);
            if (pdf_l > 0.0f && luminance(Lrgb) > 0.0f) {
                float f[3];
                float pdf_b = spec_eval(&surf, Nsh, wo, wi_l, nm, f);
                float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_l));
                if (pdf_b > 0.0f && (f[0] + f[1] + f[2]) > 0.0f) {
                    lrt_ray sr = pt_make_ray(hi.P, wi_l, hi.Ng, 1e30f);
                    if (!lrt_tri_occluded1(s->bvh, &sr)) {
                        float L[3], w = pt_mis_power(pdf_l, pdf_b);
                        lift(sh->env_tab, Lrgb, nm, L);
                        for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * f[i] * L[i] * ndl * w / pdf_l;
                    }
                }
            }
        }
        /* ---- NEE for the sun ---- */
        if (cfg->sun.enabled) {
            v3 wi_s = cfg->sun.dir;
            float f[3];
            spec_eval(&surf, Nsh, wo, wi_s, nm, f);
            float ndl = fabsf(v3_dot(v3_normalize(Nsh), wi_s));
            if ((f[0] + f[1] + f[2]) > 0.0f && ndl > 0.0f) {
                lrt_ray sr = pt_make_ray(hi.P, wi_s, hi.Ng, 1e30f);
                if (!lrt_tri_occluded1(s->bvh, &sr)) {
                    float L[3];
                    lift(sh->env_tab, cfg->sun.radiance, nm, L);
                    for (int i = 0; i < 3; ++i) radiance[i] += thr[i] * f[i] * L[i] * ndl;
                }
            }
        }

        /* ---- BSDF sampling ---- */
        SpecSample bs;
        if (!spec_sample(&surf, Nsh, wo, rng, nm, &bs) || !(bs.pdf > 0.0f)) break;
        for (int i = 0; i < 3; ++i) thr[i] *= bs.weight[i];
        specular_bounce = bs.delta;
        prev_pdf = bs.pdf;
        for (int i = 0; i < 3; ++i) if (!isfinite(thr[i])) goto done;

        if (depth >= 3) { /* Russian roulette on the brightest lane */
            float q = clampf(fmaxf(thr[0], fmaxf(thr[1], thr[2])), 0.02f, 0.95f);
            if (pcg32_f(rng) >= q) break;
            for (int i = 0; i < 3; ++i) thr[i] /= q;
        }

        if (bs.crossed) {
            if (!in_medium) {
                in_medium = 1;
                float depth_t = params.transmission_depth;
                for (int i = 0; i < 3; ++i) {
                    float T = collapsed || lbs_dispersive(&surf.lp) ? spec_colour(&surf, SPEC_TRANSMISSION, nm[0])
                                                                    : spec_colour(&surf, SPEC_TRANSMISSION, nm[i]);
                    med_sigma[i] = depth_t > 0.0f ? -logf(clampf(T, 1e-3f, 1.0f)) / depth_t : 0.0f;
                    /* reduced extinction: scattering (grey, from the RGB parameter) redistributes light */
                    float ss = (params.transmission_scatter.x + params.transmission_scatter.y +
                                params.transmission_scatter.z) * (1.0f / 3.0f) / (depth_t > 0.0f ? depth_t : 1.0f);
                    med_sigma[i] = fmaxf(med_sigma[i] - fminf(ss, med_sigma[i]), 0.0f);
                }
                if (surf.medium_thin) in_medium = 0;
            } else in_medium = 0;
        }
        ray = pt_make_ray(hi.P, bs.wi, hi.Ng, 1e30f);
    }
done:
    *collapsed_out = collapsed;
    return sample_rgb(nm, pdfw, radiance);
}

static void *worker(void *arg) {
    Job *j = (Job *)arg;
    int W = j->cfg->width, H = j->cfg->height, nnode = j->doc->nnode;
    MtlxValue *memo = (MtlxValue *)malloc(sizeof(MtlxValue) * (size_t)(nnode > 0 ? nnode : 1));
    char *memo_done = (char *)malloc((size_t)(nnode > 0 ? nnode : 1));
    for (;;) {
        int tile = atomic_fetch_add(&j->next_tile, 1);
        if (tile >= j->ntiles) break;
        int tx = (tile % j->tiles_x) * TILE, ty = (tile / j->tiles_x) * TILE;
        int x1 = tx + TILE < W ? tx + TILE : W, y1 = ty + TILE < H ? ty + TILE : H;
        for (int y = ty; y < y1; y++) {
            for (int x = tx; x < x1; x++) {
                pcg32 rng;
                pcg32_seed(&rng, ((uint64_t)j->cfg->seed << 32) ^ ((uint64_t)y * W + x), 0x9e3779b9u);
                v3 sum = v3_splat(0.0f);
                long nc = 0;
                for (int sp = 0; sp < j->cfg->spp; sp++) {
                    float px = (x + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / W;
                    float py = (y + mtlx_pixel_offset(pcg32_f(&rng), j->cfg->pixel_filter_tent)) / H;
                    lrt_ray r = camera_ray(j->cam, px, py);
                    float nm[3], pdfw[3];
                    wl_hero(&j->sh->wl, ((float)sp + pcg32_f(&rng)) / (float)j->cfg->spp, nm, pdfw);
                    int col = 0;
                    v3 L = trace_spec(j, r, nm, pdfw, &rng, memo, memo_done, &col);
                    nc += col;
                    if (v3_is_finite(L)) sum = v3_add(sum, L);
                }
                int i = y * W + x;
                j->fb->accum[i] = sum;
                j->fb->nsamp[i] = j->cfg->spp;
                if (nc) atomic_fetch_add(&j->collapsed, nc);
            }
        }
        int d = atomic_fetch_add(&j->done_tiles, 1) + 1;
        if ((d % 16) == 0 || d == j->ntiles) fprintf(stderr, "\rrendering (spectral): %d/%d tiles", d, j->ntiles);
    }
    free(memo); free(memo_done);
    return NULL;
}

void render_spectral(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                     TextureCache *tex, const Env *env, const Camera *cam,
                     RenderConfig *cfg, Framebuffer *fb) {
    SpecShared *sh = (SpecShared *)calloc(1, sizeof *sh);
    int id = cfg->spectral.light;
    build_table(sh->env_tab, id, cfg->spectral.kelvin);
    build_table(sh->d65_tab, SC_D65, 0.0f);
    wl_build(&sh->wl, sh->env_tab, cfg->spectral.mode >= 2);
    Job j;
    memset(&j, 0, sizeof j);
    j.s = scene; j.doc = doc; j.bind = bind; j.tex = tex; j.env = env; j.cam = cam;
    j.cfg = cfg; j.fb = fb; j.sh = sh;
    j.tiles_x = (cfg->width + TILE - 1) / TILE;
    j.tiles_y = (cfg->height + TILE - 1) / TILE;
    j.ntiles = j.tiles_x * j.tiles_y;
    atomic_init(&j.next_tile, 0); atomic_init(&j.done_tiles, 0); atomic_init(&j.collapsed, 0);
    int nt = cfg->nthreads > 0 ? cfg->nthreads : 1;
    pthread_t *threads = (pthread_t *)malloc(sizeof(pthread_t) * nt);
    for (int t = 0; t < nt; t++) pthread_create(&threads[t], NULL, worker, &j);
    for (int t = 0; t < nt; t++) pthread_join(threads[t], NULL);
    free(threads);
    fprintf(stderr, "\n");
    cfg->spectral.collapsed_paths = atomic_load(&j.collapsed);
    free(sh);
}
