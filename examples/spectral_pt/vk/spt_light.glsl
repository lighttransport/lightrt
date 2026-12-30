// spt_light.glsl - ../spt_light.h for Vulkan (keep the two in step); included by spt_shade.comp.

const float LIGHT_FREE = 0.25; // SPT_LIGHT_FREE

layout(std430, binding = 8) buffer XyzBits { uint xyz_bits[]; };
layout(std430, binding = 9) buffer BandBits { uint band_bits[]; };

void splat(uint i, vec4 lam, vec4 L) {
    const float w = (LAMBDA1 - LAMBDA0) / float(NL);
    for (uint j = 0u; j < NL; j++) {
        if (!(L[j] > 0.0)) continue;
        vec3 c = cmf_eval(lam[j]);
        for (uint k = 0u; k < 3u; k++) {
            uint a = i * 3u + k, old = xyz_bits[a], seen;
            while ((seen = atomicCompSwap(xyz_bits[a], old, floatBitsToUint(uintBitsToFloat(old) + L[j] * c[k] * w))) != old) old = seen;
        }
        // The last draw below one can round to exactly 780 nm.
        int b = lam[j] == LAMBDA1 ? int(NBANDS) - 1 : int((lam[j] - LAMBDA0) / 5.0);
        if (b >= 0 && b < int(NBANDS)) {
            uint a = i * NBANDS + uint(b), old = band_bits[a], seen;
            while ((seen = atomicCompSwap(band_bits[a], old, floatBitsToUint(uintBitsToFloat(old) + L[j] * w / 5.0))) != old) old = seen;
        }
    }
}

const float VIEW_END = 0.75; // SPT_VIEW_END
const uint LIGHT_PASS = 0x80000000u, VIEW_VALID = 0x80000000u, VIEW_INSIDE = 0x40000000u; // SPT_LIGHT_PASS, SPT_VIEW_VALID, SPT_VIEW_INSIDE
uint view_depth(uint info) { return (info & 0x3FFFFFFFu) >> 1; }
uint grid_slot(ivec3 c) { return 1u + (hash4(uint(c.x), uint(c.y), uint(c.z), 0u) & (pc.gridn - 1u)); }

const int GRID_SIDE = 3; // SPT_GRID_SIDE
float grid_cell() { return 2.0 / float(GRID_SIDE - 1) * uintBitsToFloat(grid[0]); }
uint grid_first(vec3 p, float cell, int n, out ivec3 c) {
    const float rmax = uintBitsToFloat(grid[0]);
    c = ivec3(floor(p / cell - 0.5 * float(GRID_SIDE - 1))) + ivec3(n, n / GRID_SIDE, n / (GRID_SIDE * GRID_SIDE)) % GRID_SIDE;
    const vec3 a = vec3(c) * cell - p, d = max(max(a, -a - cell), 0.0);
    return dot(d, d) < 1.001 * rmax * rmax ? grid[grid_slot(c)] : NO_HIT;
}

// where particles start, learned (spt_k_aim_build): the sums and the table follow the grid
void aim_learn(uint cell, vec3 L) {
    const uint a = 1u + pc.gridn + cell;
    const float sum = min(L.x + L.y + L.z, 1e30);
    if (!(sum > 0.0)) return;
    uint old = grid[a], seen;
    while ((seen = atomicCompSwap(grid[a], old, floatBitsToUint(uintBitsToFloat(old) + sum))) != old) old = seen;
}

void view_add(uint i, uint cell, vec3 L) { // spt_view_add
    for (uint k = 0u; k < 3u; k++) {
        if (!(L[k] > 0.0)) continue;
        uint old = views[i].sum[k], seen;
        while ((seen = atomicCompSwap(views[i].sum[k], old, floatBitsToUint(uintBitsToFloat(old) + L[k]))) != old) old = seen;
    }
    aim_learn(cell, L);
}

#ifndef SPT_LB
void view_flush(uint i) {
    if (views[i].info == 0u) return;
    const vec3 x = pc.hero + vec3(0.0, 1.0, 2.0) / 3.0;
    splat(i, LAMBDA0 + (LAMBDA1 - LAMBDA0) * (x - floor(x)).xyzx,
          vec4(uintBitsToFloat(views[i].sum[0]), uintBitsToFloat(views[i].sum[1]), uintBitsToFloat(views[i].sum[2]), 0.0));
}

const float AIM_KEEP = 0.25; // SPT_AIM_KEEP
#define AIM_CELLS ((pc.aim & 0xFFFFu) * (pc.aim & 0xFFFFu))
float sun_share() { return HAS_SUN != 0u ? P_SUN / (P_SUN + P_LIGHT) : 0.0; }
float aim_base(uint way) {
    const float ps = sun_share();
    return (way == 0u ? ps : (1.0 - ps) * (way == 1u ? 1.0 - LIGHT_FREE : LIGHT_FREE)) / float(AIM_CELLS);
}
float aim_cdf(uint c) { return uintBitsToFloat(grid[1u + pc.gridn + 3u * AIM_CELLS + c]); }

float aim_sum(uint c) { return uintBitsToFloat(grid[1u + pc.gridn + c] & 0x7F800000u); } // spt_aim_round

void aim_build() {
    if ((pc.iter & (pc.iter - 1u)) != 0u) return;
    const uint m = AIM_CELLS, n = 3u * m, a = 1u + pc.gridn;
    float sum = 0.0, at = 0.0;
    if (pc.iter == 0u) for (uint c = 0u; c < n; c++) grid[a + c] = 0u;
    for (uint c = 0u; c < n; c++) sum += aim_sum(c);
    for (uint c = 0u; c < n; c++) {
        const float base = aim_base(c / m);
        at += sum > 0.0 ? AIM_KEEP * base + (1.0 - AIM_KEEP) * (aim_sum(c) / sum) : base;
        grid[a + n + c] = floatBitsToUint(at);
    }
}

uint aim_find(float u) {
    uint lo = 0u, hi = 3u * AIM_CELLS - 1u;
    while (lo < hi) {
        uint mid = (lo + hi) / 2u;
        if (aim_cdf(mid) < u) lo = mid + 1u; else hi = mid;
    }
    return lo;
}

void view_start(uint i) {
    if (i < pc.gridn) grid[1u + i] = NO_HIT;
    if (i == 0u) grid[0] = 0u;
    views[i].info = 0u;
    for (uint k = 0u; k < 3u; k++) views[i].sum[k] = 0u;
    S[i].valid = 0u;
    P[i].sample_ = 0x40000000u | pc.iter; // SPT_VIEW_PASS
    start_path(i);
    const vec3 x = pc.hero + vec3(0.0, 1.0, 2.0) / 3.0;
    P[i].T = vec4(1.0, 1.0, 1.0, 0.0);
    P[i].lam = LAMBDA0 + (LAMBDA1 - LAMBDA0) * (x - floor(x)).xyzx;
    if (GLASS) { // start_path filled the media for other wavelengths
        for (int a = 0; a < SPT_MED_NOTE; a++) REC[med_base(i) + uint(a)] = cam_med(a);
        med_resolve(med_base(i), P[i].lam.xyz);
    }
    P[i].sigma = GLASS ? vec4(med_sigma(med_base(i)), 0.0) : vec4(0.0); // .w: distance so far
}

void view_insert(uint i) {
    if (views[i].info == 0u) return;
    views[i].next = atomicExchange(grid[grid_slot(ivec3(floor(views[i].p / grid_cell())))], i);
}

uint cdf_find(uint at, uint n, float u) {
    uint lo = 0u, hi = n - 1u;
    while (lo < hi) {
        uint mid = (lo + hi) / 2u;
        if (light_cdf(at + mid) < u) lo = mid + 1u; else hi = mid;
    }
    return lo;
}

void light_start(uint i) {
    if (GLASS) REC[med_base(i)] = 0.0; // a lamp or the sun is outside all glass
    const uint pass_ = P[i].sample_;
    P[i].alive = 1u;
    P[i].depth = 0u;
    P[i].medium = 0u;
    P[i].mirror = 0u;
    P[i].mono = 0u;
    P[i].cone = 0.0;
    P[i].sigma = vec4(0.0);
    S[i].valid = 0u;
    vec3 x = (pc.gather > 0.0 ? pc.hero : rnd(i, pass_, 0u, 0u)) + vec3(0.0, 1.0, 2.0) / 3.0;
    vec4 lam = vec4(LAMBDA0 + (LAMBDA1 - LAMBDA0) * (x - floor(x)), 0.0);
    lam.w = lam.x;
    vec4 T = vec4(vec3(float(NL) / 3.0), 0.0);
    const uint cells = AIM_CELLS;
    const float all = aim_cdf(3u * cells - 1u), ps = sun_share();
    const uint cell = aim_find(rnd(i, pass_, 0u, 1u) * all), way = cell / cells, e = cell % cells;
    const float more = (aim_cdf(cell) - (cell != 0u ? aim_cdf(cell - 1u) : 0.0)) / all / aim_base(way);
    if (!(more > 0.0)) { P[i].alive = 0u; inert_ray(i); return; } // a way there is not
    P[i].sigma.w = float(cell); // sigma is .xyz
    const uint across = way == 2u ? pc.aim & 0xFFFFu : pc.aim >> 16, parts = across * across;
    const bool from_sun = way == 0u;
    const uint cast_ = pc.nlights + (from_sun ? NCAST : 0u);
    const uint q = cdf_find(cast_, NCAST, (float(e / parts) + rnd(i, pass_, 0u, 4u)) / float(cells / parts));
    const uint target = light_tris(pc.nlights + q);
    float su = sqrt((float(e % across) + rnd(i, pass_, 0u, 5u)) / float(across)), pdf = 0.0;
    float sv = (float(e / across % across) + rnd(i, pass_, 0u, 6u)) / float(across);
    S[i].light = target;
    Surf y = surf(target, sv * su, 1.0 - su);
    y.ng = safe_normalize(y.ng);
    float u1 = rnd(i, pass_, 0u, 2u), u2 = rnd(i, pass_, 0u, 3u);
    vec3 d, o;
    float w = CAST_AREA;
    if ((mats(mat(target) * 24u + 23u) & SPT_GF_POLISH) != 0u) w /= CAST_POLISH;
    if (from_sun) {
        float t = u1 * SUN_OMC, ct = 1.0 - t, st = sqrt(t * (2.0 - t)), ph = 2.0 * PI * u2;
        vec3 sdir = SUN_DIR, sx, sy;
        frame(sdir, sx, sy);
        d = -(st * cos(ph) * sx + st * sin(ph) * sy + ct * sdir);
        o = y.p - d * FAR;
        const float prob = light_cdf(cast_ + q) - (q != 0u ? light_cdf(cast_ + q - 1u) : 0.0);
        w = prob > 0.0 ? y.area / prob * 2.0 * PI * SUN_OMC / ps * abs(dot(y.ng, d)) : 0.0;
        for (uint j = 0u; j < 3u; j++) T[j] *= w * tex_eval(SUN_OFF, 1u, 1u, 0.0, 0.0, lam[j]);
    } else {
        const uint li = cdf_find(0u, pc.nlights, u1), lt = light_tris(li), lb = mat(lt) * 24u;
        float b = sqrt(rnd(i, pass_, 0u, 7u));
        Surf l = surf(lt, u2 * b, 1.0 - b);
        l.ng = safe_normalize(l.ng);
        o = l.p + l.ng * pc.eps;
        d = y.p - o;
        if (way == 2u) {
            vec3 tx, ty;
            const float ph = 2.0 * PI * sv;
            frame(l.ng, tx, ty);
            d = su * cos(ph) * tx + su * sin(ph) * ty + sqrt(max(0.0, 1.0 - su * su)) * l.ng;
            S[i].light = NO_HIT;
        }
        d = safe_normalize(d);
        const float cx = dot(d, l.ng);
        pdf = cx / PI;
        w = !(cx > 0.0) || (mats(lb + 23u) & SPT_GF_EMIT) != 0u ? 0.0 : l.area / (light_pmf(li) * (1.0 - ps)) * cx;
        for (uint j = 0u; j < 3u; j++)
            T[j] *= w * tex_eval(mats(lb + 3u), mats(lb + 4u), mats(lb + 5u), l.uv.x, l.uv.y, lam[j]);
        if (GLASS && LAMP_MED != 0u) { // a lamp inside glass: its media, and its weight is flux over n^2 there
            const uint mb_ = med_base(i), in_ = LAMP_MED + li * uint(SPT_MED_N);
            for (int a = 0; a < SPT_MED_NOTE; a++) REC[mb_ + uint(a)] = tex(in_ + uint(a));
            med_resolve(mb_, lam.xyz);
            const float n = med_ior(mb_, med_top(mb_, -1));
            T.xyz /= n * n;
            P[i].sigma.xyz = med_sigma(mb_);
        }
    }
    T.xyz /= more;
    P[i].T = T;
    P[i].lam = lam;
    P[i].pdf_bsdf = pdf;
    float r[8];
    set_ray(r, o, d, 0.0, 1e30);
    store_ray(i, r);
    if (!(T.x + T.y + T.z > 0.0)) { P[i].alive = 0u; inert_ray(i); }
}

void light_resolve(uint i) {
    if (S[i].valid != 0u && occ[i * 4u + 3u] == NO_HIT) {
        splat(S[i].light, P[i].lam, S[i].L);
        aim_learn(uint(P[i].sigma.w), S[i].L.xyz);
    }
    if (P[i].alive == 0u) {
        S[i].valid = 0u;
        if ((P[i].sample_ & LIGHT_PASS) == 0u) return;
        if ((P[i].sample_ & 0x7FFFFFFFu) - pc.iter * (pc.per + 1u) + 1u >= pc.per + (i < pc.extra ? 1u : 0u)) return;
        P[i].sample_ += 1u;
        light_start(i);
    }
    if (pc.mode == 3u) atomicAdd(count_alive, 1u);
}
#endif

// the surface at a particle's hit; h_n and h_ns face where the particle came from
uint h_mb, h_tri;
vec3 h_n, h_ns;
vec4 h_kd, h_lam;
bool h_mono, h_thin, h_lobe, h_polish;
float h_outer; // nested glass: the index on the other side, 0 = air

void light_normals(vec3 dir, out vec3 n, out vec3 ns) {
    const float side = dot(h_n, dir) < 0.0 ? 1.0 : -1.0;
    n = side * h_n;
    ns = side * h_ns;
    if (!(dot(ns, dir) < 0.0)) ns = n;
}

#ifdef SPT_LB
Lb light_view(vec3 dir, vec3 ns) {
    Lb b = lb_init(h_mb, h_mono, h_mono ? h_kd.xxx : h_kd.xyz, h_mono ? h_lam.xxx : h_lam.xyz, ns, dir, h_tri);
#if SPT_LB == 2
    lb_glass(b, h_mono, h_thin);
    if (h_outer > 0.0) {
        b.q.outer_ior = h_outer;
    }
    if (h_lobe && REC[g_rec + SPT_GR_LOBE] >= SPT_LOBE_ANISO) {
        lb_brush(ns, tri_du(h_tri), 0.0, b.tx, b.ty);
        b.v = lb_normalize(-vec3(dot(dir, b.tx), dot(dir, b.ty), dot(dir, ns)));
    }
#endif
    return b;
}
#endif

// f |cos| for light from wi and a viewer along dir, exactly as a camera path evaluates it;
// at a polished surface only bounces that are (1) or are not (0) by its sharp lobe, -1: all
bool light_eval(vec3 dir, vec3 wi, int sharp, out vec4 f) {
    vec3 n, ns;
    f = vec4(0.0);
    light_normals(dir, n, ns);
    const float cn = dot(n, wi), cs = dot(ns, wi);
    if (!(cn * cs > 0.0) || (!h_thin && !(cs > 0.0))) return false;
#ifdef SPT_LB
    Lb b = light_view(dir, ns);
    vec3 l = vec3(dot(wi, b.tx), dot(wi, b.ty), cs), g;
#if SPT_LB == 2
    float pdf = h_lobe ? lobe_eval(b, l, g) : lb_glass_eval(b, false, l, g);
#else
    if (sharp >= 0 && h_polish && polished(b, l) != (sharp == 1)) return false;
    float pdf = lb_eval_wi(b, l, g);
#endif
    f.xyz = g;
    return pdf > 0.0;
#else
    f = h_kd / PI * cs;
    return true;
#endif
}

float light_camera() { // spt_light_camera
    if (!GLASS) return 1.0;
    int c = -1;
    uint at = 0u;
    for (int k = 0; k < int(cam_med(0)); k++) {
        uint p = med_prio(uint(cam_med(1 + SPT_MED_W * k)));
        if (p >= at) { c = k; at = p; }
    }
    float n = c < 0 ? 1.0 : cam_med(2 + SPT_MED_W * c);
    return n * n;
}

void light_gather(uint cell_, vec4 T, vec3 p, vec3 ng, vec3 wi, uint d1, float scale) {
    const float cell = grid_cell();
    if (!(cell > 0.0)) return;
    ivec3 c;
    for (int n = 0; n < GRID_SIDE * GRID_SIDE * GRID_SIDE; n++) {
        for (uint i = grid_first(p, cell, n, c); i != NO_HIT; i = views[i].next) {
            const vec3 vp = views[i].p, d = p - vp;
            const float r = views[i].r;
            vec4 f;
            if (!(dot(d, d) < r * r)) continue;
            const uint info = views[i].info;
            const vec3 vn = views[i].ng;
            if (!(abs(dot(d, vn)) < 0.2 * r) || !(dot(ng, vn) > 0.9)) continue;
            if (ivec3(floor(vp / cell)) != c) continue;
            if ((info & VIEW_INSIDE) != 0u || view_depth(info) + d1 >= pc.max_depth || !light_eval(views[i].dir, wi, 0, f)) continue;
            const float w = scale / (PI * r * r) / ((info & 1u) != 0u && h_mono ? 3.0 : 1.0);
            const vec3 L = T.xyz * views[i].T * f.xyz * w;
            view_add(i, cell_, L);
        }
    }
}

void light_shade(uint i) {
#ifdef SPT_LB
    if (owner(i) != uint(SPT_LB)) return;
#else
    if (owner(i) != 0u) return;
#endif
    const uint target = S[i].light, pass_ = P[i].sample_, tri = hits[i * 4u + 3u];
    float sr[8];
    S[i].valid = 0u;
    set_ray(sr, vec3(0.0), vec3(0.0, 0.0, 1.0), 0.0, -1.0);
    store_sray(i, sr);
    if (P[i].alive == 0u) return;
    const uint depth = P[i].depth, d1 = depth + 1u;
    const bool view = (pass_ & LIGHT_PASS) == 0u;
    P[i].depth = d1;
    P[i].alive = 0u; // until the end
    const vec3 wi = -vec3(rays[i * 8u + 4u], rays[i * 8u + 5u], rays[i * 8u + 6u]);
    inert_ray(i);
    if (tri == NO_HIT || (!view && depth == 0u && target != NO_HIT && tri != target)) return;
    const uint mb = mat(tri) * 24u, gf = mats(mb + 23u);
    if (mats(mb + 7u) != 0u) return;
    const float ht = uintBitsToFloat(hits[i * 4u]), hu = uintBitsToFloat(hits[i * 4u + 1u]), hv = uintBitsToFloat(hits[i * 4u + 2u]);
    if (view) P[i].sigma.w += ht;
    vec4 T = P[i].T;
    vec3 sigma = P[i].sigma.xyz;
    const bool leaving = GLASS && med_leaving(med_base(i), tri, -wi);
    med_flight(T, sigma, leaving, ht);
    float before = max(max(T.x, T.y), T.z);

    Surf sp = surf(tri, hu, hv);
    sp.ng = safe_normalize(sp.ng);
    const bool back = !(dot(sp.ng, wi) > 0.0);
    h_mb = mb;
    h_tri = tri;
    h_lam = P[i].lam;
    h_n = back ? -sp.ng : sp.ng;
    h_ns = shading_normal(tri, hu, hv, h_n);
    for (uint j = 0u; j < NL; j++)
        h_kd[j] = min(max(tex_eval(mats(mb), mats(mb + 1u), mats(mb + 2u), sp.uv.x, sp.uv.y, h_lam[j]), 0.0), 1.0);
    h_mono = P[i].mono != 0u;
    h_lobe = false;
    h_thin = false;
    h_polish = (gf & SPT_GF_POLISH) != 0u;
    bool sharp = h_polish && depth == 0u;
#ifdef SPT_LB
    if (GRAPH != 0u && mats(mb + 21u) != 0u) {
        g_rec = i * SPT_GR_N;
        if ((gf & SPT_GF_NORMAL) != 0u) h_ns = rec3(SPT_GR_NORMAL);
        if ((gf & SPT_GF_KD) == 0u) h_kd.xyz = rec3(SPT_GR_BASE);
    }
    g_alb = mats(mb + 17u);
#if SPT_LB == 2
    const float kind = (gf & SPT_GF_LOBE) != 0u ? REC[g_rec + SPT_GR_LOBE] : 0.0;
    h_lobe = kind > 0.0;
    h_thin = h_lobe ? kind == SPT_LOBE_TRANSLUCENT || kind == SPT_LOBE_HAIR : (gf & SPT_GF_THIN) != 0u;
    const bool thick = !h_lobe && !h_thin && (gf & SPT_GF_GLASS) != 0u;
#else
    const bool thick = false;
#endif
    const bool spec = thick || (gf & SPT_GF_MIRROR) != 0u;
    // nested glass, as the camera paths: this material's entry when leaving, and the other side
    const bool med = GLASS && thick;
    uint mb_med = 0u;
    int left = -1;
    h_outer = 0.0;
    if (med) {
        mb_med = med_base(i);
        const MedSurf f = med_surface(mb_med, mat(tri), back, 0.0); // the index does not matter yet
        left = f.left;
        h_outer = f.outer;
    }
    if (!view && depth == 0u && !spec && !h_polish) return;
    if (GRAPH != 0u && (gf & SPT_GF_SCALE) != 0u && (!view || spec || sharp)) {
        const uint g = i * SPT_GR_N;
        T.xyz *= vec3(REC[g + SPT_GR_SCALE], REC[g + SPT_GR_SCALE + 1u], REC[g + SPT_GR_SCALE + 2u]) * REC[g + SPT_GR_SCALES];
    }
    if (!h_mono && needs_hero(mb)) {
        h_mono = true;
        P[i].mono = 1u;
        T = vec4(3.0 * T.x, 0.0, 0.0, T.w);
        before *= 3.0;
    }
#else
    const bool thick = false, spec = false;
    if (!view && depth == 0u) return;
    if (GRAPH != 0u && (gf & SPT_GF_SCALE) != 0u && (!view || spec)) {
        const uint g = i * SPT_GR_N;
        T.xyz *= vec3(REC[g + SPT_GR_SCALE], REC[g + SPT_GR_SCALE + 1u], REC[g + SPT_GR_SCALE + 2u]) * REC[g + SPT_GR_SCALES];
    }
#endif
    const float cg = abs(dot(sp.ng, wi));
    if (!(cg > 1e-7)) return;
    vec4 f;
#ifdef SPT_LB
    if (!view && depth == 0u && P[i].pdf_bsdf > 0.0) // a lamp's particle: both densities per solid angle
        T.xyz /= LIGHT_FREE * P[i].pdf_bsdf + (1.0 - LIGHT_FREE) * ht * ht * (h_polish ? CAST_POLISH : 1.0) / (cg * CAST_AREA);
#endif

    if (view && !spec) {
#if defined(SPT_LB) && SPT_LB == 1
        const bool wave = lbf(19u) > 0.0 || lbf(22u) > 0.0;
#else
        const bool wave = false;
#endif
        const float end = wave ? 0.5 : h_polish ? VIEW_END : 1.0;
        const bool here = depth != 0u && (end == 1.0 || rnd(i, pass_, d1, 11u) < end);
        if (depth != 0u) T.xyz /= here ? end : 1.0 - end;
        if (here) {
            const float r = pc.gather * P[i].sigma.w;
            views[i] = View(sp.p, r, sp.ng, 0u, -wi, VIEW_VALID | depth << 1 | P[i].mono, T.xyz * light_camera(), i, uint[3](0u, 0u, 0u), 0u);
            atomicMax(grid[0], floatBitsToUint(r));
            return;
        }
        if (!wave && !h_polish) return;
        sharp = h_polish;
        if (GRAPH != 0u && sharp && depth != 0u && (gf & SPT_GF_SCALE) != 0u) {
            const uint g = i * SPT_GR_N;
            T.xyz *= vec3(REC[g + SPT_GR_SCALE], REC[g + SPT_GR_SCALE + 1u], REC[g + SPT_GR_SCALE + 2u]) * REC[g + SPT_GR_SCALES];
        }
    }
    if (!view && !spec && depth != 0u && pc.gather > 0.0)
        light_gather(uint(P[i].sigma.w), T, sp.p, sp.ng, wi, d1, float(pc.spp) / (pc.perpix * float(pc.w * pc.h) * cg));
    if (!view && !spec && depth != 0u && d1 < pc.max_depth) {
        const vec3 eye = vec3(pc.eye_x, pc.eye_y, pc.eye_z);
        const vec3 org = sp.p + (dot(h_n, eye - sp.p) > 0.0 ? pc.eps : -pc.eps) * h_n, e = eye - org;
        const float d2 = dot(e, e), dist = sqrt(d2);
        const vec3 o = -e / dist;
        const float z = dot(o, vec3(pc.fwd_x, pc.fwd_y, pc.fwd_z));
        const float x = 0.5 * (1.0 + dot(o, vec3(pc.right_x, pc.right_y, pc.right_z)) / (z * pc.tan_w)) * float(pc.w);
        const float y = 0.5 * (1.0 - dot(o, vec3(pc.up_x, pc.up_y, pc.up_z)) / (z * pc.tan_h)) * float(pc.h);
        if (z > 0.0 && x >= 0.0 && y >= 0.0 && x < float(pc.w) && y < float(pc.h) && light_eval(o, wi, 0, f)) {
            const float w = abs(dot(sp.ng, o)) / cg / d2 / (4.0 * pc.tan_w * pc.tan_h * z * z * z) * float(pc.spp) / pc.perpix;
            S[i].L = T * f * w * light_camera() * vec4(exp(-sigma * dist), 1.0);
            vec3 ss;
            if (GLASS && med_scatter(med_base(i), P[i].lam.xyz, ss) != 0u) S[i].L.xyz *= exp(-ss * dist);
            S[i].valid = 1u;
            S[i].light = uint(y) * pc.w + uint(x);
            set_ray(sr, org, -o, 0.0, dist * (1.0 - 1e-4));
            store_sray(i, sr);
        }
    }
    if (d1 + 2u > pc.max_depth) return;

    vec3 n, ns, o, l, weight = vec3(0.0);
    float w = 1.0, pdf = 0.0, side;
    const vec4 u = vec4(rnd(i, pass_, d1, 13u), rnd(i, pass_, d1, 3u), rnd(i, pass_, d1, 4u), rnd(i, pass_, d1, 14u));
    uint how = 1u; // 2: weight is complete
#if SPT_LB == 2
    bool crossed = false, delta;
    vec3 sig = vec3(0.0); // of this glass
    float ior = 1.0;
    if (thick) {
        light_normals(-wi, n, ns);
        Lb g = light_view(-wi, ns);
        sig = glass_sigma(g.q.transmission_color);
        if (med) {
            if (med_learns(mb_med, left, leaving)) med_learn(mb_med, left, leaving, sig, P[i].sigma, T, ht);
            ior = max(1.0, min(3.0, g.q.specular_ior));
            const MedSurf f = med_surface(mb_med, mat(tri), back, lb_film_on(g.q.film) ? 0.0 : ior);
            if (f.crossed) med_note(mb_med, uint(SPT_NOTE_CROSS));
            if (f.through) { // no step in the index, or inside a medium of higher priority: straight on
                med_pass(mb_med, back, left, mat(tri), ior, back ? vec3(0.0) : sig);
                P[i].sigma.xyz = med_sigma(mb_med);
                float on[8];
                set_ray(on, sp.p - pc.eps * h_n, -wi, 0.0, 1e30);
                store_ray(i, on);
                P[i].T = T;
                P[i].alive = 1u;
                return;
            }
        }
    }
    if (thick) {
        const bool smooth_ = !view && dot(h_n, h_ns) < 0.999999;
        const bool flat_ = smooth_ && rnd(i, pass_, d1, 11u) < 0.1;
        const vec3 h0 = h_ns;
        if (smooth_) w = flat_ ? 10.0 : 1.0 / 0.9;
        if (flat_) h_ns = h_n;
        else if (!view && !(dot(h_ns, wi) > 0.0)) return;
        light_normals(-wi, n, ns);
        Lb b = light_view(-wi, ns);
        const vec3 a = back ? vec3(b.v.xy, -b.v.z) : b.v;
        if (!lb_sample_mode(b.q, true, a, u, uint(rnd(i, pass_, d1, 15u) * 16777216.0), l, weight, pdf, crossed, delta)) return;
        vec3 le = l;
        if (back) l.z = -l.z;
        o = safe_normalize(l.x * b.tx + l.y * b.ty + l.z * ns);
        side = dot(o, n);
        if (smooth_ && (side * dot(o, h0) > 0.0) == flat_) return;
        if (!(side * l.z > 0.0)) return;
        if (!view) w *= abs(dot(ns, wi) * side) / (cg * abs(l.z));
        if (l.z < 0.0) {
            LbState si, so;
            if (!lb_prepare(b.q, a, si) || !lb_prepare(b.q, le, so)) return;
            if (!view) w *= si.eta * si.eta;
            for (int j = 0; j < 3 && !view; j++) T[j] *= si.w.coat_through[j] > 0.0 ? so.w.coat_through[j] / si.w.coat_through[j] : 0.0;
            P[i].sigma.xyz = back ? vec3(0.0) : sig;
            if (med && !(back && left < 0)) {
                med_pass(mb_med, back, left, mat(tri), ior, P[i].sigma.xyz);
                P[i].sigma.xyz = med_sigma(mb_med);
            }
        }
        T.xyz *= w * weight;
    } else
#endif
    {
        light_normals(-wi, n, ns);
#ifdef SPT_LB
        Lb b = light_view(-wi, ns);
#if SPT_LB == 2
        if (h_lobe ? !lobe_draw(b, u, l, weight, pdf)
                   : !lb_sample_mode(b.q, true, b.v, u, uint(rnd(i, pass_, d1, 15u) * 16777216.0), l, weight, pdf, crossed, delta)) return;
#else
        vec3 g;
        if (sharp) pdf = polish_draw(b, u.x, u.y, u.z, l);
        else how = lb_draw(b, u.x, u.y, u.z, u.w, l, weight);
        if (how == 0u) return;
        if (how == 1u && !sharp) pdf = lb_eval_wi(b, l, g);
#endif
        o = safe_normalize(l.x * b.tx + l.y * b.ty + l.z * ns);
#else
        vec3 tx, ty;
        frame(ns, tx, ty);
        const float rr = sqrt(u.y), ph = 2.0 * PI * u.z;
        l = vec3(rr * cos(ph), rr * sin(ph), sqrt(max(0.0, 1.0 - u.y)));
        pdf = l.z / PI;
        o = safe_normalize(l.x * tx + l.y * ty + l.z * ns);
#endif
        if ((how == 1u && !(pdf > 0.0)) || (view && !spec && !sharp && how != 2u)) return;
        side = dot(o, n);
        w = view ? 1.0 : abs(side) / cg;
        if (how == 2u) {
            if (!(side > 0.0)) return;
            T.xyz *= w * weight;
        } else {
            if (!light_eval(view ? -wi : -o, view ? o : wi, sharp ? 1 : -1, f)) return;
            T.xyz *= w * f.xyz / pdf;
        }
    }
    const float after = max(max(T.x, T.y), T.z);
    if (!(after > 0.0)) return;
    if (depth >= 2u) {
        const float a = min(after / before, 0.95);
        if (rnd(i, pass_, d1, 5u) >= a) return;
        T.xyz /= rr_grid_probability(a);
    }
    float lr[8];
    set_ray(lr, sp.p + (side > 0.0 ? pc.eps : -pc.eps) * n, o, 0.0, 1e30);
    store_ray(i, lr);
    if (view) P[i].pdf_bsdf = abs(dot(sp.ng, o)); // for scatter_step
    P[i].T = T;
    P[i].alive = 1u;
}
