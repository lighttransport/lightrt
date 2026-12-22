/* spt_mtlx.h - a loaded MaterialX scene with its document, for the checks. */
#ifndef SPECTRAL_PT_MTLX_H_
#define SPECTRAL_PT_MTLX_H_

#include "../mtlxrender/mtlx_doc.h"
#include "../mtlxrender/texture.h"
#include "spt.h"

typedef struct SptMtlx {
    MtlxDoc *doc;
    TextureCache *images;
    int *surface; /* per material of the scene: its surface node, -1 for unbound geometry */
} SptMtlx;

int spt_mtlx_open(const char *geom, const char *mtlx, SptScene *out, SptMtlx *x, char *err, size_t errlen);
void spt_mtlx_close(SptMtlx *x);

/* spt_graph_check.c; 0 on success, as exit codes. backend: cpu, cuda or vk. */
int spt_check_nodes(const char *backend, const char *dump);
int spt_check_glass(const char *backend, const char *part); /* spt_glass_check.c */
int spt_check_graph(const char *geom, const char *mtlx, const char *backend, const char *dump);

#endif
