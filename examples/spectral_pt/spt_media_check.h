/* spt_media_check.h - replays the Lean model of the nested-glass media stack
 * (materialx-conformance, MtlxSpec/Extension/NestedMedia.lean) through the
 * kernel's spt_med_surface, spt_med_pass and spt_med_top. The sequences in
 * generated/nested_media.inc are written by its mtlxspec-ext-gen. Included
 * after spt_kernel.h by the CPU and the CUDA check. */
#ifndef SPT_MEDIA_CHECK_H
#define SPT_MEDIA_CHECK_H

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
#endif
