// spt_volume.glsl - volumes on Vulkan, included by spt_shade.comp for spt_volume.spv.h
// (SPT_VOLUME): a port of spt_volume.h, ../../mtlxrender/light_volume.h and tinyvdb's
// tinyvdb_bricks_device.h. Keep them in step.
//   mode 1  after the closest hits, before the graph and shading passes: spt_k_volume
//   mode 2  after the occlusion test: spt_k_volume_shadow
// Mode 1 also draws the flame sample of the surface that the path goes on to, so that the shading
// shaders need no grids: S[i].L = radiance and density per squared distance, srays = the point.

struct Field {
    uint bits, top, top_max, child, child_max, data, range, dens; // word offsets in VD; bits 0: absent
    int cells;
    int dim[3];
    float lo[3], hi[3], w2i[12], i2w[12];
};
struct Volume {
    uint temp_is_soot;
    float t_scale, t_off, g0, g1, gw, bb, soot_max, ks, ks_exponent;
    float table[243]; // absorption, scattering, emission: 81 each
};
layout(std430, binding = 15) readonly buffer VolumeInfo {
    int vol_n;
    uint nflame, flame_off;
    float bb_norm;
    Volume V[8];
    Field F[24]; // density, soot, temperature of each volume
};
layout(std430, binding = 16) readonly buffer VolumeData { uint VD[]; };
#define vdf(i) uintBitsToFloat(VD[i])

const uint NONE = 0xffffffffu;
struct Cell { float t0, t1, bound; uint brick; ivec3 lo; int size; };

// ---- pcg32 (LvRng) in 32-bit halves: x = low, y = high
uvec2 rng_state, rng_inc;
uvec2 add64(uvec2 a, uvec2 b) { uint c; uint l = uaddCarry(a.x, b.x, c); return uvec2(l, a.y + b.y + c); }
uint lv_u32() {
    const uvec2 s = rng_state, m = uvec2(0x4C957F2Du, 0x5851F42Du);
    uint hi, lo;
    umulExtended(s.x, m.x, hi, lo);
    rng_state = add64(uvec2(lo, hi + s.x * m.y + s.y * m.x), rng_inc);
    const uvec2 q = uvec2(s.x >> 18 | s.y << 14, s.y >> 18) ^ s;
    const uint x = q.x >> 27 | q.y << 5, k = s.y >> 27;
    return x >> k | x << ((32u - k) & 31u);
}
float lv_rnd() { return float(lv_u32() >> 8) * (1.0 / 16777216.0); }
float lv_free_path() { return -log(1.0 - lv_rnd()); }
void vol_rng(uint i, uint pass_, uint d1, uint dim) {
    const uint a = hash4(i, pass_ ^ (pc.seed << 16), d1, dim), b = hash4(i, pass_ ^ (pc.seed << 16), d1, dim + 1u);
    rng_state = uvec2(0u);
    rng_inc = uvec2(b << 1 | 1u, b >> 31);
    lv_u32();
    rng_state = add64(rng_state, uvec2(0x748fea9bu, a ^ 0x853c49e6u));
    lv_u32();
}

float max3(vec3 a) { return max(a.x, max(a.y, a.z)); }

// ---- what the path sees of each volume (LvLanes)
vec3 l_st[8], l_ss[8], l_em[8], l_ks[8];
void vdb_lanes(vec3 nm) {
    for (int j = 0; j < 3; j++) {
        const float x = min(max((nm[j] - 380.0) * 0.2, 0.0), 80.0 - 1e-3);
        const int k = int(x);
        const float f = x - float(k);
        for (int i = 0; i < vol_n; i++) {
            vec3 c;
            for (int q = 0; q < 3; q++) c[q] = V[i].table[81 * q + k] * (1.0 - f) + V[i].table[81 * q + k + 1] * f;
            l_st[i][j] = c.x + c.y;
            l_ss[i][j] = c.y;
            l_em[i][j] = c.z;
            l_ks[i][j] = V[i].ks > 0.0 ? V[i].ks * pow(560.0 / nm[j], V[i].ks_exponent) : 0.0;
        }
    }
}

// ---- phase function
float lv_hg(float g, float c) {
    const float q = max(1.0 + g * g - 2.0 * g * c, 1e-7);
    return (1.0 - g * g) / (4.0 * PI * q * sqrt(q));
}
float lv_phase(int v, float c) { return (1.0 - V[v].gw) * lv_hg(V[v].g0, c) + V[v].gw * lv_hg(V[v].g1, c); }
float lv_phase_sample(int v, vec3 d, float u0, float u1, float u2, out vec3 w) {
    const float g = u0 < V[v].gw ? V[v].g1 : V[v].g0;
    float c;
    if (abs(g) < 1e-3) c = 1.0 - 2.0 * u1;
    else {
        const float s = (1.0 - g * g) / (1.0 + g - 2.0 * g * u1);
        c = (1.0 + g * g - s * s) / (2.0 * g);
    }
    c = clamp(c, -1.0, 1.0);
    const float r = sqrt(max(0.0, 1.0 - c * c)), ph = 2.0 * PI * u2;
    const float sg = d.z < 0.0 ? -1.0 : 1.0, a = -1.0 / (sg + d.z), b = d.x * d.y * a;
    w = r * cos(ph) * vec3(1.0 + sg * d.x * d.x * a, sg * b, -sg * d.x) +
        r * sin(ph) * vec3(b, sg + d.y * d.y * a, -d.y) + c * d;
    return lv_phase(v, c);
}

vec3 lv_blackbody(vec3 nm, float kelvin) {
    vec3 B = vec3(0.0);
    if (!(kelvin > 0.0)) return B;
    for (int j = 0; j < 3; j++) {
        const float x = 1.4387769e7 / (nm[j] * kelvin);
        if (!(x < 80.0)) continue;
        const float l = 560.0 / nm[j], l2 = l * l;
        B[j] = bb_norm * l2 * l2 * l / (exp(x) - 1.0);
    }
    return B;
}

// ---- brick tree
float brick_value(uint g, uint b, uint i) {
    const uint k = b * 729u + i, o = F[g].data;
    if (F[g].bits == 32u) return vdf(o + k);
    const uint q = F[g].bits == 16u ? VD[o + (k >> 1)] >> (16u * (k & 1u)) & 0xffffu : VD[o + (k >> 2)] >> (8u * (k & 3u)) & 0xffu;
    return vdf(F[g].range + 2u * b) + vdf(F[g].range + 2u * b + 1u) * float(q);
}
float brick_eval(uint g, Cell c, vec3 x) {
    if (c.brick == NONE) return c.bound;
    const vec3 q = clamp(x - vec3(c.lo), 0.0, 8.0);
    const ivec3 i = min(ivec3(q), ivec3(7));
    const vec3 f = q - vec3(i);
    const uint k = uint(i.x + 9 * (i.y + 9 * i.z));
    float v[2];
    for (uint z = 0u; z < 2u; z++) {
        const uint kz = k + 81u * z;
        const float a = brick_value(g, c.brick, kz), b = brick_value(g, c.brick, kz + 1u);
        const float d = brick_value(g, c.brick, kz + 9u), e = brick_value(g, c.brick, kz + 10u);
        const float lo = a + (b - a) * f.x, hi = d + (e - d) * f.x;
        v[z] = lo + (hi - lo) * f.y;
    }
    return v[0] + (v[1] - v[0]) * f.z;
}
Cell brick_find(uint g, ivec3 i) {
    Cell c;
    c.t0 = c.t1 = 0.0;
    const uint t = uint((i.x >> 7) + F[g].dim[0] * ((i.y >> 7) + F[g].dim[1] * (i.z >> 7)));
    const uint node = VD[F[g].top + t];
    const float m = vdf(F[g].top_max + t);
    c.brick = NONE;
    if (node == NONE || !(m > 0.0)) {
        c.bound = m;
        c.size = 128;
    } else {
        const uint k = node * 4096u + uint((i.x >> 3 & 15) + 16 * ((i.y >> 3 & 15) + 16 * (i.z >> 3 & 15)));
        c.bound = vdf(F[g].child_max + k);
        c.brick = VD[F[g].child + k];
        c.size = 8;
    }
    c.lo = i & ivec3(~(c.size - 1));
    return c;
}
bool in_box(uint g, vec3 x) {
    for (int a = 0; a < 3; a++) if (!(x[a] >= F[g].lo[a] && x[a] <= F[g].hi[a])) return false;
    return true;
}
vec3 to_index(uint g, vec3 p, float w) {
    vec3 r;
    for (int a = 0; a < 3; a++)
        r[a] = F[g].w2i[4 * a] * p.x + F[g].w2i[4 * a + 1] * p.y + F[g].w2i[4 * a + 2] * p.z + F[g].w2i[4 * a + 3] * w;
    return r;
}
float field_at(uint g, vec3 p) {
    const vec3 x = to_index(g, p, 1.0);
    return in_box(g, x) ? brick_eval(g, brick_find(g, ivec3(x)), x) : 0.0;
}
Cell brick_step(uint g, vec3 o, vec3 d, float t) {
    ivec3 i;
    float m = 0.0;
    for (int a = 0; a < 3; a++) {
        const float x = o[a] + t * d[a], n = float(F[g].dim[a] * 128);
        i[a] = x > 0.0 ? (x < n ? int(x) : F[g].dim[a] * 128 - 1) : 0;
        if (d[a] < 0.0 && x == float(i[a]) && i[a] > 0) i[a]--;
        m = max(m, abs(d[a]));
    }
    Cell c = brick_find(g, i);
    float t1 = 3.0e38;
    for (int a = 0; a < 3; a++)
        if (d[a] != 0.0) t1 = min(t1, (float(d[a] > 0.0 ? c.lo[a] + c.size : c.lo[a]) - o[a]) / d[a]);
    c.t0 = t;
    c.t1 = max(t1, t + abs(t) * 1e-6 + 1e-6 / m);
    return c;
}

// ---- fields along a ray; W[2 i]: density, W[2 i + 1]: soot of volume i, in field 3 i and 3 i + 1
struct Walk { vec3 o, d; float t0, t1; Cell c; };
Walk W[16];
uint fld(int w) { return uint(3 * (w >> 1) + (w & 1)); }

bool walk_start(int w, vec3 o, vec3 d, float tmax) {
    const uint g = fld(w);
    W[w].c.t1 = -1.0;
    W[w].c.bound = 0.0;
    W[w].c.brick = NONE;
    float a0 = 0.0, a1 = tmax;
    if (F[g].bits != 0u) {
        const vec3 io = to_index(g, o, 1.0), id = to_index(g, d, 0.0);
        bool hit = true;
        for (int a = 0; a < 3; a++) {
            if (id[a] == 0.0) {
                if (!(io[a] >= F[g].lo[a] && io[a] <= F[g].hi[a])) hit = false;
                continue;
            }
            const float inv = 1.0 / id[a], n = (F[g].lo[a] - io[a]) * inv, f = (F[g].hi[a] - io[a]) * inv;
            a0 = max(a0, min(n, f));
            a1 = min(a1, max(n, f));
        }
        if (hit && a0 < a1) {
            W[w].o = io;
            W[w].d = id;
            W[w].t0 = a0;
            W[w].t1 = a1;
            return true;
        }
    }
    W[w].t0 = W[w].t1 = 3.0e38;
    return false;
}
float walk_bound(int w, float t, inout float end) {
    if (t < W[w].t0) { end = min(end, W[w].t0); return 0.0; }
    if (t >= W[w].t1) return 0.0;
    if (!(t < W[w].c.t1)) W[w].c = brick_step(fld(w), W[w].o, W[w].d, t);
    end = min(end, min(W[w].c.t1, W[w].t1));
    return W[w].c.bound;
}
float walk_value(int w, float t) {
    if (t < W[w].t0 || t >= W[w].t1 || !(W[w].c.bound > 0.0)) return 0.0;
    return brick_eval(fld(w), W[w].c, W[w].o + t * W[w].d);
}
float lv_soot(int v, float value) { return clamp(value / V[v].soot_max, 0.0, 1.0); }

bool lv_begin(vec3 o, vec3 d, float tmax, out float t0, out float t1) {
    t0 = 3.0e38;
    t1 = 0.0;
    for (int w = 0; w < 2 * vol_n; w++)
        if (walk_start(w, o, d, tmax)) { t0 = min(t0, W[w].t0); t1 = max(t1, W[w].t1); }
    return t0 < t1;
}
float lv_rate(int i, float a) { return a * max(max3(l_st[i]), 1e-3 * max3(l_em[i])); }
float lv_majorant(float t, inout float end) {
    float M = 0.0;
    for (int i = 0; i < vol_n; i++) {
        const float a = walk_bound(2 * i, t, end), b = walk_bound(2 * i + 1, t, end);
        if (a > 0.0) M += lv_rate(i, a);
        if (b > 0.0) M += lv_soot(i, b) * max3(l_ks[i]);
    }
    return M * (1.0 + 1e-6);
}
float next_after(float t) { return uintBitsToFloat(floatBitsToUint(max(t, 1e-30)) + 1u); }
bool lv_roulette(inout vec3 T) {
    const float m = max3(T);
    if (m >= 0.05) return true;
    if (!(lv_rnd() < m * 10.0)) return false;
    T /= rr_grid_probability(m * 10.0);
    return true;
}

float lv_flame_density(uint g, ivec3 lo, ivec3 i) {
    const ivec3 q = lo >> 7, c = lo >> 3 & 15;
    const uint node = VD[F[g].top + uint(q.x + F[g].dim[0] * (q.y + F[g].dim[1] * q.z))], n = uint(F[g].cells);
    if (node == NONE) return 0.0;
    const uint at = uint(vdf(F[g].dens + node * 4096u + uint(c.x + 16 * (c.y + 16 * c.z))));
    return at == 0u ? 0.0 : vdf(F[g].dens + ((at * n + uint(i.z)) * n + uint(i.y)) * n + uint(i.x));
}
float flame_weight(int w, float k, float pf, float r) {
    const uint g = fld(w);
    if (!(pf > 0.0) || F[g].dens == NONE) return 1.0;
    const vec3 x = (W[w].o + r * W[w].d - vec3(W[w].c.lo)) * 0.125 * float(F[g].cells);
    const float q = pf * lv_flame_density(g, W[w].c.lo, clamp(ivec3(x), ivec3(0), ivec3(F[g].cells - 1))) * r * r / k;
    return 1.0 / (1.0 + q * q);
}

const int LV_PASS = 0, LV_SCATTER = 1, LV_END = 2;
int lv_track(vec3 nm, vec3 o, vec3 d, float tmax, float pf, inout vec3 T, inout vec3 add, out float t_out, out int vol) {
    float t, t1;
    t_out = 0.0;
    vol = 0;
    if (!lv_begin(o, d, tmax, t, t1)) return LV_PASS;
    float tau = lv_free_path();
    for (uint it = 0u; t < t1 && it < (1u << 22); it++) {
        float end = t1;
        const float M = lv_majorant(t, end);
        if (!(end > t)) end = next_after(t);
        if (!(M > 0.0)) { t = end; continue; }
        if (!(t + tau / M < end)) { tau = max(tau - M * (end - t), 0.0); t = end; continue; }
        t += tau / M;
        tau = lv_free_path();
        vec3 st = vec3(0.0), ss = vec3(0.0);
        float sv[8], rho[8];
        for (int i = 0; i < vol_n; i++) {
            const float a = walk_value(2 * i, t);
            float b = walk_value(2 * i + 1, t);
            rho[i] = a;
            const float wa = a > 0.0 && max3(l_em[i]) > 0.0 ? flame_weight(2 * i, lv_rate(i, W[2 * i].c.bound), pf, t) : 1.0;
            st += a * l_st[i];
            ss += a * l_ss[i];
            sv[i] = a * dot(T, l_ss[i]);
            add += wa * T * a * l_em[i] / M;
            if (b > 0.0 && max3(l_ks[i]) > 0.0) {
                float k = b;
                if (V[i].temp_is_soot == 0u) k = F[3 * i + 2].bits != 0u ? field_at(uint(3 * i + 2), o + t * d) : 0.0;
                b = lv_soot(i, b);
                const vec3 B = lv_blackbody(nm, V[i].t_off + V[i].t_scale * k);
                const float wb = flame_weight(2 * i + 1, lv_soot(i, W[2 * i + 1].c.bound) * max3(l_ks[i]), pf, t);
                st += b * l_ks[i];
                add += wb * T * b * l_ks[i] * V[i].bb * B / M;
            }
        }
        const vec3 n = max(vec3(M) - st, 0.0);
        const float ps = dot(T, ss), pn = dot(T, n);
        if (!(ps + pn > 0.0)) return LV_END;
        const float p = ps / (ps + pn);
        if (lv_rnd() < p) {
            float u = lv_rnd() * ps;
            int k = -1;
            for (int i = 0; i < vol_n; i++) {
                if (!(sv[i] > 0.0)) continue;
                k = i;
                if (u < sv[i]) break;
                u -= sv[i];
            }
            if (k < 0) return LV_END;
            T *= rho[k] * l_ss[k] / (p * (sv[k] / ps) * M);
            t_out = t;
            vol = k;
            return LV_SCATTER;
        }
        T *= n / ((1.0 - p) * M);
        if (!lv_roulette(T)) return LV_END;
    }
    return LV_PASS;
}

vec3 lv_transmittance(vec3 o, vec3 d, float tmax) {
    float t, t1;
    vec3 T = vec3(1.0);
    if (!lv_begin(o, d, tmax, t, t1)) return T;
    float tau = lv_free_path();
    for (uint it = 0u; t < t1 && it < (1u << 22); it++) {
        float end = t1;
        const float M = lv_majorant(t, end);
        if (!(end > t)) end = next_after(t);
        if (!(M > 0.0)) { t = end; continue; }
        if (!(t + tau / M < end)) { tau = max(tau - M * (end - t), 0.0); t = end; continue; }
        t += tau / M;
        tau = lv_free_path();
        vec3 st = vec3(0.0);
        for (int i = 0; i < vol_n; i++) st += walk_value(2 * i, t) * l_st[i] + lv_soot(i, walk_value(2 * i + 1, t)) * l_ks[i];
        T *= max(1.0 - st / M, 0.0);
        if (!lv_roulette(T)) return vec3(0.0);
    }
    return T;
}

// lv_flame_sample without the point it is seen from: its density is pdf d^2 at distance d
bool flame_sample(vec3 nm, vec4 u, out vec3 p, out vec3 e, out float pdf) {
    p = e = vec3(0.0);
    pdf = 0.0;
    if (nflame == 0u) return false;
    uint a = 0u, b = nflame - 1u;
    while (a < b) {
        const uint m = (a + b) / 2u;
        if (vdf(flame_off + 5u * m) <= u.x) a = m + 1u; else b = m;
    }
    a = flame_off + 5u * a;
    const ivec3 lo = ivec3(VD[a + 1u], VD[a + 2u], VD[a + 3u]);
    const int w = int(VD[a + 4u]), v = w >> 1;
    const uint g = fld(w);
    const vec3 x = vec3(lo) + 8.0 / float(F[g].cells) * u.yzw;
    if (!in_box(g, x)) return false;
    for (int j = 0; j < 3; j++)
        p[j] = F[g].i2w[4 * j] * x.x + F[g].i2w[4 * j + 1] * x.y + F[g].i2w[4 * j + 2] * x.z + F[g].i2w[4 * j + 3];
    const Cell c = brick_find(g, lo);
    const float value = brick_eval(g, c, x);
    float k;
    if ((w & 1) != 0) {
        const float kelvin = V[v].temp_is_soot != 0u ? value : F[3 * v + 2].bits != 0u ? field_at(uint(3 * v + 2), p) : 0.0;
        e = lv_soot(v, value) * l_ks[v] * V[v].bb * lv_blackbody(nm, V[v].t_off + V[v].t_scale * kelvin);
        k = lv_soot(v, c.bound) * max3(l_ks[v]);
    } else {
        e = value * l_em[v];
        k = lv_rate(v, c.bound);
    }
    if (!(k > 0.0) || !(e.x + e.y + e.z > 0.0)) return false;
    e /= k;
    pdf = lv_flame_density(g, lo, (lo & 7) * F[g].cells / 8) / k;
    return pdf > 0.0;
}

// ---- the wavefront steps
void volume_light(uint i, vec3 lam, int v, vec3 o, vec3 d) { // spt_vol_light
    const float sel = lv_rnd(), u0 = lv_rnd(), u1 = lv_rnd(), u2 = lv_rnd();
    const vec3 T = P[i].T.xyz;
    vec3 wi, L;
    float tmax = 1e30, pl;
    if (HAS_SUN != 0u && sel < P_SUN) {
        const float t = u1 * SUN_OMC, st = sqrt(t * (2.0 - t)), ph = 2.0 * PI * u2;
        vec3 sx, sy;
        frame(SUN_DIR, sx, sy);
        wi = st * cos(ph) * sx + st * sin(ph) * sy + (1.0 - t) * SUN_DIR;
        const float w = lv_phase(v, dot(d, wi)) * 2.0 * PI * SUN_OMC / P_SUN;
        for (int j = 0; j < 3; j++) L[j] = w * T[j] * tex_eval(SUN_OFF, 1u, 1u, 0.0, 0.0, lam[j]);
    } else if (ENV_N != 0u && P_ENV > 0.0 && sel < P_SUN + P_ENV) {
        if (!env_sample(u0, u1, u2, wi, pl)) return;
        pl *= P_ENV;
        if (!(pl > 0.0)) return;
        const float f = lv_phase(v, dot(d, wi)), w = f * pl / (pl * pl + f * f);
        for (int j = 0; j < 3; j++) L[j] = w * T[j] * env_eval(wi, lam[j]);
    } else if (P_FIRE > 0.0 && sel < P_SUN + P_ENV + P_FIRE) {
        vec3 p, e;
        if (!flame_sample(lam, vec4((sel - P_SUN - P_ENV) / P_FIRE, u0, u1, u2), p, e, pl)) return;
        wi = p - o;
        const float d2 = dot(wi, wi);
        if (!(d2 > 0.0)) return;
        tmax = sqrt(d2);
        wi /= tmax;
        pl *= d2 * P_FIRE;
        const float f = lv_phase(v, dot(d, wi));
        L = f * pl / (pl * pl + f * f) * T * e;
    } else if (pc.nlights > 0u) {
        uint lo = 0u, hi = pc.nlights - 1u;
        while (lo < hi) {
            const uint mid = (lo + hi) / 2u;
            if (light_cdf(mid) < u0) lo = mid + 1u; else hi = mid;
        }
        const uint lt = light_tris(lo), lb = mat(lt) * 24u;
        const float su = sqrt(u1), b1 = u2 * su, b2 = 1.0 - su;
        const Surf lp = surf(lt, b1, b2);
        wi = lp.p - o;
        const float d2 = dot(wi, wi), dist = sqrt(d2);
        wi /= dist;
        const float cl = -dot(safe_normalize(lp.ng), wi);
        if (!(cl > 0.0)) return;
        pl = P_LIGHT * light_pmf(lo) / lp.area * d2 / cl;
        const float f = lv_phase(v, dot(d, wi)), w = f * pl / (pl * pl + f * f);
        for (int j = 0; j < 3; j++) L[j] = w * T[j] * tex_eval(mats(lb + 3u), mats(lb + 4u), mats(lb + 5u), lp.uv.x, lp.uv.y, lam[j]);
        if ((mats(lb + 23u) & SPT_GF_EMIT) != 0u) {
            S[i].light = lt + 1u;
            S[i].b1 = floatBitsToUint(b1);
            S[i].b2 = floatBitsToUint(b2);
        }
        tmax = dist * (1.0 - 1e-4);
    } else return;
    S[i].L = vec4(L, 0.0);
    S[i].valid = 1u;
    float sr[8];
    set_ray(sr, o, wi, 0.0, tmax);
    store_sray(i, sr);
}

// the flame sample for the surface hit that the shading shaders do next
void volume_offer(uint i) {
    if (!(P_FIRE > 0.0) || hits[i * 4u + 3u] == NO_HIT) return;
    const uint pass_ = P[i].sample_, d1 = P[i].depth + 1u;
    const float sel = rnd(i, pass_, d1, 6u) - P_SUN - P_ENV;
    if (!(sel >= 0.0 && sel < P_FIRE)) return;
    vec3 p, e;
    float pl;
    if (!flame_sample(P[i].lam.xyz, vec4(sel / P_FIRE, rnd(i, pass_, d1, 0u), rnd(i, pass_, d1, 1u), rnd(i, pass_, d1, 2u)), p, e, pl)) pl = 0.0;
    S[i].L = vec4(e, pl * P_FIRE);
    for (uint c = 0u; c < 3u; c++) srays[i * 8u + c] = p[c];
}

void volume(uint i) {
    if (P[i].alive == 0u) return;
    const vec3 lam = P[i].lam.xyz;
    vdb_lanes(lam);
    const uint prim = hits[i * 4u + 3u], pass_ = P[i].sample_, depth = P[i].depth;
    const vec3 org = vec3(rays[i * 8u], rays[i * 8u + 1u], rays[i * 8u + 2u]), d = vec3(rays[i * 8u + 4u], rays[i * 8u + 5u], rays[i * 8u + 6u]);
    bool pass = P[i].medium != 0u; // skin has its own medium
    if (!pass && prim != NO_HIT) { // leaving thick glass: a volume does not reach into it
        const uint gf = mats(mat(prim) * 24u + 23u);
        if ((gf & (SPT_GF_GLASS | SPT_GF_THIN)) == SPT_GF_GLASS &&
            dot(surf(prim, uintBitsToFloat(hits[i * 4u + 1u]), uintBitsToFloat(hits[i * 4u + 2u])).ng, d) > 0.0) pass = true;
    }
    if (pass) { volume_offer(i); return; }
    vol_rng(i, pass_, depth + 1u, 17u);
    vec3 T = P[i].T.xyz, add = vec3(0.0);
    float t;
    int v;
    const float pdf = P[i].pdf_bsdf;
    const int e = lv_track(lam, org, d, prim != NO_HIT ? uintBitsToFloat(hits[i * 4u]) : 1e30, pdf > 0.0 ? P_FIRE / pdf : 0.0, T, add, t, v);
    P[i].T.xyz = T;
    if (add.x + add.y + add.z > 0.0) accum(i, P[i].lam, vec4(add, 0.0));
    if (e == LV_PASS) { volume_offer(i); return; }
    hits[i * 4u + 3u] = VOL_HIT;
    S[i].valid = 0u;
    S[i].light = 0u;
    float r[8];
    set_ray(r, vec3(0.0), vec3(0.0, 0.0, 1.0), 0.0, -1.0);
    store_sray(i, r);
    if (e == LV_END) { P[i].alive = 0u; inert_ray(i); return; }
    const vec3 o = org + t * d;
    volume_light(i, lam, v, o, d);
    const float u0 = lv_rnd(), u1 = lv_rnd(), u2 = lv_rnd();
    vec3 w;
    if (CONE_PX > 0.0) P[i].cone += (pdf > 0.0 ? min(CONE_B / sqrt(pdf), 1.0) : CONE_PX) * t;
    P[i].pdf_bsdf = lv_phase_sample(v, d, u0, u1, u2, w);
    P[i].mirror = 0u;
    P[i].depth = depth + 1u;
    set_ray(r, o, safe_normalize(w), 0.0, 1e30);
    store_ray(i, r);
    const float m = max3(T);
    if (m < 0.5) {
        if (!(lv_rnd() < 2.0 * m)) { P[i].alive = 0u; inert_ray(i); return; }
        P[i].T.xyz = T / rr_grid_probability(2.0 * m);
    }
}

void volume_shadow(uint i) {
    if (S[i].valid == 0u || occ[i * 4u + 3u] != NO_HIT) return;
    vdb_lanes(P[i].lam.xyz);
    vol_rng(i, P[i].sample_, P[i].depth, 19u);
    S[i].L.xyz *= lv_transmittance(vec3(srays[i * 8u], srays[i * 8u + 1u], srays[i * 8u + 2u]),
                                   vec3(srays[i * 8u + 4u], srays[i * 8u + 5u], srays[i * 8u + 6u]), srays[i * 8u + 7u]);
}
