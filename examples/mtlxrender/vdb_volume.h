/* vdb_volume.h - .vdb files as LightVolume media (light_volume.h), for mtlxrender and
 * spectral_pt. Needs deps/tinyvdb (vendor_deps.sh). */
#ifndef VDB_VOLUME_H_
#define VDB_VOLUME_H_

#include <stddef.h>

#include "light_volume.h"
#include "spectral.h"

typedef struct {
    char path[1024];
    char density[128], temperature[128]; /* grid names; "": density / temperature, or the first scalar grid */
    float density_scale;  /* extinction per world unit where the grid is 1 */
    float color[3];       /* relative extinction per channel or, spectral, as a smooth spectrum */
    float albedo[3];
    float g0, g1, gw;
    float fire;           /* soot absorption per world unit where the temperature grid is highest; 0: none */
    float soot_exponent;  /* absorption ~ wavelength^-exponent */
    float emission;       /* factor on the black body's radiance */
    float kelvin;         /* temperature of the grid's largest value; 0: the values are kelvin, or 2200 if none reaches 500 */
    float scale, move[3]; /* world = move + scale * (the file's world) */
    int center;           /* move is where the middle of the volume goes */
    float rotate_x;       /* degrees, first: -90 turns z up into y up */
} VdbSpec;

typedef struct VdbVolumes {
    LvScene lv;
    float ext_max[LV_MAX], ext_c[LV_MAX][8], ext_rgb[LV_MAX][3]; /* spectra as sp_s8 coefficients */
    float alb_max[LV_MAX], alb_c[LV_MAX][8], alb_rgb[LV_MAX][3];
    float fire[LV_MAX], soot_exponent[LV_MAX];
    float emission; /* of the scene: applied to bb_norm and bb */
    float bmin[3], bmax[3];
    float voxel; /* smallest voxel size, world units */
    size_t bytes;
    struct { LvField *f; size_t tops, nodes, bricks; } field[2 * LV_MAX]; /* the grids in lv, for copying them to a GPU */
    int nfield;
    void *own;
} VdbVolumes;

/* The coefficients one path sees: at three wavelengths, or in R, G and B (nm = NULL). */
LV_FN void vdb_lanes(const VdbVolumes *v, const float *nm, LvLanes L[LV_MAX]) {
    for (int i = 0; i < v->lv.n; i++)
        for (int j = 0; j < 3; j++) {
            const float st = nm ? v->ext_max[i] * sp_s8_eval(v->ext_c[i], nm[j], 0.0f, 1.0f) : v->ext_rgb[i][j];
            const float al = nm ? v->alb_max[i] * sp_s8_eval(v->alb_c[i], nm[j], 0.0f, 1.0f) : v->alb_rgb[i][j];
            const float l = nm ? nm[j] : j == 0 ? 610.0f : j == 1 ? 550.0f : 465.0f;
            L[i].st[j] = st;
            L[i].ss[j] = st * fminf(al, 1.0f);
            L[i].em[j] = 0.0f;
            L[i].ks[j] = v->fire[i] > 0.0f ? v->fire[i] * powf(560.0f / l, v->soot_exponent[i]) : 0.0f;
        }
}

#ifdef __cplusplus
extern "C" {
#endif
void vdb_spec_defaults(VdbSpec *s);
/* 0 on success. budget: bytes for all grids, 0 = no limit; above it values are stored in 16 or 8
 * bits, then at half the resolution, each with a message. */
int vdb_volumes_load(VdbVolumes *v, const VdbSpec *specs, int n, size_t budget);
void vdb_volumes_free(VdbVolumes *v);
/* A command line option "--vdb..." at argv[i]; returns how many arguments it takes, 0 if it is
 * none, -1 on an error. "--vdb file" starts a new volume, the others change the last one. */
int vdb_option(int argc, char **argv, int i, VdbSpec *specs, int *n);
extern const char vdb_usage[];
#ifdef __cplusplus
}
#endif

#endif
