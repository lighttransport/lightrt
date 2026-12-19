// light_hair.glsl - LightHairBSDF (EXT-005) in GLSL: a float port of examples/mtlxrender/light_hair.h
// (offset-h interface). tests/light_hair_vk_test replays it against the C double reference.
//
// Float differences from the C port: the longitudinal term uses the exponentially scaled Bessel function,
// exp(-si so / v + z - 1/v) I0e(z) / (v (1 - exp(-2/v))) with z = ci co / v, so it does not overflow for
// small roughness; I0e uses its power series for z < 12 and the asymptotic series above.
#ifndef LIGHT_HAIR_GLSL
#define LIGHT_HAIR_GLSL

const float LH_PI = 3.14159265358979;
const float LH_EU_550 = 0.697, LH_EU_EXP = -3.33, LH_PH_550 = 0.4, LH_PH_EXP = -4.7;
const float LH_A1 = 0.807898788, LH_A2 = 0.727078261, LH_A3 = 7.82078814e-16;
const float LH_B1 = 1.94757137, LH_B2 = 0.0463706519, LH_AZ_K = 0.348644516;
const float LH_ECC_K = 0.501869387, LH_ECC_Q = 1.1327055, LH_ECC_R = 2.51495652;
const float LH_TILT_R = 0.585203958, LH_TILT_TT0 = 1.28289557, LH_TILT_TT1 = 1.60037431;
const float LH_TILT_TRT0 = 1.0495333, LH_TILT_TRT1 = 0.613450057;   // common/light_hair_tables.inc

struct LhParams {
    float ior, vR, sR, vTT, sTT, vTRT, sTRT, cuticle;
    float eumelanin, pheomelanin;
    float dye[9];
    float medulla, medulla_scatter, medulla_melanin, voids, g;
    float aspect;        // equal-area cross-section aspect, 1 = round
    bool facet_shifts;   // cuticle shifts calibrated to tilted facets
};

float lh_internal_fresnel(LhParams p, float f, float so) {
    float b = clamp(p.aspect, 0.3, 1.0);
    if (b >= 1.0) return f;
    return min(1.0, f + LH_ECC_K * pow(1.0 - b, LH_ECC_Q) * (1.0 + LH_ECC_R * so * so) * (1.0 - f));
}

float lh_sigma_a(LhParams p, float nm) {
    float d = clamp(nm - 380.0, 0.0, 400.0) / 50.0;
    int i = min(int(d), 7);
    float f = d - float(i), dye = p.dye[i] * (1.0 - f) + p.dye[i + 1] * f;
    return max(0.0, p.eumelanin) * LH_EU_550 * pow(nm / 550.0, LH_EU_EXP) +
           max(0.0, p.pheomelanin) * LH_PH_550 * pow(nm / 550.0, LH_PH_EXP) + max(0.0, dye);
}

float lh_pade(float x) { return 1.0 / (1.0 + x + 0.5 * x * x + x * x * x / 6.0); }

float lh_seg(float mus, float mua, float len, out float T) {
    float mut = mus + mua;
    T = exp(-mut * len);
    return mut > 0.0 ? mus / mut * (1.0 - T) : 0.0;
}

void lh_lobes(LhParams p, float sa, float f, float f2, float cg, float sg, float cosT, out float a[5]) {
    float m = clamp(p.medulla, 0.0, 0.9);
    float mus_m = max(0.0, p.medulla_scatter), mus_c = max(0.0, p.voids);
    float sa_m = max(0.0, p.medulla_melanin) * sa, g = clamp(p.g, 0.0, 0.95);
    float as = abs(sg);   // (m - |sg|)(m + |sg|): no cancellation at the medulla's edge
    float L = 2.0 * cg / cosT, Lm = 2.0 * sqrt(max(0.0, (m - as) * (m + as))) / cosT, Lc = max(0.0, L - Lm);
    float T1, T2, T3;
    float s1 = lh_seg(mus_c, sa, Lc * 0.5, T1), s2 = lh_seg(mus_m, sa_m, Lm, T2), s3 = lh_seg(mus_c, sa, Lc * 0.5, T3);
    float t = T1 * T2 * T3, sig_m = T1 * s2, sig_c = s1 + T1 * T2 * s3;
    float oneF = 1.0 - f, oneF2 = 1.0 - f2, d = 1.0 - f2 * t;
    a[0] = f;
    a[1] = oneF * oneF2 * t;
    a[2] = oneF * f2 * oneF2 * t * t;
    a[3] = d > 0.0 ? oneF * f2 * f2 * oneF2 * t * t * t / d : 0.0;
    float k = d > 0.0 ? oneF / d : 0.0;
    float vm = sa_m + mus_m > 0.0 ? sqrt(sa_m / (sa_m + mus_m * (1.0 - g))) : 1.0;
    float rho_m = lh_pade(LH_A1 * sa * (1.0 - m) + LH_A2 * sa) * (1.0 - vm) / (1.0 + LH_A3 * vm);
    float rho_c = lh_pade(LH_B1 * sa / sqrt(sa + LH_B2 * mus_c * (1.0 - g) + 1e-12));
    a[4] = rho_m * k * sig_m + rho_c * k * sig_c;
}

// e^-z I0(z), z >= 0
float lh_i0e(float z) {
    if (z < 30.0) {
        float a = z * z * 0.25, term = 1.0, acc = 1.0;
        for (int k = 1; k < 160; ++k) {
            term *= a / float(k * k);
            acc += term;
            if (term < acc * 1e-8) break;
        }
        return acc * exp(-z);
    }
    float r = 1.0 / z;
    return inversesqrt(2.0 * LH_PI * z) * (1.0 + r * (0.125 + r * (0.0703125 + r * (0.0732421875 + r * 0.112152099609375))));
}
float lh_fresnel(float eta, float c) {
    float g2 = eta * eta + c * c - 1.0;
    if (g2 < 0.0) return 1.0;
    float g = sqrt(g2), r = (g - c) / (g + c), q = (c * (g + c) - 1.0) / (c * (g - c) + 1.0);
    return 0.5 * r * r * (1.0 + q * q);
}
float lh_long(float v, float si, float ci, float so, float co) {
    float z = ci * co / v;
    return exp(-(si * so) / v + z - 1.0 / v) * lh_i0e(z) / (v * (1.0 - exp(-2.0 / v)));
}
float lh_logistic(float x, float s) {
    float e = exp(-abs(x) / s);   // symmetric in x
    float span = 1.0 / (1.0 + exp(-LH_PI / s)) - 1.0 / (1.0 + exp(LH_PI / s));
    return e / (s * (1.0 + e) * (1.0 + e)) / span;
}
float lh_wrap(float a) {
    a = mod(a + LH_PI, 2.0 * LH_PI);
    return a - LH_PI;
}
float lh_shift(LhParams p, int k, float alpha, float co) {
    if (k == 3) return 0.0;
    float s = 1.0;
    if (p.facet_shifts) {
        float gc = 1.0 / max(co, 0.05) - 1.0;
        s = k == 0 ? LH_TILT_R : (k == 1 ? LH_TILT_TT0 + LH_TILT_TT1 * gc : LH_TILT_TRT0 + LH_TILT_TRT1 * gc);
    }
    return (2.0 - 3.0 * float(k)) * alpha * s;
}

struct LhGeo {
    bool ok;
    vec3 T, ex, ey;
    float so, co, gammaO, gammaT, sg, cg, f, f2, cosT;   // sg = sin gamma_t = h / eta', exact
    float w[5];
};

LhGeo lh_geometry(LhParams p, vec3 T, vec3 wo, float h) {
    LhGeo G;
    G.ok = false;
    G.T = T;
    G.so = dot(wo, T);
    G.co = sqrt(max(0.0, 1.0 - G.so * G.so));
    for (int k = 0; k < 5; ++k) G.w[k] = 0.0;
    if (G.co < 1e-6) return G;
    G.ex = (wo - T * G.so) / G.co;
    G.ey = cross(T, G.ex);
    h = clamp(h, -1.0, 1.0);
    float eta = p.ior;
    G.gammaO = asin(h);
    float etaP = sqrt(max(0.0, eta * eta - G.so * G.so)) / G.co;
    G.sg = clamp(h / etaP, -1.0, 1.0);
    G.cg = sqrt(max(0.0, (1.0 - G.sg) * (1.0 + G.sg)));
    G.gammaT = asin(G.sg);
    float sinT = G.so / eta;
    G.cosT = sqrt(max(0.0, 1.0 - sinT * sinT));
    G.f = lh_fresnel(eta, G.co * cos(G.gammaO));
    G.f2 = lh_internal_fresnel(p, G.f, G.so);
    float sum = 0.0;
    for (int j = 0; j < 3; ++j) {
        float a[5];
        lh_lobes(p, lh_sigma_a(p, 450.0 + 100.0 * float(j)), G.f, G.f2, G.cg, G.sg, G.cosT, a);
        for (int k = 0; k < 5; ++k) G.w[k] += a[k];
    }
    for (int k = 0; k < 5; ++k) sum += G.w[k];
    if (!(sum > 0.0)) return G;
    for (int k = 0; k < 5; ++k) G.w[k] /= sum;
    G.ok = true;
    return G;
}

// values at three wavelengths (BCSDF x |cos theta_i|); returns the solid-angle pdf of the C sampler
float lh_eval(LhParams p, LhGeo G, vec3 wi, vec3 nm, out vec3 val) {
    val = vec3(0.0);
    if (!G.ok) return 0.0;
    float si = dot(wi, G.T), ci = sqrt(max(0.0, 1.0 - si * si));
    if (ci < 1e-6) return 0.0;
    float thetaI = asin(clamp(si, -1.0, 1.0)), phi = atan(dot(wi, G.ey), dot(wi, G.ex));
    float alpha = LH_PI * p.cuticle - LH_PI * 0.5;
    float v[4] = float[4](p.vR, p.vTT, p.vTRT, p.vTRT);
    float sc[3] = float[3](p.sR, p.sTT, p.sTRT);
    float ti[4];
    for (int k = 0; k < 4; ++k) ti[k] = thetaI + lh_shift(p, k, alpha, G.co);
    float m[4], nAz[3];
    for (int k = 0; k < 4; ++k) m[k] = lh_long(v[k], sin(ti[k]), cos(ti[k]), G.so, G.co);
    for (int k = 0; k < 3; ++k) {
        float Phi = 2.0 * float(k) * G.gammaT - 2.0 * G.gammaO + float(k) * LH_PI;
        nAz[k] = lh_logistic(lh_wrap(phi - Phi), sc[k] * sqrt(LH_PI / 8.0));
    }
    float nS = (1.0 + LH_AZ_K * cos(phi)) / (2.0 * LH_PI);
    for (int i = 0; i < 3; ++i) {
        float a[5];
        lh_lobes(p, lh_sigma_a(p, nm[i]), G.f, G.f2, G.cg, G.sg, G.cosT, a);
        float acc = a[3] * m[3] / (2.0 * LH_PI);
        for (int k = 0; k < 3; ++k) acc += a[k] * m[k] * nAz[k];
        val[i] = acc + a[4] * 0.5 * nS;
    }
    float pdf = 0.0;
    for (int k = 0; k < 4; ++k) {
        if (G.w[k] <= 0.0) continue;
        float tp = thetaI + lh_shift(p, k, alpha, G.co);
        if (abs(tp) > LH_PI * 0.5) continue;
        float mm = lh_long(v[k], sin(tp), cos(tp), G.so, G.co);
        pdf += G.w[k] * mm * cos(tp) * (k < 3 ? nAz[k] : 1.0 / (2.0 * LH_PI)) / ci;
    }
    return pdf + G.w[4] * 0.5 * nS;
}

#endif
