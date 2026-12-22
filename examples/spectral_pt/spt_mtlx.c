/* spt_mtlx.c - geometry with MaterialX materials. Geometry, document and
 * binding come from mtlxrender's loaders; spt_graph.c compiles the surfaces. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../mtlxrender/material_bind.h"
#include "../mtlxrender/obj_load.h"
#include "spt_graph_build.h"
#include "spt_mtlx.h"

static void dir_of(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    snprintf(out, cap, "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
}

int spt_mtlx_open(const char *geom, const char *mtlx, SptScene *out, SptMtlx *x, char *err, size_t errlen) {
    Scene g;
    char dir[4096];
    const char *dot = strrchr(geom, '.');
    memset(out, 0, sizeof *out);
    memset(x, 0, sizeof *x);
    memset(&g, 0, sizeof g);
    dir_of(mtlx, dir, sizeof dir);
    int obj = dot && !strcmp(dot, ".obj");
    if (obj ? scene_load_obj(geom, &g, 0) : scene_load_gltf(geom, &g, 0)) {
        snprintf(err, errlen, "%s: failed to load the geometry", geom);
        return 0;
    }
    x->doc = mtlx_load(mtlx);
    if (!x->doc) {
        snprintf(err, errlen, "%s: failed to load the MaterialX document", mtlx);
        scene_free(&g);
        return 0;
    }
    x->images = texcache_create(dir);
    MaterialBinding b = material_bind(&g, x->doc);
    /* one material per surface node in use, node -1 for unbound geometry */
    x->surface = (int *)malloc((size_t)(b.ngeom + 1) * sizeof(int));
    uint32_t *of_geom = (uint32_t *)malloc((size_t)(b.ngeom + 1) * sizeof(uint32_t));
    out->mats = (SptMaterial *)calloc((size_t)b.ngeom + 1, sizeof(SptMaterial));
    SptGraph *graph = spt_graph_new(out, x->images);
    int ok = 1;
    for (int i = 0; ok && i < b.ngeom; i++) {
        size_t k = 0;
        while (k < out->nmats && x->surface[k] != b.geom_to_surface[i]) k++;
        of_geom[i] = (uint32_t)k;
        if (k < out->nmats) continue;
        SptMaterial *m = &out->mats[out->nmats++];
        const int node = x->surface[k] = b.geom_to_surface[i];
        snprintf(m->name, sizeof m->name, "%s", node >= 0 && x->doc->nodes[node].name ? x->doc->nodes[node].name : "(default)");
        m->kd.w = m->kd.h = 1; /* unused: the program sets the base colour */
        m->kd.data = (float *)calloc(SPT_NB, sizeof(float));
        spt_graph_begin(graph, x->doc);
        char why[420] = "";
        ok = spt_graph_surface(graph, node, dir, m, why, sizeof why);
        if (!ok) snprintf(err, errlen, "material %s: %s", m->name, why);
    }
    spt_graph_free(graph);
    if (ok) {
        out->ntris = g.ntri;
        out->mat = (uint32_t *)malloc(g.ntri * sizeof(uint32_t));
        for (size_t i = 0; i < g.ntri; i++) out->mat[i] = of_geom[g.tri_geom[i]];
        out->verts = g.verts; out->uvs = g.tri_uv; out->nrm = g.tri_n; /* taken over */
        g.verts = g.tri_uv = g.tri_n = NULL;
    }
    free(of_geom);
    material_binding_free(&b);
    scene_free(&g);
    if (!ok) { spt_scene_free(out); spt_mtlx_close(x); return 0; }
    if (!spt_scene_finish(out, err, errlen)) { spt_mtlx_close(x); return 0; }
    return 1;
}

void spt_mtlx_close(SptMtlx *x) {
    if (x->doc) mtlx_free(x->doc);
    if (x->images) texcache_free(x->images);
    free(x->surface);
    memset(x, 0, sizeof *x);
}

int spt_scene_load_mtlx(const char *geom, const char *mtlx, SptScene *out, char *err, size_t errlen) {
    SptMtlx x;
    int ok = spt_mtlx_open(geom, mtlx, out, &x, err, errlen);
    if (ok) spt_mtlx_close(&x);
    return ok;
}
