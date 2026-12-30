/*
 * lightbsdf.h - LightBSDF (lightbsdf_surface, EXT-003), header only, binary32.
 *
 * Follows materialx-conformance doc/design/lightbsdf.md and the Lean model
 * MtlxSpec/Extension/LightBsdf.lean. Directions are in the local frame of the
 * OUTWARD normal (z); wo.z < 0 is a view from inside the medium. Every lobe is
 * non-delta (alpha >= 1/64), so sampling is one-sample MIS over lb_eval.
 *
 * The albedo bounds are the model's formulas evaluated in binary32 without the
 * upward corrections of LightBsdfBinary32.lean, so they may round a few units
 * below the exact formula.
 *
 * LbParams.compensate replaces the single-scatter lobe of THICK glass by a
 * random walk on the Smith microsurface (Heitz et al. 2016), so light that
 * would be lost to masking scatters again. A walk only multiplies factors in
 * [0, 1], so it cannot gain energy (LightBsdfWalk.lean). Its single-scatter
 * reflection equals the lobe lb_eval returns, which keeps light sampling; the
 * rest is sampled only (LbSample.delta).
 */
#ifndef MTLXRENDER_LIGHTBSDF_H_
#define MTLXRENDER_LIGHTBSDF_H_

#include <math.h>
#include <stdint.h>

/* The direction test compiles this header for CUDA/HIP and replaces the
 * walk's normal distribution through these hooks. */
#ifndef LB_FN
#define LB_FN static inline
#endif
#ifndef LB_WALK_LAMBDA
#define LB_WALK_LAMBDA(a, w) lb_lambda(a, w)
#endif
#ifndef LB_WALK_HALF
#define LB_WALK_HALF(a, v, seed) lb_walk_half(a, v, seed)
#endif
#ifndef LB_WALK_CROSS
#define LB_WALK_CROSS(u) (1.0f - (u)) /* height seen from the other side */
#endif

#define LB_PI 3.14159265358979323846f
#define LB_MU_MIN 1e-4f

typedef struct { float n[4], d[4]; } LbStack;

/* A thin film on the base, under the coat. nm is for the glass interface, seen at one wavelength.
 * All zero: no film. */
typedef struct {
    float weight, ior, thickness, nm; /* thickness and wavelength in nm */
    LbStack layers;
    float outside, inside;
    int rev;
} LbFilm;

typedef struct {
    float base_weight, base_color[3], base_metalness;
    float specular_weight, specular_roughness, specular_ior;
    float transmission_weight, transmission_color[3], transmission_depth;
    float subsurface_weight, subsurface_color[3];
    float coat_weight, coat_color[3], coat_roughness, coat_ior;
    int thin_walled;
    int compensate; /* multiple scattering in thick glass */
    LbFilm film;
    float outer_ior; /* index of the medium outside the surface; 0 = air */
    float film_nm[3]; /* wavelength of each channel, for the film on metal and the opaque highlight; 0 = none there */
    float metal_n[3], metal_k[3]; /* positive n selects explicit optical constants */
    LbStack coat_layers;
} LbParams;

typedef struct { float x, y, z; } LbV;

LB_FN float lb_clamp01(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }
LB_FN float lb_alpha(float r) { r = lb_clamp01(r); return fmaxf(r * r, 1.0f / 64.0f); }
LB_FN float lb_ior(float n) { return fmaxf(1.05f, fminf(3.0f, n)); }
LB_FN float lb_f0(float n) {
    n = lb_ior(n);
    float r = (n - 1.0f) / (n + 1.0f);
    return r * r;
}

/* ---- albedo bounds ------------------------------------------------------ */

LB_FN float lb_ramp(float mu) { return fmaxf(0.0f, fminf(1.0f, 2.0f - 64.0f * mu)); }

LB_FN float lb_a_raw(float a, float mu) {
    float t = fmaxf(0.0f, a - .28f);
    float view = mu / (mu + .62f);
    float rough = (t * t) / (t + .075f);
    return 1.0f - 1.13f * view * rough;
}

LB_FN float lb_b_raw(float a, float mu) {
    float o = 1.0f - mu;
    float o2 = o * o;
    float poly = .017f + .044f * o + .122f * o2;
    float scale = .74f * a + 7.7f * a * a;
    return poly + (1.16f * o2 * o2 * o) / (1.0f + scale / (mu + .087f));
}

/* Albedo at f0 = 1, alpha in [1/64, 1]. */
LB_FN float lb_white_upper(float a, float mu) {
    return fminf(1.0f, fmaxf(lb_ramp(mu), lb_a_raw(a, mu)));
}

LB_FN float lb_albedo_upper(float a, float f0, float mu) {
    return fminf(1.0f, fmaxf(lb_ramp(mu), f0 * lb_a_raw(a, mu) + (1.0f - f0) * lb_b_raw(a, mu)));
}

/* ---- layer throughputs --------------------------------------------------- */

typedef struct {
    float coat_through[3]; /* coat tint times what the coat passes */
    float spec_through;    /* what the dielectric highlight passes */
    float white_through;   /* what a white highlight passes */
    float diffuse[3];      /* diffuse/subsurface coefficient below the coat */
    float metal_comp[3];   /* metal compensation coefficient below the coat */
} LbWeights;

LB_FN int lb_film_opaque(const LbParams *p) {
    return p->film.weight > 0.0f && p->film.thickness > 0.0f && p->film_nm[0] > 0.0f;
}
/* The film's reflectance on the opaque highlight is cut to Schlick's with this F0: the largest it has at normal
 * incidence for any thickness plus a reserve for grazing. Low-F0 bases
 * need more headroom. At and above F0=0.04 the reserve stays at 2%. */
LB_FN float lb_film_margin(float f0, float e) {
    float low = 0.125f*fmaxf(0.0f,1.0f-25.0f*f0);
    float window = lb_clamp01(fminf(12.0f*e,2.0f-8.0f*e));
    return (0.02f+low) + (0.125f*fmaxf(0.0f,1.0f-250.0f*f0))*window;
}
LB_FN float lb_film_f0(float f0, float nf) {
    float t = sqrtf(f0), n = (1.0f + t) / (1.0f - t);
    nf = fmaxf(1.0f, nf);
    float a = (1.0f - nf) / (1.0f + nf), b = (nf - n) / (nf + n);
    float x = (a + b) / (1.0f + a * b), y = (a - b) / (1.0f - a * b);
    float e = fmaxf(x * x, y * y);
    float margin = lb_film_margin(f0,e);
    return e + margin * (1.0f - e);
}
/* F0 of the opaque highlight, and with a film that of a Schlick reflectance never below the mix of both.
 * The layers under the highlight get what this leaves. */
/* Compose worst-case normal amplitude magnitudes from the substrate up. */
LB_FN float lb_stack_cap(LbStack s, float f0) {
    float t = sqrtf(f0), n = (1.0f+t)/(1.0f-t), a = 0.0f;
    for (int j = 3; j >= 0; --j) {
        if (s.d[j] <= 0.0f) continue;
        float b = fabsf((n-s.n[j])/(n+s.n[j]));
        a = (a+b)/(1.0f+a*b);
        n = s.n[j];
    }
    float b = (n-1.0f)/(n+1.0f);
    a = (a+b)/(1.0f+a*b);
    float margin = lb_film_margin(f0,a*a);
    return lb_clamp01(a*a+margin*(1.0f-a*a));
}
LB_FN float lb_spec_f0(const LbParams *p) {
    float f0 = lb_clamp01(p->specular_weight) * lb_f0(p->specular_ior);
    if (!lb_film_opaque(p)) return f0;
    float cap = p->film.layers.d[0] > 0 ? lb_stack_cap(p->film.layers,f0) : lb_film_f0(f0,p->film.ior);
    return f0 + lb_clamp01(p->film.weight) * (cap - f0);
}

LB_FN float lb_coat_budget(const LbParams *p) {
    float r = lb_f0(p->coat_ior);
    return p->coat_layers.d[0] > 0 ? lb_stack_cap(p->coat_layers,r) : r;
}

LB_FN LbWeights lb_weights(const LbParams *p, float mu) {
    LbWeights w;
    float a = lb_alpha(p->specular_roughness);
    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float ss = lb_clamp01(p->subsurface_weight);
    float coat_pass = fmaxf(0.0f, 1.0f - cw * lb_albedo_upper(lb_alpha(p->coat_roughness),
                                                             lb_coat_budget(p), mu));
    w.spec_through = fmaxf(0.0f, 1.0f - lb_albedo_upper(a, lb_spec_f0(p), mu));
    w.white_through = fmaxf(0.0f, 1.0f - lb_white_upper(a, mu));
    for (int i = 0; i < 3; ++i) {
        float bc = lb_clamp01(p->base_color[i]);
        w.coat_through[i] = (1.0f - cw * (1.0f - lb_clamp01(p->coat_color[i]))) * coat_pass;
        w.diffuse[i] = (1.0f - m) * (1.0f - tw) * w.spec_through *
            ((1.0f - ss) * (lb_clamp01(p->base_weight) * bc) +
             ss * lb_clamp01(p->subsurface_color[i]));
        float metal = bc;
        if (p->metal_n[i] > 0.0f) {
            float n = p->metal_n[i], k = p->metal_k[i];
            metal = ((n-1)*(n-1)+k*k) / ((n+1)*(n+1)+k*k);
        }
        w.metal_comp[i] = m * w.white_through * metal;
    }
    return w;
}

/* ---- microfacets --------------------------------------------------------- */

LB_FN float lb_dot(LbV a, LbV b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
LB_FN LbV lb_v(float x, float y, float z) { LbV v = {x, y, z}; return v; }
LB_FN LbV lb_normalize(LbV a) {
    float l = sqrtf(lb_dot(a, a));
    return l > 0.0f ? lb_v(a.x / l, a.y / l, a.z / l) : lb_v(0.0f, 0.0f, 1.0f);
}

LB_FN uint32_t lb_f2u(float f) { union { float f; uint32_t u; } c; c.f = f; return c.u; }
LB_FN float lb_u2f(uint32_t u) { union { float f; uint32_t u; } c; c.u = u; return c.f; }

/* sin(2 pi u) and cos(2 pi u) for u in [0, 1]. q is the nearest integer to 4u, x = 4u - q is exact,
 * r = x pi/2 rounded, then the sine and cosine kernels of VerifiedTrig (the same coefficients and
 * Horner schedule as mtlx_verified_sincos) and the quadrant q. LightBsdfTurnSinCos.lean proves
 * both results within 2^-20 of the real values (turnSincos_error); the exhaustive check over
 * all 2^24 inputs is tests/lightbsdf_sincos_test.c. */
LB_FN void lb_sincos_turn(float u, float *sn, float *cs) {
    float u4 = 4.0f * u, kf = rintf(u4);
    int q = (int)kf & 3;
    float r = (u4 - kf) * lb_u2f(0x3fc90fdbu), z = r * r;
    float p = lb_u2f(0x2f309231u);
    p = lb_u2f(0xb2d7322bu) + z * p;
    p = lb_u2f(0x3638ef1du) + z * p;
    p = lb_u2f(0xb9500d01u) + z * p;
    p = lb_u2f(0x3c088889u) + z * p;
    p = lb_u2f(0xbe2aaaabu) + z * p;
    p = lb_u2f(0x3f800000u) + z * p;
    float s = r * p;
    float c = lb_u2f(0xad49cba5u);
    c = lb_u2f(0x310f76c7u) + z * c;
    c = lb_u2f(0xb493f27eu) + z * c;
    c = lb_u2f(0x37d00d01u) + z * c;
    c = lb_u2f(0xbab60b61u) + z * c;
    c = lb_u2f(0x3d2aaaabu) + z * c;
    c = lb_u2f(0xbf000000u) + z * c;
    c = lb_u2f(0x3f800000u) + z * c;
    switch (q) {
    case 0: *sn = s; *cs = c; break;
    case 1: *sn = c; *cs = -s; break;
    case 2: *sn = -s; *cs = -c; break;
    default: *sn = -c; *cs = s; break;
    }
}

/* Visible normal from the stretched spherical cap; v.z > 0. */
/* The formula replayed bit for bit by the Lean model (LightBsdfBitsHalf.lean) and bounded by kernel_half_error.
 * When the stretched view is close to a pole, 1 + s.z and 1 - z*z cancel and the unit vector that is normalised
 * last is short, so rounding in them reaches 6e-3 in the direction (alpha = 1/64, v.z < 0). */
LB_FN LbV lb_half_lean(float a, LbV v, float u, float w) {
    LbV s = lb_normalize(lb_v(a * v.x, a * v.y, v.z));
    float z = (1.0f - w) * (1.0f + s.z) - s.z;
    float r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
    float sp, cp;
    lb_sincos_turn(u, &sp, &cp);
    LbV h = lb_v(r * cp + s.x, r * sp + s.y, z + s.z);
    return lb_normalize(lb_v(a * h.x, a * h.y, fmaxf(h.z, 0.0f)));
}

/* The same half-vector without those cancellations. With s the stretched view, t = 1 + s.z and u' = 1 - s.z, the
 * smaller of the two is a^2 (vx^2 + vy^2) / (n^2 (the larger)). The cap point has 1 - z = w t, 1 + z = 2 (1 - w) +
 * w u' and z + s.z = (1 - w) t, so r = sqrt(1 - z^2) and h.z have no subtraction. Measured against double on
 * 10^7 walks per row: p99.999 of the walk exit error 1e-5 and worst 1.4e-4, against 3e-4 and 8.8e-3 before
 * (doc/design/lightbsdf.md). Not covered by the Lean proofs; define LB_HALF_LEAN for the formula that is. */
LB_FN LbV lb_half_stable(float a, LbV v, float u, float w) {
    float px = a * v.x, py = a * v.y, rho2 = px * px + py * py, n2 = rho2 + v.z * v.z;
    if (!(n2 > 0.0f)) return lb_half_lean(a, v, u, w);
    float n = sqrtf(n2), sx = px / n, sy = py / n, sz = v.z / n, t, tp;
    if (v.z < 0.0f) { tp = 1.0f - sz; t = rho2 / (n2 * tp); }
    else { t = 1.0f + sz; tp = rho2 / (n2 * t); }
    float r = sqrtf(fmaxf(0.0f, w * t * (2.0f * (1.0f - w) + w * tp))), hz = (1.0f - w) * t, sp, cp;
    lb_sincos_turn(u, &sp, &cp);
    LbV h = lb_v(fmaf(r, cp, sx), fmaf(r, sp, sy), hz);
    return lb_normalize(lb_v(a * h.x, a * h.y, fmaxf(h.z, 0.0f)));
}

#ifdef LB_HALF_LEAN
#define lb_half lb_half_lean
#else
#define lb_half lb_half_stable
#endif

LB_FN LbV lb_reflect(LbV v, LbV h) {
    float c = 2.0f * lb_dot(v, h);
    return lb_v(c * h.x - v.x, c * h.y - v.y, c * h.z - v.z);
}

/* eta = n_incident / n_transmitted; k = 1 - eta^2 (1 - c^2). */
LB_FN float lb_snell_k(float eta, float c) { return 1.0f - eta * eta * (1.0f - c * c); }

LB_FN LbV lb_refract(float eta, LbV v, LbV h) {
    float c = lb_dot(v, h);
    float s = eta * c - sqrtf(fmaxf(0.0f, lb_snell_k(eta, c)));
    return lb_v(s * h.x - eta * v.x, s * h.y - eta * v.y, s * h.z - eta * v.z);
}

LB_FN float lb_fresnel(float eta, float c) {
    float k = lb_snell_k(eta, c);
    if (k <= 0.0f) return 1.0f;
    float t = sqrtf(k);
    float a = (eta * c - t) / (eta * c + t), b = (c - eta * t) / (c + eta * t);
    return (a * a + b * b) / 2.0f;
}

LB_FN int lb_film_on(LbFilm f) { return f.weight > 0.0f && f.thickness > 0.0f && f.nm > 0.0f; }

/* One polarisation's reflectance of a lossless film between two media, from the
 * amplitudes at its two faces; b = 4 r12 r23 sin^2(phase). */
LB_FN float lb_airy(float r12, float r23, float sin2) {
    float a = r12 + r23, d = 1.0f + r12 * r23, b = 4.0f * r12 * r23 * sin2;
    float den = d * d - b;
    return den > 1e-12f ? (a * a - b) / den : 1.0f;
}

/* Unpolarised reflectance of a film of index nf and thickness d (nm) at the
 * wavelength nm. eta is the incident over the transmitted index, one of which
 * is air, and c the incident cosine. nf >= 1, so a film that only carries an
 * evanescent wave has total reflection behind it too. */
LB_FN float lb_film_reflectance(float eta, float c, float nf, float d, float nm) {
    float n1 = eta > 1.0f ? eta : 1.0f, n3 = eta > 1.0f ? 1.0f : 1.0f / eta;
    nf = fmaxf(1.0f, nf);
    float q = n1 / nf, k2 = 1.0f - q * q * fmaxf(0.0f, 1.0f - c * c), k3 = lb_snell_k(eta, c);
    if (k2 <= 0.0f || k3 <= 0.0f) return 1.0f;
    float c2 = sqrtf(k2), c3 = sqrtf(k3), turn = nf * d * c2 / nm, sp, cp;
    lb_sincos_turn(turn - floorf(turn), &sp, &cp);
    float rs12 = (n1 * c - nf * c2) / (n1 * c + nf * c2), rs23 = (nf * c2 - n3 * c3) / (nf * c2 + n3 * c3);
    float rp12 = (nf * c - n1 * c2) / (nf * c + n1 * c2), rp23 = (n3 * c2 - nf * c3) / (n3 * c2 + nf * c3);
    return lb_clamp01(0.5f * (lb_airy(rs12, rs23, sp * sp) + lb_airy(rp12, rp23, sp * sp)));
}

/* The glass interface's reflectance: Fresnel, mixed with the film's by its weight. */
/* Normalize to the lower of the two bulk indices. Snell angles depend on
 * ratios, and scaling the thickness back preserves the optical length. */
LB_FN LbFilm lb_glass_film(const LbParams *p, int rev) {
    LbFilm f = p->film;
    if (f.layers.d[0] > 0.0f) {
        f.outside = fmaxf(1.0f,p->outer_ior);
        f.inside = fmaxf(1.0f, fminf(3.0f,p->specular_ior));
        f.rev = rev;
        return f;
    }

    if (p->outer_ior > 0.0f && lb_film_on(f)) {
        float scale = fminf(p->outer_ior, fmaxf(1.0f, fminf(3.0f, p->specular_ior)));
        f.ior /= scale;
        f.thickness *= scale;
    }
    return f;
}

/* Characteristic matrix for a lower-index layer, including the critical
 * limit. For an imaginary normal wave number divide by cosh to keep even
 * a thick tunnelling layer finite. s uses n*cos, p its dual cos/n. */
LB_FN float lb_low_power(float a, float b, float q2, float cs, float sinc) {
    float u = (a-b)*cs, v = (a+b)*cs;
    float x = (q2-a*b)*sinc, y = (q2+a*b)*sinc;
    float den = v*v+y*y;
    return den > 0.0f ? (u*u+x*x)/den : 1.0f;
}
LB_FN float lb_low_film(float eta, float c, float nf, float d, float nm) {
    float k3 = lb_snell_k(eta, c);
    if (k3 <= 0.0f || c <= 0.0f) return 1.0f;
    float n1 = fmaxf(1.0f, eta), n3 = fmaxf(1.0f, 1.0f/eta), c3 = sqrtf(k3);
    float f2 = nf*nf, q2 = f2 - n1*n1*fmaxf(0.0f, 1.0f-c*c);
    float q = sqrtf(fabsf(q2)), turn = q*d/nm, cs = 1.0f, sinc = 2.0f*LB_PI*d/nm;
    if (turn > 0.00001f) {
        if (q2 < 0.0f) {
            float e = expf(-4.0f*LB_PI*turn);
            sinc = (1.0f-e)/((1.0f+e)*q);
        } else {
            float sn;
            lb_sincos_turn(turn-floorf(turn), &sn, &cs);
            sinc = sn/q;
        }
    }
    float rs = lb_low_power(n1*c, n3*c3, q2, cs, sinc);
    float rp = lb_low_power(c/n1, c3/n3, q2/(f2*f2), cs, sinc*f2);
    return lb_clamp01(0.5f*(rs+rp));
}

/* At critical incidence recover (i*c)^2 - (i-n)*(i+n) exactly
 * before conversion to float. Indices use 23 fractional bits and c
 * uses 36. Base 512 keeps every convolution and carry in int32.
 * Distinct indices in [1,3] have critical cosine above 2^-13. */
LB_FN float lb_critical_q2(float i, float n, float c, float approx) {
    if (!(i > n && n >= 1.0f && i <= 3.0f && c >= 0.0001220703125f && c < 1.0f &&
          fabsf(approx) < 0.00001f)) return approx;
    int a = (int)(i * 8388608.0f), b = (int)(n * 8388608.0f);
    int x[3], y[4], p[7], z[14];
    for (int j = 0; j < 3; ++j) x[j] = (a >> (9*j)) & 511;
    for (int j = 3; j >= 0; --j) {
        c *= 512.0f;
        y[j] = (int)(c);
        c -= (float)(y[j]);
    }
    for (int j = 0; j < 7; ++j) p[j] = 0;
    for (int j = 0; j < 3; ++j)
        for (int l = 0; l < 4; ++l) p[j+l] += x[j]*y[l];
    for (int j = 0; j < 6; ++j) {
        p[j+1] += p[j] >> 9;
        p[j] &= 511;
    }
    for (int j = 0; j < 14; ++j) z[j] = 0;
    for (int j = 0; j < 7; ++j)
        for (int l = 0; l < 7; ++l) z[j+l] += p[j]*p[l];
    for (int j = 0; j < 3; ++j)
        for (int l = 0; l < 3; ++l)
            z[8+j+l] -= (((a-b) >> (9*j)) & 511) * (((a+b) >> (9*l)) & 511);
    /* Bias before shifting so even negative carries use a positive shift. */
    for (int j = 0; j < 13; ++j) {
        int biased = z[j] + 4194304;
        z[j+1] += (biased >> 9) - 8192;
        z[j] = biased & 511;
    }
    int signum = z[13] < 0 ? -1 : 1;
    int carry = 0;
    float value = 0.0f;
    for (int j = 0; j < 14; ++j) {
        int digit = 512 + signum*z[j] + carry;
        carry = (digit >> 9) - 1;
        value = (value + (float)(digit & 511)) / 512.0f;
    }
    return (float)(signum)*value*256.0f;
}

/* Avoid underflow of both squares in the complex normal wave. */
LB_FN float lb_wave_mod(float x, float y) {
    float m = fmaxf(fabsf(x),fabsf(y));
    if (m > 0.0f && (m < 1.0e-18f || m > 1.0e18f)) {
        x /= m; y /= m;
        return m*sqrtf(x*x+y*y);
    }
    return sqrtf(x*x+y*y);
}
/* Product of characteristic matrices [A,-iB;-iC,D]. For p use
 * the dual admittance q/n^2. Normalize after each layer, since a
 * common real factor cancels from the reflection amplitude. */
LB_FN float lb_stack_power(LbStack layers, int rev, float n0, float n, float k, float c, float nm) {
    c = lb_clamp01(c);
    float t = n0*n0*(1.0f-c*c);
    /* At grazing, factor the index difference before adding the small
     * normal term. Near normal incidence use the tangential form. */
    float normal2 = (n0*c)*(n0*c);
    float exit2 = c <= 0.5f ? (n-n0)*(n+n0)+normal2 : n*n-t;
    if (k == 0.0f) exit2 = lb_critical_q2(n0,n,c,exit2);
    int matched = k == 0.0f && n == n0;
    if (c <= 0.0f || (!matched && k == 0.0f && exit2 <= 0.0f)) return 1.0f;
    float er = n*n-k*k, ei = 2.0f*n*k, re = k == 0.0f ? exit2 : c <= 0.5f ? exit2-k*k : er-t;
    float qr, qi;
    if (k == 0.0f) {
        /* Squaring a small positive exit2 can discard the entire modulus. */
        qr = matched ? n0*c : sqrtf(exit2);
        qi = 0.0f;
    } else {
        float h = sqrtf(0.5f*(lb_wave_mod(re,ei)+fabsf(re)));
        float l = h > 0.0f ? 0.5f*ei/h : 0.0f;
        qr = re >= 0.0f ? h : l;
        qi = re >= 0.0f ? l : h;
    }
    float sum = 0.0f;
    for (int pol = 0; pol < 2; ++pol) {
        float A = 1.0f, B = 0.0f, C = 0.0f, D = 1.0f;
        for (int j = 0; j < 4; ++j) {
            int i = rev != 0 ? 3-j : j;
            float d = layers.d[i];
            if (d <= 0.0f) continue;
            float ni = layers.n[i], f2 = ni*ni;
            float q2 = c <= 0.5f || ni == n0 ? (ni-n0)*(ni+n0)+normal2 : f2-t;
            q2 = lb_critical_q2(n0,ni,c,q2);
            float q = sqrtf(fabsf(q2));
            float turn = q*d/nm, u = 1.0f, v = 2.0f*LB_PI*d/nm;
            if (turn > 0.00001f) {
                if (q2 < 0.0f) {
                    float e = expf(-4.0f*LB_PI*turn);
                    v = (1.0f-e)/((1.0f+e)*q);
                } else {
                    float sn;
                    lb_sincos_turn(turn-floorf(turn), &sn, &u);
                    v = sn/q;
                }
            }
            float w = v*q2;
            if (pol != 0) { v *= f2; w /= f2; }
            float aa = A*u-B*w, bb = A*v+B*u, cc = C*u+D*w, dd = D*u-C*v;
            float scale = fmaxf(fmaxf(fabsf(aa),fabsf(bb)),fmaxf(fabsf(cc),fabsf(dd)));
            if (!(scale > 0.0f)) return 1.0f;
            A = aa/scale; B = bb/scale; C = cc/scale; D = dd/scale;
        }
        float a = n0*c, yr = qr, yi = qi;
        if (pol != 0) {
            a = c/n0;
            if (k == 0.0f) {
                yr = matched ? a : qr/er;
            } else {
                float den = er*er+ei*ei;
                yr = (qr*er+qi*ei)/den;
                yi = (qi*er-qr*ei)/den;
            }
        }
        float x = a*(A+B*yi), y = -a*B*yr, z = D*yr, w = D*yi-C;
        /* Normalize tiny terminal amplitudes before squaring them. */
        float peak = fmaxf(fmaxf(fabsf(x),fabsf(y)),fmaxf(fabsf(z),fabsf(w)));
        if (peak > 0.0f && peak < 1.0e-18f) {
            x /= peak; y /= peak; z /= peak; w /= peak;
        }
        float den = (x+z)*(x+z)+(y+w)*(y+w);
        sum += den > 0.0f ? lb_clamp01(((x-z)*(x-z)+(y-w)*(y-w))/den) : 1.0f;
    }
    return 0.5f*sum;
}
LB_FN float lb_iface(LbFilm film, float eta, float c) {
    float f = lb_fresnel(eta, c);
    if (!lb_film_on(film)) return f;
    if (film.layers.d[0] > 0.0f) {
        float n0 = film.rev != 0 ? film.inside : film.outside;
        float n = film.rev != 0 ? film.outside : film.inside;
        float rstack = lb_stack_power(film.layers, film.rev, n0, n, 0.0f, c, film.nm);
        return f + lb_clamp01(film.weight)*(rstack-f);
    }
    float r = film.ior < 1.0f ? lb_low_film(eta, c, film.ior, film.thickness, film.nm)
                              : lb_film_reflectance(eta, c, film.ior, film.thickness, film.nm);
    return f + lb_clamp01(film.weight) * (r - f);
}

LB_FN float lb_schlick(float f0, float c) {
    float o = fmaxf(0.0f, 1.0f - c), o2 = o * o;
    return f0 + (1.0f - f0) * (o2 * o2 * o);
}

LB_FN float lb_root(float a, float x, float y, float z) {
    return sqrtf((a * x) * (a * x) + (a * y) * (a * y) + z * z);
}

/* Smith weight G2/G1 of a direction with |cos| = cl. Below LB_CL_MIN the weight
 * is taken as zero: cl * (v.z + rv) would underflow further down, outside the
 * range of the error bound (LightBsdfMaskRel.lean), and the weight there is
 * below 1e-11 for v.z >= LB_MU_MIN. */
#define LB_CL_MIN 1e-18f
LB_FN float lb_mask(float a, LbV v, float lx, float ly, float cl) {
    if (cl < LB_CL_MIN) return 0.0f;
    float rv = lb_root(a, v.x, v.y, v.z);
    return cl * (v.z + rv) / (v.z * lb_root(a, lx, ly, cl) + cl * rv);
}

/* Density of the visible normal h per solid angle. The GGX denominator uses
 * 1 - hz^2 = hx^2 + hy^2 to avoid cancellation near the normal. */
LB_FN float lb_visible_d(float a, LbV v, LbV h) {
    float t = h.x * h.x + h.y * h.y + a * a * h.z * h.z;
    float d = a * a / (LB_PI * t * t);
    float c = lb_dot(v, h);
    return c > 0.0f ? d * c * 2.0f / (v.z + lb_root(a, v.x, v.y, v.z)) : 0.0f;
}

/* ---- random walk on the microsurface ------------------------------------ */

#define LB_WALK_MAX 32

LB_FN float lb_rng(uint32_t *state) {
    *state = *state * 747796405u + 2891336453u;
    uint32_t r = ((*state >> ((*state >> 28) + 4u)) ^ *state) * 277803737u;
    return (float)(((r >> 22) ^ r) >> 8) * 0x1p-24f;
}

/* Smith Lambda of GGX; negative (-1 - Lambda) for a downward direction. */
LB_FN float lb_lambda(float a, LbV w) {
    float x = a * w.x / w.z, y = a * w.y / w.z;
    float r = sqrtf(1.0f + x * x + y * y);
    return ((w.z > 0.0f ? r : -r) - 1.0f) / 2.0f;
}

LB_FN LbV lb_walk_half(float a, LbV v, uint32_t *seed) {
    float r1 = lb_rng(seed), r2 = lb_rng(seed);
    return lb_half(a, v, r1, r2);
}

/* Own powf, replacing libm: pow(x, y) = exp2(y log2 x) with the two polynomials of
 * LightBsdfPowLog.lean and LightBsdfPowExp.lean. Every operation is one binary32 multiply, add or
 * divide (build with -ffp-contract=off); the coefficients are the binary32 roundings of
 * 2/ln2A/(2k+1) and ln2A^k/k! with ln2A = 287209/414355. powf_error (LightBsdfPow.lean) bounds the
 * relative error by 36 u + 13 u |y| + 3 u |tau|, u = 2^-24, tau = y log2 x, for x a normal float,
 * |y| <= 1000 and |tau| <= 100; tests/lightbsdf_pow_test.c checks the same operations bit for bit
 * against the Lean model. Outside |tau| <= 100 the exponent is clamped (2^-100 or 2^100). */

/* log2 of a positive normal x: x = M 2^E with M in [0.7071, 1.4142), s = (M-1)/(M+1). */
LB_FN float lb_log2(float x) {
    uint32_t b = lb_f2u(x);
    int32_t e = (int32_t)(b - 0x3f3504f3u) >> 23;
    float m = lb_u2f(b - ((uint32_t)e << 23));
    float s = (m - 1.0f) / (m + 1.0f), z = s * s;
    float p = lb_u2f(0x3ea4258au);
    p = lb_u2f(0x3ed30bb1u) + z * p;
    p = lb_u2f(0x3f13bb63u) + z * p;
    p = lb_u2f(0x3f76384fu) + z * p;
    p = lb_u2f(0x4038aa3bu) + z * p;
    return (float)e + s * p;
}

/* 2^t for |t| <= 100: k = nearest integer, f = t - k, P(f) the degree-6 polynomial, times 2^k. */
LB_FN float lb_exp2(float t) {
    float kf = rintf(t);
    int32_t k = (int32_t)kf;
    float f = t - kf;
    float p = lb_u2f(0x39218489u);
    p = lb_u2f(0x3aaec3ffu) + f * p;
    p = lb_u2f(0x3c1d955bu) + f * p;
    p = lb_u2f(0x3d635847u) + f * p;
    p = lb_u2f(0x3e75fdf0u) + f * p;
    p = lb_u2f(0x3f317218u) + f * p;
    p = 1.0f + f * p;
    return p * lb_u2f((uint32_t)(k + 127) << 23);
}

LB_FN float lb_pow(float x, float y) {
    float t = y * lb_log2(fmaxf(x, 0x1p-126f));
    return lb_exp2(fmaxf(-100.0f, fminf(100.0f, t)));
}

/* Height after a collision draw r in [0, 1). l is the signed Smith lambda of the ray (lb_lambda):
 * positive up, minus (1 + Lambda(-w)) down. Upward this is upHeight and downward downHeight of
 * LightBsdfWalkStep.lean, which prove that it samples the Smith free path and that, in exact
 * arithmetic, the cap at one is never active for a draw that does not escape. In binary32 the
 * escape threshold 1 - u^l is rounded, so the cap absorbs an overshoot of at most about
 * 1.2e-7 / (l u^l) (tests/lightbsdf_walk_dir.c). */
LB_FN float lb_collide(float l, float u, float r) {
    return fminf(1.0f, u * lb_pow(fmaxf(1.0f - r, 0x1p-24f), -1.0f / l));
}

typedef struct {
    LbV wi;        /* exit direction in the starting side's frame */
    int bounces;   /* microfacet interactions */
    int crossings; /* refractions */
} LbWalk;

/* v is the view (v.z > 0), eta the incident over transmitted index on its side.
 * u is the height as the fraction of the surface below the ray. Returns 0 if
 * the walk does not leave within LB_WALK_MAX interactions. */
LB_FN int lb_walk_film(float a, float eta, LbFilm film, LbV v, uint32_t *seed, LbWalk *out) {
    LbV w = lb_v(-v.x, -v.y, -v.z); /* propagation, in the current side's frame */
    float u = 1.0f;
    int flipped = 0;
    out->bounces = out->crossings = 0;
    for (;;) {
        if (w.z > 0.99999f) break;
        if (w.z < -0.99999f) {
            u *= lb_rng(seed);
        } else if (fabsf(w.z) > 1e-5f) {
            float l = LB_WALK_LAMBDA(a, w), r = lb_rng(seed);
            if (w.z > 0.0f && r > 1.0f - lb_pow(u, l)) break; /* escapes */
            u = lb_collide(l, u, r);
        }
        if (out->bounces == LB_WALK_MAX) return 0;
        ++out->bounces;
        LbV from = lb_v(-w.x, -w.y, -w.z);
        LbV h = LB_WALK_HALF(a, from, seed);
        if (lb_rng(seed) < lb_iface(film, eta, lb_dot(from, h))) {
            w = lb_reflect(from, h);
        } else {
            LbV t = lb_refract(eta, from, h);
            w = lb_v(t.x, t.y, -t.z); /* mirror into the other side's frame */
            u = LB_WALK_CROSS(u);
            eta = 1.0f / eta;
            film.rev = 1-film.rev;
            flipped ^= 1;
            ++out->crossings;
        }
        w = lb_normalize(w);
    }
    if (out->bounces == 0) return 0;
    out->wi = lb_v(w.x, w.y, flipped ? -w.z : w.z);
    return 1;
}

LB_FN int lb_walk(float a, float eta, LbV v, uint32_t *seed, LbWalk *out) {
    LbFilm none = {0.0f, 0.0f, 0.0f, 0.0f, {{0},{0}}, 0, 0, 0};
    return lb_walk_film(a, eta, none, v, seed, out);
}

/* ---- evaluation ----------------------------------------------------------- */

enum { LB_COAT, LB_SPEC, LB_GLASS, LB_UP, LB_DOWN, LB_LOBES };

/* A metal of normal reflectance r as an index n + ik (Gulbrandsen 2014): n between its bounds. The colour alone
 * leaves this open. LB_FILM_EDGE is within 0.03 of measured titanium and iron under an oxide of index 2.4 (RMS over
 * thickness, angle and wavelength), 0.14 for gold; a real index is 0.15 to 0.2 off. */
#define LB_FILM_EDGE 0.65f
LB_FN void lb_metal_index(float r, float *n, float *k) {
    r = fmaxf(0.0f, fminf(0.999f, r));
    float t = sqrtf(r);
    *n = LB_FILM_EDGE * (1.0f - r) / (1.0f + r) + (1.0f - LB_FILM_EDGE) * (1.0f + t) / (1.0f - t);
    *k = sqrtf(fmaxf(0.0f, (r * (*n + 1.0f) * (*n + 1.0f) - (*n - 1.0f) * (*n - 1.0f)) / (1.0f - r)));
}
/* |r + z|^2 / |1 + r z|^2 for the amplitudes r at the film's outer and x + iy at its inner face, whose
 * phase has turned by (cs, sn) on the way through the film and back. */
LB_FN float lb_airy_c(float r, float x, float y, float cs, float sn) {
    float a = x * cs - y * sn, b = x * sn + y * cs;
    float n = (r + a) * (r + a) + b * b, d = (1.0f + r * a) * (1.0f + r * a) + r * b * (r * b);
    /* A positive tiny denominator can still describe a transparent resonance. */
    return d > 0.0f ? lb_clamp01(n / d) : 1.0f;
}
/* Unpolarised reflectance at cosine c in air of a film (index nf, d nm) on a metal n + ik. */
LB_FN float lb_film_metal(float n, float k, float c, float nf, float d, float nm) {
    nf = fmaxf(1.0f, nf);
    c = lb_clamp01(c);
    float k2 = ((nf - 1.0f) * (nf + 1.0f) + c * c) / (nf * nf);
    if (!(k2 > 0.0f)) return 1.0f;
    float c2 = sqrtf(k2), turn = nf * d * c2 / nm, sp, cp;
    lb_sincos_turn(turn - floorf(turn), &sp, &cp);
    float cs = 1.0f - 2.0f * sp * sp, sn = 2.0f * sp * cp;
    float er = n * n - k * k, ei = 2.0f * n * k; /* the metal's index squared */
    /* Avoid subtracting nearly equal numbers for a black metal at grazing,
     * and reconstruct the smaller root component from 2 qr qi = ei. */
    float re = (n - 1.0f) * (n + 1.0f) - k * k + c * c;
    float mod = lb_wave_mod(re,ei);
    float hi = sqrtf(0.5f * (mod + fabsf(re)));
    float lo = hi > 0.0f ? 0.5f * ei / hi : 0.0f;
    float qr = re >= 0.0f ? hi : lo, qi = re >= 0.0f ? lo : hi;
    float a = nf * c2, den = (a + qr) * (a + qr) + qi * qi, sum = 0.0f;
    if (!(den > 0.0f)) return 1.0f;
    sum += lb_airy_c((c - a) / (c + a), (a * a - qr * qr - qi * qi) / den, -2.0f * a * qi / den, cs, sn);
    float ur = er * c2, ui = ei * c2, vr = nf * qr, vi = nf * qi; /* (u - v) / (u + v) */
    float xr = ur - vr, xi = ui - vi, yr = ur + vr, yi = ui + vi;
    den = yr * yr + yi * yi;
    if (!(den > 0.0f)) return 1.0f;
    sum += lb_airy_c((nf * c - c2) / (nf * c + c2), (xr * yr + xi * yi) / den, (xi * yr - xr * yi) / den, cs, sn);
    return lb_clamp01(0.5f * sum);
}
/* Under a film: the reflectances of the opaque highlight and of the metal in channel i. */
LB_FN void lb_film_opaque_f(const LbParams *p, int i, float c, float *fs, float *fm) {
    float w = lb_clamp01(p->film.weight), nm = p->film_nm[i], m = lb_clamp01(p->base_metalness);
    if (m < 1.0f && lb_clamp01(p->transmission_weight) < 1.0f) {
        float f0 = lb_clamp01(p->specular_weight) * lb_f0(p->specular_ior), t = sqrtf(f0);
        float r = p->film.layers.d[0] > 0 ?
            lb_stack_power(p->film.layers,0,1.0f,(1+t)/(1-t),0,c,nm) :
            lb_film_reflectance((1.0f - t) / (1.0f + t), c, p->film.ior, p->film.thickness, nm);
        *fs = (1.0f - w) * lb_schlick(f0, c) + w * fminf(r, lb_schlick(p->film.layers.d[0] > 0 ? lb_stack_cap(p->film.layers,f0) : lb_film_f0(f0,p->film.ior), c));
    }
    if (m > 0.0f) {
        float n = p->metal_n[i], k = p->metal_k[i];
        if (!(n > 0.0f)) lb_metal_index(lb_clamp01(p->base_color[i]), &n, &k);
        *fm = (1.0f - w) * *fm + w * (p->film.layers.d[0] > 0 ?
            lb_stack_power(p->film.layers,0,1,n,k,c,nm) : lb_film_metal(n,k,c,p->film.ior,p->film.thickness,nm));
    }
}

typedef struct {
    LbParams p;
    LbWeights w;
    LbV v;            /* view in the frame of its own side, v.z > 0 */
    int inside;
    float a, ac, f0s, f0c, eta, back;
    int walk;
    float prob[LB_LOBES];
} LbState;

/* Returns 0 if the surface scatters nothing. */
LB_FN int lb_prepare(const LbParams *p, LbV wo, LbState *s) {
    s->p = *p;
    s->inside = wo.z < 0.0f;
    s->v = lb_normalize(lb_v(wo.x, wo.y, fabsf(wo.z)));
    if (s->v.z < LB_MU_MIN) s->v.z = LB_MU_MIN;
    s->a = lb_alpha(p->specular_roughness);
    s->ac = lb_alpha(p->coat_roughness);
    s->f0s = lb_spec_f0(p);
    s->f0c = lb_coat_budget(p);
    float n = lb_ior(p->specular_ior);
    /* A thin wall of index 1 under a film is the film alone, a soap bubble. */
    if (p->thin_walled && lb_film_on(p->film)) n = fmaxf(1.0f, fminf(3.0f, p->specular_ior));
    /* Between two media the ratio of their indices counts, which may be below 1. */
    if (p->outer_ior > 0.0f)
        n = fmaxf(1.0f / 3.0f, fminf(3.0f, fmaxf(1.0f, fminf(3.0f, p->specular_ior)) / p->outer_ior));
    s->eta = s->inside && !p->thin_walled ? n : 1.0f / n;
    s->back = lb_iface(lb_glass_film(p, s->inside), s->eta, s->v.z);
    s->w = lb_weights(p, s->v.z);
    s->walk = p->compensate && !p->thin_walled;

    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float below = (s->w.coat_through[0] + s->w.coat_through[1] + s->w.coat_through[2]) / 3.0f;
    float diff = 0.0f;
    for (int i = 0; i < 3; ++i) diff += (s->w.diffuse[i] + s->w.metal_comp[i]) / 3.0f;
    float thin = p->thin_walled ? below * (1.0f - m) * tw * s->w.white_through : 0.0f;
    s->prob[LB_COAT] = cw * lb_albedo_upper(s->ac, s->f0c, s->v.z);
    s->prob[LB_SPEC] = below * ((1.0f - m) * (1.0f - tw) *
                                lb_albedo_upper(s->a, s->f0s, s->v.z) + m);
    s->prob[LB_GLASS] = below * (1.0f - m) * tw;
    s->prob[LB_UP] = below * diff + thin * s->back;
    s->prob[LB_DOWN] = thin * (1.0f - s->back);
    float sum = 0.0f;
    for (int i = 0; i < LB_LOBES; ++i) sum += s->prob[i];
    if (!(sum > 0.0f)) return 0;
    for (int i = 0; i < LB_LOBES; ++i) s->prob[i] /= sum;
    return 1;
}

/* value * |cos| into out[3] and the sampling density. wi is in the frame of the
 * view's side (wi.z < 0 is transmission). *diffuse_out, if set, gets the part
 * of out[] that comes from the cosine lobes. glass_on = 0 leaves out the rough
 * glass that the walk samples. Thick glass under the walk has no evaluated
 * transmission. */
LB_FN float lb_eval_terms_mode(const LbState *s, LbV wi, float out[3], float diffuse_out[3],
                                  int glass_on, int reciprocal) {
    const LbParams *p = &s->p;
    LbV v = s->v;
    float cw = lb_clamp01(p->coat_weight);
    float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
    float pdf = 0.0f;
    for (int i = 0; i < 3; ++i) { out[i] = 0.0f; if (diffuse_out) diffuse_out[i] = 0.0f; }
    if (wi.z > 0.0f) {
        LbV h = lb_normalize(lb_v(v.x + wi.x, v.y + wi.y, v.z + wi.z));
        float voh = lb_dot(v, h);
        if (voh <= 0.0f) return 0.0f;
        float lam = wi.z / LB_PI;
        float d = lb_visible_d(s->a, v, h) / (4.0f * voh);
        float dc = lb_visible_d(s->ac, v, h) / (4.0f * voh);
        float g = lb_mask(s->a, v, wi.x, wi.y, wi.z) * d;
        float coat = cw * lb_schlick(s->f0c, voh) * lb_mask(s->ac, v, wi.x, wi.y, wi.z) * dc;
        float f = lb_iface(lb_glass_film(p, s->inside), s->eta, voh);
        float glass = (glass_on ? f * g : 0.0f) + (p->thin_walled ? s->w.white_through * s->back * lam : 0.0f);
        /* The EXT-003 reference uses one-sided attenuation. In the reciprocal
         * mode each elastic reflection term takes the smaller of its two
         * layer budgets. Keep the sampling probabilities view-conditioned. */
        LbWeights in_w = s->w;
        float back = s->back;
        int opaque = lb_film_opaque(p);
        if (reciprocal) {
            in_w = lb_weights(p, wi.z);
            if (p->thin_walled) back = lb_iface(lb_glass_film(p, s->inside), s->eta, wi.z);
        }
        for (int i = 0; i < 3; ++i) {
            float bc = lb_clamp01(p->base_color[i]);
            float cos_part = s->w.diffuse[i] * lam + s->w.metal_comp[i] * lam;
            float fs = lb_schlick(s->f0s, voh), fm = lb_schlick(bc, voh);
            if (m > 0.0f && p->metal_n[i] > 0.0f && (!opaque || p->film.weight < 1.0f))
                fm = lb_film_metal(p->metal_n[i], p->metal_k[i], voh, 1.0f, 0.0f, 550.0f);
            if (cw > 0 && p->coat_layers.d[0] > 0 && p->film_nm[i] > 0) {
                float rc = lb_stack_power(p->coat_layers,0,1,lb_ior(p->coat_ior),0,voh,p->film_nm[i]);
                coat = cw * fminf(rc,lb_schlick(s->f0c,voh)) * lb_mask(s->ac,v,wi.x,wi.y,wi.z) * dc;
            }
            if (opaque) lb_film_opaque_f(p, i, voh, &fs, &fm);
            float spec = (1.0f - m) * (1.0f - tw) * fs * g + m * fm * g;
            if (reciprocal) {
                float co = s->w.coat_through[i], ci = in_w.coat_through[i];
                float diffuse = fminf(co * s->w.diffuse[i], ci * in_w.diffuse[i]);
                float metal = fminf(co * s->w.metal_comp[i], ci * in_w.metal_comp[i]);
                float thin = p->thin_walled ? fminf(co * s->w.white_through * s->back,
                                                    ci * in_w.white_through * back) : 0.0f;
                float beneath = spec + (glass_on ? (1.0f - m) * tw * f * g : 0.0f);
                out[i] = coat + fminf(co, ci) * beneath +
                         (diffuse + metal + (1.0f - m) * tw * thin) * lam;
                if (diffuse_out) diffuse_out[i] = (diffuse + metal) * lam;
            } else {
                out[i] = coat + s->w.coat_through[i] * (spec + (1.0f - m) * tw * glass + cos_part);
                if (diffuse_out) diffuse_out[i] = s->w.coat_through[i] * cos_part;
            }
        }
        pdf = s->prob[LB_COAT] * dc + s->prob[LB_SPEC] * d + (glass_on ? s->prob[LB_GLASS] * f * d : 0.0f) +
              s->prob[LB_UP] * lam;
    } else if (wi.z < 0.0f) {
        float ci = -wi.z, val = 0.0f, comp = 0.0f, lam = ci / LB_PI;
        /* The surface tint; with a positive depth the volume tints instead. */
        int tint = p->thin_walled || p->transmission_depth <= 0.0f;
        if (p->thin_walled) {
            LbV h = lb_normalize(lb_v(v.x + wi.x, v.y + wi.y, v.z + ci));
            float voh = lb_dot(v, h);
            if (voh > 0.0f) {
                float d = lb_visible_d(s->a, v, h) / (4.0f * voh);
                float f = lb_iface(lb_glass_film(p, s->inside), s->eta, voh);
                val = (1.0f - f) * lb_mask(s->a, v, wi.x, wi.y, ci) * d;
                pdf = s->prob[LB_GLASS] * (1.0f - f) * d;
            }
            comp = s->w.white_through * (1.0f - s->back) * lam;
            pdf += s->prob[LB_DOWN] * lam;
        } else if (!s->walk) {
            float e = 1.0f / s->eta;
            LbV raw = lb_v(v.x + e * wi.x, v.y + e * wi.y, v.z + e * wi.z);
            float sign = raw.z < 0.0f ? -1.0f : 1.0f;
            LbV hn = lb_normalize(raw);
            LbV h = lb_v(sign * hn.x, sign * hn.y, sign * hn.z);
            float voh = lb_dot(v, h), vih = lb_dot(wi, h);
            if (voh > 0.0f && vih < 0.0f) {
                float jac = e * e * -vih / ((voh + e * vih) * (voh + e * vih));
                float d = lb_visible_d(s->a, v, h) * jac;
                float f = lb_iface(lb_glass_film(p, s->inside), s->eta, voh);
                val = (1.0f - f) * lb_mask(s->a, v, wi.x, wi.y, ci) * d;
                pdf = s->prob[LB_GLASS] * (1.0f - f) * d;
            }
        }
        for (int i = 0; i < 3; ++i) {
            float t = tint ? lb_clamp01(p->transmission_color[i]) : 1.0f;
            float k = s->w.coat_through[i] * (1.0f - m) * tw * t;
            out[i] = k * (val + comp);
            if (diffuse_out) diffuse_out[i] = k * comp;
        }
    }
    return pdf;
}

LB_FN float lb_eval_terms(const LbState *s, LbV wi, float out[3], float diffuse_out[3], int glass_on) {
    return lb_eval_terms_mode(s, wi, out, diffuse_out, glass_on, 0);
}

LB_FN float lb_eval_local(const LbState *s, LbV wi, float out[3], float diffuse_out[3]) {
    return lb_eval_terms(s, wi, out, diffuse_out, 1);
}

/* wo, wi in the outward-normal frame. */
LB_FN float lb_eval(const LbParams *p, LbV wo, LbV wi, float out[3]) {
    LbState s;
    if (!lb_prepare(p, wo, &s)) { out[0] = out[1] = out[2] = 0.0f; return 0.0f; }
    if (s.inside) wi.z = -wi.z;
    return lb_eval_local(&s, wi, out, 0);
}

typedef struct {
    LbV wi;          /* outward-normal frame */
    float weight[3]; /* value * |cos| / pdf */
    float pdf;
    int transmitted; /* wi is on the other side of the surface */
    int delta;       /* light sampling cannot produce it: MIS weight one */
} LbSample;

/* r0 picks the lobe, (r1, r2) the direction, r3 reflection or refraction;
 * seed drives the walk. Returns 0 for an absorbed sample. */
LB_FN int lb_sample_mode(const LbParams *p, int reciprocal, LbV wo, float r0, float r1, float r2, float r3,
                            uint32_t seed, LbSample *out) {
    LbState s;
    if (!lb_prepare(p, wo, &s)) return 0;
    int lobe = 0;
    float acc = 0.0f;
    for (int i = 0; i < LB_LOBES; ++i) {
        if (s.prob[i] <= 0.0f) continue;
        lobe = i;
        acc += s.prob[i];
        if (r0 < acc) break;
    }
    out->delta = 0;
    if (s.walk && lobe == LB_GLASS) {
        LbWalk k;
        if (!lb_walk_film(s.a, s.eta, lb_glass_film(p, s.inside), s.v, &seed, &k)) return 0;
        LbV l = lb_normalize(k.wi);
        float m = lb_clamp01(p->base_metalness), tw = lb_clamp01(p->transmission_weight);
        for (int i = 0; i < 3; ++i) {
            float t = 1.0f;
            if (p->transmission_depth <= 0.0f)
                for (int c = 0; c < k.crossings; ++c) t *= lb_clamp01(p->transmission_color[i]);
            float pass = s.w.coat_through[i];
            if (reciprocal && l.z > 0.0f)
                pass = fminf(pass, lb_weights(p, l.z).coat_through[i]);
            out->weight[i] = pass * (1.0f - m) * tw * t / s.prob[LB_GLASS];
        }
        out->transmitted = l.z < 0.0f;
        out->delta = !(k.bounces == 1 && l.z > 0.0f);
        out->pdf = s.prob[LB_GLASS];
        if (!out->delta) {
            float val[3];
            out->pdf = lb_eval_local(&s, l, val, 0);
            if (!(out->pdf > 0.0f)) return 0;
        }
        if (s.inside) l.z = -l.z;
        out->wi = l;
        return 1;
    }
    LbV wi;
    if (lobe == LB_UP || lobe == LB_DOWN) {
        float r = sqrtf(r1), sp, cp;
        lb_sincos_turn(r2, &sp, &cp);
        float z = sqrtf(fmaxf(0.0f, 1.0f - r1));
        wi = lb_v(r * cp, r * sp, lobe == LB_UP ? z : -z);
    } else {
        LbV h = lb_half(lobe == LB_COAT ? s.ac : s.a, s.v, r1, r2);
        wi = lb_reflect(s.v, h);
        if (lobe == LB_GLASS && r3 >= lb_iface(lb_glass_film(p, s.inside), s.eta, lb_dot(s.v, h))) {
            if (p->thin_walled) wi.z = -wi.z;
            else wi = lb_refract(s.eta, s.v, h);
            if (!(wi.z < 0.0f)) return 0;
        } else if (!(wi.z > 0.0f)) {
            return 0;
        }
    }
    wi = lb_normalize(wi);
    float val[3];
    float pdf = lb_eval_terms_mode(&s, wi, val, 0, !s.walk, reciprocal);
    if (!(pdf > 0.0f)) return 0;
    for (int i = 0; i < 3; ++i) out->weight[i] = val[i] / pdf;
    /* light sampling weighs against the full mixture, walk included */
    if (s.walk) {
        float all[3];
        pdf = lb_eval_local(&s, wi, all, 0);
    }
    out->pdf = pdf;
    out->transmitted = wi.z < 0.0f;
    if (s.inside) wi.z = -wi.z;
    out->wi = wi;
    return 1;
}

LB_FN int lb_sample(const LbParams *p, LbV wo, float r0, float r1, float r2, float r3,
                    uint32_t seed, LbSample *out) {
    return lb_sample_mode(p, 0, wo, r0, r1, r2, r3, seed, out);
}

#endif /* MTLXRENDER_LIGHTBSDF_H_ */
