/* Dump a C-built BVH4/BVH8 scene for the Lean BVH validator (CheckBVH.lean).
 *
 * Includes lightrt_c_tri.c to reach the internal node/leaf arrays and the
 * scalar traversal `tri_intersect_scalar`. All floats are hex bit patterns.
 *   usage: bvhdump <seed> <ntris> <nrays> <quality 0|1|2> <layout 4|8> <scene 0=soup|1=grid|2=all vertices identical|3=coplanar overlap>
 * Output:
 *   W <width> ROOT <ref> NODES <n> BLOCKS <b> ROBUST <r> EXACTN <e> INPUTS <n> SPATIAL <s> DEPTH <d> WOOP <w>
 *   N <nchildren> {lo0 lo1 lo2 hi0 hi1 hi2 ref}*           (per node)
 *   B {v0x v0y v0z e1x e1y e1z e2x e2y e2z id}*width       (per block)
 *   V {xyz}*3 per original triangle in Woop mode (B uses vertices there)
 *   R o0 o1 o2 tmin d0 d1 d2 tmax  hit t prim  hitS tS primS
 *   T {t|-}*(b*width)        per ray: tri_isect_lane_s(t_best=+inf) per slot
 * `hitS..` is the dispatched (SIMD) lrt_tri_intersect1 for comparison. */
#include "../../lightrt_c_tri.c"
#include <stdio.h>

static uint64_t rs;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)rs; }
static float frand(void) { return (rnd() >> 8) * (1.0f / 16777216.0f); }
static uint32_t fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* A skewed centroid split at depth 93 would leave seven of eight items
 * on one side with only two levels left. Exercise both recursive builders. */
static unsigned binary_height(const tri_bnode *nodes, uint32_t i) {
    if (nodes[i].count) return 0;
    unsigned l = binary_height(nodes, nodes[i].a);
    unsigned r = binary_height(nodes, nodes[i].b);
    return 1 + (l > r ? l : r);
}

static int depth_test(void) {
    /* Compare the compiled helper against the natural-number rule
     * at every depth, especially the first 32-bit shift and the last. */
    if (TRI_MAX_DEPTH != 96) return 1;
    for (uint32_t depth = 0; depth < 96; ++depth) {
        uint32_t d = 95 - depth;
        uint64_t limit = d >= 32 ? UINT32_MAX : UINT64_C(1) << d;
        uint32_t cases[] = {2, 3, 17, 65535, 0x80000000u, UINT32_MAX};
        for (size_t k = 0; k < sizeof cases / sizeof *cases; ++k) {
            uint32_t n = cases[k];
            uint32_t mids[] = {0, 1, n/2, n-1, n, (uint32_t)limit, (uint32_t)(limit+1)};
            for (size_t j = 0; j < sizeof mids / sizeof *mids; ++j) {
                uint32_t mid = mids[j];
                if (mid > n) continue;
                uint32_t want = !mid || mid == n || mid > limit || n-mid > limit ? n/2 : mid;
                if (tri_bounded_split(n, mid, depth) != want) return 1;
            }
        }
    }
    tri_bnode nodes[15];
    float xyz[24] = {0};
    uint32_t ids[8];
    tri_pref refs[8] = {0};
    for (unsigned i = 0; i < 8; ++i) {
        ids[i] = refs[i].prim = i;
        xyz[3*i] = refs[i].lo[0] = refs[i].hi[0] = (float)(1u << (2*i));
    }
    tri_build_ctx c = {0};
    c.plo = c.phi = xyz;
    c.indices = ids;
    c.bnodes = nodes;
    c.node_end = 15;
    c.max_leaf = 1;
    c.block_shift = 2;
    uint32_t root = tri_build_recursive(&c, 0, 8, TRI_MAX_DEPTH - 3);
    if (c.failed || c.node_next != 15 || binary_height(nodes, root) != 3) {
        fprintf(stderr, "object split exceeded remaining depth\n");
        return 1;
    }
    tri_sbvh_ctx s = {0};
    s.refs = refs;
    s.bnodes = nodes;
    s.node_end = 15;
    s.max_leaf = 1;
    s.block_shift = 2;
    root = tri_sbvh_recursive(&s, 0, 8, 8, TRI_MAX_DEPTH - 3);
    if (s.failed || s.node_next != 15 || binary_height(nodes, root) != 3) {
        fprintf(stderr, "SBVH split exceeded remaining depth\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--depth-test")) return depth_test();
    if (argc < 7) { fprintf(stderr, "usage\n"); return 2; }
    rs = 0x9E3779B97F4A7C15ull ^ (uint64_t)atoll(argv[1]) * 0x2545F4914F6CDD1Dull;
    size_t n = (size_t)atoi(argv[2]);
    int nrays = atoi(argv[3]), quality = atoi(argv[4]), layout = atoi(argv[5]);
    int grid = atoi(argv[6]);
    float *v;
    int hf = grid == 1 || grid == 3; /* rays come from above a y = const layer */
    if (grid == 4) { /* EntryPrune.guard_counterexample at the original endpoint */
        v = malloc(sizeof(float) * 9 * n);
        for (size_t i = 0; i < n; ++i) {
            float z = i < n/2 ? .25f : .5f;
            float t[] = {0,0,z, 0,0x1p-74f,z, 0x1p-75f,0,z};
            memcpy(v+9*i, t, sizeof t);
        }
    } else if (grid == 2) { /* pathological: every vertex at one point (all degenerate) */
        v = malloc(sizeof(float) * 9 * n);
        for (size_t i = 0; i < 9 * n; i++) v[i] = 0.5f;
    } else if (grid == 3) { /* pathological: n distinct triangles overlapping in one plane */
        v = malloc(sizeof(float) * 9 * n);
        for (size_t i = 0; i < n; i++) {
            float ox = 0.02f * frand(), oz = 0.02f * frand();
            float T[3][2] = {{0.1f, 0.1f}, {0.9f, 0.15f}, {0.3f, 0.9f}};
            for (int j = 0; j < 3; j++) {
                v[9 * i + 3 * j + 0] = T[j][0] + ox;
                v[9 * i + 3 * j + 1] = 0.15f;
                v[9 * i + 3 * j + 2] = T[j][1] + oz;
            }
        }
    } else if (grid) { /* g x g heightfield: triangles sharing edges, jittered */
        int g = 1; while (2 * g * g < (int)n) g++;
        n = (size_t)(2 * g * g);
        float *h = malloc(sizeof(float) * (g + 1) * (g + 1));
        for (int i = 0; i < (g + 1) * (g + 1); i++) h[i] = 0.3f * frand();
        v = malloc(sizeof(float) * 9 * n);
        size_t k = 0;
        for (int y = 0; y < g; y++) for (int x = 0; x < g; x++) {
            float P[4][3];
            for (int c = 0; c < 4; c++) {
                int xx = x + (c & 1), yy = y + (c >> 1);
                P[c][0] = (float)xx / g; P[c][1] = h[yy * (g + 1) + xx]; P[c][2] = (float)yy / g;
            }
            int T[2][3] = {{0, 1, 3}, {0, 3, 2}};
            for (int t = 0; t < 2; t++) for (int c = 0; c < 3; c++) for (int a = 0; a < 3; a++)
                v[k++] = P[T[t][c]][a];
        }
        free(h);
    } else {
        v = malloc(sizeof(float) * 9 * n);
        for (size_t i = 0; i < n; i++) {
            float c[3] = {frand(), frand(), frand()};
            for (int j = 0; j < 3; j++) for (int a = 0; a < 3; a++)
                v[9 * i + 3 * j + a] = c[a] + 0.1f * (frand() - 0.5f);
        }
    }
    lrt_tri_build_options o = {(lrt_tri_quality)quality, (lrt_tri_layout)layout, 0, 0};
    lrt_result err;
    lrt_tri_scene *s = lrt_tri_scene_build(v, n, &o, &err);
    if (!s) { fprintf(stderr, "build failed %d\n", (int)err); return 1; }
    int W = s->layout;
    if (W != 4 && W != 8) { fprintf(stderr, "layout %d unsupported\n", W); return 1; }
    if (W == 8 && s->quantized) { fprintf(stderr, "quantized\n"); return 1; }
    #ifdef LRT_TRI_SLAB_ROBUST
    int robust = 1;
#else
    int robust = 0;
#endif
#ifdef LRT_TRI_EXACT_NEAREST
    int exactn = 1;
#else
    int exactn = 0;
#endif
    int woop = 0;
#ifdef LRT_TRI_WATERTIGHT_TRI
    if (!s->wblk) return 1;
    woop = 1;
#endif
    printf("W %d ROOT %08x NODES %u BLOCKS %u ROBUST %d EXACTN %d INPUTS %zu SPATIAL %d DEPTH %u WOOP %d\n",
           W, s->root, s->node_count, s->block_count, robust, exactn, n,
           quality == LRT_TRI_BUILD_HQ, s->stats.max_depth, woop);
    for (uint32_t i = 0; i < s->node_count; i++) {
        const float *lo[3], *hi[3]; const uint32_t *ch; uint32_t nc;
        if (W == 4) { const lrt_bvh4_node *nd = &s->nodes4[i];
            lo[0] = nd->lo_x; lo[1] = nd->lo_y; lo[2] = nd->lo_z;
            hi[0] = nd->hi_x; hi[1] = nd->hi_y; hi[2] = nd->hi_z; ch = nd->child; nc = nd->nchildren;
        } else { const lrt_bvh8_node *nd = &s->nodes8[i];
            lo[0] = nd->lo_x; lo[1] = nd->lo_y; lo[2] = nd->lo_z;
            hi[0] = nd->hi_x; hi[1] = nd->hi_y; hi[2] = nd->hi_z; ch = nd->child; nc = nd->nchildren; }
        if (nc < 2 || nc > (uint32_t)W) { fprintf(stderr, "bad fanout %u\n", nc); return 1; }
        printf("N %u", nc);
        for (uint32_t c = 0; c < nc; c++) {
            for (int a = 0; a < 3; a++) printf(" %08x", fb(lo[a][c]));
            for (int a = 0; a < 3; a++) printf(" %08x", fb(hi[a][c]));
            printf(" %08x", ch[c]);
        }
        printf("\n");
    }
    for (uint32_t b = 0; b < s->block_count; b++) {
        const float *f = tri_block_floats(s->blocks, b, W);
        const uint32_t *ids = (const uint32_t *)(f + 9 * W);
#ifdef LRT_TRI_WATERTIGHT_TRI
        f = s->wblk + (size_t)b * 10 * W;
        if (memcmp(ids, f + 9 * W, W * sizeof *ids)) return 1;
#endif
        printf("B");
        for (int l = 0; l < W; l++) {
            for (int q = 0; q < 9; q++) printf(" %08x", fb(f[q * W + l]));
            printf(" %08x", ids[l]);
        }
        printf("\n");
    }
    if (woop) for (size_t i = 0; i < n; ++i) {
        printf("V");
        for (int k = 0; k < 9; ++k) printf(" %08x", fb(v[9*i+k]));
        printf("\n");
    }
    for (int r = 0; r < nrays; r++) {
        lrt_ray ray;
        float tgt[3] = {frand(), hf ? 0.15f : frand(), frand()};
        if (grid == 2) tgt[0] = tgt[1] = tgt[2] = 0.5f;
        if (grid == 1 && (r & 1)) { /* aim exactly at a grid vertex/edge */
            int g = 1; while (2 * g * g < (int)n) g++;
            tgt[0] = (float)(rnd() % (g + 1)) / g; tgt[2] = (float)(rnd() % (g + 1)) / g;
        }
        for (int a = 0; a < 3; a++) ray.org[a] = tgt[a] + 2.0f * (frand() - 0.5f) * 2.0f;
        if (hf) ray.org[1] = 2.0f + frand();
        for (int a = 0; a < 3; a++) ray.dir[a] = tgt[a] - ray.org[a];
        if (r % 7 == 3) { ray.dir[0] = 0.0f; ray.org[0] = tgt[0]; }
        if (r % 11 == 5) { ray.dir[0] = 0.0f; ray.dir[2] = 0.0f; ray.org[0] = tgt[0]; ray.org[2] = tgt[2]; }
        ray.tmin = 0.0f; ray.tmax = (r % 5 == 1) ? 1.0f : 1e30f;
        if (grid == 4) ray = (lrt_ray){{0,0,0}, 0, {0,0,1}, .125f};
        lrt_hit h1, h2;
        int k1 = tri_intersect_scalar(s, &ray, &h1);
        int k2 = lrt_tri_intersect1(s, &ray, &h2);
        int o1 = tri_occluded_scalar(s, &ray), o2 = lrt_tri_occluded1(s, &ray);
        printf("R %08x %08x %08x %08x %08x %08x %08x %08x %d %08x %08x %d %08x %08x %d %d\n",
               fb(ray.org[0]), fb(ray.org[1]), fb(ray.org[2]), fb(ray.tmin),
               fb(ray.dir[0]), fb(ray.dir[1]), fb(ray.dir[2]), fb(ray.tmax),
               k1, fb(h1.t), h1.prim_id, k2, fb(h2.t), h2.prim_id, o1, o2);
        tri_ray_ctx rc; tri_ray_setup(&ray, &rc);
        printf("T");
        for (uint32_t b = 0; b < s->block_count; b++) {
            const float *f = tri_block_floats(s->blocks, b, W);
            const uint32_t *ids = (const uint32_t *)(f + 9 * W);
            for (int l = 0; l < W; l++) {
                float t, u, vv;
                if (ids[l] != LRT_TRI_NO_HIT && tri_isect_lane_s(s, f, W, l, &rc, INFINITY, &t, &u, &vv))
                    printf(" %08x", fb(t));
                else printf(" -");
            }
        }
        printf("\n");
    }
    lrt_tri_scene_free(s); free(v);
    return 0;
}
