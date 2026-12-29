/* spt_media_check.h - replays the Lean model of the nested-glass media stack
 * (materialx-conformance, MtlxSpec/Extension/NestedMedia.lean) through the
 * kernel's spt_med_surface, spt_med_pass and spt_med_top. The sequences in
 * generated/nested_media.inc are written by its mtlxspec-ext-gen. Included
 * after spt_kernel.h by the CPU and the CUDA check; vk/spt_media_check.comp does the same for the
 * GLSL copy. SptAbsorbEv is 16 bytes, handed to it as words in this order.
 *
 * spt_absorb_replay does the same for MediaAbsorb.lean: what spt_med_leaving, spt_med_flight and
 * spt_med_learn absorb of one stretch and keep (generated/media_absorb.inc). */
#ifndef SPT_MEDIA_CHECK_H
#define SPT_MEDIA_CHECK_H

/* Inputs and rounded double references for the half-turn certificate.
 * 16 floats per record to share the Vulkan replay transport. */
typedef struct { float f[16]; } SptPhase;
SPT_FN int spt_phase_bad(const SptPhase *p) {
    const float *f = p->f;
    float turn = f[0] * f[1] * f[2] / f[3], s, c;
    lb_sincos_turn(turn - floorf(turn), &s, &c);
    return !(fabsf(turn - f[4]) <= 0.00025f && fabsf(s-f[5]) <= 0.002f && fabsf(c-f[6]) <= 0.002f);
}


typedef struct SptMedEv {
    signed char mat, inside, sent, left, outer, through, crossed;
    short stack;
    signed char top;
} SptMedEv;
typedef struct SptMedSeq { int first, count, prio[3]; } SptMedSeq;

/* The number of events of sequence q on which the kernel and the model differ. */
SPT_FN int spt_med_replay(const SptMedSeq *q, const SptMedEv *ev) {
    SptMatK mats[3];
    SptKScene s;
    memset(&s, 0, sizeof s);
    for (int m = 0; m < 3; m++) {
        memset(&mats[m], 0, sizeof mats[m]);
        mats[m].g_flags = (uint32_t)q->prio[m] << 16;
    }
    s.mats = mats;
    float md[SPT_MED_N] = {0.0f};
    const float sigma[3] = {0.0f, 0.0f, 0.0f};
    int bad = 0;
    for (int i = q->first; i < q->first + q->count; i++) {
        const SptMedEv *e = ev + i;
        const uint32_t mat = (uint32_t)e->mat;
        const float ior = mat == 1u ? 1.25f : 1.5f; /* the model's indices */
        const SptMedSurf f = spt_med_surface(&s, md, mat, e->inside, ior);
        if (f.through || e->sent) spt_med_pass(md, e->inside, f.left, mat, ior, sigma);
        int stack = 0;
        for (int k = (int)md[0] - 1; k >= 0; k--) stack = 4 * stack + (int)md[1 + SPT_MED_W * k] + 1;
        const float top = spt_med_ior(md, spt_med_top(&s, md, -1));
        bad += f.left != e->left || f.outer * 8.0f != (float)e->outer || f.through != e->through ||
               f.crossed != e->crossed ||
               stack != e->stack || top * 8.0f != (float)e->top;
    }
    return bad;
}

/* An entry is 32 * mat + 16 * known + sigma, as in the .inc. */
typedef struct SptAbsorbEv {
    unsigned char prio[3], n, e[4], hit, inside, colour, total, after[4];
} SptAbsorbEv;

/* 1 if the kernel and the model differ on this stretch. */
SPT_FN int spt_absorb_replay(const SptAbsorbEv *v) {
    SptMatK mats[3];
    float verts[27];
    uint32_t mat_of[3] = {0u, 1u, 2u};
    SptKScene s;
    memset(&s, 0, sizeof s);
    memset(verts, 0, sizeof verts);
    for (int m = 0; m < 3; m++) {
        memset(&mats[m], 0, sizeof mats[m]);
        mats[m].g_flags = (uint32_t)v->prio[m] << 16;
        verts[9 * m + 3] = verts[9 * m + 7] = 1.0f; /* triangle m, of material m, normal +z */
    }
    s.mats = mats; s.mat = mat_of; s.verts = verts;
    float uvs[18];
    memset(uvs, 0, sizeof uvs);
    s.uvs = uvs;
    float md[SPT_MED_N] = {0.0f};
    md[0] = (float)v->n;
    for (int k = 0; k < v->n; k++) {
        float *e = md + 1 + SPT_MED_W * k;
        const float held = (float)(v->e[k] & 15);
        e[0] = (float)(v->e[k] >> 5);
        e[1] = 1.5f;
        e[2] = e[3] = e[4] = (v->e[k] & 16) ? held : -1.0f - held;
    }
    const float dir[3] = {0.0f, 0.0f, v->inside ? 1.0f : -1.0f}, t = 0.125f;
    const float sig[3] = {(float)v->colour, (float)v->colour, (float)v->colour};
    float sigma[3], T[3] = {1.0f, 1.0f, 1.0f};
    spt_med_sigma(&s, md, sigma);
    const int leaving = spt_med_leaving(&s, md, v->hit, dir);
    spt_med_flight(T, sigma, leaving, t);
    const SptMedSurf f = spt_med_surface(&s, md, v->hit, v->inside, 1.5f);
    spt_med_learn(md, f.left, leaving, sig, sigma, T, t);
    const float want = expf(-(float)v->total * t);
    int bad = !(fabsf(T[0] - want) <= 1e-5f * want) || T[1] != T[0] || T[2] != T[0];
    for (int k = 0; k < v->n; k++) {
        const float x = md[3 + SPT_MED_W * k];
        const int code = 32 * (int)md[1 + SPT_MED_W * k] + (x < 0.0f ? (int)(-1.0f - x) : 16 + (int)x);
        bad |= code != v->after[k];
    }
    return bad;
}
#endif
