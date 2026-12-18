/*
 * bsdf_spec.h - the spectral LightBSDF at a surface point (EXT-004): the world-space entry points
 * the spectral path tracer uses, mirroring bsdf_eval / bsdf_sample.
 *
 * Colours are SpVar: cosine-8 for smooth spectra (the lightbsdf_spectral.h fast path) or a
 * knot curve (spectrum_var.h). One hero set of three wavelengths is carried in the three lanes.
 */
#ifndef MTLXRENDER_BSDF_SPEC_H_
#define MTLXRENDER_BSDF_SPEC_H_

#include "lightbsdf_spectral.h"
#include "mtlx_eval.h"
#include "spectrum_var.h"
#include "vecmath.h"

enum { SPEC_BASE = 0, SPEC_TRANSMISSION = 1, SPEC_SUBSURFACE = 2, SPEC_COAT = 3 };

typedef struct SpecSurface {
    LbsParams lp;          /* scalars; the cosine-8 colours when use_var[k] == 0 */
    SpVar var[4];          /* curve colours, used when use_var[k] != 0 */
    int use_var[4];
    int any_var;
    int medium_thin;       /* thin-walled: no interior medium */
} SpecSurface;

/* Lift the RGB parameters of a surface (all four colours via the uplift table). */
void spec_surface_from_rgb(SpecSurface *s, const OpenPBRParams *p);
/* Replace one colour by an adaptive spectrum. */
void spec_surface_set(SpecSurface *s, int slot, const SpVar *v);
/* Colour `slot` at wavelength nm (reflectance clamp). */
float spec_colour(const SpecSurface *s, int slot, float nm);

/* Value of the BSDF per lane (without the cosine) and the sampling density. */
float spec_eval(const SpecSurface *s, v3 Ns, v3 wo, v3 wi, const float nm[3], float f[3]);

typedef struct {
    v3 wi;
    float weight[3];   /* value * |cos| / pdf per lane */
    float pdf;
    int delta, transmitted, crossed;
} SpecSample;
int spec_sample(const SpecSurface *s, v3 Ns, v3 wo, pcg32 *rng, const float nm[3], SpecSample *out);

#endif
