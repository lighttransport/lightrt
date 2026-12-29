/* spt_graph_build.h - compiles material graphs to spt_graph.h programs (host). */
#ifndef SPECTRAL_PT_GRAPH_BUILD_H_
#define SPECTRAL_PT_GRAPH_BUILD_H_

#include <stdio.h>

#include "../mtlxrender/mtlx_doc.h"
#include "../mtlxrender/texture.h"
#include "spt.h"

typedef struct SptGraph SptGraph;

/* Images are read through tc and appended to s->texels, once per file. */
SptGraph *spt_graph_new(SptScene *s, TextureCache *tc);
void spt_graph_free(SptGraph *g);

/* Keeps operations on constants in the programs (for tests of the interpreters). */
void spt_graph_no_folding(SptGraph *g);

/* From now on images get mip levels, for SptKScene.cone_px (--mipmaps). */
void spt_graph_mipmaps(int on);

/* Starts a material's program; doc may be NULL. */
void spt_graph_begin(SptGraph *g, const MtlxDoc *doc);
/* The surface node of doc as a LightBSDF material: parameters, emission and
 * program into m. base_dir is for spectral textures. 0 with a message naming
 * the node if something in it is not supported. */
int spt_graph_surface(SptGraph *g, int node, const char *base_dir, SptMaterial *m, char *err, size_t errlen);
/* Any node: its lanes to record[0..3]. */
int spt_graph_node(SptGraph *g, int node, SptMaterial *m, char *err, size_t errlen);
/* An image over the surface's uv, for map_lb_*: n lanes, times scale and
 * clamped to [lo, hi], to record[slot]. */
int spt_graph_map(SptGraph *g, const char *file, int slot, float scale, float lo, float hi, char *err,
                  size_t errlen);
/* Glass for the lb_* keys: colour is an RGB triple or a spectrum as MaterialX text. */
int spt_graph_metal_nk(SptGraph *g, const char *dir, const char *file, char *err, size_t errlen);
int spt_graph_coefficients(SptGraph *g, SptMaterial *m, const char *absorb, const char *scatter,
                           char *err, size_t errlen);
int spt_graph_glass(SptGraph *g, const char *colour, int thin, char *err, size_t errlen);
/* The same for a tangent-space normal map. */
void spt_graph_stack(SptGraph *g, const float *rec);
int spt_graph_map_normal(SptGraph *g, const char *file, char *err, size_t errlen);
/* Allocates registers and stores code, constants and rec0 (from m->lb) in m. */
int spt_graph_finish(SptGraph *g, SptMaterial *m, char *err, size_t errlen);
/* Writes the value graph and the register program of the last finish, for
 * materialx-conformance's checker (scripts/check-spectral-pt-graphs.py). */
void spt_graph_dump(const SptGraph *g, const char *name, FILE *f);

#endif
