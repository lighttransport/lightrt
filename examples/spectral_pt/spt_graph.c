/* spt_graph.c - MaterialX graphs to spt_graph.h programs.
 *
 * Nodes are lowered to values, one interpreter instruction each, in the order
 * of operations of ../mtlxrender/mtlx_eval.c (the reference these programs are
 * tested against). Equal values are shared and constant ones folded by running
 * the interpreter. The values that the results need then get registers in one
 * linear pass. A node, input or option that is not handled is an error. */
#define SPT_HOST_TABLES
#include "spt_graph_build.h"

#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "../mtlxrender/color.h"
#include "../mtlxrender/spectral_texture.h"
#include "../mtlxrender/spectrum_parse.h"

#define OP_CONST 200u /* a value without an instruction */

typedef struct {
    uint32_t op;
    int nsrc;
    uint32_t ext, imm, w2;
    int src[4];        /* value ids */
    int splat[4];
    float c[4];        /* OP_CONST */
    int reg, last;
} Val;

typedef struct { int id, n; MtlxType type; } V; /* n lanes of value id mean something */

typedef struct { char *key; uint32_t off, wh; int mips; } Img;

static int use_mips;
void spt_graph_mipmaps(int on) { use_mips = on; }

struct SptGraph {
    int no_fold; /* keep operations on constants, so that --check-nodes runs them on the backend */
    SptScene *s;
    TextureCache *tc;
    const MtlxDoc *doc;
    Img *img;
    int nimg;
    Val *v;
    int nv, cap;
    V *memo;           /* per document node */
    char *state;       /* 0 new, 1 being compiled, 2 done */
    float *K;          /* constant pool, vec4 */
    int nk, capk, uplift;
    float *tab;        /* 81-bin spectra */
    int ntab;
    uint32_t *code;
    int ncode;
    uint32_t flags;
    const MtlxNode *at;
    char err[400];
    struct Cap *part;  /* a surface of a mix: puts go here instead of the program */
    V emit, rnd;       /* its emission; the number that draws a stack, if has_rnd */
    int has_rnd;
};
typedef struct Cap { V v; int n, rgb; } Cap;

static void fail(SptGraph *g, const char *fmt, ...) {
    if (g->err[0]) return;
    int k = g->at ? snprintf(g->err, sizeof g->err, "node '%s' (%s): ", g->at->name ? g->at->name : "", g->at->category)
                  : 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g->err + k, sizeof g->err - (size_t)k, fmt, ap);
    va_end(ap);
}

SptGraph *spt_graph_new(SptScene *s, TextureCache *tc) {
    SptGraph *g = (SptGraph *)calloc(1, sizeof *g);
    g->s = s;
    g->tc = tc;
    if (!s->texels) { /* the sRGB decoding table */
        s->ntexels = 256;
        s->texels = (uint32_t *)malloc(256 * sizeof(uint32_t));
        for (int i = 0; i < 256; i++) {
            float f = srgb_to_linear_f((float)i / 255.0f);
            memcpy(&s->texels[i], &f, 4);
        }
    }
    return g;
}

void spt_graph_begin(SptGraph *g, const MtlxDoc *doc) {
    free(g->memo); free(g->state); free(g->tab); free(g->code);
    size_t n = doc && doc->nnode > 0 ? (size_t)doc->nnode : 1;
    g->doc = doc;
    g->memo = (V *)calloc(n, sizeof(V));
    g->state = (char *)calloc(n, 1);
    g->tab = NULL; g->code = NULL;
    g->ntab = g->ncode = g->nv = g->nk = 0;
    g->uplift = -1;
    g->flags = 0u;
    g->at = NULL;
    g->err[0] = '\0';
}

void spt_graph_no_folding(SptGraph *g) { g->no_fold = 1; }
void spt_graph_free(SptGraph *g) {
    if (!g) return;
    for (int i = 0; i < g->nimg; i++) free(g->img[i].key);
    free(g->img); free(g->v); free(g->memo); free(g->state); free(g->K); free(g->tab); free(g->code);
    free(g);
}

/* ---- values -------------------------------------------------------------------- */
static int ncomp(MtlxType t) {
    switch (t) {
    case MV_VEC2: return 2;
    case MV_COLOR3: case MV_VEC3: return 3;
    case MV_COLOR4: case MV_VEC4: return 4;
    case MV_MATRIX33: return 9;
    case MV_MATRIX44: return 16;
    default: return 1;
    }
}

static int is_const(const SptGraph *g, int id) { return g->v[id].op == OP_CONST; }
static const float *cval(const SptGraph *g, V a) { return g->v[a.id].c; }

static int emit(SptGraph *g, const Val *t) {
    const int out = t->op >= SPT_G_OUT && t->op != OP_CONST;
    for (int i = 0; !out && i < g->nv; i++) { /* share equal values */
        const Val *q = &g->v[i];
        if (q->op != t->op || q->ext != t->ext || q->imm != t->imm || q->w2 != t->w2 || q->nsrc != t->nsrc) continue;
        if (memcmp(q->src, t->src, sizeof t->src) || memcmp(q->splat, t->splat, sizeof t->splat)) continue;
        if (t->op == OP_CONST && memcmp(q->c, t->c, sizeof t->c)) continue;
        return i;
    }
    if (g->nv == g->cap) {
        g->cap = g->cap ? 2 * g->cap : 256;
        g->v = (Val *)realloc(g->v, (size_t)g->cap * sizeof(Val));
    }
    g->v[g->nv] = *t;
    return g->nv++;
}
static int const4(SptGraph *g, const float c[4]) {
    Val t;
    memset(&t, 0, sizeof t);
    t.op = OP_CONST;
    memcpy(t.c, c, sizeof t.c);
    return emit(g, &t);
}
static V mk(int id, int n, MtlxType t) { V r = {id, n, t}; return r; }
static V flt(SptGraph *g, float x) { float c[4] = {x, 0, 0, 0}; return mk(const4(g, c), 1, MV_FLOAT); }
static V cvec(SptGraph *g, MtlxType t, float x, float y, float z, float w) {
    float c[4] = {x, y, z, w};
    return mk(const4(g, c), ncomp(t), t);
}
static V zero(SptGraph *g, MtlxType t) { V r = cvec(g, t, 0, 0, 0, 0); return r; }

typedef struct { int id, splat; } S;
#define NOSRC ((S){-1, 0})

static int op4(SptGraph *g, uint32_t op, uint32_t ext, uint32_t imm, uint32_t w2, S a, S b, S c, S d) {
    const S s[4] = {a, b, c, d};
    Val t;
    memset(&t, 0, sizeof t);
    t.op = op; t.ext = ext; t.imm = imm; t.w2 = w2;
    int fold = op < SPT_G_GEOM && !g->no_fold;
    for (int i = 0; i < 4; i++) {
        t.src[i] = s[i].id;
        t.splat[i] = s[i].splat;
        if (s[i].id >= 0) { t.nsrc = i + 1; fold &= is_const(g, s[i].id); }
    }
    if (!fold) return emit(g, &t);
    static const SptGHit nowhere;
    static const float none[SPT_NB + 4];
    static const uint32_t nothing[1];
    float K[4][4] = {{0}}, r[SPT_GR_N];
    uint32_t w[8] = {op | ext << 16, 0, 0, imm, SPT_G_OUT | 4u << 16, 0, 0, 0}, q[4];
    for (int i = 0; i < 4; i++) {
        q[i] = SPT_GS_CONST | (uint32_t)i | (t.splat[i] ? SPT_GS_X : 0u);
        if (s[i].id >= 0) memcpy(K[i], g->v[s[i].id].c, sizeof K[i]);
    }
    w[1] = q[0] | q[1] << 16;
    w[2] = q[2] | q[3] << 16;
    spt_g_run(w, 2u, &K[0][0], nothing, none, none, &nowhere, r);
    return const4(g, r);
}

/* Operands: a scalar in every lane, a vector with at least n lanes defined
 * (zeros after its own, as in an MtlxValue), or lane i alone. */
static S sw(SptGraph *g, V a, uint32_t lanes) {
    S r = {op4(g, SPT_G_SWIZ, 0, lanes, 0, (S){a.id, 0}, NOSRC, NOSRC, NOSRC), 0};
    return r;
}
static S full(SptGraph *g, V a, int n) {
    if (a.n >= n || is_const(g, a.id)) return (S){a.id, 0};
    uint32_t l = 0;
    for (int i = 0; i < 4; i++) l |= (uint32_t)(i < a.n ? i : 4) << (4 * i);
    return sw(g, a, l);
}
static S bc(SptGraph *g, V a, int n) { return a.n == 1 ? (S){a.id, 1} : full(g, a, n); }
static V lane(SptGraph *g, V a, int i) {
    if (is_const(g, a.id)) return flt(g, i < 4 ? cval(g, a)[i] : 0.0f);
    if (i >= a.n) return flt(g, 0.0f);
    if (i == 0) return mk(a.id, 1, MV_FLOAT);
    S r = sw(g, a, (uint32_t)i | 0x4440u);
    return mk(r.id, 1, MV_FLOAT);
}
static V like(int id, V a) { return mk(id, a.n, a.type); }
static V un(SptGraph *g, uint32_t op, V a) { return like(op4(g, op, 0, 0, 0, (S){a.id, 0}, NOSRC, NOSRC, NOSRC), a); }
static V bin(SptGraph *g, uint32_t op, V a, V b) { return like(op4(g, op, 0, 0, 0, (S){a.id, 0}, bc(g, b, a.n), NOSRC, NOSRC), a); }
static V tri(SptGraph *g, uint32_t op, V a, V b, V c) {
    return like(op4(g, op, 0, 0, 0, (S){a.id, 0}, bc(g, b, a.n), bc(g, c, a.n), NOSRC), a);
}
/* cond(a, b) ? x : y per lane of x's width */
static V sel(SptGraph *g, uint32_t op, V a, V b, V x, V y) {
    int n = x.n > y.n ? x.n : y.n;
    if (a.n == 1 && b.n == 1 && is_const(g, a.id) && is_const(g, b.id)) {
        float p = cval(g, a)[0], q = cval(g, b)[0];
        return (op == SPT_G_SELGT ? p > q : op == SPT_G_SELGE ? p >= q : p == q) ? x : y;
    }
    V r = x.n >= y.n ? x : y;
    r.id = op4(g, op, 0, 0, 0, bc(g, a, n), bc(g, b, n), full(g, x, n), full(g, y, n));
    return r;
}
static V add(SptGraph *g, V a, V b) { return bin(g, SPT_G_ADD, a, b); }
static V sub(SptGraph *g, V a, V b) { return bin(g, SPT_G_SUB, a, b); }
static V mul(SptGraph *g, V a, V b) { return bin(g, SPT_G_MUL, a, b); }
static V quo(SptGraph *g, V a, V b) { return bin(g, SPT_G_DIV, a, b); }
/* scalar a against a vector: a's lanes repeated to b's width */
static V wide(SptGraph *g, V a, V b) {
    if (a.n > 1) return a;
    float *c = g->v[a.id].c;
    if (is_const(g, a.id)) return cvec(g, b.type, c[0], c[0], c[0], c[0]);
    if (b.n == 1) return like(a.id, b);
    S r = sw(g, a, 0u);
    return like(r.id, b);
}
static V divz(SptGraph *g, V a, V b) { /* b != 0 ? a / b : 0 */
    b = b.n == 1 ? wide(g, b, a) : like(full(g, b, a.n).id, a);
    return sel(g, SPT_G_SELEQ, b, flt(g, 0), zero(g, a.type), quo(g, a, b));
}
static V nonzero(SptGraph *g, V a) { /* a != 0 ? a : 1 */
    return sel(g, SPT_G_SELEQ, a, flt(g, 0), wide(g, flt(g, 1), a), a);
}
static V dotn(SptGraph *g, V a, V b, int n) {
    return mk(op4(g, SPT_G_DOT, (uint32_t)n, 0, 0, full(g, a, n), full(g, b, n), NOSRC, NOSRC), 1, MV_FLOAT);
}
static V pack(SptGraph *g, MtlxType t, V a, V b, V c, V d) {
    if (is_const(g, a.id) && is_const(g, b.id) && is_const(g, c.id) && is_const(g, d.id))
        return cvec(g, t, cval(g, a)[0], cval(g, b)[0], cval(g, c)[0], cval(g, d)[0]);
    return mk(op4(g, SPT_G_PACK, 0, 0, 0, (S){a.id, 0}, (S){b.id, 0}, (S){c.id, 0}, (S){d.id, 0}), ncomp(t), t);
}
static V to_float(SptGraph *g, V a) { /* mv_as_float */
    if (a.type == MV_FLOAT || a.type == MV_INT || a.type == MV_BOOL) return a;
    return mul(g, add(g, add(g, lane(g, a, 0), lane(g, a, 1)), lane(g, a, 2)), flt(g, 1.0f / 3.0f));
}
static V to_v3(SptGraph *g, V a, MtlxType t) { /* mv_as_v3 */
    if (a.n == 1) return wide(g, a, zero(g, t));
    return mk(full(g, a, 3).id, 3, t);
}
static V normalize(SptGraph *g, V a) {
    V l2 = dotn(g, a, a, a.n);
    V inv = sel(g, SPT_G_SELGT, l2, flt(g, 0), quo(g, flt(g, 1), un(g, SPT_G_SQRT, l2)), flt(g, 0));
    return mul(g, a, inv);
}
static V clamp(SptGraph *g, V a, float lo, float hi) { return tri(g, SPT_G_CLAMP, a, flt(g, lo), flt(g, hi)); }
static V geom(SptGraph *g, uint32_t what, MtlxType t) {
    return mk(op4(g, SPT_G_GEOM, what, 0, 0, NOSRC, NOSRC, NOSRC, NOSRC), ncomp(t), t);
}

/* ---- inputs --------------------------------------------------------------------- */
static V node(SptGraph *g, int id);

static const MtlxInput *find(const MtlxNode *n, const char *name) {
    for (int i = 0; i < n->ninput; i++)
        if (!strcmp(n->inputs[i].name, name)) return &n->inputs[i];
    return NULL;
}
static int channel(char c) {
    const char *s = "rgbaxyzw", *p = c ? strchr(s, c) : NULL;
    return p ? (int)(p - s) % 4 : -1;
}
static V channels(SptGraph *g, V v, const char *ch, MtlxType type) {
    if (!ch || !ch[0]) return v;
    int n = 0;
    V l[4] = {flt(g, 0), flt(g, 0), flt(g, 0), flt(g, 1)};
    for (; n < 4 && ch[n]; n++) {
        int k = channel(ch[n]);
        l[n] = k >= 0 ? lane(g, v, k) : flt(g, 0);
    }
    if (n <= 1) return l[0];
    return pack(g, n == 2 ? MV_VEC2 : n == 3 ? (type == MV_VEC3 ? MV_VEC3 : MV_COLOR3)
                   : type == MV_VEC4 ? MV_VEC4 : MV_COLOR4, l[0], l[1], l[2], l[3]);
}
static V artistic_ior(SptGraph *g, const MtlxNode *n, int extinction);
static V hair_roughness(SptGraph *g, const MtlxNode *n, const char *out);
static V poly(SptGraph *g, V x, int n, const float *c);
static V rgb_in(SptGraph *g, const MtlxNode *n, const char *name, float r, float gr, float b);
static V input(SptGraph *g, const MtlxInput *in) {
    V r;
    if (!in) return zero(g, MV_NONE);
    if (in->src_node >= 0) {
        const char *cat = g->doc->nodes[in->src_node].category, *out = in->src_output;
        if (out && !strcmp(cat, "artistic_ior"))
            return channels(g, artistic_ior(g, &g->doc->nodes[in->src_node], !strcmp(out, "extinction")), in->channels, in->type);
        if (out && !strcmp(cat, "chiang_hair_roughness"))
            return channels(g, hair_roughness(g, &g->doc->nodes[in->src_node], out), in->channels, in->type);
        if (out && !strncmp(cat, "flake", 5)) {
            fail(g, "input '%s': output '%s' of a %s node is not supported", in->name, out, cat);
            return zero(g, in->type);
        }
        r = node(g, in->src_node);
        if (out && !strncmp(out, "out", 3) && out[3] && !out[4] && channel(out[3]) >= 0)
            r = lane(g, r, channel(out[3]));
    } else if (in->has_connection) {
        fail(g, "input '%s': unresolved connection", in->name);
        r = zero(g, in->type);
    } else if (in->has_value) {
        const float *c = in->value.v;
        if (ncomp(in->value.type) > 4) fail(g, "input '%s': matrices are not supported", in->name);
        r = cvec(g, in->value.type, c[0], c[1], c[2], c[3]);
        if (r.n > 4) r.n = 4;
    } else r = zero(g, in->type);
    return channels(g, r, in->channels, in->type);
}
static V in_or(SptGraph *g, const MtlxNode *n, const char *name, V d) {
    const MtlxInput *in = find(n, name);
    return in ? input(g, in) : d;
}
static V in_f(SptGraph *g, const MtlxNode *n, const char *name, float d) { return in_or(g, n, name, flt(g, d)); }
/* An input that selects code and must be known at load. */
static float in_static(SptGraph *g, const MtlxNode *n, const char *name, float d) {
    V v = in_f(g, n, name, d);
    if (!is_const(g, v.id)) { fail(g, "input '%s' must be constant", name); return d; }
    return cval(g, v)[0];
}
static const char *in_string(const MtlxNode *n, const char *name, const char *d) {
    const MtlxInput *in = find(n, name);
    return in && in->has_value && in->value.s ? in->value.s : d;
}
static V uv(SptGraph *g) { return geom(g, SPT_GG_UV, MV_VEC2); }
static V tc(SptGraph *g, const MtlxNode *n) { return in_or(g, n, "texcoord", uv(g)); }
static V pos(SptGraph *g, const MtlxNode *n) { /* as mv_as_v3 */
    return to_v3(g, in_or(g, n, "position", geom(g, SPT_GG_P, MV_VEC3)), MV_VEC3);
}

/* ---- images ---------------------------------------------------------------------- */
static uint32_t texels(SptGraph *g, size_t words) {
    SptScene *s = g->s;
    if (s->ntexels + words > 0xffffffffu) { fail(g, "more than 16 GB of textures"); return 0u; }
    uint32_t *p = (uint32_t *)realloc(s->texels, (s->ntexels + words) * sizeof(uint32_t));
    if (!p) { fail(g, "out of memory for textures"); return 0u; }
    s->texels = p;
    uint32_t off = (uint32_t)s->ntexels;
    s->ntexels += words;
    return off;
}
/* Half the size of the float image p (w x h, n channels) in place: every texel is the
 * mean over the area it covers. */
static void halve(float *p, int *w, int *h, int n) {
    const int w0 = *w, h0 = *h, w1 = w0 > 1 ? w0 / 2 : 1, h1 = h0 > 1 ? h0 / 2 : 1;
    float *t = (float *)malloc((size_t)w1 * (size_t)h0 * (size_t)n * sizeof(float));
    for (int axis = 0; axis < 2; axis++) {
        const int m0 = axis ? h0 : w0, m1 = axis ? h1 : w1, rows = axis ? w1 : h0;
        const float *src = axis ? t : p;
        float *dst = axis ? p : t;
        const size_t s = axis ? (size_t)w1 : 1u, r0 = axis ? 1u : (size_t)w0, r1 = axis ? 1u : (size_t)w1;
        const double len = (double)m0 / m1;
        for (int i = 0; i < m1; i++) {
            const double a = i * len, b = i + 1 == m1 ? m0 : a + len;
            for (int j = 0; j < rows; j++)
                for (int c = 0; c < n; c++) {
                    double sum = 0.0;
                    for (int k = (int)a; k < m0 && k < b; k++) {
                        const double lo = k > a ? k : a, hi = k + 1 < b ? k + 1 : b;
                        sum += (hi - lo) * src[((size_t)k * s + (size_t)j * r0) * (size_t)n + (size_t)c];
                    }
                    dst[((size_t)i * s + (size_t)j * r1) * (size_t)n + (size_t)c] = (float)(sum / len);
                }
        }
    }
    free(t);
    *w = w1;
    *h = h1;
}
static float srgb_encode(float x) { return x <= 0.0031308f ? 12.92f * x : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f; }
/* The levels below an image that ends the texel buffer: spectral texels, or RGBA8
 * whose colour is averaged in linear light when it is sRGB. */
static void mipmap(SptGraph *g, Img *m, int spectral, int srgb) {
    int w = (int)(m->wh & 0xffffu) + 1, h = (int)(m->wh >> 16) + 1;
    const int n = spectral ? 8 : 4;
    const size_t count = (size_t)w * (size_t)h;
    float *p = (float *)malloc(count * (size_t)n * sizeof(float));
    if (spectral) memcpy(p, g->s->texels + m->off, count * 32);
    else for (size_t i = 0; i < count; i++)
        for (int c = 0; c < 4; c++) {
            const uint32_t b = g->s->texels[m->off + i] >> (8 * c) & 255u;
            p[4 * i + (size_t)c] = srgb && c < 3 ? srgb_to_linear_f((float)b / 255.0f) : (float)b / 255.0f;
        }
    m->mips = 1;
    while (w > 1 || h > 1) {
        halve(p, &w, &h, n);
        const size_t k = (size_t)w * (size_t)h;
        const uint32_t off = texels(g, spectral ? 8 * k : k);
        if (!off) break;
        uint32_t *q = g->s->texels + off;
        if (spectral) memcpy(q, p, k * 32);
        else for (size_t i = 0; i < k; i++) {
            q[i] = 0u;
            for (int c = 0; c < 4; c++) {
                const float x = srgb && c < 3 ? srgb_encode(p[4 * i + (size_t)c]) : p[4 * i + (size_t)c];
                q[i] |= (uint32_t)(fminf(fmaxf(x, 0.0f), 1.0f) * 255.0f + 0.5f) << (8 * c);
            }
        }
    }
    free(p);
}
static const Img *image(SptGraph *g, const char *file, int spectral, int srgb) {
    char key[1200];
    srgb = srgb && use_mips; /* only the levels depend on it */
    snprintf(key, sizeof key, "%d%d|%s", spectral, srgb, file);
    for (int i = 0; i < g->nimg; i++)
        if (!strcmp(g->img[i].key, key)) return &g->img[i];
    Img m = {NULL, 0, 0, 0};
    if (spectral) {
        SpecTex *t = spectex_load(file);
        if (!t) return NULL;
        if (t->w > 65536 || t->h > 65536) { fail(g, "%s: larger than 65536 texels", file); spectex_free(t); return NULL; }
        size_t n = 8 * (size_t)t->w * (size_t)t->h;
        m.off = texels(g, n);
        if (m.off) memcpy(g->s->texels + m.off, t->coef, n * 4);
        m.wh = (uint32_t)(t->w - 1) | (uint32_t)(t->h - 1) << 16;
        spectex_free(t);
    } else {
        int w, h, comp, id = texcache_get(g->tc, file, 0);
        const unsigned char *p = texcache_pixels(g->tc, id, &w, &h, &comp);
        if (!p) return NULL;
        if (w > 65536 || h > 65536) { fail(g, "%s: larger than 65536 texels", file); return NULL; }
        size_t n = (size_t)w * (size_t)h;
        m.off = texels(g, n);
        for (size_t i = 0; m.off && i < n; i++, p += comp) {
            uint32_t r = p[0], q = comp >= 3 ? p[1] : r, b = comp >= 3 ? p[2] : r;
            uint32_t a = comp == 4 ? p[3] : comp == 2 ? p[1] : 255u;
            g->s->texels[m.off + i] = r | q << 8 | b << 16 | a << 24;
        }
        m.wh = (uint32_t)(w - 1) | (uint32_t)(h - 1) << 16;
    }
    if (!m.off) return NULL;
    if (use_mips) mipmap(g, &m, spectral, srgb);
    m.key = strdup(key);
    g->img = (Img *)realloc(g->img, (size_t)(g->nimg + 1) * sizeof(Img));
    g->img[g->nimg] = m;
    return &g->img[g->nimg++];
}
/* The derivatives of a value's lanes by the surface's u and v, where they are the
 * same at every point (steps aside); 0 if they are not known to be. */
static int slope(const SptGraph *g, int id, float J[4][2]) {
    const Val *v = &g->v[id];
    float a[3][4][2];
    memset(J, 0, 8 * sizeof(float));
    if (v->op == OP_CONST) return 1;
    if (v->op == SPT_G_GEOM) {
        J[0][0] = J[1][1] = 1.0f;
        return v->ext == SPT_GG_UV;
    }
    int flat = 1;
    for (int k = 0; k < v->nsrc; k++) {
        float q[4][2];
        if (v->src[k] < 0) continue;
        if (!slope(g, v->src[k], q)) return 0;
        if (v->splat[k]) for (int i = 1; i < 4; i++) memcpy(q[i], q[0], sizeof q[0]);
        for (int i = 0; i < 4; i++) flat &= q[i][0] == 0.0f && q[i][1] == 0.0f;
        if (k < 3) memcpy(a[k], q, sizeof q);
        else if (v->op == SPT_G_PACK) memcpy(J[3], q[0], sizeof q[0]);
    }
    if (flat || v->op == SPT_G_FLOOR || v->op == SPT_G_CEIL || v->op == SPT_G_ROUND) { memset(J, 0, 8 * sizeof(float)); return 1; }
    const Val *x = &g->v[v->src[0]], *y = v->nsrc > 1 && v->src[1] >= 0 ? &g->v[v->src[1]] : NULL;
    for (int i = 0; i < 4; i++)
        for (int c = 0; c < 2; c++) switch (v->op) {
            case SPT_G_ADD: J[i][c] = a[0][i][c] + a[1][i][c]; break;
            case SPT_G_SUB: J[i][c] = a[0][i][c] - a[1][i][c]; break;
            case SPT_G_MUL:
                if (y->op == OP_CONST) J[i][c] = a[0][i][c] * y->c[v->splat[1] ? 0 : i];
                else if (x->op == OP_CONST) J[i][c] = a[1][i][c] * x->c[v->splat[0] ? 0 : i];
                else return 0;
                break;
            case SPT_G_DIV:
                if (y->op != OP_CONST) return 0;
                J[i][c] = a[0][i][c] == 0.0f ? 0.0f : a[0][i][c] / y->c[v->splat[1] ? 0 : i];
                break;
            case SPT_G_SWIZ: {
                const uint32_t k = v->imm >> (4 * i) & 15u;
                J[i][c] = k < 4u ? a[0][k][c] : 0.0f;
                break;
            }
            case SPT_G_PACK: if (i < 3) J[i][c] = a[i][0][c]; break;
            default: return 0;
        }
    return 1;
}
/* The mip bits for a lookup of m at `at`: the square root of the area its texture
 * coordinate covers per unit of the surface's uv. */
static uint32_t lod_bits(const SptGraph *g, const Img *m, V at) {
    float J[4][2];
    if (!m->mips || !slope(g, at.id, J)) return 0u;
    const float det = fabsf(J[0][0] * J[1][1] - J[0][1] * J[1][0]);
    if (!(det > 0.0f) || !isfinite(det)) return 0u;
    const float b = 512.0f + roundf(4.0f * log2f(det));
    return (uint32_t)(b < 1.0f ? 1.0f : b > 1023.0f ? 1023.0f : b) * SPT_GT_LOD;
}
static V tex(SptGraph *g, const Img *m, uint32_t ext, V at, V dflt) { /* rgba */
    if (!(ext & SPT_GT_CLOSEST) && ext < SPT_GT_LOD) ext |= lod_bits(g, m, at);
    return mk(op4(g, SPT_G_TEX, ext, m->wh, m->off, full(g, at, 2), full(g, dflt, 3), NOSRC, NOSRC), 4, MV_COLOR4);
}
static uint32_t address(SptGraph *g, const MtlxNode *n, const char *name) {
    static const char *const mode[4] = {"periodic", "clamp", "mirror", "constant"};
    const char *s = in_string(n, name, "periodic");
    for (uint32_t i = 0; i < 4u; i++) if (!strcmp(s, mode[i])) return i;
    fail(g, "input '%s': unknown mode '%s'", name, s);
    return 0u;
}
static V image_node(SptGraph *g, const MtlxNode *n) {
    const MtlxInput *f = find(n, "file"), *t = find(n, "texcoord");
    const char *path = f && f->value.s ? f->value.s : NULL, *filter = in_string(n, "filtertype", "linear");
    V at = t && (t->src_node >= 0 || t->has_value) ? input(g, t) : uv(g);
    if (f && f->has_connection) fail(g, "a connected file name is not supported");
    if (path && strstr(path, "<UDIM>")) fail(g, "UDIM textures are not supported");
    if (strcmp(filter, "linear") && strcmp(filter, "closest")) fail(g, "filter '%s' is not supported", filter);
    if (!strcmp(n->category, "tiledimage")) {
        V one = cvec(g, MV_VEC2, 1, 1, 0, 0);
        V tile = in_or(g, n, "uvtiling", one), off = in_or(g, n, "uvoffset", zero(g, MV_VEC2));
        V size = in_or(g, n, "realworldimagesize", one), rep = in_or(g, n, "realworldtilesize", one);
        at = mk(full(g, at, 2).id, 2, MV_VEC2);
        /* a scalar here is (x, 0), as in the reference */
        tile = mk(full(g, tile, 2).id, 2, MV_VEC2); off = mk(full(g, off, 2).id, 2, MV_VEC2);
        size = mk(full(g, size, 2).id, 2, MV_VEC2); rep = mk(full(g, rep, 2).id, 2, MV_VEC2);
        at = mul(g, quo(g, sub(g, mul(g, at, tile), off), size), rep);
    }
    V d = to_v3(g, in_or(g, n, "default", zero(g, n->type)), MV_COLOR3), r;
    uint32_t ext = address(g, n, "uaddressmode") * SPT_GT_U + address(g, n, "vaddressmode") * SPT_GT_V;
    if (f && f->colorspace_srgb) ext |= SPT_GT_SRGB;
    if (!strcmp(filter, "closest")) ext |= SPT_GT_CLOSEST;
    const Img *m = path && !g->err[0] ? image(g, path, 0, f->colorspace_srgb) : NULL; /* a missing file: the default, with a message */
    r = m ? tex(g, m, ext, at, d) : pack(g, MV_COLOR4, lane(g, d, 0), lane(g, d, 1), lane(g, d, 2), flt(g, 1));
    MtlxType ty = n->type == MV_FLOAT || n->type == MV_VEC2 || n->type == MV_VEC3 || n->type == MV_COLOR4 ? n->type : MV_COLOR3;
    return mk(r.id, ncomp(ty), ty);
}

/* ---- nodes ------------------------------------------------------------------------ */
static V luma(SptGraph *g, const MtlxNode *n, V a) {
    V k = in_or(g, n, "lumacoeffs", cvec(g, MV_COLOR3, 0.2126f, 0.7152f, 0.0722f, 0));
    return dotn(g, a, k, 3);
}
static V keep_alpha(SptGraph *g, V rgb, V a) { /* a with its first three lanes replaced */
    if (a.n < 4) return mk(rgb.id, a.n, a.type);
    return pack(g, a.type, lane(g, rgb, 0), lane(g, rgb, 1), lane(g, rgb, 2), lane(g, a, 3));
}
static V hsv(SptGraph *g, uint32_t op, V a) { return like(op4(g, op, 0, 0, 0, full(g, a.n == 1 ? to_v3(g, a, MV_COLOR3) : a, 3), NOSRC, NOSRC, NOSRC), a); }
static V mixv(SptGraph *g, V fg, V bg, V t) { /* bg (1 - t) + fg t */
    return like(op4(g, SPT_G_MIX, 0, 0, 0, (S){fg.id, 0}, full(g, bg, fg.n), bc(g, t, fg.n), NOSRC), fg);
}
static V lerp(SptGraph *g, V q, V bg, V t) { /* bg + t (q - bg) */
    return like(op4(g, SPT_G_LERP, 0, 0, 0, full(g, q, bg.n), (S){bg.id, 0}, bc(g, t, bg.n), NOSRC), bg);
}
static V one_minus(SptGraph *g, V a) { return sub(g, wide(g, flt(g, 1), a), a); }
static V smooth(SptGraph *g, V t) { return mul(g, mul(g, t, t), sub(g, wide(g, flt(g, 3), t), mul(g, wide(g, flt(g, 2), t), t))); }
static V fract(SptGraph *g, V a) { return sub(g, a, un(g, SPT_G_FLOOR, a)); }
static V sgn(SptGraph *g, V a, V pos_, V neg, V nil) {
    return sel(g, SPT_G_SELGT, a, flt(g, 0), pos_, sel(g, SPT_G_SELGT, flt(g, 0), a, neg, nil));
}
static V scalar_const_like(SptGraph *g, float x, V a) { return wide(g, flt(g, x), a); }
static V turn2(SptGraph *g, V p, V deg, float dir) { /* (x c - y s, x s + y c), s = dir sin */
    V a = mul(g, deg, flt(g, MTLX_PI / 180.0f)), c = un(g, SPT_G_COS, a), s = un(g, SPT_G_SIN, a);
    V x = lane(g, p, 0), y = lane(g, p, 1);
    if (dir > 0) return pack(g, MV_VEC2, sub(g, mul(g, x, c), mul(g, y, s)), add(g, mul(g, x, s), mul(g, y, c)), flt(g, 0), flt(g, 0));
    return pack(g, MV_VEC2, add(g, mul(g, x, c), mul(g, y, s)), add(g, mul(g, sub(g, flt(g, 0), x), s), mul(g, y, c)), flt(g, 0), flt(g, 0));
}
static V noise(SptGraph *g, uint32_t op, V p, V amp, V piv, MtlxType type) {
    int n = ncomp(type);
    if (n > 4) { fail(g, "matrices are not supported"); n = 1; }
    V r = mk(op4(g, op, (uint32_t)n, 0, 0, full(g, p, op == SPT_G_NOISE2 ? 2 : 3), NOSRC, NOSRC, NOSRC), n, type);
    return add(g, mul(g, r, n == 1 ? lane(g, amp, 0) : amp), n == 1 ? lane(g, piv, 0) : piv);
}
static V ramp_step(SptGraph *g, V r, V x, V lo, V hi, V next, int interp) {
    V t;
    if (interp == 2) t = sel(g, SPT_G_SELGE, x, hi, flt(g, 1), flt(g, 0));
    else {
        t = clamp(g, quo(g, sub(g, x, lo), nonzero(g, sub(g, hi, lo))), 0, 1);
        if (interp == 1) t = smooth(g, t);
    }
    return sel(g, SPT_G_SELGT, x, lo, lerp(g, next, r, t), r);
}
static V as4(SptGraph *g, V a) { return mk(full(g, a, 4).id, 4, MV_COLOR4); }

/* ---- hexagonal tiling: eval_hextiledimage ------------------------------------------- */
static V vec2(SptGraph *g, V x, V y) { return pack(g, MV_VEC2, x, y, flt(g, 0), flt(g, 0)); }
static void hash2(SptGraph *g, V x, V y, V *ox, V *oy) {
    V p[3] = {fract(g, mul(g, x, flt(g, 0.1031f))), fract(g, mul(g, y, flt(g, 0.1030f))),
              fract(g, mul(g, x, flt(g, 0.0973f)))}, k = flt(g, 33.33f);
    V d = add(g, add(g, mul(g, p[0], add(g, p[1], k)), mul(g, p[1], add(g, p[2], k))), mul(g, p[2], add(g, p[0], k)));
    for (int i = 0; i < 3; i++) p[i] = add(g, p[i], d);
    *ox = fract(g, mul(g, add(g, p[0], p[1]), p[2]));
    *oy = fract(g, mul(g, add(g, p[0], p[2]), p[1]));
}
static V hextiled_node(SptGraph *g, const MtlxNode *n) {
    const MtlxInput *f = find(n, "file"), *t = find(n, "texcoord");
    const char *path = f && f->value.s ? f->value.s : NULL, *filter = in_string(n, "filtertype", "linear");
    MtlxType ty = n->type == MV_FLOAT || n->type == MV_VEC2 || n->type == MV_VEC3 || n->type == MV_COLOR4 ? n->type : MV_COLOR3;
    if (f && f->has_connection) fail(g, "a connected file name is not supported");
    if (path && strstr(path, "<UDIM>")) fail(g, "UDIM textures are not supported");
    if (strcmp(filter, "linear") && strcmp(filter, "closest")) fail(g, "filter '%s' is not supported", filter);
    const Img *m = path && !g->err[0] ? image(g, path, 0, f->colorspace_srgb) : NULL;
    if (!m) return in_or(g, n, "default", zero(g, n->type));
    uint32_t ext = (f->colorspace_srgb ? SPT_GT_SRGB : 0u) | (strcmp(filter, "closest") ? 0u : SPT_GT_CLOSEST);
    V at = t && (t->src_node >= 0 || t->has_value) ? input(g, t) : uv(g), z = flt(g, 0), one = flt(g, 1);
    V tv = in_or(g, n, "tiling", cvec(g, MV_VEC2, 1, 1, 0, 0)), rr = in_or(g, n, "rotationrange", cvec(g, MV_VEC2, 0, 360, 0, 0));
    V sr = in_or(g, n, "scalerange", cvec(g, MV_VEC2, 0.5f, 2, 0, 0)), orr = in_or(g, n, "offsetrange", cvec(g, MV_VEC2, 0, 1, 0, 0));
    V rotation = to_float(g, in_f(g, n, "rotation", 1)), scale = to_float(g, in_f(g, n, "scale", 1));
    V offset = to_float(g, in_f(g, n, "offset", 1)), falloff = to_float(g, in_f(g, n, "falloff", 0.5f));
    V con = to_float(g, in_f(g, n, "falloffcontrast", 0.5f));
    V luma3 = to_v3(g, in_or(g, n, "lumacoeffs", cvec(g, MV_COLOR3, 0.2722287f, 0.6740818f, 0.0536895f, 0)), MV_COLOR3);
    V ty1 = lane(g, tv, 1), cx = mul(g, lane(g, at, 0), lane(g, tv, 0));
    V cy = mul(g, lane(g, at, 1), sel(g, SPT_G_SELEQ, ty1, z, lane(g, tv, 0), ty1));
    /* mip levels as without the tiles' own scales, whose mean is about 1 */
    if (!(ext & SPT_GT_CLOSEST)) ext |= lod_bits(g, m, vec2(g, cx, cy));
    /* the simplex cell of the point, its three corners and their weights */
    V k = flt(g, 3.46410162f), sx = mul(g, cx, k), sy = mul(g, cy, k);
    V kx = sub(g, sx, mul(g, flt(g, 0.57735027f), sy)), ky = mul(g, flt(g, 1.15470054f), sy);
    V bx = un(g, SPT_G_FLOOR, kx), by = un(g, SPT_G_FLOOR, ky), fx = sub(g, kx, bx), fy = sub(g, ky, by);
    V tz = sub(g, sub(g, one, fx), fy), s = sel(g, SPT_G_SELGT, tz, z, z, one), s2 = sub(g, mul(g, flt(g, 2), s), one);
    V w[3] = {sub(g, z, mul(g, tz, s2)), sub(g, s, mul(g, fy, s2)), sub(g, s, mul(g, fx, s2))};
    V o = sub(g, one, s), ix[3] = {add(g, bx, s), add(g, bx, s), add(g, bx, o)}, iy[3] = {add(g, by, s), add(g, by, o), add(g, by, s)};
    V c[3], bw[3], sum = flt(g, 1e-8f), deg = flt(g, (float)MTLX_PI / 180.0f);
    for (int i = 0; i < 3; i++) {
        V ax = quo(g, ix[i], k), ay = quo(g, iy[i], k), rx, ry;
        V mx = add(g, ax, mul(g, flt(g, 0.5f), ay)), my = mul(g, flt(g, 0.866025404f), ay);
        hash2(g, add(g, ix[i], flt(g, 0.12345f)), add(g, iy[i], flt(g, 0.12345f)), &rx, &ry);
        V r0 = mul(g, lane(g, rr, 0), deg), rot = add(g, r0, mul(g, sub(g, mul(g, lane(g, rr, 1), deg), r0), mul(g, rx, rotation)));
        V sc = add(g, lane(g, sr, 0), mul(g, sub(g, lane(g, sr, 1), lane(g, sr, 0)), ry));
        sc = add(g, one, mul(g, sub(g, sc, one), scale));
        V o0 = lane(g, orr, 0), od = sub(g, lane(g, orr, 1), o0);
        V dx = sub(g, cx, mx), dy = sub(g, cy, my), cr = un(g, SPT_G_COS, rot), sn = un(g, SPT_G_SIN, rot);
        V px = add(g, add(g, quo(g, sub(g, mul(g, dx, cr), mul(g, dy, sn)), sc), mx), add(g, o0, mul(g, od, mul(g, rx, offset))));
        V py = add(g, add(g, quo(g, add(g, mul(g, dx, sn), mul(g, dy, cr)), sc), my), add(g, o0, mul(g, od, mul(g, ry, offset))));
        c[i] = tex(g, m, ext, vec2(g, px, py), zero(g, MV_COLOR3));
        V l = add(g, one, mul(g, sub(g, dotn(g, c[i], luma3, 3), one), con));
        V b = bin(g, SPT_G_MAX, w[i], z), b2 = mul(g, b, b);
        bw[i] = mul(g, l, mul(g, mul(g, mul(g, b2, b2), b2), b));
        sum = add(g, sum, bw[i]);
    }
    for (int i = 0; i < 3; i++) bw[i] = quo(g, bw[i], sum);
    if (!is_const(g, falloff.id) || cval(g, falloff)[0] != 0.5f) {
        V r = clamp(g, falloff, 0.001f, 0.999f), q = sub(g, quo(g, one, r), flt(g, 2)), gain[3], half = flt(g, 0.5f);
        sum = flt(g, 1e-8f);
        for (int i = 0; i < 3; i++) {
            V a = mul(g, q, sub(g, one, mul(g, flt(g, 2), bw[i])));
            gain[i] = sel(g, SPT_G_SELGT, half, bw[i], quo(g, bw[i], add(g, a, one)), quo(g, sub(g, a, bw[i]), sub(g, a, one)));
            sum = add(g, sum, gain[i]);
        }
        for (int i = 0; i < 3; i++) bw[i] = sel(g, SPT_G_SELEQ, falloff, half, bw[i], quo(g, gain[i], sum));
    }
    V r = add(g, add(g, mul(g, c[0], bw[0]), mul(g, c[1], bw[1])), mul(g, c[2], bw[2]));
    return mk(r.id, ncomp(ty), ty);
}

/* ---- shapes ------------------------------------------------------------------------- */
static V sq(SptGraph *g, V x) { return mul(g, x, x); }
static V fabs1(SptGraph *g, V x) { return un(g, SPT_G_ABS, x); }
static V mod1(SptGraph *g, V x, V y) { return sub(g, x, mul(g, y, un(g, SPT_G_FLOOR, quo(g, x, y)))); }
static V within(SptGraph *g, V a, V b) { return sel(g, SPT_G_SELGE, b, a, flt(g, 1), flt(g, 0)); } /* a <= b */
static V beyond(SptGraph *g, V a, V b) { return sel(g, SPT_G_SELGT, a, b, flt(g, 1), flt(g, 0)); }
static V either(SptGraph *g, V a, V b) { return bin(g, SPT_G_MAX, a, b); }
enum { DISC, CLOVER, HEX };
static V shape(SptGraph *g, V x, V y, V r, int kind) { /* 1 inside, centred at 0 */
    if (kind == DISC) return within(g, add(g, sq(g, x), sq(g, y)), sq(g, r));
    if (kind == CLOVER) {
        V sx = mul(g, flt(g, 2), x), sy = mul(g, flt(g, 2), y), r2 = sq(g, r);
        V a = either(g, within(g, add(g, sq(g, add(g, sx, r)), sq(g, sy)), r2), within(g, add(g, sq(g, sub(g, sx, r)), sq(g, sy)), r2));
        V b = either(g, within(g, add(g, sq(g, sx), sq(g, sub(g, sy, r))), r2), within(g, add(g, sq(g, sx), sq(g, add(g, sy, r))), r2));
        return either(g, a, b);
    }
    V px = fabs1(g, y), py = fabs1(g, x), kx = flt(g, -0.866025f), ky = flt(g, 0.5f), kz = flt(g, 0.57735f);
    V p = mul(g, flt(g, 2), bin(g, SPT_G_MIN, add(g, mul(g, kx, px), mul(g, ky, py)), flt(g, 0))), e = mul(g, kz, r);
    px = sub(g, px, mul(g, p, kx));
    py = sub(g, sub(g, py, mul(g, p, ky)), r);
    px = sub(g, px, tri(g, SPT_G_CLAMP, px, sub(g, flt(g, 0), e), e));
    V d = un(g, SPT_G_SQRT, add(g, sq(g, px), sq(g, py)));
    return within(g, sel(g, SPT_G_SELGT, flt(g, 0), py, sub(g, flt(g, 0), d), d), flt(g, 0));
}
static V shape_node(SptGraph *g, const MtlxNode *n) {
    static const char *const name[] = {"grid", "crosshatch", "tiledcircles", "tiledcloverleafs", "tiledhexagons",
                                       "circle", "cloverleaf", "hexagon", "line"};
    int k = 0;
    while (k < 9 && strcmp(name[k], n->category)) k++;
    V p = tc(g, n), x = lane(g, p, 0), y = lane(g, p, 1), one = flt(g, 1), two = flt(g, 2), half = flt(g, 0.5f);
    if (k >= 5) {
        const float mid = k == 6 || k == 7 ? 0.5f : 0.0f;
        V c = in_or(g, n, "center", cvec(g, MV_VEC2, mid, mid, 0, 0)), r = lane(g, in_f(g, n, "radius", k == 8 ? 0.1f : 0.5f), 0);
        x = sub(g, x, lane(g, c, 0));
        y = sub(g, y, lane(g, c, 1));
        if (k < 8) return shape(g, x, y, r, k - 5);
        V a = in_or(g, n, "point1", cvec(g, MV_VEC2, 0.25f, 0.25f, 0, 0)), b = in_or(g, n, "point2", cvec(g, MV_VEC2, 0.75f, 0.75f, 0, 0));
        V ax = lane(g, a, 0), ay = lane(g, a, 1), bx = sub(g, lane(g, b, 0), ax), by = sub(g, lane(g, b, 1), ay);
        x = sub(g, x, ax);
        y = sub(g, y, ay);
        V bb = add(g, sq(g, bx), sq(g, by)), t = quo(g, add(g, mul(g, x, bx), mul(g, y, by)), bb);
        t = clamp(g, sel(g, SPT_G_SELGT, bb, flt(g, 1e-12f), t, flt(g, 0)), 0, 1);
        V d = un(g, SPT_G_SQRT, add(g, sq(g, sub(g, x, mul(g, bx, t))), sq(g, sub(g, y, mul(g, by, t)))));
        return within(g, d, r);
    }
    V tile = in_or(g, n, "uvtiling", cvec(g, MV_VEC2, 1, 1, 0, 0)), off = in_or(g, n, "uvoffset", zero(g, MV_VEC2)), q;
    V r = lane(g, in_f(g, n, k <= 1 ? "thickness" : "size", k <= 1 ? 0.05f : 0.5f), 0);
    const int stag = in_static(g, n, "staggered", 0) != 0.0f;
    x = sub(g, mul(g, x, lane(g, tile, 0)), lane(g, off, 0));
    y = sub(g, mul(g, y, lane(g, tile, 1)), lane(g, off, 1));
    if (k <= 1) {
        if (stag) x = add(g, x, mul(g, half, beyond(g, mod1(g, y, two), one)));
        x = sub(g, mul(g, two, mod1(g, x, one)), one);
        y = sub(g, mul(g, two, mod1(g, y, one)), one);
        V d = flt(g, 0.70710678f), e = sub(g, one, r);
        if (k == 0) q = either(g, beyond(g, fabs1(g, x), e), beyond(g, fabs1(g, y), e));
        else q = either(g, within(g, mul(g, fabs1(g, sub(g, x, y)), d), r), within(g, mul(g, fabs1(g, add(g, x, y)), d), r));
    } else if (!stag) q = shape(g, sub(g, mul(g, two, mod1(g, x, one)), one), sub(g, mul(g, two, mod1(g, y, one)), one), r, k - 2);
    else {
        V h = flt(g, k == 3 ? 0.5f : 0.866025f), sh = mul(g, half, beyond(g, mod1(g, y, mul(g, two, h)), h));
        V mx = mod1(g, add(g, x, sh), one), my = mod1(g, y, h);
        r = mul(g, r, half);
        q = either(g, shape(g, mx, my, r, k - 2), either(g, shape(g, sub(g, one, mx), my, r, k - 2),
                                                        shape(g, sub(g, mx, half), sub(g, h, my), r, k - 2)));
    }
    return to_v3(g, q, MV_COLOR3);
}

/* ---- matrices ------------------------------------------------------------------------- */
/* c[i] holds elements i*dim .. i*dim+dim-1 of an MtlxValue. Registers are vec4,
 * so a matrix exists only while the nodes that use it are compiled. */
typedef struct { int dim; V c[4]; } M;
static int mdim(MtlxType t) { return t == MV_MATRIX33 ? 3 : t == MV_MATRIX44 ? 4 : 0; }
static MtlxType mcol(int dim) { return dim == 3 ? MV_VEC3 : MV_VEC4; }
static M mzero(SptGraph *g, int dim) {
    M r = {dim, {{0, 0, MV_NONE}}};
    for (int i = 0; i < 4; i++) r.c[i] = zero(g, mcol(dim));
    return r;
}
static V mrow(SptGraph *g, M m, int k) { /* element k of every c */
    V l[4];
    for (int i = 0; i < 4; i++) l[i] = i < m.dim ? lane(g, m.c[i], k) : flt(g, 0);
    return pack(g, mcol(m.dim), l[0], l[1], l[2], l[3]);
}
static V mdet3(SptGraph *g, V a, V b, V c) {
    V x = mk(op4(g, SPT_G_CROSS, 0, 0, 0, (S){b.id, 0}, (S){c.id, 0}, NOSRC, NOSRC), 3, MV_VEC3);
    return dotn(g, a, x, 3);
}
static V but(SptGraph *g, V a, int k) { /* the three lanes other than k */
    return pack(g, MV_VEC3, lane(g, a, k > 0 ? 0 : 1), lane(g, a, k > 1 ? 1 : 2), lane(g, a, k > 2 ? 2 : 3), flt(g, 0));
}
static V cofactor(SptGraph *g, M m, int i, int k) {
    if (m.dim == 3) {
        V x = mk(op4(g, SPT_G_CROSS, 0, 0, 0, (S){m.c[(i + 1) % 3].id, 0}, (S){m.c[(i + 2) % 3].id, 0}, NOSRC, NOSRC), 3, MV_VEC3);
        return lane(g, x, k);
    }
    V r[3];
    for (int j = 0, q = 0; j < 4; j++) if (j != i) r[q++] = but(g, m.c[j], k);
    V d = mdet3(g, r[0], r[1], r[2]);
    return (i + k) & 1 ? sub(g, flt(g, 0), d) : d;
}
static V mdet(SptGraph *g, M m) {
    if (m.dim == 3) return mdet3(g, m.c[0], m.c[1], m.c[2]);
    V k = pack(g, MV_VEC4, cofactor(g, m, 0, 0), cofactor(g, m, 0, 1), cofactor(g, m, 0, 2), cofactor(g, m, 0, 3));
    return dotn(g, m.c[0], k, 4);
}
static M matrix_node(SptGraph *g, int id);
static M matrix_in(SptGraph *g, const MtlxNode *n, const char *name, int dim) {
    const MtlxInput *in = find(n, name);
    M r = mzero(g, dim);
    if (!in) return r;
    if (in->src_node >= 0) return matrix_node(g, in->src_node);
    if (in->has_connection) { fail(g, "input '%s': unresolved connection", name); return r; }
    r.dim = mdim(in->value.type) ? mdim(in->value.type) : dim;
    const float *v = in->value.v;
    for (int i = 0; in->has_value && mdim(in->value.type) && i < r.dim; i++, v += r.dim)
        r.c[i] = cvec(g, mcol(r.dim), v[0], v[1], v[2], r.dim == 4 ? v[3] : 0.0f);
    return r;
}
static M matrix_compile(SptGraph *g, const MtlxNode *n) {
    const char *c = n->category;
    const int dim = mdim(n->type);
    M a = mzero(g, dim), b, r = a;
#define IS(s) (!strcmp(c, s))
    if (!dim) { fail(g, "a matrix is expected here"); return mzero(g, 4); }
    if (IS("constant")) return matrix_in(g, n, "value", dim);
    if (IS("dot")) return matrix_in(g, n, "in", dim);
    if (IS("creatematrix")) {
        for (int i = 0; i < dim; i++) {
            char name[8];
            snprintf(name, sizeof name, "in%d", i + 1);
            V v = in_or(g, n, name, zero(g, mcol(dim))), l[4];
            for (int k = 0; k < 4; k++) l[k] = k < v.n ? lane(g, v, k) : flt(g, k == 3 && i == 3 ? 1.0f : 0.0f);
            r.c[i] = pack(g, mcol(dim), l[0], l[1], l[2], l[3]);
        }
        return r;
    }
    if (IS("transpose")) {
        a = matrix_in(g, n, "in", dim);
        for (int i = 0; i < dim; i++) r.c[i] = mrow(g, a, i);
        return r;
    }
    if (IS("invertmatrix")) { /* the matrix itself where it is singular */
        a = matrix_in(g, n, "in", dim);
        V det = mdet(g, a), tiny = flt(g, 1e-12f), inv = quo(g, flt(g, 1), det);
        for (int i = 0; i < dim; i++) {
            V l[4];
            for (int k = 0; k < 4; k++) l[k] = k < dim ? mul(g, cofactor(g, a, k, i), inv) : flt(g, 0);
            r.c[i] = sel(g, SPT_G_SELGT, un(g, SPT_G_ABS, det), tiny, pack(g, mcol(dim), l[0], l[1], l[2], l[3]), a.c[i]);
        }
        return r;
    }
    if (IS("ifgreater") || IS("ifgreatereq") || IS("ifequal")) {
        V x = to_float(g, in_f(g, n, "value1", 0)), y = to_float(g, in_f(g, n, "value2", 0));
        a = matrix_in(g, n, "in1", dim);
        b = matrix_in(g, n, "in2", dim);
        for (int i = 0; i < dim; i++)
            r.c[i] = sel(g, IS("ifgreater") ? SPT_G_SELGT : IS("ifequal") ? SPT_G_SELEQ : SPT_G_SELGE, x, y, a.c[i], b.c[i]);
        return r;
    }
    if (IS("switch")) {
        V w = un(g, SPT_G_FLOOR, to_float(g, in_f(g, n, "which", 0)));
        a = matrix_in(g, n, "in10", dim);
        for (int k = 9; k >= 1; k--) {
            char name[8];
            snprintf(name, sizeof name, "in%d", k);
            b = matrix_in(g, n, name, dim);
            for (int i = 0; i < dim; i++) a.c[i] = sel(g, SPT_G_SELGT, flt(g, (float)k), w, b.c[i], a.c[i]);
        }
        return a;
    }
    const uint32_t op = IS("add") ? SPT_G_ADD : IS("subtract") ? SPT_G_SUB : IS("multiply") ? SPT_G_MUL : IS("divide") ? SPT_G_DIV : 0u;
    if (op) {
        const MtlxInput *q = find(n, "in2");
        const MtlxType t = !q ? MV_FLOAT : q->src_node >= 0 ? g->doc->nodes[q->src_node].type : q->has_value ? q->value.type : q->type;
        a = matrix_in(g, n, "in1", dim);
        if (!mdim(t)) {
            V x = in_f(g, n, "in2", op == SPT_G_MUL || op == SPT_G_DIV ? 1.0f : 0.0f);
            if (x.n != 1) fail(g, "input 'in2': a matrix or a number is expected");
            for (int i = 0; i < dim; i++) r.c[i] = bin(g, op, a.c[i], x);
            return r;
        }
        b = matrix_in(g, n, "in2", dim);
        for (int i = 0; i < dim; i++) {
            if (op != SPT_G_MUL) { r.c[i] = bin(g, op, a.c[i], b.c[i]); continue; }
            r.c[i] = mul(g, b.c[0], lane(g, a.c[i], 0));
            for (int k = 1; k < dim; k++) r.c[i] = add(g, r.c[i], mul(g, b.c[k], lane(g, a.c[i], k)));
        }
        return r;
    }
#undef IS
    fail(g, "this node is not supported for matrices");
    return a;
}
static M matrix_node(SptGraph *g, int id) {
    const MtlxNode *n = &g->doc->nodes[id], *outer = g->at;
    M r = mzero(g, mdim(n->type) ? mdim(n->type) : 4);
    g->at = n;
    if (g->state[id] == 1) fail(g, "the graph has a cycle here");
    else if (!g->err[0]) {
        g->state[id] = 1;
        r = matrix_compile(g, n);
        g->state[id] = 0; /* equal values are shared, so it needs no memo */
    }
    g->at = outer;
    return r;
}

static V compile(SptGraph *g, const MtlxNode *n) {
    const char *c = n->category;
    V a, b, z = ncomp(n->type) <= 4 ? zero(g, n->type) : zero(g, MV_FLOAT);
#define IS(s) (!strcmp(c, s))
    if (IS("input")) return n->ninput > 0 ? input(g, &n->inputs[0]) : z;
    /* textures and geometry */
    if (IS("image") || IS("tiledimage") || IS("gltf_image") || IS("gltf_colorimage")) return image_node(g, n);
    if (IS("hextiledimage")) return hextiled_node(g, n);
    if (IS("grid") || IS("crosshatch") || IS("tiledcircles") || IS("tiledcloverleafs") || IS("tiledhexagons") ||
        IS("circle") || IS("cloverleaf") || IS("hexagon") || IS("line")) return shape_node(g, n);
    if (IS("determinant")) return mdet(g, matrix_in(g, n, "in", 4));
    if (IS("transformmatrix")) {
        a = in_or(g, n, "in", z);
        M m = matrix_in(g, n, "mat", 4);
        V r = zero(g, m.dim == 3 ? MV_VEC3 : MV_VEC4);
        for (int k = 0; k < m.dim; k++) /* one more coordinate than the vector has: a point */
            if (k < a.n || (k == m.dim - 1 && a.n + 1 == m.dim)) r = add(g, r, k < a.n ? mul(g, m.c[k], lane(g, a, k)) : m.c[k]);
        return mk(full(g, r, a.n).id, a.n, a.type);
    }
    if (IS("disjointover")) {
        V z4 = zero(g, MV_COLOR4), fg = as4(g, in_or(g, n, "fg", z4)), bg = as4(g, in_or(g, n, "bg", z4));
        V fa = lane(g, fg, 3), ba = lane(g, bg, 3), s = add(g, fa, ba), one = flt(g, 1);
        V over = add(g, fg, mul(g, bg, quo(g, sub(g, one, fa), ba)));
        over = sel(g, SPT_G_SELGE, un(g, SPT_G_ABS, ba), flt(g, 1e-6f), over, z4);
        V q = sel(g, SPT_G_SELGE, one, s, add(g, fg, bg), over), al = bin(g, SPT_G_MIN, s, one);
        return lerp(g, keep_alpha(g, q, pack(g, MV_COLOR4, al, al, al, al)), bg, in_f(g, n, "mix", 1));
    }
    if (IS("normalmap") || IS("gltf_normalmap")) {
        const MtlxInput *in = find(n, "in");
        a = in && (in->src_node >= 0 || in->has_value) ? input(g, in) : find(n, "file") ? image_node(g, n)
            : cvec(g, MV_VEC3, 0.5f, 0.5f, 1.0f, 0);
        b = to_float(g, in_f(g, n, "scale", 1.0f));
        return mk(op4(g, SPT_G_NORMALMAP, 0, 0, 0, full(g, to_v3(g, a, MV_VEC3), 3), (S){b.id, 0}, NOSRC, NOSRC), 3, MV_VEC3);
    }
    if (IS("texcoord") || IS("texcoord0")) {
        if (in_static(g, n, "index", 0) != 0.0f) fail(g, "only the first UV set is available");
        return uv(g);
    }
    if (IS("position")) return geom(g, SPT_GG_P, MV_VEC3); /* one space: world */
    if (IS("normal")) return geom(g, SPT_GG_N, MV_VEC3);
    if (IS("tangent")) return geom(g, SPT_GG_T, MV_VEC3);
    if (IS("bitangent")) return geom(g, SPT_GG_B, MV_VEC3);
    if (IS("transformpoint") || IS("transformvector")) return to_v3(g, in_or(g, n, "in", zero(g, MV_VEC3)), MV_VEC3);
    if (IS("transformnormal")) return normalize(g, to_v3(g, in_or(g, n, "in", zero(g, MV_VEC3)), MV_VEC3));
    if (IS("viewdirection") || IS("viewdir")) return geom(g, SPT_GG_V, MV_VEC3);
    if (IS("roughness_anisotropy")) {
        V r = to_float(g, in_f(g, n, "roughness", 0.0f)), a = to_float(g, in_f(g, n, "anisotropy", 0.0f));
        r = clamp(g, mul(g, r, r), 1e-8f, 1.0f);
        V s = un(g, SPT_G_SQRT, one_minus(g, clamp(g, a, 0.0f, 0.98f)));
        return pack(g, MV_VEC2, bin(g, SPT_G_MIN, quo(g, r, s), flt(g, 1.0f)), mul(g, r, s), z, z);
    }
    if (IS("blackbody")) { /* mx_blackbody: the colour of luminance 1; planck_input gives emission the spectrum */
        static const float X[2][4] = {{0.179910f, 0.8776956f, -0.2343580f, -0.2661239f}, {0.240390f, 0.2226347f, 2.1070379f, -3.0258469f}};
        static const float Y[3][4] = {{-0.20219683f, 2.18555832f, -1.34811020f, -1.1063814f}, {-0.16748867f, 2.09137015f, -1.37418593f, -0.9549476f},
                                      {-0.37001483f, 3.75112997f, -5.87338670f, 3.0817580f}};
        static const float RGB[3][3] = {{3.2406f, -1.5372f, -0.4986f}, {-0.9689f, 1.8758f, 0.0415f}, {0.0557f, -0.2040f, 1.0570f}};
        V k = clamp(g, to_float(g, in_f(g, n, "temperature", 5000.0f)), 800.0f, 25000.0f), t = quo(g, flt(g, 1000.0f), k), c[3];
        V hot = flt(g, 4000.0f), x = sel(g, SPT_G_SELGE, k, hot, poly(g, t, 4, X[1]), poly(g, t, 4, X[0]));
        V y = sel(g, SPT_G_SELGE, k, hot, poly(g, x, 4, Y[2]), sel(g, SPT_G_SELGE, k, flt(g, 2222.0f), poly(g, x, 4, Y[1]), poly(g, x, 4, Y[0])));
        V a = quo(g, x, y), b = quo(g, sub(g, sub(g, flt(g, 1.0f), x), y), y);
        for (int i = 0; i < 3; i++)
            c[i] = bin(g, SPT_G_MAX, add(g, add(g, mul(g, a, flt(g, RGB[i][0])), flt(g, RGB[i][1])), mul(g, b, flt(g, RGB[i][2]))), flt(g, 0.0f));
        return pack(g, MV_COLOR3, c[0], c[1], c[2], z);
    }
    if (IS("randomfloat") || IS("randomcolor")) {
        V a = in_f(g, n, "in", 0.0f), seed = un(g, SPT_G_FLOOR, to_float(g, in_f(g, n, "seed", 0.0f)));
        if (a.type != MV_INT) a = mul(g, to_float(g, a), flt(g, 4096.0f));
#define RANDOM(s, lo, hi) add(g, lo, mul(g, sub(g, hi, lo), mk(op4(g, SPT_G_CELL2, 0, 0, 0, pack(g, MV_VEC2, a, s, z, z).id >= 0 ? full(g, pack(g, MV_VEC2, a, s, z, z), 2) : NOSRC, NOSRC, NOSRC, NOSRC), 1, MV_FLOAT)))
        if (n->category[6] == 'f') {
            V lo = to_float(g, in_f(g, n, "min", 0.0f)), hi = to_float(g, in_f(g, n, "max", 1.0f));
            return RANDOM(seed, lo, hi);
        }
        static const struct { const char *lo, *hi; float dlo, seed; } R[3] = {
            {"huelow", "huehigh", 0.0f, 413.3f}, {"saturationlow", "saturationhigh", 0.825f, 1522.4f}, {"brightnesslow", "brightnesshigh", 1.0f, 1813.8f}};
        V c[3];
        for (int k = 0; k < 3; k++) {
            V lo = to_float(g, in_f(g, n, R[k].lo, R[k].dlo)), hi = to_float(g, in_f(g, n, R[k].hi, 1.0f));
            V s = un(g, SPT_G_CEIL, add(g, seed, flt(g, R[k].seed)));
            c[k] = RANDOM(s, lo, hi);
        }
#undef RANDOM
        return hsv(g, SPT_G_HSV2RGB, pack(g, MV_COLOR3, c[0], c[1], c[2], z));
    }
    if (IS("chiang_hair_absorption_from_color")) {
        static const float c[] = {5.969f, -0.215f, 2.532f, -10.73f, 5.574f, 0.245f};
        V b = poly(g, to_float(g, in_f(g, n, "azimuthal_roughness", 0.2f)), 6, c);
        V x = quo(g, un(g, SPT_G_LOG, clamp(g, rgb_in(g, n, "color", 1, 1, 1), 0.001f, 1.0f)), b);
        x = mul(g, x, x);
        return mk(x.id, 3, MV_VEC3);
    }
    if (IS("deon_hair_absorption_from_melanin")) {
        V one = flt(g, 1.0f), red = to_float(g, in_f(g, n, "melanin_redness", 0.5f));
        V a = sub(g, z, un(g, SPT_G_LOG, bin(g, SPT_G_MAX, sub(g, one, to_float(g, in_f(g, n, "melanin_concentration", 0.25f))), flt(g, 0.0001f))));
        V eu = un(g, SPT_G_LOG, rgb_in(g, n, "eumelanin_color", 0.657704f, 0.498077f, 0.254107f));
        V ph = un(g, SPT_G_LOG, rgb_in(g, n, "pheomelanin_color", 0.829444f, 0.67032f, 0.349938f));
        V x = add(g, mul(g, eu, mul(g, a, sub(g, one, red))), mul(g, ph, mul(g, a, red)));
        x = bin(g, SPT_G_MAX, sub(g, zero(g, MV_COLOR3), x), zero(g, MV_COLOR3));
        return mk(x.id, 3, MV_VEC3);
    }
    if (IS("roughness_dual")) {
        V r = in_or(g, n, "roughness", zero(g, MV_VEC2)), x = lane(g, r, 0), y = lane(g, r, 1);
        x = clamp(g, mul(g, x, x), 1e-8f, 1.0f);
        y = sel(g, SPT_G_SELGT, flt(g, 0.0f), y, x, clamp(g, mul(g, y, y), 1e-8f, 1.0f));
        return pack(g, MV_VEC2, x, y, z, z);
    }
    if (IS("constant")) return in_or(g, n, "value", z);
    if (IS("dot")) return in_or(g, n, "in", z);
    if (IS("place2d")) {
        V p = tc(g, n), piv = in_or(g, n, "pivot", zero(g, MV_VEC2));
        V s = in_or(g, n, "scale", cvec(g, MV_VEC2, 1, 1, 0, 0)), off = in_or(g, n, "offset", zero(g, MV_VEC2));
        V deg = lane(g, in_f(g, n, "rotate", 0), 0);
        float order = in_static(g, n, "operationorder", 0);
        p = mk(full(g, p, 2).id, 2, MV_VEC2); piv = mk(full(g, piv, 2).id, 2, MV_VEC2);
        s = nonzero(g, mk(full(g, s, 2).id, 2, MV_VEC2)); off = mk(full(g, off, 2).id, 2, MV_VEC2);
        p = sub(g, p, piv);
        if (order < 1.0f) return add(g, sub(g, turn2(g, quo(g, p, s), deg, -1), off), piv);
        if (order < 2.0f) return add(g, quo(g, turn2(g, sub(g, p, off), deg, -1), s), piv);
        return zero(g, MV_VEC2);
    }
    if (IS("rotate2d")) return turn2(g, in_or(g, n, "in", zero(g, MV_VEC2)), lane(g, in_f(g, n, "amount", 0), 0), 1);

    /* binary */
    static const struct { const char *cat; float in2; } B[] = {
        {"add", 0}, {"subtract", 0}, {"multiply", 1}, {"divide", 1}, {"modulo", 1}, {"power", 1}, {"safepower", 1},
        {"min", 0}, {"minimum", 0}, {"max", 0}, {"maximum", 0}};
    for (size_t k = 0; k < sizeof B / sizeof B[0]; k++) {
        if (!IS(B[k].cat)) continue;
        a = in_or(g, n, "in1", z);
        b = in_f(g, n, "in2", B[k].in2);
        switch (c[0]) {
        case 'a': return add(g, a, b);
        case 'd': return divz(g, a, b);
        case 'p': return bin(g, SPT_G_POW, bin(g, SPT_G_MAX, a, flt(g, 0)), b);
        case 's':
            if (c[1] == 'u') return sub(g, a, b);
            else {
                V p = bin(g, SPT_G_POW, un(g, SPT_G_ABS, a), b);
                return sgn(g, a, p, sub(g, scalar_const_like(g, 0, p), p), scalar_const_like(g, 0, p));
            }
        default: break;
        }
        if (IS("multiply")) return mul(g, a, b);
        if (IS("modulo")) {
            b = b.n == 1 ? wide(g, b, a) : like(full(g, b, a.n).id, a);
            V q = sub(g, a, mul(g, b, un(g, SPT_G_FLOOR, quo(g, a, b))));
            return sel(g, SPT_G_SELEQ, b, flt(g, 0), zero(g, a.type), q);
        }
        return bin(g, c[1] == 'i' ? SPT_G_MIN : SPT_G_MAX, a, b);
    }
    if (IS("atan2") || IS("arctan2")) {
        int std = find(n, "iny") || find(n, "inx");
        return bin(g, SPT_G_ATAN2, in_f(g, n, std ? "iny" : "in1", 0), in_f(g, n, std ? "inx" : "in2", 1));
    }
    /* unary */
    static const struct { const char *cat; uint32_t op; } U[] = {
        {"sin", SPT_G_SIN}, {"cos", SPT_G_COS}, {"tan", SPT_G_TAN}, {"atan", SPT_G_ATAN}, {"exp", SPT_G_EXP},
        {"absval", SPT_G_ABS}, {"abs", SPT_G_ABS}, {"floor", SPT_G_FLOOR}, {"ceil", SPT_G_CEIL},
        {"ceiling", SPT_G_CEIL}, {"round", SPT_G_ROUND}};
    for (size_t k = 0; k < sizeof U / sizeof U[0]; k++)
        if (IS(U[k].cat)) return un(g, U[k].op, in_f(g, n, "in", 0));
    if (IS("asin")) return un(g, SPT_G_ASIN, clamp(g, in_f(g, n, "in", 0), -1, 1));
    if (IS("acos")) return un(g, SPT_G_ACOS, clamp(g, in_f(g, n, "in", 0), -1, 1));
    if (IS("sqrt")) return un(g, SPT_G_SQRT, bin(g, SPT_G_MAX, in_f(g, n, "in", 0), flt(g, 0)));
    if (IS("ln") || IS("log") || IS("logarithm")) return un(g, SPT_G_LOG, bin(g, SPT_G_MAX, in_f(g, n, "in", 0), flt(g, 1e-8f)));
    if (IS("fract") || IS("fraction")) return fract(g, in_f(g, n, "in", 0));
    if (IS("sign")) {
        a = in_f(g, n, "in", 0);
        return sgn(g, a, scalar_const_like(g, 1, a), scalar_const_like(g, -1, a), scalar_const_like(g, 0, a));
    }
    if (IS("oneminus")) return one_minus(g, in_or(g, n, "in", z));
    if (IS("trianglewave")) {
        V q = fract(g, un(g, SPT_G_ABS, lane(g, in_f(g, n, "in", 0), 0)));
        return sub(g, flt(g, 0.5f), un(g, SPT_G_ABS, sub(g, q, flt(g, 0.5f))));
    }
    if (IS("invert")) {
        a = in_f(g, n, "in", 0);
        b = in_f(g, n, "amount", 1);
        return sub(g, a.n == b.n ? like(b.id, a) : wide(g, lane(g, b, 0), a), a);
    }
    if (IS("step")) {
        a = in_f(g, n, "in", 0);
        return like(op4(g, SPT_G_SELGT, 0, 0, 0, bc(g, in_f(g, n, "edge", 0), a.n), (S){a.id, 0},
                        (S){flt(g, 0).id, 1}, (S){flt(g, 1).id, 1}), a);
    }
    /* vectors */
    if (IS("normalize")) return normalize(g, in_or(g, n, "in", zero(g, MV_VEC3)));
    if (IS("magnitude") || IS("length")) { a = in_or(g, n, "in", zero(g, MV_VEC3)); return un(g, SPT_G_SQRT, dotn(g, a, a, a.n)); }
    if (IS("dotproduct") || IS("distance")) {
        a = in_or(g, n, "in1", zero(g, MV_VEC3));
        b = in_or(g, n, "in2", zero(g, MV_VEC3));
        if (IS("dotproduct")) return dotn(g, a, b, a.n);
        a = sub(g, a, like(full(g, b, a.n).id, a));
        return un(g, SPT_G_SQRT, dotn(g, a, a, a.n));
    }
    if (IS("crossproduct") || IS("cross")) {
        a = to_v3(g, in_or(g, n, "in1", zero(g, MV_VEC3)), MV_VEC3);
        b = to_v3(g, in_or(g, n, "in2", zero(g, MV_VEC3)), MV_VEC3);
        return mk(op4(g, SPT_G_CROSS, 0, 0, 0, (S){a.id, 0}, (S){b.id, 0}, NOSRC, NOSRC), 3, MV_VEC3);
    }
    if (IS("reflect") || IS("refract")) {
        a = to_v3(g, in_or(g, n, "in", zero(g, MV_VEC3)), MV_VEC3);
        b = to_v3(g, in_or(g, n, "normal", cvec(g, MV_VEC3, 0, 0, 1, 0)), MV_VEC3);
        V d = dotn(g, a, b, 3);
        if (IS("reflect")) return sub(g, a, mul(g, b, mul(g, flt(g, 2), d)));
        V e = lane(g, in_f(g, n, "ior", 1), 0);
        V k = sub(g, flt(g, 1), mul(g, mul(g, e, e), sub(g, flt(g, 1), mul(g, d, d))));
        V r = sub(g, mul(g, a, e), mul(g, b, add(g, mul(g, e, d), un(g, SPT_G_SQRT, k))));
        return sel(g, SPT_G_SELGT, flt(g, 0), k, zero(g, MV_VEC3), r);
    }
    /* mixing */
    if (IS("mix")) return mixv(g, in_or(g, n, "fg", z), in_or(g, n, "bg", z), in_f(g, n, "mix", 0));
    static const char *const M[] = {"screen", "overlay", "burn", "dodge", "plus", "minus", "difference"};
    for (int k = 0; k < 7; k++) {
        if (!IS(M[k])) continue;
        V fg = in_or(g, n, "fg", z), bg = in_or(g, n, "bg", z), t = in_f(g, n, "mix", 1), q;
        V one = scalar_const_like(g, 1, fg), eps = flt(g, 1e-6f);
        fg = like(full(g, fg, bg.n).id, bg);
        if (k == 0) q = sub(g, one, mul(g, sub(g, one, fg), sub(g, one, bg)));
        else if (k == 1)
            q = sel(g, SPT_G_SELGE, bg, flt(g, 0.5f),
                    sub(g, one, mul(g, mul(g, scalar_const_like(g, 2, fg), sub(g, one, fg)), sub(g, one, bg))),
                    mul(g, mul(g, scalar_const_like(g, 2, fg), fg), bg));
        else if (k == 2 || k == 3) {
            V den = k == 2 ? fg : sub(g, one, fg), tt = t.n == 1 ? wide(g, t, bg) : t;
            V v = k == 2 ? sub(g, one, quo(g, sub(g, one, bg), den)) : quo(g, bg, den);
            v = add(g, mul(g, tt, v), mul(g, sub(g, one, tt), bg));
            return sel(g, SPT_G_SELGT, eps, un(g, SPT_G_ABS, den), scalar_const_like(g, 0, bg), v);
        } else if (k == 4) q = add(g, bg, fg);
        else if (k == 5) q = sub(g, bg, fg);
        else q = un(g, SPT_G_ABS, sub(g, fg, bg));
        return lerp(g, q, bg, t);
    }
    if (IS("in") || IS("mask") || IS("matte") || IS("out") || IS("over")) {
        V z4 = zero(g, MV_COLOR4), fg = as4(g, in_or(g, n, "fg", z4)), bg = as4(g, in_or(g, n, "bg", z4));
        V t = in_f(g, n, "mix", 1), fa = lane(g, fg, 3), ba = lane(g, bg, 3), q;
        if (IS("in")) q = mul(g, fg, ba);
        else if (IS("mask")) q = mul(g, bg, fa);
        else if (IS("out")) q = mul(g, fg, sub(g, flt(g, 1), ba));
        else {
            q = add(g, IS("matte") ? mul(g, fg, fa) : fg, mul(g, bg, sub(g, flt(g, 1), fa)));
            if (IS("matte")) q = keep_alpha(g, q, pack(g, MV_COLOR4, fa, fa, fa, add(g, fa, mul(g, ba, sub(g, flt(g, 1), fa)))));
        }
        return lerp(g, q, bg, t);
    }
    if (IS("premult") || IS("unpremult")) {
        a = as4(g, in_or(g, n, "in", zero(g, MV_COLOR4)));
        V al = lane(g, a, 3), q = al;
        if (IS("unpremult")) q = sel(g, SPT_G_SELEQ, al, flt(g, 0), flt(g, 1), quo(g, flt(g, 1), al));
        return keep_alpha(g, mul(g, a, q), a);
    }
    if (IS("inside") || IS("outside")) {
        a = in_or(g, n, "in", z);
        b = lane(g, in_f(g, n, "mask", 0), 0);
        return mul(g, a, IS("inside") ? b : sub(g, flt(g, 1), b));
    }
    /* adjustment */
    if (IS("clamp")) return tri(g, SPT_G_CLAMP, in_f(g, n, "in", 0), in_f(g, n, "low", 0), in_f(g, n, "high", 1));
    if (IS("smoothstep") || IS("remap") || IS("range")) {
        int smo = IS("smoothstep"), ran = IS("range");
        a = ran ? in_or(g, n, "in", z) : in_f(g, n, "in", 0);
        V lo = in_f(g, n, smo ? "low" : "inlow", 0), hi = in_f(g, n, smo ? "high" : "inhigh", 1);
        V l = lo.n > 1 ? lo : wide(g, lo, a), h = hi.n > 1 ? hi : wide(g, hi, a);
        V d = like(sub(g, like(full(g, h, a.n).id, a), l).id, a), t = quo(g, sub(g, a, lo), ran ? d : nonzero(g, d));
        if (smo) return smooth(g, clamp(g, t, 0, 1));
        V ol = in_f(g, n, "outlow", 0), oh = in_f(g, n, "outhigh", 1);
        ol = ol.n == 1 ? wide(g, ol, a) : like(full(g, ol, a.n).id, a);
        oh = oh.n == 1 ? wide(g, oh, a) : like(full(g, oh, a.n).id, a);
        if (!ran) return add(g, ol, mul(g, t, sub(g, oh, ol)));
        V e = in_f(g, n, "gamma", 1);
        e = quo(g, scalar_const_like(g, 1, a), e);
        V s = sgn(g, t, scalar_const_like(g, 1, a), scalar_const_like(g, -1, a), scalar_const_like(g, 0, a));
        V r = add(g, ol, mul(g, mul(g, s, bin(g, SPT_G_POW, un(g, SPT_G_ABS, t), e)), sub(g, oh, ol)));
        V lim = tri(g, SPT_G_CLAMP, r, bin(g, SPT_G_MIN, ol, oh), bin(g, SPT_G_MAX, ol, oh));
        return sel(g, SPT_G_SELEQ, lane(g, in_f(g, n, "doclamp", 0), 0), flt(g, 0), r, lim);
    }
    if (IS("contrast")) {
        a = in_or(g, n, "in", z);
        V p = in_f(g, n, "pivot", 0.5f);
        return add(g, mul(g, sub(g, a, p), in_f(g, n, "amount", 1)), p);
    }
    if (IS("luminance")) {
        a = in_or(g, n, "in", zero(g, MV_COLOR3));
        return keep_alpha(g, wide(g, luma(g, n, a), zero(g, MV_COLOR3)), a);
    }
    if (IS("saturate")) {
        a = in_or(g, n, "in", zero(g, MV_COLOR3));
        V l = wide(g, luma(g, n, a), zero(g, MV_COLOR3)), k = lane(g, in_f(g, n, "amount", 1), 0);
        return keep_alpha(g, add(g, l, mul(g, sub(g, mk(full(g, a, 3).id, 3, MV_COLOR3), l), k)), a);
    }
    if (IS("rgbtohsv")) return hsv(g, SPT_G_RGB2HSV, in_or(g, n, "in", zero(g, MV_COLOR3)));
    if (IS("hsvtorgb")) return hsv(g, SPT_G_HSV2RGB, in_or(g, n, "in", zero(g, MV_COLOR3)));
    if (IS("hsvadjust")) {
        a = in_or(g, n, "in", z);
        V k = in_or(g, n, "amount", cvec(g, MV_VEC3, 0, 1, 1, 0)), h = mk(hsv(g, SPT_G_RGB2HSV, a).id, 3, MV_COLOR3);
        h = pack(g, MV_COLOR3, add(g, lane(g, h, 0), lane(g, k, 0)), mul(g, lane(g, h, 1), lane(g, k, 1)),
                 mul(g, lane(g, h, 2), lane(g, k, 2)), flt(g, 0));
        return keep_alpha(g, hsv(g, SPT_G_HSV2RGB, h), a);
    }
    if (IS("colorcorrect")) {
        a = in_or(g, n, "in", cvec(g, n->type, 1, 1, 1, 0));
#define F(name, d) lane(g, in_f(g, n, name, d), 0)
        V h = mk(hsv(g, SPT_G_RGB2HSV, a).id, 3, MV_COLOR3), hue = F("hue", 0), x = lane(g, h, 0);
        x = sub(g, add(g, x, hue), un(g, SPT_G_FLOOR, add(g, x, hue)));
        V rgb = hsv(g, SPT_G_HSV2RGB, pack(g, MV_COLOR3, x, lane(g, h, 1), lane(g, h, 2), flt(g, 0)));
        V lum = wide(g, dotn(g, cvec(g, MV_COLOR3, 0.2722287f, 0.6740818f, 0.0536895f, 0), rgb, 3), rgb);
        V e = bin(g, SPT_G_POW, flt(g, 2), F("exposure", 0)), lift = F("lift", 0), piv = F("contrastpivot", 0.5f);
        V q = add(g, lum, mul(g, sub(g, rgb, lum), F("saturation", 1)));
        V p = bin(g, SPT_G_POW, un(g, SPT_G_ABS, q), quo(g, flt(g, 1), F("gamma", 1)));
        q = sgn(g, q, p, sub(g, zero(g, MV_COLOR3), p), zero(g, MV_COLOR3));
        q = mul(g, add(g, mul(g, q, sub(g, flt(g, 1), lift)), lift), F("gain", 1));
        q = mul(g, add(g, mul(g, sub(g, q, piv), F("contrast", 1)), piv), e);
        return keep_alpha(g, q, a);
#undef F
    }
    /* channels */
    if (IS("separate2") || IS("separate3") || IS("separate4")) return in_or(g, n, "in", zero(g, MV_VEC3));
    if (IS("combine2") || IS("combine3") || IS("combine4")) {
        V l[4], o = flt(g, 0);
        a = in_or(g, n, "in1", o);
        b = in_or(g, n, "in2", o);
        if (c[7] == '2') {
            if (n->type == MV_VEC2 || n->type == MV_NONE) return pack(g, MV_VEC2, lane(g, a, 0), lane(g, b, 0), o, o);
            int k = 0;
            for (int i = 0; i < a.n && k < 4; i++) l[k++] = lane(g, a, i);
            for (int i = 0; i < b.n && k < 4; i++) l[k++] = lane(g, b, i);
            while (k < 4) l[k++] = o;
            return pack(g, n->type, l[0], l[1], l[2], l[3]);
        }
        l[2] = lane(g, in_or(g, n, "in3", o), 0);
        l[3] = c[7] == '4' ? lane(g, in_or(g, n, "in4", o), 0) : o;
        return pack(g, c[7] == '4' ? MV_COLOR4 : n->type == MV_VEC3 ? MV_VEC3 : MV_COLOR3, lane(g, a, 0), lane(g, b, 0), l[2], l[3]);
    }
    if (IS("extract")) return lane(g, in_or(g, n, "in", zero(g, MV_COLOR3)), (int)(in_static(g, n, "index", 0) + 0.5f) & 3);
    if (IS("swizzle")) return channels(g, in_or(g, n, "in", z), in_string(n, "channels", NULL), n->type);
    if (IS("convert") || !strncmp(c, "convert_", 8)) {
        a = in_or(g, n, "in", zero(g, MV_COLOR3));
        if (n->type == MV_NONE) return a;
        if (a.n == 1) return wide(g, a, z);
        V l[4];
        for (int i = 0; i < 4; i++) l[i] = i < a.n ? lane(g, a, i) : flt(g, i == 3 ? 1 : 0);
        return pack(g, n->type, l[0], l[1], l[2], l[3]);
    }
    if (IS("mincomponent") || IS("maxcomponent")) {
        a = in_or(g, n, "in", zero(g, MV_COLOR3));
        V q = lane(g, a, 0);
        for (int i = 1; i < a.n; i++) q = bin(g, c[1] == 'i' ? SPT_G_MIN : SPT_G_MAX, q, lane(g, a, i));
        return q;
    }
    /* conditionals */
    if (IS("ifgreater") || IS("ifgreatereq") || IS("ifequal")) {
        uint32_t op = IS("ifgreater") ? SPT_G_SELGT : IS("ifequal") ? SPT_G_SELEQ : SPT_G_SELGE;
        a = to_float(g, in_f(g, n, "value1", 0));
        b = to_float(g, in_f(g, n, "value2", 0));
        if (n->type == MV_BOOL) return mk(sel(g, op, a, b, flt(g, 1), flt(g, 0)).id, 1, MV_BOOL);
        return sel(g, op, a, b, in_or(g, n, "in1", z), in_or(g, n, "in2", z));
    }
    if (IS("switch")) {
        a = to_float(g, in_f(g, n, "which", 0));
        V r = in_or(g, n, "in1", z);
        for (int k = 1; k < 10; k++) {
            char nm[8];
            snprintf(nm, sizeof nm, "in%d", k + 1);
            r = sel(g, SPT_G_SELGE, a, flt(g, (float)k), in_or(g, n, nm, z), r);
        }
        return r;
    }
    if (IS("and") || IS("or") || IS("xor") || IS("not")) {
        V t = flt(g, 1), f = flt(g, 0);
        a = sel(g, SPT_G_SELEQ, to_float(g, in_f(g, n, IS("not") ? "in" : "in1", 0)), f, f, t);
        if (IS("not")) return sub(g, t, a);
        b = sel(g, SPT_G_SELEQ, to_float(g, in_f(g, n, "in2", 0)), f, f, t);
        return IS("and") ? mul(g, a, b) : IS("or") ? bin(g, SPT_G_MAX, a, b) : un(g, SPT_G_ABS, sub(g, a, b));
    }
    /* procedural */
    if (IS("noise2d")) return noise(g, SPT_G_NOISE2, tc(g, n), in_f(g, n, "amplitude", 1), in_f(g, n, "pivot", 0), n->type);
    if (IS("noise3d")) return noise(g, SPT_G_NOISE3, pos(g, n), in_f(g, n, "amplitude", 1), in_f(g, n, "pivot", 0), n->type);
    if (IS("fractal2d") || IS("fractal3d")) {
        int d3 = c[7] == '3', w = z.n;
        a = d3 ? pos(g, n) : tc(g, n);
        V amp = in_f(g, n, "amplitude", 1);
        V r = like(op4(g, d3 ? SPT_G_FRACT3 : SPT_G_FRACT2, (uint32_t)w, 0, 0, full(g, a, d3 ? 3 : 2),
                       (S){in_f(g, n, "octaves", 3).id, 0}, (S){in_f(g, n, "lacunarity", 2).id, 0},
                       (S){in_f(g, n, "diminish", 0.5f).id, 0}), z);
        return mul(g, r, w == 1 ? lane(g, amp, 0) : amp);
    }
    if (IS("cellnoise2d")) return mk(op4(g, SPT_G_CELL2, 0, 0, 0, full(g, tc(g, n), 2), NOSRC, NOSRC, NOSRC), 1, MV_FLOAT);
    if (IS("cellnoise3d")) {
        V r = mk(op4(g, SPT_G_CELL3, 0, 0, 0, full(g, pos(g, n), 3), NOSRC, NOSRC, NOSRC), 1, MV_FLOAT);
        return n->type == MV_FLOAT ? r : wide(g, r, zero(g, MV_COLOR3));
    }
    if (IS("worleynoise2d") || IS("worleynoise3d")) {
        int d3 = c[11] == '3', w = z.n > 3 ? 3 : z.n;
        uint32_t ext = (uint32_t)w | (in_static(g, n, "style", 0) == 1.0f ? 16u : 0u) | (d3 ? 32u : 0u);
        return like(op4(g, SPT_G_WORLEY, ext, 0, 0, full(g, d3 ? pos(g, n) : tc(g, n), d3 ? 3 : 2),
                        (S){in_f(g, n, "jitter", 1).id, 0}, NOSRC, NOSRC), z);
    }
    if (IS("unifiednoise2d") || IS("unifiednoise3d")) {
        const int d3 = c[12] == '3', kind = (int)in_static(g, n, "type", 0), w = d3 ? 3 : 2;
        MtlxType ty = d3 ? MV_VEC3 : MV_VEC2;
        V one = cvec(g, ty, 1, 1, d3, 0), jit = lane(g, in_f(g, n, "jitter", 1), 0), jp, q;
        a = mk(full(g, d3 ? pos(g, n) : tc(g, n), w).id, w, ty);
        a = add(g, mul(g, a, mk(full(g, in_or(g, n, "freq", one), w).id, w, ty)),
                mk(full(g, in_or(g, n, "offset", zero(g, ty)), w).id, w, ty));
        V angle = mul(g, sub(g, jit, flt(g, 1)), flt(g, 90000.0f));
        if (d3) { /* turned about an axis */
            V axis = normalize(g, cvec(g, MV_VEC3, 0.1f, 1, 0, 0)), rad = quo(g, mul(g, angle, flt(g, (float)MTLX_PI)), flt(g, 180));
            V cs = un(g, SPT_G_COS, rad), sn = un(g, SPT_G_SIN, rad);
            V cr = mk(op4(g, SPT_G_CROSS, 0, 0, 0, (S){axis.id, 0}, (S){a.id, 0}, NOSRC, NOSRC), 3, MV_VEC3);
            jp = add(g, add(g, mul(g, a, cs), mul(g, cr, sn)), mul(g, axis, mul(g, dotn(g, axis, a, 3), sub(g, flt(g, 1), cs))));
        } else jp = turn2(g, a, angle, 1);
        if (kind == 1) q = mk(op4(g, d3 ? SPT_G_CELL3 : SPT_G_CELL2, 0, 0, 0, (S){jp.id, 0}, NOSRC, NOSRC, NOSRC), 1, MV_FLOAT);
        else if (kind == 2)
            q = mk(op4(g, SPT_G_WORLEY, 1u | (in_static(g, n, "style", 0) == 1.0f ? 16u : 0u) | (d3 ? 32u : 0u), 0, 0,
                       (S){a.id, 0}, (S){jit.id, 0}, NOSRC, NOSRC), 1, MV_FLOAT);
        else if (kind == 3) {
            V p = d3 ? jp : pack(g, MV_VEC3, lane(g, a, 0), lane(g, a, 1), angle, flt(g, 0));
            q = mk(op4(g, SPT_G_FRACT3, 1, 0, 0, (S){p.id, 0}, (S){in_f(g, n, "octaves", 3).id, 0},
                       (S){in_f(g, n, "lacunarity", 2).id, 0}, (S){in_f(g, n, "diminish", 0.5f).id, 0}), 1, MV_FLOAT);
        } else {
            q = mk(op4(g, d3 ? SPT_G_NOISE3 : SPT_G_NOISE2, 1, 0, 0, (S){jp.id, 0}, NOSRC, NOSRC, NOSRC), 1, MV_FLOAT);
            q = add(g, mul(g, flt(g, 0.5f), q), flt(g, 0.5f));
        }
        V lo = lane(g, in_f(g, n, "outmin", 0), 0), hi = lane(g, in_f(g, n, "outmax", 1), 0);
        q = add(g, lo, mul(g, q, sub(g, hi, lo)));
        V lim = tri(g, SPT_G_CLAMP, q, bin(g, SPT_G_MIN, lo, hi), bin(g, SPT_G_MAX, lo, hi));
        return sel(g, SPT_G_SELEQ, lane(g, in_f(g, n, "clampoutput", 1), 0), flt(g, 0), q, lim);
    }
    if (IS("ramplr") || IS("ramptb")) {
        int lr = IS("ramplr");
        a = in_or(g, n, lr ? "valuer" : "valuet", z);
        b = in_or(g, n, lr ? "valuel" : "valueb", z);
        return mixv(g, a, b, clamp(g, lane(g, tc(g, n), lr ? 0 : 1), 0, 1));
    }
    if (IS("splitlr") || IS("splittb")) {
        int lr = IS("splitlr");
        return sel(g, SPT_G_SELGT, lane(g, in_f(g, n, "center", 0.5f), 0), lane(g, tc(g, n), lr ? 0 : 1),
                   in_or(g, n, lr ? "valuel" : "valueb", z), in_or(g, n, lr ? "valuer" : "valuet", z));
    }
    if (IS("ramp4")) {
        V t = tc(g, n), u = clamp(g, lane(g, t, 0), 0, 1), v = clamp(g, lane(g, t, 1), 0, 1);
        return mixv(g, mixv(g, in_or(g, n, "valuetr", z), in_or(g, n, "valuetl", z), u),
                    mixv(g, in_or(g, n, "valuebr", z), in_or(g, n, "valuebl", z), u), v);
    }
    if (IS("ramp")) {
        V t = tc(g, n), x = lane(g, t, 0), dx = sub(g, x, flt(g, 0.5f)), dy = sub(g, lane(g, t, 1), flt(g, 0.5f));
        int kind = (int)in_static(g, n, "type", 0), interp = (int)in_static(g, n, "interpolation", 1);
        int count = (int)in_static(g, n, "num_intervals", 2);
        count = count < 2 ? 2 : count > 10 ? 10 : count;
        if (kind == 1) x = add(g, quo(g, bin(g, SPT_G_ATAN2, dy, dx), flt(g, 2 * (float)MTLX_PI)), flt(g, 0.5f));
        if (kind == 2) x = mul(g, un(g, SPT_G_SQRT, add(g, mul(g, dx, dx), mul(g, dy, dy))), flt(g, 1.41421356f));
        if (kind == 3) x = mul(g, flt(g, 2), bin(g, SPT_G_MAX, un(g, SPT_G_ABS, dx), un(g, SPT_G_ABS, dy)));
        V r = as4(g, in_or(g, n, "color1", zero(g, MV_COLOR4)));
        for (int k = 1; k < count; k++) {
            char lo[16], hi[16], col[16];
            snprintf(lo, sizeof lo, "interval%d", k);
            snprintf(hi, sizeof hi, "interval%d", k + 1);
            snprintf(col, sizeof col, "color%d", k + 1);
            r = ramp_step(g, r, x, lane(g, in_f(g, n, lo, k == 1 ? 0 : 1), 0), lane(g, in_f(g, n, hi, 1), 0),
                          as4(g, in_or(g, n, col, zero(g, MV_COLOR4))), interp);
        }
        return r;
    }
    if (IS("checkerboard")) {
        V t = in_or(g, n, "uvtiling", cvec(g, MV_VEC2, 8, 8, 0, 0)), o = in_or(g, n, "uvoffset", zero(g, MV_VEC2)), p = tc(g, n);
        V ix = un(g, SPT_G_FLOOR, sub(g, mul(g, lane(g, p, 0), lane(g, t, 0)), lane(g, o, 0)));
        V iy = un(g, SPT_G_FLOOR, sub(g, mul(g, lane(g, p, 1), lane(g, t, 1)), lane(g, o, 1)));
        V s = add(g, ix, iy), q = sub(g, s, mul(g, flt(g, 2), un(g, SPT_G_FLOOR, quo(g, s, flt(g, 2)))));
        return sel(g, SPT_G_SELEQ, q, flt(g, 0), in_or(g, n, "color2", zero(g, MV_COLOR3)),
                   in_or(g, n, "color1", cvec(g, MV_COLOR3, 1, 1, 1, 0)));
    }
#undef IS
    fail(g, "this node is not supported");
    return z;
}

static V node(SptGraph *g, int id) {
    if (g->state[id] == 2) return g->memo[id];
    const MtlxNode *n = &g->doc->nodes[id], *outer = g->at;
    V r = zero(g, MV_FLOAT);
    g->at = n;
    if (g->state[id] == 1) fail(g, "the graph has a cycle here");
    else if (ncomp(n->type) > 4) fail(g, "matrices are not supported");
    else if (!g->err[0]) {
        g->state[id] = 1;
        r = compile(g, n);
        g->state[id] = 2;
        g->memo[id] = r;
    }
    g->at = outer;
    return r;
}

/* ---- results ------------------------------------------------------------------------- */
/* n lanes to record[slot]: into rec0 when constant */
static void put(SptGraph *g, float *rec, int slot, V v, int n) {
    if (g->part) { g->part[slot] = (Cap){v, n, 0}; return; }
    if (is_const(g, v.id)) { memcpy(rec + slot, cval(g, v), (size_t)n * sizeof(float)); return; }
    op4(g, SPT_G_OUT, (uint32_t)n, (uint32_t)slot, 0, full(g, v, n), NOSRC, NOSRC, NOSRC);
}
static void put_rgb(SptGraph *g, int slot, V v) {
    if (g->part) { g->part[slot] = (Cap){v, 3, 1}; return; }
    if (g->uplift < 0) g->uplift = 0; /* the rows are the pool's first constants */
    op4(g, SPT_G_OUTRGB, (uint32_t)slot, 0, 0, (S){to_v3(g, v, MV_COLOR3).id, 0}, NOSRC, NOSRC, NOSRC);
}
static void put_table_limit(SptGraph *g, int slot, const SpVar *s, float hi) {
    g->tab = (float *)realloc(g->tab, (size_t)(g->ntab + 1) * SPT_NB * sizeof(float));
    for (int b = 0; b < SPT_NB; b++)
        g->tab[g->ntab * SPT_NB + b] = spv_eval(s, SPT_LAMBDA0 + SPT_DLAMBDA * (float)b, 0.0f, hi);
    op4(g, SPT_G_OUTTAB, (uint32_t)slot, (uint32_t)(g->ntab++ * SPT_NB), 0, NOSRC, NOSRC, NOSRC, NOSRC);
}

static void put_table(SptGraph *g, int slot, const SpVar *s) {
    put_table_limit(g,slot,s,1.0f);
}

static void coefficients(SptGraph *g, SptMaterial *m, const SpVar *a, const SpVar *s) {
    m->rec0[SPT_GR_TSCAT] = SPT_DIRECT_SIGMA;
    m->rec0[SPT_GR_TDEPTH] = 1.0f;
    g->flags |= SPT_GF_GLASS;
    put_table_limit(g,SPT_GR_TRANSC,a,1e30f);
    put_table_limit(g,SPT_GR_SCATC,s,1e30f);
}

int spt_graph_coefficients(SptGraph *g, SptMaterial *m, const char *absorb, const char *scatter,
                           char *err, size_t errlen) {
    SpVar a, s;
    SpvReport rep;
    if (spv_parse(absorb ? absorb : "0",0,spv_default_budget(),&a,&rep,err,errlen) ||
        spv_parse(scatter ? scatter : "0",0,spv_default_budget(),&s,&rep,err,errlen)) return 0;
    coefficients(g,m,&a,&s);
    return 1;
}

int spt_graph_node(SptGraph *g, int id, SptMaterial *m, char *err, size_t errlen) {
    if (mdim(g->doc->nodes[id].type)) {
        M a = matrix_node(g, id);
        for (int i = 0; i < a.dim && !g->err[0]; i++)
            op4(g, SPT_G_OUT, (uint32_t)a.dim, (uint32_t)(i * a.dim), 0, (S){a.c[i].id, 0}, NOSRC, NOSRC, NOSRC);
        return spt_graph_finish(g, m, err, errlen);
    }
    V v = node(g, id);
    if (!g->err[0]) op4(g, SPT_G_OUT, 4u, 0u, 0, full(g, v, 4), NOSRC, NOSRC, NOSRC);
    return spt_graph_finish(g, m, err, errlen);
}

int spt_graph_map(SptGraph *g, const char *file, int slot, float scale, float lo, float hi, char *err, size_t errlen) {
    const Img *m = image(g, file, 0, 0);
    if (!m) { snprintf(err, errlen, "%s", g->err[0] ? g->err : "cannot read the image"); return 0; }
    V t = tex(g, m, 0u, uv(g), zero(g, MV_COLOR3));
    if (slot >= SPT_LB_FILM && slot < SPT_LB_N) g->flags |= SPT_GF_FILM;
    t = clamp(g, mul(g, lane(g, t, 0), flt(g, scale)), lo, hi);
    op4(g, SPT_G_OUT, 1u, (uint32_t)slot, 0, (S){t.id, 0}, NOSRC, NOSRC, NOSRC);
    return 1;
}
/* Emit one real output so that even an otherwise constant MTL stack
 * gets a full hit record on both the camera and light paths. */
void spt_graph_stack(SptGraph *g, const float *rec) {
    g->flags |= SPT_GF_STACK;
    op4(g, SPT_G_OUT, 1u, SPT_GR_STACK, 0, (S){flt(g,rec[SPT_GR_STACK]).id,0}, NOSRC,NOSRC,NOSRC);
}
int spt_graph_map_normal(SptGraph *g, const char *file, char *err, size_t errlen) {
    const Img *m = image(g, file, 0, 0);
    if (!m) { snprintf(err, errlen, "%s", g->err[0] ? g->err : "cannot read the image"); return 0; }
    V t = tex(g, m, 0u, uv(g), zero(g, MV_COLOR3));
    int id = op4(g, SPT_G_NORMALMAP, 0, 0, 0, (S){t.id, 0}, (S){flt(g, 1).id, 0}, NOSRC, NOSRC);
    op4(g, SPT_G_OUT, 3u, SPT_GR_NORMAL, 0, (S){id, 0}, NOSRC, NOSRC, NOSRC);
    g->flags |= SPT_GF_NORMAL;
    return 1;
}

/* ---- registers -------------------------------------------------------------------------- */
static uint32_t pool(SptGraph *g, const float c[4]) {
    for (int i = 0; i < g->nk; i++)
        if (!memcmp(g->K + 4 * i, c, 16)) return (uint32_t)i;
    if (g->nk == g->capk) {
        g->capk = g->capk ? 2 * g->capk : 64;
        g->K = (float *)realloc(g->K, (size_t)g->capk * 16);
    }
    memcpy(g->K + 4 * g->nk, c, 16);
    return (uint32_t)g->nk++;
}

int spt_graph_finish(SptGraph *g, SptMaterial *m, char *err, size_t errlen) {
    if (g->uplift == 0) /* first, so distinct rows get indices 0..7 */
        for (int k = 0; k < 8; k++) {
            float r[4] = {SP_UPLIFT[k][0], SP_UPLIFT[k][1], SP_UPLIFT[k][2], 0.0f};
            pool(g, r);
        }
    for (int i = 0; i < g->nv; i++) g->v[i].last = -1, g->v[i].reg = -1;
    int used = 0;
    for (int i = g->nv - 1; i >= 0; i--) { /* what the results need, and where it is last read */
        Val *v = &g->v[i];
        if (v->op == OP_CONST || (v->last < 0 && v->op < SPT_G_OUT)) continue;
        used++;
        for (int k = 0; k < v->nsrc; k++)
            if (v->src[k] >= 0 && g->v[v->src[k]].last < 0) g->v[v->src[k]].last = i;
    }
    /* does the absorption depend on the hit? From geometry or a texture to the three outputs */
    unsigned char *vary = (unsigned char *)calloc((size_t)g->nv + 1, 1);
    for (int i = 0; i < g->nv; i++) {
        const Val *v = &g->v[i];
        int w = v->op == SPT_G_GEOM || v->op == SPT_G_TEX || v->op == SPT_G_TEXS;
        for (int k = 0; k < v->nsrc; k++) w |= v->src[k] >= 0 && vary && vary[v->src[k]];
        if (vary) vary[i] = (unsigned char)w;
        if (!w && vary) continue;
        const int at = v->op == SPT_G_OUT ? (int)v->imm
                     : v->op == SPT_G_OUTRGB || v->op == SPT_G_OUTS8 ? (int)v->ext : -1;
        const int n = v->op == SPT_G_OUT ? (int)v->ext : 3;
        if (at >= 0 && ((at < (int)SPT_GR_TRANSC + 3 && at + n > (int)SPT_GR_TRANSC) ||
                        (at <= (int)SPT_GR_TDEPTH && at + n > (int)SPT_GR_TDEPTH) ||
                        (at < (int)SPT_GR_SCATC + 3 && at + n > (int)SPT_GR_SCATC) ||
                        (at <= (int)SPT_GR_TSCAT && at + n > (int)SPT_GR_TSCAT)))
            g->flags |= SPT_GF_VARY;
    }
    free(vary);
    g->code = (uint32_t *)malloc((size_t)(used + 1) * 16);
    g->ncode = 0;
    uint32_t busy = 0u;
    for (int i = 0; i < g->nv && !g->err[0]; i++) {
        Val *v = &g->v[i];
        if (v->op == OP_CONST || (v->last < 0 && v->op < SPT_G_OUT)) continue;
        uint32_t s[4] = {0, 0, 0, 0}, *w = g->code + 4 * g->ncode++;
        for (int k = 0; k < v->nsrc; k++) {
            if (v->src[k] < 0) continue;
            const Val *q = &g->v[v->src[k]];
            s[k] = q->op == OP_CONST ? SPT_GS_CONST | pool(g, q->c) : (uint32_t)q->reg;
            if (v->splat[k]) s[k] |= SPT_GS_X;
        }
        for (int k = 0; k < v->nsrc; k++) { /* a register read for the last time may be written */
            if (v->src[k] < 0) continue;
            const Val *q = &g->v[v->src[k]];
            if (q->op != OP_CONST && q->last == i) busy &= ~((q->op == SPT_G_TEXS ? 3u : 1u) << q->reg);
        }
        if (v->op < SPT_G_OUT) {
            uint32_t need = v->op == SPT_G_TEXS ? 3u : 1u;
            int r = 0;
            while (r < SPT_G_NREG && ((busy >> r & need) || (need == 3u && r == SPT_G_NREG - 1))) r++;
            if (r == SPT_G_NREG) { g->at = NULL; fail(g, "the graph needs more than %d registers", SPT_G_NREG); break; }
            v->reg = r;
            busy |= need << r;
        }
        w[0] = v->op | (uint32_t)(v->reg < 0 ? 0 : v->reg) << 8 | v->ext << 16;
        w[1] = s[0] | s[1] << 16;
        w[2] = v->op == SPT_G_TEX || v->op == SPT_G_TEXS ? v->w2 : s[2] | s[3] << 16;
        w[3] = v->imm;
        if (v->op == SPT_G_OUTS8) w[1] = s[0] | (s[0] + 1u) << 16;
    }
    if (g->nk > (int)SPT_GS_INDEX) { g->at = NULL; fail(g, "the graph needs too many constants"); }
    if (g->err[0]) { snprintf(err, errlen, "%s", g->err); return 0; }
    m->ncode = (size_t)g->ncode;
    m->code = (uint32_t *)malloc((m->ncode + 1) * 16);
    memcpy(m->code, g->code, m->ncode * 16);
    m->nconst = (size_t)g->nk;
    m->consts = (float *)malloc((m->nconst + 1) * 16);
    memcpy(m->consts, g->K, m->nconst * 16);
    m->ntab = (size_t)g->ntab * SPT_NB;
    m->tabs = (float *)malloc((m->ntab + 1) * sizeof(float));
    if (m->ntab) memcpy(m->tabs, g->tab, m->ntab * sizeof(float));
    m->g_flags = g->flags;
    m->has_lb = 1;
    return 1;
}

void spt_graph_dump(const SptGraph *g, const char *name, FILE *f) {
    /* value graph: "v id op ext imm w2 src..." with -1 for none and splats as id:x */
    fprintf(f, "program %s\n", name);
    for (int i = 0; i < g->nv; i++) {
        const Val *v = &g->v[i];
        if (v->op == OP_CONST) {
            uint32_t b[4];
            memcpy(b, v->c, 16);
            fprintf(f, "c %d %u %u %u %u\n", i, b[0], b[1], b[2], b[3]);
            continue;
        }
        fprintf(f, "v %d %u %u %u %u", i, v->op, v->ext, v->imm, v->w2);
        for (int k = 0; k < 4; k++) fprintf(f, " %d%s", k < v->nsrc ? v->src[k] : -1, k < v->nsrc && v->splat[k] ? "x" : "");
        fprintf(f, "\n");
    }
    for (int i = 0; i < g->nk; i++) {
        uint32_t b[4];
        memcpy(b, g->K + 4 * i, 16);
        fprintf(f, "k %u %u %u %u\n", b[0], b[1], b[2], b[3]);
    }
    for (int i = 0; i < g->ncode; i++)
        fprintf(f, "i %u %u %u %u\n", g->code[4 * i], g->code[4 * i + 1], g->code[4 * i + 2], g->code[4 * i + 3]);
}

/* ---- surfaces ---------------------------------------------------------------------------- */
#include "../mtlxrender/dispersion.h"
#include "../mtlxrender/spectral_color.h"

/* Inputs of the RGB surface models as LightBSDF parameters, as mtlx_eval_surface
 * and spec_surface_from_rgb read them. alt: a second name for the input. */
enum { ZERO = -1, EMIT = -2, DROP = -3, OPAQUE = -4, GLOSS = -5, THIN = -6, ABBE = -7, DISP = -8, FILMW = -9, FILMT = -10, FILMI = -11, PHASE = -12 };
/* slot: must be 0, emission, ignored, must be 1, 1 - roughness, thin walls, Abbe number and its scale */
typedef struct { const char *cat, *name, *alt; int slot; float def; } SurfIn;
static const SurfIn surf_in[] = {
#define BOTH(cat) \
    {cat, "base_weight", 0, SPT_GR_BASEW, 1}, {cat, "base_color", 0, SPT_GR_BASE, 0.8f}, \
    {cat, "base_metalness", 0, SPT_LB_METAL, 0}, {cat, "specular_weight", 0, SPT_LB_SPEC, 1}, \
    {cat, "specular_ior", 0, SPT_LB_IOR, 1.5f}, {cat, "transmission_weight", 0, SPT_GR_TRANS, 0}, \
    {cat, "transmission_color", 0, SPT_GR_TRANSC, 1}, {cat, "transmission_depth", 0, SPT_GR_TDEPTH, 0}, \
    {cat, "subsurface_weight", 0, SPT_GR_SSW, 0}, {cat, "subsurface_color", 0, SPT_GR_SSC, 0.8f}, \
    {cat, "coat_weight", 0, SPT_LB_COAT, 0}, {cat, "coat_color", 0, SPT_GR_COATC, 1}, \
    {cat, "coat_roughness", 0, SPT_LB_COAT_ROUGH, 0}, {cat, "coat_ior", 0, SPT_LB_COAT_IOR, 1.6f}, \
    {cat, "emission_luminance", 0, EMIT, 0}, {cat, "geometry_opacity", 0, OPAQUE, 1}, \
    {cat, "geometry_thin_walled", 0, THIN, 0}, {cat, "geometry_normal", 0, SPT_GR_NORMAL, 0}
    BOTH("open_pbr_surface"), {"open_pbr_surface", "specular_roughness", "base_roughness", SPT_LB_ROUGH, 0.3f},
    {"open_pbr_surface", "transmission_scatter", 0, SPT_GR_TSCAT, 0},
    {"open_pbr_surface", "transmission_scatter_anisotropy", 0, PHASE, 0},
    {"open_pbr_surface", "transmission_dispersion_abbe_number", 0, ABBE, 20},
    {"open_pbr_surface", "transmission_dispersion_scale", 0, DISP, 0},
    {"open_pbr_surface", "base_diffuse_roughness", 0, DROP, 0}, {"open_pbr_surface", "specular_color", 0, DROP, 1},
    {"open_pbr_surface", "fuzz_weight", 0, DROP, 0},
    {"open_pbr_surface", "thin_film_weight", 0, FILMW, 0},
    {"open_pbr_surface", "thin_film_thickness", 0, FILMT, 0.5f},
    {"open_pbr_surface", "thin_film_ior", 0, FILMI, 1.4f},
    BOTH("lightbsdf_surface"), {"lightbsdf_surface", "specular_roughness", 0, SPT_LB_ROUGH, 0.3f},
#undef BOTH
#define C "gltf_pbr"
    {C, "base_color", 0, SPT_GR_BASE, 0.8f}, {C, "metallic", 0, SPT_LB_METAL, 1}, {C, "roughness", 0, SPT_LB_ROUGH, 0.5f},
    {C, "specular", 0, SPT_LB_SPEC, 1}, {C, "ior", 0, SPT_LB_IOR, 1.5f}, {C, "transmission", 0, SPT_GR_TRANS, 0},
    {C, "attenuation_distance", 0, SPT_GR_TDEPTH, 0}, {C, "attenuation_color", 0, SPT_GR_TRANSC, 1}, {C, "dispersion", 0, ABBE, 0},
    {C, "clearcoat", 0, SPT_LB_COAT, 0}, {C, "clearcoat_roughness", 0, SPT_LB_COAT_ROUGH, 0}, {C, "normal", 0, SPT_GR_NORMAL, 0},
    {C, "sheen_color", 0, DROP, 0}, {C, "specular_color", 0, DROP, 1}, {C, "alpha", 0, OPAQUE, 1},
    {C, "iridescence", 0, FILMW, 0}, {C, "iridescence_ior", 0, FILMI, 1.3f}, {C, "iridescence_thickness", 0, FILMT, 100},
#undef C
#define C "UsdPreviewSurface"
    {C, "diffuseColor", 0, SPT_GR_BASE, 0.8f}, {C, "metallic", 0, SPT_LB_METAL, 0}, {C, "roughness", 0, SPT_LB_ROUGH, 0.5f},
    {C, "ior", 0, SPT_LB_IOR, 1.5f}, {C, "clearcoat", 0, SPT_LB_COAT, 0}, {C, "clearcoatRoughness", 0, SPT_LB_COAT_ROUGH, 0.01f},
    {C, "opacity", 0, OPAQUE, 1}, {C, "useSpecularWorkflow", 0, DROP, 0}, {C, "normal", 0, SPT_GR_NORMAL, 0},
#undef C
#define C "disney_principled"
    {C, "baseColor", 0, SPT_GR_BASE, 0.8f}, {C, "metallic", 0, SPT_LB_METAL, 0}, {C, "roughness", 0, SPT_LB_ROUGH, 0.5f},
    {C, "ior", 0, SPT_LB_IOR, 1.5f}, {C, "specTrans", 0, SPT_GR_TRANS, 0}, {C, "clearcoat", 0, SPT_LB_COAT, 0},
    {C, "clearcoatGloss", 0, GLOSS, 0.9f}, {C, "sheen", 0, DROP, 0}, {C, "subsurface", 0, SPT_GR_SSW, 0},
    {C, "normal", 0, SPT_GR_NORMAL, 0},
#undef C
#define C "standard_surface"
    {C, "base", 0, SPT_GR_BASEW, 1}, {C, "base_color", 0, SPT_GR_BASE, 0.8f}, {C, "metalness", 0, SPT_LB_METAL, 0},
    {C, "specular", 0, SPT_LB_SPEC, 1}, {C, "specular_roughness", "roughness", SPT_LB_ROUGH, 0.2f},
    {C, "specular_IOR", "specular_ior", SPT_LB_IOR, 1.5f}, {C, "transmission", 0, SPT_GR_TRANS, 0},
    {C, "transmission_color", 0, SPT_GR_TRANSC, 1}, {C, "transmission_depth", 0, SPT_GR_TDEPTH, 0},
    {C, "transmission_scatter", 0, SPT_GR_TSCAT, 0}, {C, "transmission_scatter_anisotropy", 0, PHASE, 0},
    {C, "transmission_dispersion", 0, ABBE, 0},
    {C, "transmission_extra_roughness", 0, DROP, 0},
    {C, "subsurface", 0, SPT_GR_SSW, 0}, {C, "subsurface_color", 0, SPT_GR_SSC, 0.8f}, {C, "coat", 0, SPT_LB_COAT, 0},
    {C, "coat_color", 0, SPT_GR_COATC, 1}, {C, "coat_roughness", 0, SPT_LB_COAT_ROUGH, 0.1f},
    {C, "coat_IOR", "coat_ior", SPT_LB_COAT_IOR, 1.5f}, {C, "emission", 0, EMIT, 0}, {C, "opacity", 0, OPAQUE, 1},
    {C, "normal", 0, SPT_GR_NORMAL, 0}, {C, "diffuse_roughness", 0, DROP, 0}, {C, "specular_color", 0, DROP, 1},
    {C, "specular_anisotropy", 0, DROP, 0}, {C, "coat_anisotropy", 0, DROP, 0}, {C, "sheen", 0, DROP, 0},
    {C, "thin_film_thickness", 0, FILMT, 0}, {C, "thin_film_IOR", 0, FILMI, 1.5f}, {C, "thin_walled", 0, THIN, 0}};
#undef C

static int is_col(int slot) {
    return slot == SPT_GR_BASE || slot == SPT_GR_COATC || slot == SPT_GR_SSC || slot == SPT_GR_TRANSC;
}
static int present(const SptGraph *g, V v) { return !is_const(g, v.id) || cval(g, v)[0] != 0.0f; }
static void put_normal(SptGraph *g, float *rec, const MtlxInput *in) {
    if (!in || in->src_node < 0) return;
    V v = to_v3(g, node(g, in->src_node), MV_VEC3);
    put(g, rec, SPT_GR_NORMAL, v, 3);
    g->flags |= SPT_GF_NORMAL;
}
static int emission(SptMaterial *m, const float tab[SPT_NB]) {
    m->ke.w = m->ke.h = 1;
    m->ke.data = (float *)malloc(SPT_NB * sizeof(float));
    memcpy(m->ke.data, tab, SPT_NB * sizeof(float));
    m->emissive = 1;
    return 1;
}
/* The graph writes the emission, as a factor of tab at the path's wavelengths and
 * a strength. spt_emit_mean estimates each triangle's share when lights are
 * chosen, and spt_k_emit runs the graph at the sampled point. */
static void varying_emission(SptGraph *g, SptMaterial *m, const float tab[SPT_NB]) {
    emission(m, tab);
    m->emissive = 0;
    g->flags |= SPT_GF_EMIT;
}
static float bin_nm(int b) { return SPT_LAMBDA0 + SPT_DLAMBDA * (float)b; }

/* RGB radiance col * emit under D65. */
/* Temperature of a blackbody node connected straight to an input, if it does not vary; else 0. */
static float planck_input(SptGraph *g, const MtlxNode *n, const char *name) {
    const MtlxInput *in = n ? find(n, name) : NULL;
    if (!in || in->src_node < 0 || (in->channels && in->channels[0]) || strcmp(g->doc->nodes[in->src_node].category, "blackbody")) return 0.0f;
    V k = to_float(g, in_f(g, &g->doc->nodes[in->src_node], "temperature", 5000.0f));
    return is_const(g, k.id) ? fminf(fmaxf(cval(g, k)[0], 800.0f), 25000.0f) : 0.0f;
}
/* kelvin > 0: col stands for a blackbody, whose own spectrum is used, at the same luminance. */
static void light_colour(SptGraph *g, SptMaterial *m, V col, V emit, float kelvin) {
    if (g->part) { g->emit = mul(g, col.n == 1 ? wide(g, col, zero(g, MV_COLOR3)) : col, emit); return; }
    float *rec = m->rec0;
    float c[3], peak = 0.0f, s8[8], t[SPT_NB], k = sc_illum_scale(kelvin > 0.0f ? SC_BB : SC_D65, kelvin);
    if (kelvin > 0.0f) {
        for (int b = 0; b < SPT_NB; b++) t[b] = k * sc_illum(SC_BB, kelvin, bin_nm(b));
        if (is_const(g, emit.id)) {
            if (!(cval(g, emit)[0] > 0.0f)) return;
            for (int b = 0; b < SPT_NB; b++) t[b] *= cval(g, emit)[0];
            emission(m, t);
            return;
        }
        put(g, rec, SPT_GR_EMITS, bin(g, SPT_G_MAX, emit, flt(g, 0)), 1);
        for (int i = 0; i < 3; i++) rec[SPT_GR_EMIT + i] = 1.0f;
        varying_emission(g, m, t);
        return;
    }
    if (!is_const(g, col.id) || !is_const(g, emit.id)) {
        const float *q = cval(g, col);
        if (!present(g, emit) || (is_const(g, col.id) && q[0] <= 0.0f && (col.n == 1 || (q[1] <= 0.0f && q[2] <= 0.0f)))) return;
        V e = bin(g, SPT_G_MAX, mul(g, col.n == 1 ? wide(g, col, zero(g, MV_COLOR3)) : col, emit), flt(g, 0));
        V p = bin(g, SPT_G_MAX, bin(g, SPT_G_MAX, lane(g, e, 0), lane(g, e, 1)), lane(g, e, 2));
        put(g, rec, SPT_GR_EMITS, p, 1);
        put_rgb(g, SPT_GR_EMIT, divz(g, e, p));
        for (int b = 0; b < SPT_NB; b++) t[b] = k * sc_illum(SC_D65, 0.0f, bin_nm(b));
        varying_emission(g, m, t);
        return;
    }
    for (int i = 0; i < 3; i++) { c[i] = fmaxf(cval(g, col)[col.n == 1 ? 0 : i] * cval(g, emit)[0], 0.0f); peak = fmaxf(peak, c[i]); }
    if (!(peak > 0.0f)) return;
    for (int i = 0; i < 3; i++) c[i] /= peak;
    sp_s8_from_rgb(c, s8);
    for (int b = 0; b < SPT_NB; b++) t[b] = peak * k * sc_illum(SC_D65, 0.0f, bin_nm(b)) * sp_s8_eval(s8, bin_nm(b), 0.0f, 1.0f);
    emission(m, t);
}

static void rgb_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m) {
    float *rec = m->rec0;
    const char *cat = n->category;
    const int gltf = !strcmp(cat, "gltf_pbr"), usd = !strcmp(cat, "UsdPreviewSurface");
    int known = 0;
    static const int cslot[3] = {SPT_GR_SSC, SPT_GR_COATC, SPT_GR_TRANSC};
    V colour[3], weight[3], ior = flt(g, 1.5f), tdepth = flt(g, 0.0f), tscat = tdepth; /* subsurface, coat, transmission */
    colour[0] = flt(g, 0.8f);
    colour[1] = colour[2] = flt(g, 1.0f);
    weight[0] = weight[1] = weight[2] = flt(g, 0.0f);
    float abbe = 0.0f, disp = 1.0f, phase = 0.0f;
    int thin = 0, scatters = 0;
    /* OpenPBR: weight and micrometres; standard_surface: nanometres, no weight; glTF: weight and nanometres */
    const int pbr = !strcmp(cat, "open_pbr_surface");
    V filmw = flt(g, pbr || gltf ? 0.0f : 1.0f), filmt = flt(g, 0), filmi = flt(g, 1.5f);
    char dropped[256] = "";
    V emit = flt(g, gltf || usd ? 1.0f : 0.0f);
    rec[SPT_GR_BASEW] = 1.0f;
    rec[SPT_LB_SPEC] = 1.0f;
    rec[SPT_LB_COAT_IOR] = 1.5f;
    for (int k = 0; k < 3; k++) rec[SPT_GR_COATC + k] = 1.0f;
    for (size_t i = 0; i < sizeof surf_in / sizeof surf_in[0]; i++) {
        const SurfIn *e = &surf_in[i];
        if (strcmp(e->cat, cat)) continue;
        known = 1;
        const MtlxInput *in = find(n, e->name);
        if (!in && e->alt) in = find(n, e->alt);
        if (e->slot == SPT_GR_NORMAL) { put_normal(g, rec, in); continue; }
        if (is_col(e->slot)) {
            V v = in ? input(g, in) : flt(g, e->def);
            if (e->slot == SPT_GR_BASE) put_rgb(g, SPT_GR_BASE, v);
            else for (int k = 0; k < 3; k++) if (e->slot == cslot[k]) colour[k] = v;
            continue;
        }
        if (e->slot == SPT_GR_TSCAT) {
            if (!in) continue;
            V v = to_v3(g, input(g, in), MV_COLOR3);
            scatters = !is_const(g, v.id) || cval(g, v)[0] > 0.0f || cval(g, v)[1] > 0.0f || cval(g, v)[2] > 0.0f;
            tscat = clamp(g, v, 0.0f, 1.0f);
            continue;
        }
        V v = in ? to_float(g, input(g, in)) : flt(g, e->def);
        if (e->slot == FILMW) { filmw = clamp(g, v, 0, 1); continue; }
        if (e->slot == FILMI) { filmi = clamp(g, v, 1, 3); continue; }
        if (e->slot == FILMT) {
            filmt = clamp(g, pbr ? mul(g, v, flt(g, 1000)) : v, 0, 1e5f);
            continue;
        }
        if (e->slot == SPT_GR_TDEPTH) { tdepth = v; continue; }
        if (e->slot == SPT_LB_IOR) ior = v;
        if (e->slot >= 0 || e->slot == GLOSS) {
            int slot = e->slot;
            if (slot == GLOSS) { v = sub(g, flt(g, 1), v); slot = SPT_LB_COAT_ROUGH; }
            if (slot == SPT_LB_ROUGH || slot == SPT_LB_COAT_ROUGH) v = clamp(g, v, 0.01f, 1.0f);
            if (slot == SPT_LB_METAL) v = clamp(g, v, 0.0f, 1.0f);
            if (slot == SPT_GR_SSW) weight[0] = v;
            if (slot == SPT_LB_COAT) weight[1] = v;
            if (slot == SPT_GR_TRANS) weight[2] = v;
            put(g, rec, slot, v, 1);
            continue;
        }
        int fixed = is_const(g, v.id);
        float x = fixed ? cval(g, v)[0] : e->def;
        if (e->slot == EMIT) {
            emit = v;
        } else if (e->slot == THIN || e->slot == ABBE || e->slot == DISP || e->slot == PHASE) {
            if (!fixed && (e->slot == PHASE || gltf)) {
                size_t k = strlen(dropped);
                snprintf(dropped + k, sizeof dropped - k, " %s", e->name);
                continue;
            }
            if (!fixed) fail(g, "input '%s' must be constant", e->name);
            if (e->slot == THIN) thin = x != 0.0f;
            else if (e->slot == ABBE) abbe = x;
            else if (e->slot == PHASE) phase = x;
            else disp = x;
        } else if ((e->slot == DROP || e->slot == OPAQUE) && (!fixed || x != e->def)) {
            size_t k = strlen(dropped);
            snprintf(dropped + k, sizeof dropped - k, " %s", e->name);
        }
    }
    if (gltf) {
        if (abbe > 0.0f) abbe = 20.0f / abbe; /* KHR_materials_dispersion */
        if (!present(g, tdepth)) colour[2] = flt(g, 1.0f); /* its colour is that of a distance, never of the surface */
    }
    for (int k = 0; k < 3; k++) /* a layer that is absent everywhere needs no colour */
        if (present(g, weight[k])) put_rgb(g, cslot[k], colour[k]);
    if (present(g, filmw) && present(g, filmt) &&
        (g->part || !is_const(g, filmw.id) || !is_const(g, filmt.id) || !is_const(g, filmi.id)))
        g->flags |= SPT_GF_FILM;
    put(g, rec, SPT_LB_FILM, filmw, 1);
    put(g, rec, SPT_LB_FILM + 1, filmi, 1);
    put(g, rec, SPT_LB_FILM + 2, filmt, 1);
    if (present(g, weight[2])) {
        g->flags |= SPT_GF_GLASS | (thin ? SPT_GF_THIN : 0u);
        put(g, rec, SPT_GR_TDEPTH, tdepth, 1);
        if (!thin && scatters && present(g, tdepth)) { /* OpenPBR's shift of a negative absorption */
            V over = add(g, tscat, un(g, SPT_G_LOG, clamp(g, to_v3(g, colour[2], MV_COLOR3), 0.001f, 1.0f)));
            over = bin(g, SPT_G_MAX, bin(g, SPT_G_MAX, lane(g, over, 0), lane(g, over, 1)), lane(g, over, 2));
            put(g, rec, SPT_GR_TSCAT, bin(g, SPT_G_MAX, over, flt(g, 0.0f)), 1);
            put_rgb(g, SPT_GR_SCATC, tscat);
            m->g = fminf(fmaxf(phase, -0.99f), 0.99f);
            if (!is_const(g, tscat.id) || !is_const(g, tdepth.id))
                fprintf(stderr, "warning: material %s: the scattering inside glass varies; its mean over the surface is used\n", m->name);
        }
        if (abbe > 0.0f && disp > 0.0f) {
            if (!is_const(g, ior.id)) fail(g, "a dispersive surface needs a constant index");
            else if (lb_sellmeier_from_abbe(lb_ior(cval(g, ior)[0]), abbe / disp, rec + SPT_LB_B, rec + SPT_LB_C) == 2)
                fprintf(stderr, "warning: material %s: the Abbe number is too low, dispersion is limited\n", m->name);
        }
    }
    if (!known) { fail(g, "this surface model is not supported"); return; }
    if (dropped[0]) fprintf(stderr, "warning: material %s: LightBSDF has no counterpart, ignored:%s\n", m->name, dropped);
    const MtlxInput *ec = find(n, gltf ? "emissive" : usd ? "emissiveColor" : "emission_color");
    V col = ec ? to_v3(g, input(g, ec), MV_COLOR3) : flt(g, gltf || usd || !strcmp(cat, "disney_principled") ? 0.0f : 1.0f);
    if (gltf) emit = to_float(g, in_f(g, n, "emissive_strength", 1.0f));
    light_colour(g, m, col, emit, ec ? planck_input(g, n, ec->name) : 0.0f);
}

/* A spectrum input that does not vary: literal text, or a spectrum node. */
static int spectrum(SptGraph *g, const MtlxNode *n, const char *name, float def, int refl, SpVar *out) {
    const MtlxInput *in = find(n, name);
    char buf[48], err[160];
    const char *text = NULL;
    snprintf(buf, sizeof buf, "%g", def);
    if (!in) text = buf;
    else if (in->src_node >= 0) {
        const MtlxNode *u = &g->doc->nodes[in->src_node];
        if (!strcmp(u->category, "spectrum_curve")) text = in_string(u, "knots", NULL);
        else if (!strcmp(u->category, "spectrum8_constant")) {
            snprintf(buf, sizeof buf, "%.9g", in_static(g, u, "value", 0.0f));
            text = buf;
        }
    } else if (in->has_value && in->value.s) text = in->value.s;
    if (!text) { fail(g, "input '%s': this spectrum is not supported", name); return 0; }
    SpvReport rep;
    if (spv_parse(text, refl, spv_default_budget(), out, &rep, err, sizeof err)) { fail(g, "input '%s': %s", name, err); return 0; }
    return 1;
}
static void spectral_colour(SptGraph *g, const MtlxNode *n, const char *name, int slot, float def, const char *dir) {
    const MtlxInput *in = find(n, name);
    const MtlxNode *u = in && in->src_node >= 0 ? &g->doc->nodes[in->src_node] : NULL;
    if (u && !strcmp(u->category, "spectrum8_from_color3")) { put_rgb(g, slot, in_or(g, u, "in", zero(g, MV_COLOR3))); return; }
    if (u && !strcmp(u->category, "image")) {
        const MtlxNode *outer = g->at;
        g->at = u;
        const char *f = in_string(u, "file", "");
        char path[1100];
        snprintf(path, sizeof path, "%s%s%s", f[0] == '/' ? "" : dir, f[0] == '/' ? "" : "/", f);
        const Img *m = image(g, path, 1, 0);
        if (!m) fail(g, "cannot read %s", path);
        const MtlxInput *t = find(u, "texcoord");
        if (m) {
            V at = t && t->src_node >= 0 ? input(g, t) : uv(g);
            int id = op4(g, SPT_G_TEXS, lod_bits(g, m, at), m->wh, m->off, full(g, at, 2), NOSRC, NOSRC, NOSRC);
            op4(g, SPT_G_OUTS8, (uint32_t)slot, 0, 0, (S){id, 0}, NOSRC, NOSRC, NOSRC);
        }
        g->at = outer;
        return;
    }
    SpVar v;
    if (spectrum(g, n, name, def, 1, &v)) put_table(g, slot, &v);
}
/* Strictly increasing nm, real index, extinction. Resample onto the same
 * 5 nm grid as Kd, retaining indices and extinction coefficients above one. */
int spt_graph_metal_nk(SptGraph *g, const char *dir, const char *file, char *err, size_t errlen) {
    char path[4096], line[1024];
    if (!dir || file[0] == '/') dir = "";
    int len = snprintf(path, sizeof path, "%s%s%s", dir, *dir && dir[strlen(dir)-1] != '/' ? "/" : "", file);
    if (!file[0] || len < 0 || (size_t)len >= sizeof path) {
        snprintf(err, errlen, "invalid metal_nk path");
        return 0;
    }
    FILE *fp = fopen(path, "r");
    if (!fp) { snprintf(err, errlen, "cannot open metal_nk '%s'", file); return 0; }
    double prev[3] = {0};
    float table[2][SPT_NB];
    int at = 0, row = 0, valid = 1;
    while (fgets(line, sizeof line, fp)) {
        ++row;
        if (!strchr(line, '\n') && !feof(fp)) { valid = 0; break; }
        line[strcspn(line, "#")] = 0;
        char *p = line + strspn(line, " \t\r\n");
        if (!*p) continue;
        double x[3];
        for (int j = 0; j < 3; ++j) {
            char *end;
            x[j] = strtod(p, &end);
            if (end == p || !isfinite(x[j]) || (j < 2 && !strspn(end, " \t"))) { valid = 0; break; }
            p = end + strspn(end, " \t\r\n");
        }
        if (!valid || *p || !(x[0] > prev[0]) || x[1] < 1e-6 || x[1] > 1e6 || x[2] < 0 || x[2] > 1e6 ||
            (!prev[0] && x[0] > SPT_LAMBDA0)) { valid = 0; break; }
        if (prev[0]) {
            while (at < SPT_NB && SPT_LAMBDA0 + at*SPT_DLAMBDA <= x[0]) {
                double t = (SPT_LAMBDA0 + at*SPT_DLAMBDA - prev[0]) / (x[0] - prev[0]);
                for (int j = 0; j < 2; ++j) table[j][at] = (float)((1-t)*prev[j+1] + t*x[j+1]);
                ++at;
            }
        }
        memcpy(prev, x, sizeof prev);
    }
    valid &= !ferror(fp);
    fclose(fp);
    if (!valid || at != SPT_NB) {
        snprintf(err, errlen, "bad metal_nk '%s' at line %d: expected increasing nm n k covering 380-780 nm", file, row);
        return 0;
    }
    float *tab = (float *)realloc(g->tab, (size_t)(g->ntab + 2)*SPT_NB*sizeof(float));
    if (!tab) { snprintf(err, errlen, "out of memory for metal_nk"); return 0; }
    g->tab = tab;
    memcpy(tab + g->ntab*SPT_NB, table, sizeof table);
    for (int j = 0; j < 2; ++j)
        op4(g, SPT_G_OUTTAB, j ? SPT_GR_METAL_K : SPT_GR_METAL_N,
            (uint32_t)(g->ntab++ * SPT_NB), 0, NOSRC, NOSRC, NOSRC, NOSRC);
    g->flags |= SPT_GF_NK;
    return 1;
}

static void spectral_surface(SptGraph *g, const MtlxNode *n, const char *dir, SptMaterial *m) {
    static const struct { const char *name; int slot, n; float def; } P[] = {
        {"base_weight", SPT_GR_BASEW, 1, 1}, {"base_metalness", SPT_LB_METAL, 1, 0}, {"specular_weight", SPT_LB_SPEC, 1, 1},
        {"specular_roughness", SPT_LB_ROUGH, 1, 0.3f}, {"specular_ior", SPT_LB_IOR, 1, 1.5f},
        {"specular_ior_sellmeier_b", SPT_LB_B, 3, 0}, {"specular_ior_sellmeier_c", SPT_LB_C, 3, 0},
        {"subsurface_weight", SPT_GR_SSW, 1, 0}, {"coat_weight", SPT_LB_COAT, 1, 0},
        {"coat_roughness", SPT_LB_COAT_ROUGH, 1, 0}, {"coat_ior", SPT_LB_COAT_IOR, 1, 1.6f},
        {"coat_ior_sellmeier_b", SPT_LB_COAT_B, 3, 0}, {"coat_ior_sellmeier_c", SPT_LB_COAT_C, 3, 0},
        {"transmission_weight", SPT_GR_TRANS, 1, 0}, {"transmission_depth", SPT_GR_TDEPTH, 1, 0}, {"skin_weight", ZERO, 1, 0}, {"fluorescence_yield", ZERO, 1, 0},
        {"geometry_thin_walled", THIN, 1, 0},
        {"wave_weight", SPT_LB_WAVE, 1, 0}, {"height_rms_nm", SPT_LB_WAVE + 1, 1, 27},
        {"correlation_length_nm", SPT_LB_WAVE + 2, 1, 1000}, {"coat_wave_weight", SPT_LB_WAVE + 3, 1, 0},
        {"coat_height_rms_nm", SPT_LB_WAVE + 4, 1, 20}, {"coat_correlation_length_nm", SPT_LB_WAVE + 5, 1, 1000},
        {"wave_all_orders", SPT_LB_WAVE + 6, 1, 0}, {"correlation_length_v_nm", SPT_LB_WAVE + 7, 1, 0},
        {"coat_correlation_length_v_nm", SPT_LB_WAVE + 8, 1, 0}, {"wave_rotation", SPT_LB_BRUSH, 1, 0},
        {"fine_height_rms_nm", SPT_LB_FINE, 1, 0}, {"fine_correlation_length_nm", SPT_LB_FINE + 1, 1, 0}};
    const int wave = !strcmp(n->category, "lightbsdf_wave_surface");
    int glass = 0, thin = 0, diffracts = 0;
    for (size_t i = 0; i < sizeof P / sizeof P[0]; i++) {
        if (P[i].slot >= SPT_LB_WAVE && P[i].slot < SPT_LB_N && !wave) continue;
        V v = in_or(g, n, P[i].name, P[i].n == 3 ? zero(g, MV_VEC3) : flt(g, P[i].def));
        if (P[i].slot == SPT_GR_TRANS) glass = present(g, v);
        if (P[i].slot == SPT_LB_WAVE || P[i].slot == SPT_LB_WAVE + 3) diffracts |= present(g, v);
        if (P[i].slot >= 0) put(g, m->rec0, P[i].slot, v, P[i].n);
        else if (P[i].slot == THIN && is_const(g, v.id)) thin = cval(g, v)[0] != 0.0f;
        else if (!is_const(g, v.id) || cval(g, v)[0] != 0.0f) fail(g, "input '%s' is not supported", P[i].name);
    }
    const MtlxInput *nk = find(n, "metal_nk");
    if (nk) {
        char why[256];
        if (wave || !nk->has_value || nk->has_connection || nk->type != MV_FILENAME || !nk->value.s)
            fail(g, "metal_nk requires a constant filename on lightbsdf_spectral_surface");
        else if (!spt_graph_metal_nk(g, dir, nk->value.s, why, sizeof why)) fail(g, "%s", why);
    }
    if (!wave && find(n, "thin_film_thickness_nm")) {
        V w = clamp(g, to_float(g, in_f(g, n, "thin_film_weight", 1)), 0, 1);
        V d = clamp(g, to_float(g, in_f(g, n, "thin_film_thickness_nm", 0)), 0, 1e5f);
        V index = clamp(g, to_float(g, in_f(g, n, "thin_film_ior", 1.4f)), 1, 3);
        if (present(g, w) && present(g, d)) g->flags |= SPT_GF_FILM;
        put(g, m->rec0, SPT_LB_FILM, w, 1);
        put(g, m->rec0, SPT_LB_FILM + 1, index, 1);
        put(g, m->rec0, SPT_LB_FILM + 2, d, 1);
    }
    V prio = in_or(g, n, "priority", flt(g, 0.0f)); /* nested glass */
    if (!is_const(g, prio.id)) fail(g, "input '%s' must be constant", "priority");
    else m->priority = (int)fminf(fmaxf(cval(g, prio)[0], 0.0f), 255.0f);
    spectral_colour(g, n, "base_color", SPT_GR_BASE, 0.8f, dir);
    spectral_colour(g, n, "subsurface_color", SPT_GR_SSC, 0.8f, dir);
    spectral_colour(g, n, "coat_color", SPT_GR_COATC, 1.0f, dir);
    int direct = find(n,"absorption_coefficient") || find(n,"scattering_coefficient");
    if (direct && (!glass || thin || g->part || find(n,"transmission_color") || find(n,"transmission_depth")))
        fail(g, "direct coefficients require unmixed thick glass without transmission_color or transmission_depth");
    if (glass) {
        g->flags |= SPT_GF_GLASS | (thin ? SPT_GF_THIN : 0u);
        if (direct) {
            SpVar a, s;
            if (spectrum(g,n,"absorption_coefficient",0,0,&a) &&
                spectrum(g,n,"scattering_coefficient",0,0,&s)) coefficients(g,m,&a,&s);
            m->g = fminf(0.99f,fmaxf(-0.99f,in_static(g,n,"transmission_scatter_anisotropy",0)));
        } else spectral_colour(g, n, "transmission_color", SPT_GR_TRANSC, 1.0f, dir);
        if (diffracts) fail(g, "diffraction cannot be combined with transmission");
    }
    put_normal(g, m->rec0, find(n, "geometry_normal"));
    V strength = to_float(g, in_f(g, n, "emission_luminance", 0.0f));
    const int varies = !is_const(g, strength.id);
    float lum = varies ? 1.0f : cval(g, strength)[0], t[SPT_NB];
    SpVar e;
    if (lum > 0.0f && spectrum(g, n, "emission_color", 1.0f, 0, &e)) {
        double y = 0.0;
        for (int i = 0; i < 400; i++) {
            float w = SP_LAMBDA_MIN + (float)i + 0.5f, c[3];
            sp_cmf(w, c);
            y += (double)c[1] * spv_eval(&e, w, 0.0f, 1e30f);
        }
        for (int b = 0; b < SPT_NB; b++)
            t[b] = y > 0.0 ? lum * (float)(SP_YBAR_INTEGRAL / y) * spv_eval(&e, bin_nm(b), 0.0f, 1e30f) : 0.0f;
        if (varies) {
            put(g, m->rec0, SPT_GR_EMITS, bin(g, SPT_G_MAX, strength, flt(g, 0)), 1);
            for (int i = 0; i < 3; i++) m->rec0[SPT_GR_EMIT + i] = 1.0f;
            varying_emission(g, m, t);
        } else emission(m, t);
    }
}

/* ---- BSDF graphs ---------------------------------------------------------------------------
 * mix, add, multiply and the weights of the closures are linear, so a graph is a weighted sum
 * of stacks that LightBSDF has: a body (diffuse, subsurface, metal, glass or nothing), one
 * dielectric interface over it and a coat over that. The program draws one stack per hit with
 * a probability proportional to its weight; its record then describes that stack, and
 * SPT_GR_SCALE carries the sum of the weights. Within a stack LightBSDF's coat and base
 * share the energy by its own rule, not by MaterialX's albedo scaling. */
/* A body from BODY_TRANSLUCENT on is a lobe of its own (SPT_GR_LOBE), without interfaces over it. */
enum { BODY_NONE, BODY_DIFFUSE, BODY_SSS, BODY_METAL, BODY_GLASS, BODY_TRANSLUCENT, BODY_CONTY, BODY_ZELTNER, BODY_ANISO, BODY_HAIR };
typedef struct {
    V w, colour, rough, ior, coat_rough, coat_ior; /* colour: of the body */
    V ax, ay;                                      /* GGX widths of BODY_ANISO */
    V tt, trt, trans, trt_v, trt_s;                /* BODY_HAIR, see SPT_LOBE_HAIR */
    V tint;                                        /* factor of the whole stack, when tinted */
    int body, spec, coat, tinted, depth;
    const MtlxInput *normal;
} Stack;
enum { MAX_STACKS = 16 };
typedef struct {
    Stack s[MAX_STACKS];
    int n, scaled; /* scaled: by a multiply, which leaves what passes through a layer alone */
    V total;       /* sum of the weights */
} Stacks;
typedef struct { char text[256]; } Notes;

static void note(Notes *d, const char *s) {
    size_t k = strlen(d->text);
    if (!strstr(d->text, s)) snprintf(d->text + k, sizeof d->text - k, " %s", s);
}
static int equals(const SptGraph *g, V v, float x) {
    if (!is_const(g, v.id)) return 0;
    for (int i = 0; i < v.n && i < 3; i++) if (cval(g, v)[i] != x) return 0;
    return 1;
}
static const MtlxNode *closure(const SptGraph *g, const MtlxNode *n, const char *name) {
    const MtlxInput *in = find(n, name);
    return in && in->src_node >= 0 ? &g->doc->nodes[in->src_node] : NULL;
}
static int is_closure(const MtlxNode *n) {
    if (!n) return 0;
    const char *c = n->category, *e = strrchr(c, '_');
    return (e && (!strcmp(e, "_bsdf") || !strcmp(e, "_edf") || !strcmp(e, "_vdf"))) || !strcmp(c, "layer") || n->type == MV_NONE;
}
static void push(SptGraph *g, Stacks *o, Stack s, V w) {
    if (equals(g, w, 0.0f)) return;
    if (o->n == MAX_STACKS) { fail(g, "the BSDF graph has more than %d layer stacks", MAX_STACKS); return; }
    s.w = w;
    o->s[o->n++] = s;
}
static V amount(SptGraph *g, const MtlxNode *n) {
    return clamp(g, to_float(g, in_or(g, n, "mix", in_f(g, n, "amount", 0.0f))), 0.0f, 1.0f);
}
/* A multiply node: its closure, and the other input as the factor. */
static const MtlxNode *factor(SptGraph *g, const MtlxNode *n, V *f) {
    const MtlxNode *a = closure(g, n, "in1"), *b = closure(g, n, "in2");
    const int first = is_closure(a) || !b;
    *f = in_f(g, n, first ? "in2" : "in1", 1.0f);
    return first ? a : b;
}
static V rgb_in(SptGraph *g, const MtlxNode *n, const char *name, float r, float gr, float b) {
    return to_v3(g, in_or(g, n, name, cvec(g, MV_COLOR3, r, gr, b, 0.0f)), MV_COLOR3);
}
static V exp3(SptGraph *g, V a) { return un(g, SPT_G_EXP, sub(g, zero(g, MV_COLOR3), a)); }

static void stacks(SptGraph *g, const MtlxNode *n, Stacks *o, Notes *d, int depth);

/* T over B; T is a bare dielectric. */
static Stack cover(SptGraph *g, const Stack *t, const Stack *b, Notes *d) {
    Stack s = *b;
    if (b->tinted) fail(g, "a layer over a BSDF multiplied by a colour is not supported");
    if (b->body == BODY_TRANSLUCENT) fail(g, "a layer over a translucent BSDF is not supported");
    if (b->body == BODY_HAIR) fail(g, "a layer over hair is not supported");
    if (b->body == BODY_CONTY || b->body == BODY_ZELTNER) { note(d, "sheen below a layer"); return *t; }
    if (b->body == BODY_ANISO) { note(d, "anisotropic roughness below a layer"); s.body = BODY_METAL; }
    if (!s.normal) s.normal = t->normal;
    else if (t->normal && (t->normal->src_node != s.normal->src_node)) note(d, "normal (of an upper layer)");
    if (!b->spec && b->body != BODY_METAL) {
        s.spec = 1;
        s.rough = t->rough;
        s.ior = t->ior;
    } else if (!b->coat) {
        s.coat = 1;
        s.coat_rough = t->rough;
        s.coat_ior = t->ior;
    } else fail(g, "more than two dielectric layers over a body are not supported");
    return s;
}
/* a polynomial c0 + c1 x + ... in the scalar x */
static V poly(SptGraph *g, V x, int n, const float *c) {
    V r = flt(g, c[n - 1]);
    for (int k = n - 2; k >= 0; k--) r = add(g, mul(g, r, x), flt(g, c[k]));
    return r;
}
/* MaterialX's fits (genglsl mx_microfacet_sheen.glsl). Conty-Kulla's is also in spt_conty_albedo, which
 * divides it out again: rounding aside, only its use below the sheen matters. */
static V sheen_albedo(SptGraph *g, const MtlxInput *normal, V y, int zeltner) {
    V nn = normal ? normalize(g, to_v3(g, node(g, normal->src_node), MV_VEC3)) : geom(g, SPT_GG_N, MV_VEC3);
    V x = dotn(g, nn, geom(g, SPT_GG_V, MV_VEC3), 3);
    x = clamp(g, un(g, SPT_G_ABS, x), 1e-4f, 1.0f);
    if (zeltner) {
        static const float s0[] = {0, 0.0206607f, 1.58491f}, s1[] = {0.0379424f, 1.32227f, 1},
                           m0[] = {0, -0.193854f, -1.14885f, 1.7932f, 0, -0.95943f}, m1[] = {0.046391f, 1},
                           o0[] = {0, 0.000654023f, -0.0207818f, 0.119681f}, o1[] = {1.26264f, -1.92021f, 1};
        V s = quo(g, poly(g, y, 3, s0), poly(g, y, 3, s1)), m = quo(g, poly(g, y, 6, m0), poly(g, y, 2, m1));
        V o = quo(g, poly(g, y, 4, o0), poly(g, y, 3, o1)), q = quo(g, sub(g, x, m), s);
        V e = un(g, SPT_G_EXP, mul(g, flt(g, -0.5f), mul(g, q, q)));
        return clamp(g, add(g, quo(g, e, mul(g, s, flt(g, 2.5066283f))), o), 0.0f, 1.0f);
    }
    static const float a0[] = {13.673f, 799.08825f, 1086.96473f}, a1[] = {-68.78018f, -905.00061f},
                       b0[] = {1, 442.78211f, 3045.55075f}, b1[] = {61.57746f, 2597.49308f};
    V a = add(g, poly(g, y, 3, a0), mul(g, x, add(g, poly(g, y, 2, a1), mul(g, x, flt(g, 60.28956f)))));
    V b = add(g, poly(g, y, 3, b0), mul(g, x, add(g, poly(g, y, 2, b1), mul(g, x, flt(g, 121.81241f)))));
    return clamp(g, quo(g, a, b), 1e-4f, 1.0f);
}
static V hair_roughness(SptGraph *g, const MtlxNode *n, const char *out) {
    V l = clamp(g, to_float(g, in_f(g, n, "longitudinal", 0.1f)), 0.001f, 1.0f);
    V a = clamp(g, to_float(g, in_f(g, n, "azimuthal", 0.2f)), 0.001f, 1.0f);
    static const float cl[] = {0, 0.726f, 0.812f}, ca[] = {0, 0.265f, 1.194f};
    V v = add(g, poly(g, l, 3, cl), mul(g, bin(g, SPT_G_POW, l, flt(g, 20.0f)), flt(g, 3.7f)));
    V s = add(g, poly(g, a, 3, ca), mul(g, bin(g, SPT_G_POW, a, flt(g, 22.0f)), flt(g, 5.372f)));
    if (!strcmp(out, "roughness_TT")) v = mul(g, v, to_float(g, in_f(g, n, "scale_TT", 0.5f)));
    if (!strcmp(out, "roughness_TRT")) v = mul(g, v, to_float(g, in_f(g, n, "scale_TRT", 2.0f)));
    return pack(g, MV_VEC2, mul(g, v, v), s, flt(g, 0), flt(g, 0));
}
/* Gulbrandsen's metal: the index and extinction of a reflectivity and an edge tint */
static V artistic_ior(SptGraph *g, const MtlxNode *n, int extinction) {
    V r = clamp(g, rgb_in(g, n, "reflectivity", .944f, .776f, .373f), 0.0f, 0.99f);
    V e = rgb_in(g, n, "edge_color", 1, 1, 1), s = un(g, SPT_G_SQRT, r), one = cvec(g, MV_COLOR3, 1, 1, 1, 0);
    V lo = quo(g, sub(g, one, r), add(g, one, r)), hi = quo(g, add(g, one, s), sub(g, one, s));
    V ior = add(g, hi, mul(g, sub(g, lo, hi), e));
    if (!extinction) return ior;
    V p = add(g, ior, one), m = sub(g, ior, one);
    V k2 = quo(g, sub(g, mul(g, mul(g, p, p), r), mul(g, m, m)), sub(g, one, r));
    return un(g, SPT_G_SQRT, bin(g, SPT_G_MAX, k2, zero(g, MV_COLOR3)));
}
static void leaf(SptGraph *g, const MtlxNode *n, Stacks *o, Notes *d) {
    const char *c = n->category;
    Stack s;
    memset(&s, 0, sizeof s);
    s.colour = s.tint = cvec(g, MV_COLOR3, 1, 1, 1, 0);
    s.rough = s.coat_rough = s.ax = s.ay = flt(g, 1.0f);
    s.tt = s.trt = s.trans = cvec(g, MV_COLOR3, 1, 1, 1, 0);
    s.trt_v = s.trt_s = flt(g, 0.0f);
    s.ior = s.coat_ior = flt(g, 1.5f);
    s.normal = find(n, "normal");
    if (s.normal && s.normal->src_node < 0) s.normal = NULL;
    V w = clamp(g, to_float(g, in_f(g, n, "weight", 1.0f)), 0.0f, 1.0f);
    o->total = w;
    const char *mode = in_string(n, "scatter_mode", "R");
    if (!strcmp(c, "diffuse_bsdf") || !strcmp(c, "oren_nayar_diffuse_bsdf") || !strcmp(c, "burley_diffuse_bsdf")) {
        s.body = BODY_DIFFUSE;
        s.colour = rgb_in(g, n, "color", 0.18f, 0.18f, 0.18f);
        if (find(n, "roughness") && !equals(g, to_float(g, in_f(g, n, "roughness", 0.0f)), 0.0f)) note(d, "diffuse roughness");
    } else if (!strcmp(c, "subsurface_bsdf")) {
        s.body = BODY_SSS;
        s.colour = rgb_in(g, n, "color", 0.18f, 0.18f, 0.18f);
        note(d, "subsurface radius");
    } else if (!strcmp(c, "conductor_bsdf") || !strcmp(c, "dielectric_bsdf") || !strcmp(c, "generalized_schlick_bsdf")) {
        /* the closures take GGX widths per axis, LightBSDF a roughness whose square is the width */
        V r = in_or(g, n, "roughness", cvec(g, MV_VEC2, 0.05f, 0.05f, 0, 0));
        V ax = lane(g, r, 0), ay = r.n > 1 ? lane(g, r, 1) : ax;
        int aniso = ay.id != ax.id && !(is_const(g, ax.id) && is_const(g, ay.id) && cval(g, ax)[0] == cval(g, ay)[0]);
        V a = un(g, SPT_G_SQRT, bin(g, SPT_G_MAX, mul(g, ax, ay), flt(g, 0.0f)));
        s.rough = clamp(g, un(g, SPT_G_SQRT, a), 0.01f, 1.0f);
        if (!equals(g, to_float(g, in_f(g, n, "thinfilm_thickness", 0.0f)), 0.0f)) note(d, "thin film");
        if (!equals(g, to_float(g, in_f(g, n, "retroreflective", 0.0f)), 0.0f)) note(d, "retroreflection");
        if (c[0] == 'c') {
            V e = rgb_in(g, n, "ior", 0.183f, 0.421f, 1.373f), k = rgb_in(g, n, "extinction", 3.424f, 2.346f, 1.770f);
            V one = cvec(g, MV_COLOR3, 1, 1, 1, 0), m = sub(g, e, one), p = add(g, e, one), k2 = mul(g, k, k);
            s.body = BODY_METAL;
            s.colour = quo(g, add(g, mul(g, m, m), k2), add(g, mul(g, p, p), k2));
        } else {
            V tint = rgb_in(g, n, "tint", 1, 1, 1);
            s.spec = 1;
            s.ior = to_float(g, in_f(g, n, "ior", 1.5f));
            if (c[0] == 'g') {
                V f0 = rgb_in(g, n, "color0", 1, 1, 1);
                const float *f = cval(g, f0);
                if (!equals(g, rgb_in(g, n, "color90", 1, 1, 1), 1.0f) || !equals(g, to_float(g, in_f(g, n, "exponent", 5.0f)), 5.0f))
                    note(d, "color90 and exponent");
                if (is_const(g, f0.id) && f[0] <= 0.25f && f[1] <= 0.25f && f[2] <= 0.25f && strcmp(mode, "RT")) { /* a dielectric */
                    float q = sqrtf(fmaxf((f[0] + f[1] + f[2]) / 3.0f, 0.0f));
                    s.ior = flt(g, (1.0f + q) / (1.0f - q));
                    if (f[0] != f[1] || f[1] != f[2]) note(d, "tint of color0");
                } else if (!strchr(mode, 'T')) { s.body = BODY_METAL; s.spec = 0; s.colour = f0; }
            }
            if (strchr(mode, 'T')) {
                if (aniso) note(d, "anisotropic roughness");
                aniso = 0;
                s.body = BODY_GLASS;
                s.colour = tint;
                if (!strcmp(mode, "T")) s.spec = 0; /* an interface above it may set the reflection */
            } else if (!equals(g, tint, 1.0f)) note(d, "tint");
        }
        if (aniso && s.body == BODY_METAL) {
            const MtlxInput *t = find(n, "tangent");
            if (t && t->src_node >= 0 && strcmp(g->doc->nodes[t->src_node].category, "tangent")) note(d, "tangent");
            s.body = BODY_ANISO;
            s.ax = clamp(g, ax, 1e-3f, 1.0f);
            s.ay = clamp(g, ay, 1e-3f, 1.0f);
        } else if (aniso) note(d, "anisotropic roughness of a dielectric");
    } else if (!strcmp(c, "sheen_bsdf")) {
        /* what lies below gets 1 - weight albedo(view), and the lobe is divided by the albedo */
        const int zeltner = !strcmp(in_string(n, "mode", "conty_kulla"), "zeltner");
        s.body = zeltner ? BODY_ZELTNER : BODY_CONTY;
        s.colour = rgb_in(g, n, "color", 1, 1, 1);
        s.rough = clamp(g, to_float(g, in_f(g, n, "roughness", 0.3f)), zeltner ? 0.01f : 0.005f, 1.0f);
        o->total = w = mul(g, w, sheen_albedo(g, s.normal, s.rough, zeltner));
    } else if (!strcmp(c, "chiang_hair_bsdf")) {
        const MtlxInput *x = find(n, "curve_direction");
        if (x && x->src_node >= 0 && strcmp(g->doc->nodes[x->src_node].category, "tangent")) note(d, "curve_direction");
        V r = in_or(g, n, "roughness_R", cvec(g, MV_VEC2, 0.1f, 0.1f, 0, 0));
        V tt = in_or(g, n, "roughness_TT", cvec(g, MV_VEC2, 0.05f, 0.05f, 0, 0));
        V trt = in_or(g, n, "roughness_TRT", cvec(g, MV_VEC2, 0.2f, 0.2f, 0, 0));
        s.body = BODY_HAIR;
        s.colour = rgb_in(g, n, "tint_R", 1, 1, 1);
        s.tt = rgb_in(g, n, "tint_TT", 1, 1, 1);
        s.trt = rgb_in(g, n, "tint_TRT", 1, 1, 1);
        s.trans = exp3(g, bin(g, SPT_G_MAX, to_v3(g, in_or(g, n, "absorption_coefficient", zero(g, MV_VEC3)), MV_COLOR3), flt(g, 0.0f)));
        s.ior = to_float(g, in_f(g, n, "ior", 1.55f));
        s.coat_ior = to_float(g, in_f(g, n, "cuticle_angle", 0.5f));
        s.ax = lane(g, r, 0);          s.ay = lane(g, r, 1);
        s.rough = lane(g, tt, 0);      s.coat_rough = lane(g, tt, 1);
        s.trt_v = lane(g, trt, 0);     s.trt_s = lane(g, trt, 1);
    } else if (!strcmp(c, "translucent_bsdf")) {
        s.body = BODY_TRANSLUCENT;
        s.colour = rgb_in(g, n, "color", 1, 1, 1);
    } else {
        fail(g, "%s is not supported", c);
        return;
    }
    push(g, o, s, w);
}
static void stacks(SptGraph *g, const MtlxNode *n, Stacks *o, Notes *d, int depth) {
    memset(o, 0, sizeof *o);
    o->total = flt(g, 0.0f);
    if (!n || g->err[0]) return;
    if (depth > 24) { fail(g, "the BSDF graph is too deep"); return; }
    const MtlxNode *outer = g->at;
    const char *c = n->category;
    g->at = n;
    Stacks *t = (Stacks *)malloc(2 * sizeof *t), *b = t + 1;
    if (!strcmp(c, "mix") || !strcmp(c, "add")) {
        const int mix = c[0] == 'm';
        V m = mix ? amount(g, n) : flt(g, 1.0f), k = mix ? one_minus(g, m) : m;
        stacks(g, closure(g, n, mix ? "bg" : "in1"), b, d, depth + 1);
        stacks(g, closure(g, n, mix ? "fg" : "in2"), t, d, depth + 1);
        for (int i = 0; i < b->n; i++) push(g, o, b->s[i], mul(g, b->s[i].w, k));
        for (int i = 0; i < t->n; i++) push(g, o, t->s[i], mul(g, t->s[i].w, m));
        o->total = mix && equals(g, b->total, 1.0f) && equals(g, t->total, 1.0f)
                       ? flt(g, 1.0f) : add(g, mul(g, b->total, k), mul(g, t->total, m));
        o->scaled = b->scaled | t->scaled;
    } else if (!strcmp(c, "multiply")) {
        V f;
        const MtlxNode *a = factor(g, n, &f);
        f = bin(g, SPT_G_MAX, f, flt(g, 0.0f));
        stacks(g, a, o, d, depth + 1);
        if (!equals(g, f, 1.0f)) {
            o->scaled = 1;
            if (f.n == 1) o->total = mul(g, o->total, f);
            for (int i = 0; i < o->n; i++) {
                Stack *s = &o->s[i];
                if (f.n == 1) s->w = mul(g, s->w, f);
                else if (s->body == BODY_DIFFUSE && !s->spec) s->colour = mul(g, s->colour, to_v3(g, f, MV_COLOR3));
                else { s->tint = mul(g, s->tint, to_v3(g, f, MV_COLOR3)); s->tinted = 1; }
            }
        }
    } else if (!strcmp(c, "layer")) {
        const MtlxNode *base = closure(g, n, "base");
        stacks(g, closure(g, n, "top"), t, d, depth + 1);
        if (base && strstr(base->category, "_vdf")) { /* a glass and its interior */
            V s = rgb_in(g, base, "absorption", 0, 0, 0);
            if (find(base, "scattering") && !equals(g, rgb_in(g, base, "scattering", 0, 0, 0), 0.0f)) note(d, "scattering");
            *o = *t;
            for (int i = 0; i < o->n; i++) {
                if (o->s[i].body != BODY_GLASS) { fail(g, "a volume needs a transmitting BSDF on top"); break; }
                if (!equals(g, o->s[i].colour, 1.0f)) note(d, "tint of a glass with an interior");
                o->s[i].colour = exp3(g, s); /* the transmittance of a unit length */
                o->s[i].depth = 1;
            }
        } else {
            /* sum_t w_t (sum_b w_b (t over b) + (1 - sum_b w_b) t) + (1 - sum_t w_t) b */
            stacks(g, base, b, d, depth + 1);
            if (t->scaled) fail(g, "a multiplied BSDF on top of a layer is not supported");
            V rt = equals(g, t->total, 1.0f) ? flt(g, 0.0f) : one_minus(g, t->total);
            V rb = equals(g, b->total, 1.0f) ? flt(g, 0.0f) : one_minus(g, b->total);
            if ((is_const(g, rt.id) && cval(g, rt)[0] < -1e-6f) || (is_const(g, rb.id) && cval(g, rb)[0] < -1e-6f))
                fail(g, "a layer needs BSDFs whose weights add to at most 1");
            rt = bin(g, SPT_G_MAX, rt, flt(g, 0.0f));
            rb = bin(g, SPT_G_MAX, rb, flt(g, 0.0f));
            for (int i = 0; i < t->n && !g->err[0]; i++) {
                const Stack *u = &t->s[i];
                if (u->body == BODY_NONE && u->spec && !u->coat) {
                    for (int j = 0; j < b->n; j++) push(g, o, cover(g, u, &b->s[j], d), mul(g, u->w, b->s[j].w));
                    push(g, o, *u, mul(g, u->w, rb));
                } else if (u->body == BODY_NONE) { /* two interfaces */
                    Stack lower = *u, upper = *u;
                    lower.coat = 0;
                    upper.coat = 0; upper.rough = u->coat_rough; upper.ior = u->coat_ior;
                    for (int j = 0; j < b->n && !g->err[0]; j++) {
                        Stack in = cover(g, &lower, &b->s[j], d);
                        push(g, o, cover(g, &upper, &in, d), mul(g, u->w, b->s[j].w));
                    }
                    push(g, o, *u, mul(g, u->w, rb));
                } else push(g, o, *u, u->w); /* opaque: nothing passes */
            }
            for (int j = 0; j < b->n; j++) push(g, o, b->s[j], mul(g, rt, b->s[j].w));
            o->total = add(g, t->total, mul(g, rt, b->total));
            if (equals(g, t->total, 1.0f)) o->total = t->total;
            o->scaled = 0;
        }
    } else leaf(g, n, o, d);
    free(t);
    g->at = outer;
}

static V radiance(SptGraph *g, const MtlxNode *n, int depth) { /* of an EDF */
    V nil = zero(g, MV_COLOR3);
    if (!n || depth > 24) return nil;
    const char *c = n->category;
    if (!strcmp(c, "uniform_edf")) return rgb_in(g, n, "color", 1, 1, 1);
    if (!strcmp(c, "add")) return add(g, radiance(g, closure(g, n, "in1"), depth + 1), radiance(g, closure(g, n, "in2"), depth + 1));
    if (!strcmp(c, "mix")) return mixv(g, radiance(g, closure(g, n, "fg"), depth + 1), radiance(g, closure(g, n, "bg"), depth + 1), wide(g, amount(g, n), nil));
    if (!strcmp(c, "multiply")) {
        V f;
        const MtlxNode *a = factor(g, n, &f);
        return mul(g, radiance(g, a, depth + 1), f);
    }
    fail(g, "%s is not supported", c);
    return nil;
}

/* Value of the drawn stack: the first whose cumulative weight exceeds at. */
static V drawn(SptGraph *g, const V *v, const V *cum, int n, V at) {
    V r = v[n - 1];
    for (int k = n - 2; k >= 0; k--) if (v[k].id != r.id) r = sel(g, SPT_G_SELGT, cum[k], at, v[k], r);
    return r;
}
static void bsdf_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m) {
    Notes d = {""};
    Stacks o;
    if (!equals(g, to_float(g, in_f(g, n, "opacity", 1.0f)), 1.0f)) note(&d, "opacity");
    stacks(g, closure(g, n, "bsdf"), &o, &d, 0);
    if (g->err[0]) return;
    for (int i = 0; i < o.n; i++)
        if (o.s[i].body == BODY_GLASS && !o.s[i].spec) note(&d, "scatter_mode T without R (the glass also reflects)");
    if (d.text[0]) fprintf(stderr, "warning: material %s: LightBSDF has no counterpart, ignored:%s\n", m->name, d.text);
    const MtlxNode *edf = closure(g, n, "edf");
    light_colour(g, m, radiance(g, edf, 0), flt(g, 1.0f), edf && !strcmp(edf->category, "uniform_edf") ? planck_input(g, edf, "color") : 0.0f);
    float *rec = m->rec0;
    for (int k = 0; k < 3; k++) rec[SPT_GR_COATC + k] = 1.0f;
    rec[SPT_LB_ROUGH] = 1.0f;
    rec[SPT_LB_IOR] = rec[SPT_LB_COAT_IOR] = 1.5f;
    if (!o.n) { put_rgb(g, SPT_GR_BASE, zero(g, MV_COLOR3)); return; } /* black */
    V cum[MAX_STACKS], v[MAX_STACKS], black = zero(g, MV_COLOR3), nil = flt(g, 0.0f), one = flt(g, 1.0f), sum = nil;
    int glass = 0, normal = 0, tinted = 0, lobes = 0, hair = 0;
    for (int i = 0; i < o.n; i++) {
        cum[i] = sum = i ? add(g, sum, o.s[i].w) : o.s[i].w;
        glass |= o.s[i].body == BODY_GLASS;
        normal |= o.s[i].normal != NULL;
        lobes |= o.s[i].body >= BODY_TRANSLUCENT;
        hair |= o.s[i].body == BODY_HAIR;
        if (o.s[i].body == BODY_ANISO) g->flags |= SPT_GF_ANISO;
        tinted |= o.s[i].tinted;
    }
    V at = o.n > 1 ? mul(g, g->has_rnd ? g->rnd : geom(g, SPT_GG_RND, MV_FLOAT), sum) : nil;
#define EACH(expr) for (int i = 0; i < o.n; i++) { const Stack *s = &o.s[i]; v[i] = (expr); }
#define PICK(slot, expr) do { EACH(expr) put(g, rec, slot, drawn(g, v, cum, o.n, at), 1); } while (0)
#define PICK_RGB(slot, expr) do { EACH(expr) put_rgb(g, slot, drawn(g, v, cum, o.n, at)); } while (0)
    PICK(SPT_GR_BASEW, s->body == BODY_DIFFUSE || s->body == BODY_METAL || s->body == BODY_GLASS ? one : nil);
    PICK(SPT_LB_METAL, s->body == BODY_METAL ? one : nil);
    PICK(SPT_LB_SPEC, s->spec || s->body == BODY_METAL || s->body == BODY_GLASS ? one : nil);
    PICK(SPT_LB_ROUGH, s->rough);
    PICK(SPT_LB_IOR, s->ior);
    PICK(SPT_LB_COAT, s->coat ? one : nil);
    PICK(SPT_LB_COAT_ROUGH, s->coat_rough);
    PICK(SPT_LB_COAT_IOR, s->coat_ior);
    PICK(SPT_GR_SSW, s->body == BODY_SSS ? one : nil);
    PICK_RGB(SPT_GR_BASE, s->body == BODY_DIFFUSE || s->body == BODY_METAL || s->body >= BODY_TRANSLUCENT ? s->colour : black);
    if (lobes) {
        g->flags |= SPT_GF_LOBE;
        PICK(SPT_GR_LOBE, s->body < BODY_TRANSLUCENT ? nil : flt(g, (float)(s->body - BODY_TRANSLUCENT) + SPT_LOBE_TRANSLUCENT));
        PICK(SPT_GR_AX, s->ax);
        PICK(SPT_GR_AY, s->ay);
    }
    int sss = 0;
    for (int i = 0; i < o.n; i++) sss |= o.s[i].body == BODY_SSS;
    const V white = cvec(g, MV_COLOR3, 1, 1, 1, 0);
    if (sss || hair) PICK_RGB(SPT_GR_SSC, s->body == BODY_SSS ? s->colour : s->tt);
    if (hair) {
        PICK_RGB(SPT_GR_HAIR_TRT, s->trt);
        PICK(SPT_GR_TSCAT, s->trt_s);
    }
    if (glass) {
        const int thin = in_static(g, n, "thin_walled", 0.0f) != 0.0f;
        g->flags |= SPT_GF_GLASS | (thin ? SPT_GF_THIN : 0u);
        PICK(SPT_GR_TRANS, s->body == BODY_GLASS ? one : nil);
    }
    if (glass || hair) {
        PICK(SPT_GR_TDEPTH, s->body == BODY_HAIR ? s->trt_v : s->depth ? one : nil);
        PICK_RGB(SPT_GR_TRANSC, s->body == BODY_GLASS ? s->colour : s->body == BODY_HAIR ? s->trans : white);
    }
    if (normal) {
        V at_n = geom(g, SPT_GG_N, MV_VEC3);
        for (int i = 0; i < o.n; i++) v[i] = o.s[i].normal ? to_v3(g, node(g, o.s[i].normal->src_node), MV_VEC3) : at_n;
        put(g, rec, SPT_GR_NORMAL, drawn(g, v, cum, o.n, at), 3);
        g->flags |= SPT_GF_NORMAL;
    }
    if (tinted || !equals(g, sum, 1.0f)) {
        V t = cvec(g, MV_COLOR3, 1, 1, 1, 0);
        if (tinted) { EACH(s->tint) t = drawn(g, v, cum, o.n, at); }
        V p = bin(g, SPT_G_MAX, bin(g, SPT_G_MAX, lane(g, t, 0), lane(g, t, 1)), lane(g, t, 2));
        put(g, rec, SPT_GR_SCALES, mul(g, sum, p), 1);
        put_rgb(g, SPT_GR_SCALE, divz(g, t, p));
        g->flags |= SPT_GF_SCALE;
    }
#undef EACH
#undef PICK
#undef PICK_RGB
}

/* A closed black surface that only emits. */
static void unlit_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m) {
    if (present(g, to_float(g, in_f(g, n, "transmission", 0.0f))) || !equals(g, to_float(g, in_f(g, n, "opacity", 1.0f)), 1.0f))
        fprintf(stderr, "warning: material %s: ignored: transmission and opacity of an unlit surface\n", m->name);
    for (int k = 0; k < 3; k++) m->rec0[SPT_GR_COATC + k] = 1.0f;
    m->rec0[SPT_LB_ROUGH] = 1.0f;
    m->rec0[SPT_LB_IOR] = m->rec0[SPT_LB_COAT_IOR] = 1.5f;
    put_rgb(g, SPT_GR_BASE, zero(g, MV_COLOR3));
    light_colour(g, m, rgb_in(g, n, "emission_color", 1, 1, 1), to_float(g, in_f(g, n, "emission", 1.0f)), planck_input(g, n, "emission_color"));
}
static void any_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m, const char *dir, int depth);

/* The parameters of one of two surfaces, drawn per hit with probability t for fg, and the mean
 * of their emission. The number that chose is stretched to [0,1) again for draws within them. */
static void mix_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m, const char *dir, int depth) {
    if (depth > 8) { fail(g, "surfaces are mixed too deeply"); return; }
    const MtlxNode *side[2] = {closure(g, n, "bg"), closure(g, n, "fg")};
    V t = clamp(g, to_float(g, in_f(g, n, "mix", 0.0f)), 0.0f, 1.0f), one = flt(g, 1.0f);
    const V u = g->has_rnd ? g->rnd : geom(g, SPT_GG_RND, MV_FLOAT);
    const int had = g->has_rnd;
    const V before = g->rnd;
    Cap *outer = g->part, *cap = (Cap *)calloc(2 * SPT_GR_N, sizeof *cap);
    SptMaterial *tmp = (SptMaterial *)calloc(2, sizeof *tmp);
    V emit[2];
    uint32_t flags = g->flags, f[2] = {0, 0};
    if (is_const(g, t.id) && (cval(g, t)[0] <= 0.0f || cval(g, t)[0] >= 1.0f)) side[cval(g, t)[0] <= 0.0f] = NULL;
    for (int k = 0; k < 2; k++) {
        V w = k ? t : one_minus(g, t);
        g->part = cap + k * SPT_GR_N;
        g->flags = 0;
        g->emit = emit[k] = zero(g, MV_COLOR3);
        g->has_rnd = 1;
        g->rnd = bin(g, SPT_G_MIN, divz(g, k ? u : sub(g, u, t), w), flt(g, 0.99999994f));
        memcpy(tmp[k].name, m->name, sizeof m->name);
        if (side[k]) any_surface(g, side[k], &tmp[k], dir, depth + 1);
        else if (!is_const(g, t.id) || (cval(g, t)[0] > 0.0f && cval(g, t)[0] < 1.0f)) unlit_surface(g, n, &tmp[k]);
        if (!side[k]) g->emit = zero(g, MV_COLOR3);
        g->at = n;
        emit[k] = g->emit;
        f[k] = g->flags;
    }
    m->g = tmp[0].g != 0.0f ? tmp[0].g : tmp[1].g; /* one phase function for both */
    g->part = outer;
    g->rnd = before;
    g->has_rnd = had;
    g->flags = flags | f[0] | f[1];
    if ((f[0] & f[1] & SPT_GF_GLASS) && ((f[0] ^ f[1]) & SPT_GF_THIN)) fail(g, "thin and thick glass cannot be mixed");
    if ((f[0] | f[1]) & SPT_GF_SCALE)
        for (int k = 0; k < 2; k++) if (!(f[k] & SPT_GF_SCALE)) for (int c = -1; c < 3; c++) tmp[k].rec0[c < 0 ? SPT_GR_SCALES : SPT_GR_SCALE + c] = 1.0f;
    for (int i = 0; i < (int)SPT_GR_N && !g->err[0];) {
        const Cap *a = &cap[i], *b = &cap[SPT_GR_N + i];
        const int lanes = a->n > b->n ? a->n : b->n > 0 ? b->n : 1, rgb = a->rgb | b->rgb;
        V v[2];
        for (int k = 0; k < 2; k++) {
            const Cap *c = &cap[k * SPT_GR_N + i];
            const float *r = tmp[k].rec0 + i;
            v[k] = c->n ? c->v : i == SPT_GR_NORMAL && lanes == 3 ? geom(g, SPT_GG_N, MV_VEC3)
                 : lanes == 1 ? flt(g, r[0]) : cvec(g, lanes == 3 ? MV_COLOR3 : MV_VEC4, r[0], r[1], r[2], lanes > 3 ? r[3] : 0);
            if (v[k].n == 1 && lanes > 1) v[k] = wide(g, v[k], zero(g, MV_COLOR3));
        }
        if (!a->n && !b->n && tmp[0].rec0[i] == tmp[1].rec0[i]) { m->rec0[i] = tmp[0].rec0[i]; i++; continue; }
        V r = is_const(g, t.id) && cval(g, t)[0] >= 1.0f ? v[1] : is_const(g, t.id) && cval(g, t)[0] <= 0.0f ? v[0] : sel(g, SPT_G_SELGT, t, u, v[1], v[0]);
        if (rgb) put_rgb(g, i, r);
        else put(g, m->rec0, i, r, lanes);
        i += lanes;
    }
    light_colour(g, m, add(g, mul(g, emit[0], one_minus(g, t)), mul(g, emit[1], t)), one, 0.0f);
    free(cap);
    free(tmp);
}
static void any_surface(SptGraph *g, const MtlxNode *n, SptMaterial *m, const char *dir, int depth) {
    g->at = n;
    if (!strcmp(n->category, "lightbsdf_spectral_surface") || !strcmp(n->category, "lightbsdf_wave_surface")) {
        if (g->part) fail(g, "this surface cannot be mixed with another");
        else spectral_surface(g, n, dir, m);
    } else if (!strcmp(n->category, "surface")) bsdf_surface(g, n, m);
    else if (!strcmp(n->category, "surface_unlit")) unlit_surface(g, n, m);
    else if (!strcmp(n->category, "mix")) mix_surface(g, n, m, dir, depth);
    else rgb_surface(g, n, m);
}

int spt_graph_glass(SptGraph *g, const char *colour, int thin, char *err, size_t errlen) {
    float c[3];
    int used = 0;
    SpVar v;
    SpvReport rep;
    g->flags |= SPT_GF_GLASS | (thin ? SPT_GF_THIN : 0u);
    if (sscanf(colour, "%f %f %f %n", &c[0], &c[1], &c[2], &used) == 3 && used && !colour[used]) {
        put_rgb(g, SPT_GR_TRANSC, cvec(g, MV_COLOR3, c[0], c[1], c[2], 0.0f));
        return 1;
    }
    if (spv_parse(colour, 1, spv_default_budget(), &v, &rep, err, errlen)) return 0;
    put_table(g, SPT_GR_TRANSC, &v);
    return 1;
}

int spt_graph_surface(SptGraph *g, int id, const char *dir, SptMaterial *m, char *err, size_t errlen) {
    const MtlxNode *n = id >= 0 ? &g->doc->nodes[id] : NULL;
    memset(m->rec0, 0, sizeof m->rec0);
    g->at = n;
    if (!n) { /* unbound geometry: openpbr_defaults */
        static const float d[][2] = {{SPT_GR_BASEW, 1}, {SPT_LB_SPEC, 1}, {SPT_LB_ROUGH, 0.3f}, {SPT_LB_IOR, 1.5f},
                                     {SPT_LB_COAT_ROUGH, 0.1f}, {SPT_LB_COAT_IOR, 1.5f}};
        for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) m->rec0[(int)d[i][0]] = d[i][1];
        put_rgb(g, SPT_GR_BASE, flt(g, 0.8f));
    } else any_surface(g, n, m, dir, 0);
    return spt_graph_finish(g, m, err, errlen);
}
