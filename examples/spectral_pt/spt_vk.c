/* spt_vk.c - spectral_pt fully on the GPU with Vulkan.
 *
 * Shading is vk/spt_shade.comp (a GLSL port of spt_kernel.h); traversal is
 * LightRT's trace_bvh.comp, dispatched here on the same resident buffers:
 * path state, rays, hits and accumulators never leave the GPU until the end.
 * Like LightRT's own Vulkan tests, this TU includes lightrt_c_vk.c to reach
 * its buffer/pipeline helpers (so lightrt_c_vk.c is not linked separately). */
#ifdef SPT_HAVE_VK

#include "lightrt_c_vk.c"

#include "spt.h"
#include "vk/spt_shade.spv.h"
#include "vk/spt_shade_lb.spv.h"
#include "vk/spt_shade_glass.spv.h"
#include "vk/spt_light.spv.h"
#include "vk/spt_light_lb.spv.h"
#include "vk/spt_light_glass.spv.h"
#include "vk/spt_volume.spv.h"
#include "vk/spt_media_check.spv.h"
#include "vk/spt_graph.spv.h"

#define SHADE_BINDINGS 15
#define VOLUME_BINDINGS 17 /* those of the shading shaders, VolumeInfo and VolumeData */
#define GRAPH_BINDINGS 9
#define SU_HEAD (37 + SPT_MED_N) /* the last words: the camera's media, the lamps' media and absorption offsets */

typedef struct ShadePush {
    uint32_t mode, spp, max_depth, w, h, seed, nlights, write_pm;
    float eps;
    float eye[3], fwd[3], right[3], up[3];
    float tan_h, tan_w;
    uint32_t iter, per, extra, gridn;
    float hero, perpix, gather;
    uint32_t aim; /* aimdir, and aimsub << 16 */
} ShadePush;
_Static_assert(sizeof(ShadePush) == 124, "push layout must match spt_shade.comp");

typedef struct {
    SptRenderer base;
    lrt_vk_engine *e;
    const SptScene *s;
    vk_pipeline shade[2], lb[2], glass[2], graph, volume; /* valid if the scene needs them; [1]: spt_light.h */
    char name[160];
} VkRenderer;

/* Packs the kernel scene: floats into SF, uints into SU. SU starts with a
 * 35-word header: 10 array offsets, then env_off, env_w, env_h, sun_off,
 * has_sun, sun_dir (3 float bits), sun_omc, p_sun (float bits), the vertex
 * normals' SF offset, the env CDF's SF offset, env_n, p_env, p_light,
 * clamp, the offset of the graph programs, cone_px, cone_b, caustics, ncast,
 * cast_area, far, cast_polish and p_fire. */
static int pack_scene(const SptKHost *kh, float **pf, size_t *nf, uint32_t **pu,
                      size_t *nu) {
    const size_t nlc = kh->nlights + kh->k.ncast; /* the glass triangles follow the lights */
    size_t nl = nlc ? nlc : 1, np = kh->nlights ? kh->nlights : 1;
    size_t env_sz = kh->env_n ? kh->env_n + 1 : 1;
    const size_t ncdf = nl + (kh->k.has_sun ? kh->k.ncast : 0u); /* the sun's casters */
    static const float zero_env = 0.0f;
    size_t fsz[9] = {kh->ntris * 9, kh->ntris * 6, kh->ntex, ncdf, np, kh->ntris,
                     (size_t)SPT_NB * 3, kh->ntris * 9, env_sz};
    const float *fsrc[9] = {kh->k.verts, kh->k.uvs, kh->tex, kh->k.light_cdf,
                            kh->k.light_pmf, kh->k.tri_light, kh->cmf, kh->k.nrm,
                            kh->k.env_cdf ? kh->k.env_cdf : &zero_env};
    size_t usz[4] = {kh->ntris, kh->nmats * (sizeof(SptMatK) / 4), nl, kh->nprog};
    const uint32_t *usrc[4] = {kh->k.mat, (const uint32_t *)kh->mats, kh->k.light_tris, kh->prog};
    *nf = 0;
    for (int i = 0; i < 9; i++) *nf += fsz[i];
    *nu = SU_HEAD;
    for (int i = 0; i < 4; i++) *nu += usz[i];
    *pf = (float *)malloc(*nf * sizeof(float));
    *pu = (uint32_t *)malloc(*nu * sizeof(uint32_t));
    if (!*pf || !*pu) return 0;
    size_t of = 0, ou = SU_HEAD;
    for (int i = 0; i < 9; i++) {
        int head = i == 7 ? 20 : (i == 8 ? 21 : i);
        (*pu)[head] = (uint32_t)of;
        if ((nlc == 0 && i == 3) || (kh->nlights == 0 && i == 4)) memset(*pf + of, 0, sizeof(float));
        else memcpy(*pf + of, fsrc[i], fsz[i] * sizeof(float));
        of += fsz[i];
    }
    const SptKScene *k = &kh->k;
    uint32_t *hd = *pu;
    hd[10] = k->env_off; hd[11] = k->env_w; hd[12] = k->env_h;
    hd[13] = k->sun_off; hd[14] = k->has_sun;
    memcpy(&hd[15], k->sun_dir, 3 * sizeof(float));
    memcpy(&hd[18], &k->sun_omc, sizeof(float));
    memcpy(&hd[19], &k->p_sun, sizeof(float));
    hd[22] = k->env_n;
    memcpy(&hd[23], &k->p_env, sizeof(float));
    memcpy(&hd[24], &k->p_light, sizeof(float));
    memcpy(&hd[25], &k->clamp, sizeof(float));
    memcpy(&hd[27], &k->cone_px, sizeof(float));
    memcpy(&hd[28], &k->cone_b, sizeof(float));
    hd[29] = k->caustics; hd[30] = k->ncast;
    memcpy(&hd[31], &k->cast_area, sizeof(float));
    memcpy(&hd[32], &k->far, sizeof(float));
    memcpy(&hd[33], &k->cast_polish, sizeof(float));
    memcpy(&hd[34], &k->p_fire, sizeof(float));
    memcpy(&hd[35], k->cam_med, sizeof k->cam_med);
    hd[35 + SPT_MED_N] = k->lamp_med;
    hd[36 + SPT_MED_N] = k->med_sig;
    for (int i = 0; i < 4; i++) {
        (*pu)[i == 3 ? 26 : 7 + i] = (uint32_t)ou;
        if (nlc == 0 && i == 2) (*pu)[ou] = 0;
        else if (usz[i]) memcpy(*pu + ou, usrc[i], usz[i] * sizeof(uint32_t));
        ou += usz[i];
    }
    return 1;
}

/* VolumeInfo of vk/spt_volume.glsl: the grids' arrays are offsets into one buffer of words. */
typedef struct {
    uint32_t bits, top, top_max, child, child_max, data, range, dens;
    int32_t cells, dim[3];
    float lo[3], hi[3], w2i[12], i2w[12];
} VkField;
typedef struct {
    uint32_t temp_is_soot;
    float t_scale, t_off, g0, g1, gw, bb, soot_max, ks, ks_exponent, table[3][VDB_NB];
} VkVolume;
typedef struct {
    int32_t n;
    uint32_t nflame, flame;
    float bb_norm;
    VkVolume v[LV_MAX];
    VkField f[3 * LV_MAX];
} VkVolumes;
_Static_assert(sizeof(VkField) == 168 && sizeof(VkVolume) == 1012 && sizeof(LvFlame) == 20, "layout must match spt_volume.glsl");

/* The next bytes of the data buffer, from a word on; d NULL: only count. */
static uint32_t put_words(uint32_t *d, size_t *at, const void *src, size_t bytes) {
    const size_t o = *at;
    if (!src || !bytes) return TVDB_BRICKS_NONE;
    if (d) memcpy(d + o, src, bytes);
    *at += (bytes + 3) / 4;
    return (uint32_t)o;
}
/* Fills h, and d if it is not NULL; returns the words of d. */
static size_t pack_volumes(const VdbVolumes *v, VkVolumes *h, uint32_t *d) {
    size_t at = 0;
    memset(h, 0, sizeof *h);
    h->n = v->lv.n;
    h->bb_norm = v->lv.bb_norm;
    for (int i = 0; i < v->lv.n; i++) {
        const LvVolume *q = &v->lv.v[i];
        VkVolume *p = &h->v[i];
        p->temp_is_soot = (uint32_t)q->temp_is_soot;
        p->t_scale = q->t_scale; p->t_off = q->t_off;
        p->g0 = q->g0; p->g1 = q->g1; p->gw = q->gw;
        p->bb = q->bb; p->soot_max = q->soot_max;
        p->ks = v->ks[i]; p->ks_exponent = v->ks_exponent[i];
        memcpy(p->table, v->table[i], sizeof p->table);
        const LvField *f[3] = {&q->rho, &q->soot, &q->temp};
        for (int k = 0; k < 3; k++) for (int j = 0; j < v->nfield; j++) {
            if (v->field[j].f != f[k] || !lv_present(f[k])) continue;
            const size_t tops = v->field[j].tops * 4, nodes = v->field[j].nodes * 4096 * 4, bricks = v->field[j].bricks;
            const tvdb_bricks_view *g = &f[k]->g;
            VkField *o = &h->f[3 * i + k];
            o->bits = g->bits;
            o->top = put_words(d, &at, g->top, tops);
            o->top_max = put_words(d, &at, g->top_max, tops);
            o->child = put_words(d, &at, g->child, nodes);
            o->child_max = put_words(d, &at, g->child_max, nodes);
            o->data = put_words(d, &at, g->data, bricks * TVDB_BRICKS_VALUES * (g->bits / 8));
            o->range = put_words(d, &at, g->bits < 32 ? g->range : NULL, bricks * 8);
            o->dens = put_words(d, &at, f[k]->dens, v->field[j].cells * 4);
            o->cells = f[k]->cells;
            for (int a = 0; a < 3; a++) { o->dim[a] = g->dim[a]; o->lo[a] = g->box_lo[a]; o->hi[a] = g->box_hi[a]; }
            memcpy(o->w2i, f[k]->w2i, sizeof o->w2i);
            memcpy(o->i2w, f[k]->i2w, sizeof o->i2w);
        }
    }
    h->nflame = v->lv.nflame;
    h->flame = put_words(d, &at, v->lv.flame, v->lv.nflame * sizeof(LvFlame));
    return at ? at : 1;
}

/* Copies a device-local buffer back through a host-visible staging buffer. */
static int read_device(lrt_vk_engine *e, const vk_buffer *src, void *dst, size_t bytes) {
    vk_buffer stage;
    if (!vk_buffer_create_ex(e, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, 0, &stage)) return 0;
    VkCommandBuffer cb = vk_cmd_begin(e);
    int ok = cb != VK_NULL_HANDLE;
    if (ok) {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof mb);
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        VkBufferCopy region;
        memset(&region, 0, sizeof region);
        region.size = bytes;
        vkCmdCopyBuffer(cb, src->buf, stage.buf, 1, &region);
        ok = vk_cmd_end_submit(e, cb) && vk_buffer_read(e, &stage, dst, bytes);
    }
    vk_buffer_destroy(e, &stage);
    return ok;
}

/* Records one dispatch; with `barrier`, first waits for the previous
 * dispatch's shader writes. Push constants are captured at record time. */
static void record(VkCommandBuffer cb, const vk_pipeline *p, VkDescriptorSet set,
                   const void *push, uint32_t push_size, uint32_t groups, int barrier) {
    if (barrier) {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof mb);
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size, push);
    vkCmdDispatch(cb, groups, 1, 1);
}

static int vk_render(SptRenderer *rr, const SptKHost *kh, int spp, int depth, float *xyz,
                     float *bands, int32_t *prim_mat) {
    VkRenderer *v = (VkRenderer *)rr;
    lrt_vk_engine *e = v->e;
    const uint32_t N = kh->k.w * kh->k.h;
    int ok = 1;

    /* BVH as LRTS, exactly as lrt_vk_trace_scene uploads it */
    void *blob = NULL;
    size_t blob_n = 0;
    if (lrt_tri_scene_save_to_memory(v->s->bvh, &blob, &blob_n) != LRT_RESULT_OK) {
        fprintf(stderr, "vk: scene not serializable\n");
        return 0;
    }
    const vk_lrts_header *h = (const vk_lrts_header *)blob;
    lrt_tri_stats st;
    lrt_tri_scene_stats(v->s->bvh, &st);
    uint32_t stack = trace_stack_for(st.max_depth, h->layout);
    vk_pipeline *trace = (h->prim_kind == 0u && stack) ? trace_get_pipeline(e, h->layout, stack) : NULL;
    if (!trace) {
        fprintf(stderr, "vk: no trace pipeline (%s)\n", lrt_vk_engine_last_error(e));
        free(blob);
        return 0;
    }
    const void *wv = NULL;
    uint32_t nwv = 0;
    if (h->aux_size >= 8u && h->aux_offset + h->aux_size <= blob_n) {
        const uint32_t *ah = (const uint32_t *)((const char *)blob + h->aux_offset);
        if (ah[0] == 0u && ah[1] > 0u && 8u + (uint64_t)ah[1] * 36u <= h->aux_size) {
            wv = ah + 2;
            nwv = ah[1];
        }
    }
    static const uint32_t zero = 0;

    float *sf = NULL;
    uint32_t *su = NULL;
    size_t nf = 0, nu = 0;
    ok = pack_scene(kh, &sf, &nf, &su, &nu);

    enum { B_NODES, B_BLOCKS, B_WV, B_SF, B_SU, B_PATHS, B_RAYS, B_HITS, B_SRAYS,
           B_SHADOWS, B_OCC, B_XYZ, B_BANDS, B_PM, B_ALIVE, B_REC, B_TEXELS, B_VIEWS, B_GRID, B_VINFO, B_VDATA, B_COUNT };
    vk_buffer b[B_COUNT];
    memset(b, 0, sizeof b);
    size_t nodes_bytes = (size_t)h->node_count * h->node_stride;
    size_t blocks_bytes = (size_t)h->block_count * h->block_stride;
    const int gather = kh->k.caustics && kh->k.gather > 0.0f;
    const VdbVolumes *vol = kh->k.vol;
    VkVolumes *vinfo = NULL;
    uint32_t *vdata = NULL;
    size_t vwords = 0;
    if (ok && vol) {
        vinfo = (VkVolumes *)malloc(sizeof *vinfo);
        if (vinfo) vwords = pack_volumes(vol, vinfo, NULL);
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(e->phys, &pr);
        if (vwords * 4u > pr.limits.maxStorageBufferRange) {
            fprintf(stderr, "vk: %.0f MB of grids do not fit in one buffer of this device; lower --vram-mb\n", (double)vwords * 4 / 1048576);
            ok = 0;
        } else if (vinfo) vdata = (uint32_t *)malloc(vwords * 4u);
        if (vdata) pack_volumes(vol, vinfo, vdata);
        ok = ok && vinfo && vdata;
    }
    VkDeviceSize sizes[B_COUNT] = {
        nodes_bytes ? nodes_bytes : 4u, blocks_bytes, nwv ? (VkDeviceSize)nwv * 36u : 4u,
        nf * sizeof(float), nu * sizeof(uint32_t),
        (VkDeviceSize)N * sizeof(SptPath), (VkDeviceSize)N * sizeof(SptRay),
        (VkDeviceSize)N * sizeof(SptHit), (VkDeviceSize)N * sizeof(SptRay),
        (VkDeviceSize)N * sizeof(SptShadow), (VkDeviceSize)N * sizeof(SptHit),
        (VkDeviceSize)N * 3 * sizeof(float), (VkDeviceSize)N * SPT_NBANDS * sizeof(float),
        (VkDeviceSize)N * sizeof(int32_t), 4u,
        kh->nprog ? (VkDeviceSize)N * (SPT_GR_N + SPT_MED_N) * sizeof(float) : 4u, kh->nprog ? (VkDeviceSize)kh->ntexels * 4u : 4u,
        gather ? (VkDeviceSize)N * sizeof(SptView) : 4u,
        /* the grid, then SptKScene.aim */
        kh->k.caustics ? (VkDeviceSize)(1u + kh->k.gridn + 6u * SPT_AIM_MAX * SPT_AIM_MAX) * 4u : 4u,
        vol ? sizeof *vinfo : 4u, vol ? (VkDeviceSize)vwords * 4u : 4u};
    /* Everything lives in device-local memory: the wavefront state is read and
     * written at every bounce, and through host-visible memory each of those
     * accesses would cross PCIe (22 s instead of ~1 s for the test scene). */
    const void *src[B_COUNT] = {nodes_bytes ? (const char *)blob + h->node_offset
                                            : (const char *)&zero, /* a one-leaf BVH has no nodes */
                                (const char *)blob + h->block_offset,
                                nwv ? wv : (const void *)&zero, sf, su};
    if (vol) { src[B_VINFO] = vinfo; src[B_VDATA] = vdata; }
    src[B_TEXELS] = kh->nprog ? (const void *)kh->k.texels : (const void *)&zero;
    for (int i = 0; ok && i < B_COUNT; i++) {
        if (src[i]) ok = vk_buffer_create_device_filled(e, sizes[i], src[i], (size_t)sizes[i], &b[i]);
        else ok = vk_buffer_create_ex(e, sizes[i],
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      0, 0, &b[i]);
    }
    if (ok) { /* zero accumulators, prim_mat = -1 */
        VkCommandBuffer cb = vk_cmd_begin(e);
        ok = cb != VK_NULL_HANDLE;
        if (ok) {
            vkCmdFillBuffer(cb, b[B_XYZ].buf, 0, VK_WHOLE_SIZE, 0u);
            vkCmdFillBuffer(cb, b[B_BANDS].buf, 0, VK_WHOLE_SIZE, 0u);
            vkCmdFillBuffer(cb, b[B_PM].buf, 0, VK_WHOLE_SIZE, 0xFFFFFFFFu);
            vkCmdFillBuffer(cb, b[B_REC].buf, 0, VK_WHOLE_SIZE, 0u);
            VkMemoryBarrier mb;
            memset(&mb, 0, sizeof mb);
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            ok = vk_cmd_end_submit(e, cb);
        }
    }

    free(vinfo);
    free(vdata);
    vinfo = NULL;
    vdata = NULL;

    VkDescriptorPool pools[5] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorSet set_trace = VK_NULL_HANDLE, set_occ = VK_NULL_HANDLE, set_shade = VK_NULL_HANDLE,
                    set_graph = VK_NULL_HANDLE, set_vol = VK_NULL_HANDLE;
    if (ok) {
        vk_buffer tb[5] = {b[B_NODES], b[B_BLOCKS], b[B_RAYS], b[B_HITS], b[B_WV]};
        vk_buffer ob[5] = {b[B_NODES], b[B_BLOCKS], b[B_SRAYS], b[B_OCC], b[B_WV]};
        vk_buffer sb[VOLUME_BINDINGS] = {b[B_SF], b[B_SU], b[B_PATHS], b[B_RAYS], b[B_HITS],
                                        b[B_SRAYS], b[B_SHADOWS], b[B_OCC], b[B_XYZ],
                                        b[B_BANDS], b[B_PM], b[B_ALIVE], b[B_REC], b[B_VIEWS], b[B_GRID], b[B_VINFO], b[B_VDATA]};
        vk_buffer gb[GRAPH_BINDINGS] = {b[B_SF], b[B_SU], b[B_PATHS], b[B_RAYS], b[B_HITS], b[B_TEXELS], b[B_REC],
                                        b[B_SRAYS], b[B_SHADOWS]};
        ok = vk_descriptors_bind(e, trace->dsl, tb, 5, &pools[0], &set_trace) &&
             vk_descriptors_bind(e, trace->dsl, ob, 5, &pools[1], &set_occ) &&
             vk_descriptors_bind(e, v->shade[0].dsl, sb, SHADE_BINDINGS, &pools[2], &set_shade) &&
             (!kh->nprog || (v->graph.valid && vk_descriptors_bind(e, v->graph.dsl, gb, GRAPH_BINDINGS, &pools[3], &set_graph))) &&
             (!vol || (v->volume.valid && vk_descriptors_bind(e, v->volume.dsl, sb, VOLUME_BINDINGS, &pools[4], &set_vol)));
    }

    trace_push tp;
    memset(&tp, 0, sizeof tp);
    tp.root = h->root;
    tp.node_count = h->node_count;
    tp.block_count = h->block_count;
    tp.ray_count = N;
    tp.prim_kind = h->prim_kind;
    tp.nwverts = nwv;
    ShadePush sp;
    memset(&sp, 0, sizeof sp);
    sp.w = kh->k.w;
    sp.h = kh->k.h;
    sp.seed = kh->k.seed;
    sp.nlights = kh->k.nlights;
    sp.eps = kh->k.eps;
    memcpy(sp.eye, kh->k.cam.eye, sizeof sp.eye);
    memcpy(sp.fwd, kh->k.cam.fwd, sizeof sp.fwd);
    memcpy(sp.right, kh->k.cam.right, sizeof sp.right);
    memcpy(sp.up, kh->k.cam.up, sizeof sp.up);
    sp.tan_h = kh->k.cam.tan_h;
    sp.tan_w = kh->k.cam.tan_w;
    const uint32_t G = (N + 63u) / 64u;

    /* Path regeneration: a pixel starts its next sample as soon as its path
     * ends, so the number of iterations is not known in advance. Each submit
     * records CHUNK iterations (trace -> shade -> occlusion trace -> resolve,
     * every dispatch behind a compute-to-compute barrier); the last resolve
     * of a chunk counts the pixels still tracing, read back after the submit.
     * The first submit also does raygen. Push constants are captured at record
     * time. The driver's watchdog bounds the length of a submit; the LightBSDF
     * shader takes about 30 ns per pixel and iteration on an RTX 3070, so its
     * chunks shrink with the image to stay near half a second. */
    enum { CHUNK = 64 };
    int chunk_n = CHUNK;
    if (kh->k.lb && (uint64_t)N * CHUNK > 1u << 24) chunk_n = N < 1u << 24 ? (int)((1u << 24) / N) : 1;
    if (vol) { /* a step through a volume takes far longer */
        const uint64_t most = (1u << 23) / N + 1u;
        if ((uint64_t)chunk_n > most) chunk_n = (int)most;
    }
    sp.spp = (uint32_t)spp;
    sp.max_depth = (uint32_t)depth;
    sp.write_pm = prim_mat != NULL;
    int light = 0; /* 1: spt_light.h, after the camera paths: view paths at even steps, particles at odd ones */
    uint32_t step = 0;
    SptKScene kl = kh->k;
    sp.gridn = kl.gridn;
    sp.gather = kl.caustics ? kl.gather : 0.0f;
    const vk_pipeline *shade = &v->shade[0], *lb = &v->lb[0], *glass = &v->glass[0];
    for (int chunk = 0; ok; chunk++) {
        VkCommandBuffer cb = vk_cmd_begin(e);
        ok = cb != VK_NULL_HANDLE;
        if (!ok) break;
        vkCmdFillBuffer(cb, b[B_ALIVE].buf, 0, VK_WHOLE_SIZE, 0u);
        VkMemoryBarrier fb;
        memset(&fb, 0, sizeof fb);
        fb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        fb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        fb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &fb, 0, NULL, 0, NULL);
        if (chunk == 0) {
            if (light) {
                if (step & 1u && kl.gather > 0.0f) {
                    sp.mode = 5; /* the grid of the view paths just ended */
                    record(cb, shade, set_shade, &sp, sizeof sp, G, 0);
                }
                spt_light_iteration(&kl, step / 2u);
                sp.iter = kl.iter; sp.per = kl.per; sp.extra = kl.extra; sp.hero = kl.hero; sp.perpix = kl.perpix;
                sp.aim = kl.aimdir | kl.aimsub << 16;
                if (step & 1u) {
                    sp.mode = 6; /* where the particles start */
                    record(cb, shade, set_shade, &sp, sizeof sp, 1, 1);
                }
            }
            sp.mode = light && !(step & 1u) ? 4 : 0;
            record(cb, shade, set_shade, &sp, sizeof sp, G, 1);
        }
        for (int it = 0; it < chunk_n; it++) {
            record(cb, trace, set_trace, &tp, sizeof tp, G, 1);
            if (vol) { /* before the graphs: what scatters in a volume is not shaded */
                sp.mode = 1;
                record(cb, &v->volume, set_vol, &sp, sizeof sp, G, 1);
            }
            if (kh->k.scatter) { /* spt_scatter.h, likewise */
                sp.mode = 7;
                record(cb, shade, set_shade, &sp, sizeof sp, G, 1);
            }
            if (kh->nprog) record(cb, &v->graph, set_graph, (const uint32_t[3]){N, 0u, kh->k.seed}, 12, G, 1);
            /* Each LightBSDF shader takes its own hits, but particles of both add to the same
             * pixels, and view paths to the grid. The base takes the rest and writes what they test. */
            sp.mode = 1;
            if (lb->valid) record(cb, lb, set_shade, &sp, sizeof sp, G, 1);
            if (glass->valid) record(cb, glass, set_shade, &sp, sizeof sp, G, 1);
            record(cb, shade, set_shade, &sp, sizeof sp, G, 1);
            if (kh->k.emit && !light) record(cb, &v->graph, set_graph, (const uint32_t[3]){N, 1u, kh->k.seed}, 12, G, 1);
            record(cb, trace, set_occ, &tp, sizeof tp, G, 1);
            if (vol) {
                sp.mode = 2;
                record(cb, &v->volume, set_vol, &sp, sizeof sp, G, 1);
            }
            sp.mode = it == chunk_n - 1 ? 3 : 2;
            record(cb, shade, set_shade, &sp, sizeof sp, G, 1);
        }
        uint32_t alive = 0;
        ok = vk_cmd_end_submit(e, cb) && read_device(e, &b[B_ALIVE], &alive, sizeof alive);
        if (alive || !ok) continue;
        if (light && (step & 1u) && kl.gather > 0.0f) { /* what the view points got, to their pixels */
            cb = vk_cmd_begin(e);
            ok = cb != VK_NULL_HANDLE;
            if (!ok) break;
            sp.mode = 8;
            record(cb, shade, set_shade, &sp, sizeof sp, G, 1);
            ok = vk_cmd_end_submit(e, cb);
            if (!ok) break;
        }
        if (!kh->k.caustics || !v->shade[1].valid) break;
        if (!light) {
            light = 1;
            shade++, lb++, glass++;
            step = kl.gather > 0.0f ? 0u : 1u;
            if (!step && chunk_n > 8) chunk_n = 8; /* many short runs */
        } else if ((step += kl.gather > 0.0f ? 1u : 2u) >= 2u * kl.iters) break; /* no view paths */
        chunk = -1; /* start the particles */
    }
    if (!ok) fprintf(stderr, "vk: %s\n", lrt_vk_engine_last_error(e));
    ok = ok && read_device(e, &b[B_XYZ], xyz, (size_t)N * 3 * sizeof(float)) &&
         read_device(e, &b[B_BANDS], bands, (size_t)N * SPT_NBANDS * sizeof(float)) &&
         (!prim_mat || read_device(e, &b[B_PM], prim_mat, N * sizeof(int32_t)));
    if (ok && kh->nprog && kh->k.glass) { /* what the media records say was left out */
        const size_t bytes = (size_t)N * (SPT_GR_N + SPT_MED_N) * sizeof(float);
        float *rec = (float *)malloc(bytes);
        if (rec && read_device(e, &b[B_REC], rec, bytes)) spt_med_notes(rec + (size_t)N * SPT_GR_N, N, rr->notes);
        free(rec);
    }

    for (int i = 0; i < 5; i++)
        if (pools[i]) vkDestroyDescriptorPool(e->device, pools[i], NULL);
    for (int i = 0; i < B_COUNT; i++) vk_buffer_destroy(e, &b[i]);
    free(sf);
    free(su);
    free(blob);
    return ok;
}

static int vk_graph(SptRenderer *rr, const SptKHost *kh, uint32_t n, const SptPath *P, const SptRay *rays,
                    const SptHit *hits, float *rec) {
    VkRenderer *v = (VkRenderer *)rr;
    lrt_vk_engine *e = v->e;
    float *sf = NULL;
    uint32_t *su = NULL;
    size_t nf = 0, nu = 0;
    vk_buffer b[GRAPH_BINDINGS];
    memset(b, 0, sizeof b);
    int ok = v->graph.valid && pack_scene(kh, &sf, &nf, &su, &nu);
    const void *src[GRAPH_BINDINGS] = {sf, su, P, rays, hits, kh->k.texels, rec, rays, rays}; /* the last two: mode 1 only */
    const size_t bytes[GRAPH_BINDINGS] = {nf * 4, nu * 4, n * sizeof(SptPath), n * sizeof(SptRay), n * sizeof(SptHit),
                                          kh->ntexels * 4, (size_t)n * SPT_GR_N * sizeof(float),
                                          sizeof(SptRay), sizeof(SptRay)};
    for (int i = 0; ok && i < GRAPH_BINDINGS; i++)
        ok = i == 6 ? vk_buffer_create_ex(e, bytes[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, 0, &b[i])
                    : vk_buffer_create_device_filled(e, bytes[i], src[i], bytes[i], &b[i]);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    ok = ok && vk_descriptors_bind(e, v->graph.dsl, b, GRAPH_BINDINGS, &pool, &set);
    if (ok) {
        VkCommandBuffer cb = vk_cmd_begin(e);
        ok = cb != VK_NULL_HANDLE;
        if (ok) {
            record(cb, &v->graph, set, (const uint32_t[3]){n, 0u, kh->k.seed}, 12, (n + 63u) / 64u, 0);
            ok = vk_cmd_end_submit(e, cb);
        }
    }
    ok = ok && read_device(e, &b[6], rec, bytes[6]);
    if (pool) vkDestroyDescriptorPool(e->device, pool, NULL);
    for (int i = 0; i < GRAPH_BINDINGS; i++) vk_buffer_destroy(e, &b[i]);
    free(sf);
    free(su);
    return ok;
}

static void vk_rdestroy(SptRenderer *rr) {
    VkRenderer *v = (VkRenderer *)rr;
    for (int i = 0; i < 2; i++) {
        if (v->shade[i].valid) vk_pipeline_destroy(v->e, &v->shade[i]);
        if (v->lb[i].valid) vk_pipeline_destroy(v->e, &v->lb[i]);
        if (v->glass[i].valid) vk_pipeline_destroy(v->e, &v->glass[i]);
    }
    if (v->graph.valid) vk_pipeline_destroy(v->e, &v->graph);
    if (v->volume.valid) vk_pipeline_destroy(v->e, &v->volume);
    lrt_vk_engine_destroy(v->e);
    free(v);
}

SptRenderer *spt_renderer_vk(const SptScene *s) {
    for (size_t i = 0; i < s->nmats; ++i) {
        const SptMaterial *m = &s->mats[i];
        const float *t = m->code ? m->rec0 : m->lb;
        if (m->has_lb && t[SPT_LB_FILM] > 0 && t[SPT_LB_FILM + 2] > 0 &&
            (!(m->g_flags & SPT_GF_GLASS) || m->rec0[SPT_GR_TRANS] < 1))
            fprintf(stderr, "warning: material %s: Vulkan ignores the opaque thin film; use cpu or cuda\n", m->name);
    }
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) return NULL;
    VkRenderer *v = (VkRenderer *)calloc(1, sizeof *v);
    /* LightBSDF surfaces have shaders of their own, one for the opaque ones (lb & 1) and one
     * for glass and the lobes of SPT_GR_LOBE (lb & 2). GRAPH and LB are constants, so that a
     * scene without programs or LightBSDF runs a shader without that code. */
    int lb = 0;
    uint32_t spec_data[3] = {0, 0, 0}; /* GRAPH, LB, CAUSTIC */
    for (size_t i = 0; v && i < s->nmats; i++) {
        const int special = s->mats[i].code && (s->mats[i].g_flags & (SPT_GF_GLASS | SPT_GF_LOBE));
        if (s->mats[i].has_lb) lb |= special ? 2 : 1;
        if (s->mats[i].code && spec_data[0] < 2) spec_data[0] = special ? 2 : 1;
    }
    spec_data[1] = lb != 0 || s->volumes; /* a volume needs three wavelengths a path too */
    spec_data[2] = s->caustics > 0 && lb;
    const VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    const VkSpecializationInfo spec = {3, entries, sizeof spec_data, spec_data};
    int ok = v != NULL;
    if (ok) {
        v->e = e;
        for (int k = 0; k <= (int)spec_data[2]; k++) {
            const struct { vk_pipeline *p; const uint32_t *code; size_t bytes; int use; uint32_t nb, push; } pipe[4] = {
                {&v->shade[k], k ? spt_light_spv : spt_shade_spv, k ? sizeof spt_light_spv : sizeof spt_shade_spv, 1, SHADE_BINDINGS, (uint32_t)sizeof(ShadePush)},
                {&v->lb[k], k ? spt_light_lb_spv : spt_shade_lb_spv, k ? sizeof spt_light_lb_spv : sizeof spt_shade_lb_spv, lb & 1, SHADE_BINDINGS, (uint32_t)sizeof(ShadePush)},
                {&v->glass[k], k ? spt_light_glass_spv : spt_shade_glass_spv, k ? sizeof spt_light_glass_spv : sizeof spt_shade_glass_spv, lb & 2, SHADE_BINDINGS, (uint32_t)sizeof(ShadePush)},
                {&v->graph, spt_graph_spv, sizeof spt_graph_spv, spec_data[0] != 0 && k == 0, GRAPH_BINDINGS, 12u}};
            for (int i = 0; ok && i < 4; i++)
                if (pipe[i].use)
                    ok = pipe[i].p->valid = vk_pipeline_build(e, pipe[i].code, pipe[i].bytes, pipe[i].nb, NULL,
                                                              pipe[i].push, i < 3 ? &spec : NULL, pipe[i].p);
        }
        if (ok && s->volumes)
            ok = v->volume.valid = vk_pipeline_build(e, spt_volume_spv, sizeof spt_volume_spv, VOLUME_BINDINGS, NULL,
                                                     (uint32_t)sizeof(ShadePush), &spec, &v->volume);
        if (!ok) fprintf(stderr, "vk: pipeline: %s\n", lrt_vk_engine_last_error(e));
    }
    if (!ok) {
        if (v) vk_rdestroy(&v->base);
        else lrt_vk_engine_destroy(e);
        return NULL;
    }
    v->base.render = vk_render;
    v->base.destroy = vk_rdestroy;
    v->base.graph = vk_graph;
    snprintf(v->name, sizeof v->name, "%s, Vulkan shading", lrt_vk_engine_device_name(e));
    v->base.name = v->name;
    v->s = s;
    return &v->base;
}

/* The number of events of the media model (spt_media_check.h) on which spt_media.glsl differs, -1
 * on error. mode 0: n sequences of 5 words over nev events of 9; 1: n stretches of 16 words. */
int spt_vk_check_media(const int32_t *seq, int n, const int32_t *ev, int nev, int mode) {
    lrt_vk_engine_options opt;
    memset(&opt, 0, sizeof opt);
    opt.device_index = -1;
    opt.prefer_discrete = 1;
    lrt_result err = LRT_RESULT_OK;
    lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
    if (!e) return -1;
    vk_pipeline pipe;
    vk_buffer b[4];
    memset(&pipe, 0, sizeof pipe);
    memset(b, 0, sizeof b);
    int32_t bad = 0;
    const size_t bytes[4] = {(size_t)n * (mode ? 16 : 5) * 4, (size_t)nev * 9 * 4, (size_t)n * SPT_MED_N * 4, 4};
    const void *src[2] = {seq, ev};
    float *zero = (float *)calloc((size_t)n * SPT_MED_N, sizeof(float));
    int ok = zero && (pipe.valid = vk_pipeline_build(e, spt_media_check_spv, sizeof spt_media_check_spv, 4, NULL, 8u, NULL, &pipe));
    for (int i = 0; ok && i < 3; i++) ok = vk_buffer_create_device_filled(e, bytes[i], i < 2 ? src[i] : zero, bytes[i], &b[i]);
    ok = ok && vk_buffer_create_ex(e, 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, 0, &b[3]);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    ok = ok && vk_descriptors_bind(e, pipe.dsl, b, 4, &pool, &set);
    if (ok) {
        VkCommandBuffer cb = vk_cmd_begin(e);
        ok = cb != VK_NULL_HANDLE;
        if (ok) {
            const VkMemoryBarrier filled = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
            vkCmdFillBuffer(cb, b[3].buf, 0, 4, 0u);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &filled, 0, NULL, 0, NULL);
            record(cb, &pipe, set, (const uint32_t[2]){(uint32_t)n, (uint32_t)mode}, 8, ((uint32_t)n + 63u) / 64u, 0);
            ok = vk_cmd_end_submit(e, cb);
        }
    }
    ok = ok && read_device(e, &b[3], &bad, 4);
    if (!ok) fprintf(stderr, "vk: media check: %s\n", lrt_vk_engine_last_error(e));
    if (pool) vkDestroyDescriptorPool(e->device, pool, NULL);
    for (int i = 0; i < 4; i++) vk_buffer_destroy(e, &b[i]);
    if (pipe.valid) vk_pipeline_destroy(e, &pipe);
    lrt_vk_engine_destroy(e);
    free(zero);
    return ok ? bad : -1;
}

#endif /* SPT_HAVE_VK */
