#include "vdb_volume.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spectral.h"
#include "tinyvdb_bricks.h"

const char vdb_usage[] =
    "  --vdb <file.vdb>       add a volume (up to 4); the options below change the last one:\n"
    "  --vdb-density <s>      extinction per world unit where the density grid is 1 (default 1)\n"
    "  --vdb-color r,g,b      relative extinction (default 1,1,1)\n"
    "  --vdb-albedo r,g,b     scattering albedo (default 0.9,0.9,0.9)\n"
    "  --vdb-g g[,g2,w]       phase function: Henyey-Greenstein g, or w of g2 and 1 - w of g (default 0)\n"
    "  --vdb-fire <s>         hot soot: absorption per world unit where the temperature is highest\n"
    "  --vdb-kelvin <K>       temperature of the grid's largest value (default: the values are kelvin, or\n"
    "                         2200 if none reaches 500)\n"
    "  --vdb-soot-exponent a  soot absorption ~ wavelength^-a (default 1)\n"
    "  --vdb-emission <s>     factor on the emission (default 1; 2000 K has luminance 1)\n"
    "  --vdb-grid <name>      density grid; --vdb-temperature-grid <name>\n"
    "  --vdb-scale <s>, --vdb-move x,y,z, --vdb-rotate-x <deg>\n";

void vdb_spec_defaults(VdbSpec *s) {
    memset(s, 0, sizeof *s);
    s->density_scale = s->emission = s->scale = s->soot_exponent = 1.0f;
    for (int c = 0; c < 3; c++) { s->color[c] = 1.0f; s->albedo[c] = 0.9f; }
}

int vdb_option(int argc, char **argv, int i, VdbSpec *specs, int *n) {
    const char *a = argv[i];
    if (strncmp(a, "--vdb", 5)) return 0;
    const char *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!v) { fprintf(stderr, "%s: missing value\n", a); return -1; }
    if (!strcmp(a, "--vdb")) {
        if (*n >= LV_MAX) { fprintf(stderr, "--vdb: at most %d volumes\n", LV_MAX); return -1; }
        vdb_spec_defaults(&specs[*n]);
        if (strlen(v) >= sizeof specs[0].path) { fprintf(stderr, "--vdb: path too long\n"); return -1; }
        strcpy(specs[(*n)++].path, v);
        return 2;
    }
    if (*n == 0) { fprintf(stderr, "%s: no --vdb before it\n", a); return -1; }
    VdbSpec *s = &specs[*n - 1];
    float *f = NULL;
    int want = 1, got;
    float x[3] = {0, 0, 0};
    if (!strcmp(a, "--vdb-grid") || !strcmp(a, "--vdb-temperature-grid")) {
        snprintf(a[6] == 'g' ? s->density : s->temperature, sizeof s->density, "%s", v);
        return 2;
    }
    if (!strcmp(a, "--vdb-density")) f = &s->density_scale;
    else if (!strcmp(a, "--vdb-color")) { f = s->color; want = 3; }
    else if (!strcmp(a, "--vdb-albedo")) { f = s->albedo; want = 3; }
    else if (!strcmp(a, "--vdb-g")) f = &s->g0;
    else if (!strcmp(a, "--vdb-fire")) f = &s->fire;
    else if (!strcmp(a, "--vdb-kelvin")) f = &s->kelvin;
    else if (!strcmp(a, "--vdb-soot-exponent")) f = &s->soot_exponent;
    else if (!strcmp(a, "--vdb-emission")) f = &s->emission;
    else if (!strcmp(a, "--vdb-scale")) f = &s->scale;
    else if (!strcmp(a, "--vdb-rotate-x")) f = &s->rotate_x;
    else if (!strcmp(a, "--vdb-move")) { f = s->move; want = 3; }
    else return 0;
    got = sscanf(v, "%f,%f,%f", &x[0], &x[1], &x[2]);
    int ok = got == want || (f == &s->g0 && got == 3);
    for (int c = 0; c < 3; c++) ok = ok && isfinite(x[c]);
    if (f == s->albedo) for (int c = 0; c < 3; c++) ok = ok && x[c] >= 0.0f && x[c] <= 1.0f;
    if (f == s->color) for (int c = 0; c < 3; c++) ok = ok && x[c] >= 0.0f;
    if (f == &s->g0) ok = ok && fabsf(x[0]) < 1.0f && fabsf(x[1]) < 1.0f && x[2] >= 0.0f && x[2] <= 1.0f;
    if (f == &s->density_scale || f == &s->fire || f == &s->emission || f == &s->kelvin) ok = ok && x[0] >= 0.0f;
    if (f == &s->scale) ok = ok && x[0] > 0.0f;
    if (!ok) { fprintf(stderr, "%s: invalid value '%s'\n", a, v); return -1; }
    if (f == &s->g0) { s->g0 = x[0]; s->g1 = x[1]; s->gw = x[2]; }
    else for (int c = 0; c < want; c++) f[c] = x[c];
    return 2;
}

void vdb_lanes(const VdbVolumes *v, const float nm[3], LvLanes L[LV_MAX]) {
    static const float rgb_nm[3] = {610.0f, 550.0f, 465.0f};
    for (int i = 0; i < v->lv.n; i++)
        for (int j = 0; j < 3; j++) {
            const float st = nm ? v->ext_max[i] * sp_s8_eval(v->ext_c[i], nm[j], 0.0f, 1.0f) : v->ext_rgb[i][j];
            const float al = nm ? v->alb_max[i] * sp_s8_eval(v->alb_c[i], nm[j], 0.0f, 1.0f) : v->alb_rgb[i][j];
            L[i].st[j] = st;
            L[i].ss[j] = st * fminf(al, 1.0f);
            L[i].em[j] = 0.0f;
            L[i].ks[j] = v->fire[i] > 0.0f ? v->fire[i] * powf(560.0f / (nm ? nm[j] : rgb_nm[j]), v->soot_exponent[i]) : 0.0f;
        }
}


#define VDB_BB_N 481
#define VDB_BB_STEP 25.0f
typedef struct { tvdb_bricks b[2 * LV_MAX]; int n; float bb[3 * VDB_BB_N]; } Own;

static void colour(const float rgb[3], float scale, float *m, float c[8], float out[3]) {
    const float x = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
    const float in[3] = {x > 0 ? rgb[0] / x : 0, x > 0 ? rgb[1] / x : 0, x > 0 ? rgb[2] / x : 0};
    *m = x * scale;
    sp_s8_from_rgb(in, c);
    for (int k = 0; k < 3; k++) out[k] = rgb[k] * scale;
}

static int find_grid(const tvdb_file_t *f, const char *name, const char *standard, int any) {
    for (int pass = 0; pass < (name[0] ? 1 : any ? 2 : 1); pass++)
        for (size_t g = 0; g < f->num_grids; g++) {
            const tvdb_grid_descriptor_t *d = &f->grids[g].descriptor;
            const char *type = d->grid_type ? d->grid_type : "";
            const int scalar = strstr(type, "float") || strstr(type, "double");
            if (pass == 0 ? d->grid_name && !strcmp(d->grid_name, name[0] ? name : standard) : scalar) return (int)g;
        }
    return -1;
}

static int load_field(Own *own, tvdb_file_t *f, int gi, const VdbSpec *sp, size_t limit, LvField *out, float *top, VdbVolumes *v) {
    tvdb_error_t err = {0};
    const char *name = f->grids[gi].descriptor.grid_name;
    tvdb_bricks *b = &own->b[own->n];
    if (tvdb_read_grid(f, (size_t)gi, &err) != TVDB_OK) {
        fprintf(stderr, "vdb: %s: grid '%s': %s\n", sp->path, name, err.message);
        return 1;
    }
    static const struct { int bits, stride; } steps[] = {{32, 1}, {16, 1}, {8, 1}, {16, 2}, {8, 2}, {8, 4}};
    tvdb_status_t st = TVDB_ERROR_OUT_OF_MEMORY;
    int k;
    for (k = 0; k < 6; k++) {
        const tvdb_bricks_options opt = {steps[k].bits, steps[k].stride, 0, limit};
        st = tvdb_bricks_create(&f->grids[gi], &opt, b, &err);
        if (st != TVDB_ERROR_OUT_OF_MEMORY) break;
    }
    if (st != TVDB_OK) {
        fprintf(stderr, "vdb: %s: grid '%s': %s\n", sp->path, name, err.message);
        return 1;
    }
    own->n++;
    v->bytes += b->bytes;
    if (k) fprintf(stderr, "vdb: grid '%s' stored in %d bits%s to fit %.0f MB\n", name, steps[k].bits,
                   steps[k].stride == 4 ? " at a quarter of the resolution" : steps[k].stride == 2 ? " at half the resolution" : "", (double)limit / 1048576);
    out->g = b->view;
    *top = b->max_value;
    /* world = move + scale * Rx * file */
    const double a = sp->rotate_x * (3.14159265358979323846 / 180.0), c = cos(a), s = sin(a);
    double w[3][4], x = 1e30;
    for (int j = 0; j < 4; j++) {
        const double *const m[3] = {b->index_to_world[0], b->index_to_world[1], b->index_to_world[2]};
        w[0][j] = sp->scale * m[0][j];
        w[1][j] = sp->scale * (c * m[1][j] - s * m[2][j]);
        w[2][j] = sp->scale * (s * m[1][j] + c * m[2][j]);
    }
    for (int r = 0; r < 3; r++) w[r][3] += sp->move[r];
    /* inverse: index = file^-1 * Rx^T * (world - move) / scale */
    for (int r = 0; r < 3; r++) {
        const double *m = b->world_to_index[r];
        const double q[3] = {m[0] / sp->scale, (c * m[1] - s * m[2]) / sp->scale, (s * m[1] + c * m[2]) / sp->scale};
        for (int j = 0; j < 3; j++) out->w2i[4 * r + j] = (float)q[j];
        out->w2i[4 * r + 3] = (float)(m[3] - q[0] * sp->move[0] - q[1] * sp->move[1] - q[2] * sp->move[2]);
    }
    for (int j = 0; j < 3; j++) x = fmin(x, sqrt(w[0][j] * w[0][j] + w[1][j] * w[1][j] + w[2][j] * w[2][j]));
    v->voxel = v->voxel > 0.0f ? fminf(v->voxel, (float)x) : (float)x;
    for (int q = 0; q < 8; q++)
        for (int r = 0; r < 3; r++) {
            const double p = w[r][3] + w[r][0] * (q & 1 ? out->g.box_hi[0] : out->g.box_lo[0]) +
                             w[r][1] * (q & 2 ? out->g.box_hi[1] : out->g.box_lo[1]) + w[r][2] * (q & 4 ? out->g.box_hi[2] : out->g.box_lo[2]);
            v->bmin[r] = fminf(v->bmin[r], (float)p);
            v->bmax[r] = fmaxf(v->bmax[r], (float)p);
        }
    fprintf(stderr, "vdb: %s: '%s' %zu bricks, %.1f MB, largest value %.4g\n", sp->path, name, b->bricks, (double)b->bytes / 1048576, b->max_value);
    return 0;
}

int vdb_volumes_load(VdbVolumes *v, const VdbSpec *specs, int n, size_t budget) {
    memset(v, 0, sizeof *v);
    Own *own = (Own *)calloc(1, sizeof *own);
    if (!own) return 1;
    v->own = own;
    v->emission = n ? specs[0].emission : 1.0f;
    for (int r = 0; r < 3; r++) { v->bmin[r] = 1e30f; v->bmax[r] = -1e30f; }
    int grids = 0;
    for (int i = 0; i < n; i++) grids += specs[i].fire > 0.0f ? 2 : 1;
    int bad = 0;
    for (int i = 0; i < n && !bad; i++) {
        const VdbSpec *sp = &specs[i];
        LvVolume *lv = &v->lv.v[i];
        tvdb_file_t f;
        tvdb_error_t err = {0};
        memset(&f, 0, sizeof f);
        if (tvdb_file_open(&f, sp->path, NULL, &err) != TVDB_OK) {
            fprintf(stderr, "vdb: cannot open %s: %s\n", sp->path, err.message);
            bad = 1;
            break;
        }
        const int fire = sp->fire > 0.0f;
        const int gd = find_grid(&f, sp->density, "density", !fire), gt = fire ? find_grid(&f, sp->temperature, "temperature", 0) : -1;
        if ((gd < 0 && (!fire || sp->density[0])) || (fire && gt < 0)) {
            fprintf(stderr, "vdb: %s has no %s grid '%s'; it has:", sp->path, fire && gt < 0 ? "temperature" : "density",
                    fire && gt < 0 ? sp->temperature : sp->density);
            for (size_t g = 0; g < f.num_grids; g++) fprintf(stderr, " %s", f.grids[g].descriptor.grid_name);
            fprintf(stderr, "\n");
            bad = 1;
        }
        float top = 0.0f;
        if (!bad && gd >= 0) {
            bad = load_field(own, &f, gd, sp, budget ? (budget > v->bytes ? budget - v->bytes : 1) / (size_t)grids + 1 : 0, &lv->rho, &top, v);
            grids--;
        }
        if (!bad && fire) {
            bad = load_field(own, &f, gt, sp, budget ? (budget > v->bytes ? budget - v->bytes : 1) / (size_t)grids + 1 : 0, &lv->soot, &top, v);
            grids--;
            lv->temp_is_soot = 1;
            lv->soot_max = top;
            const float k = sp->kelvin > 0.0f ? sp->kelvin : top >= 500.0f ? 0.0f : 2200.0f;
            lv->t_scale = k > 0.0f && top > 0.0f ? k / top : 1.0f;
            fprintf(stderr, "vdb: the largest temperature is %.0f K\n", lv->t_scale * top);
        }
        tvdb_file_close(&f);
        if (lv->soot_max <= 0.0f) lv->soot_max = 1.0f;
        lv->g0 = sp->g0; lv->g1 = sp->g1; lv->gw = sp->gw;
        colour(sp->color, sp->density_scale, &v->ext_max[i], v->ext_c[i], v->ext_rgb[i]);
        colour(sp->albedo, 1.0f, &v->alb_max[i], v->alb_c[i], v->alb_rgb[i]);
        v->fire[i] = sp->fire;
        v->soot_exponent[i] = sp->soot_exponent;
        v->lv.n = i + 1;
        if (sp->emission != v->emission) fprintf(stderr, "vdb: --vdb-emission of the first volume is used for all\n");
    }
    if (bad) { vdb_volumes_free(v); return 1; }
    /* black body: luminance 1 at LV_BB_REF; in RGB, the colour of the spectrum, negative parts cut */
    double y = 0;
    for (int j = 0; j <= 80; j++) y += SP_CMF[j][1] * lv_planck(SP_LAMBDA_MIN + 5.0f * (float)j, LV_BB_REF);
    v->lv.bb_norm = (float)(v->emission * SP_YBAR_INTEGRAL / (5.0 * y));
    for (int t = 1; t < VDB_BB_N; t++) {
        float xyz[3] = {0, 0, 0}, rgb[3];
        for (int j = 0; j <= 80; j++)
            for (int c = 0; c < 3; c++)
                xyz[c] += 5.0f * SP_CMF[j][c] * v->lv.bb_norm * lv_planck(SP_LAMBDA_MIN + 5.0f * (float)j, VDB_BB_STEP * (float)t) / SP_YBAR_INTEGRAL;
        sp_xyz_to_rgb(xyz, rgb);
        for (int c = 0; c < 3; c++) own->bb[3 * t + c] = fmaxf(rgb[c], 0.0f);
    }
    v->lv.bb = own->bb; /* a spectral renderer sets this to NULL */
    v->lv.bb_n = VDB_BB_N;
    v->lv.bb_step = VDB_BB_STEP;
    return 0;
}

void vdb_volumes_free(VdbVolumes *v) {
    Own *own = (Own *)v->own;
    if (own) for (int i = 0; i < own->n; i++) tvdb_bricks_free(&own->b[i]);
    free(own);
    memset(v, 0, sizeof *v);
}
