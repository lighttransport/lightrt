// The media stacks of nested glass: the port of spt_med_* in ../spt_kernel.h, function for function
// (keep the two in step). Record b starts at REC[b]. Included by spt_shade.comp, and by
// spt_media_check.comp, which replays the Lean model of it (../spt_media_check.h); both define
// REC, mat(), mats() and surf().
float med_ior(uint b, int k) { return k < 0 ? 1.0 : REC[b + 2u + uint(SPT_MED_W * k)]; }
uint med_prio(uint m) { return mats(m * 24u + 23u) >> 16; }
int med_top(uint b, int skip) { // highest priority, then latest entered
    int best = -1;
    uint at = 0u;
    for (int k = 0; k < int(REC[b]); k++) {
        uint p = med_prio(uint(REC[b + 1u + uint(SPT_MED_W * k)]));
        if (k != skip && p >= at) { best = k; at = p; }
    }
    return best;
}
// a colour below 0 is not known yet: -1 - v holds the estimate v, as spt_med_value
vec3 med_value(vec3 v) { return max(mix(v, -1.0 - v, lessThan(v, vec3(0.0))), 0.0); }
vec3 med_sigma(uint b) {
    int k = med_top(b, -1);
    if (k < 0) return vec3(0.0);
    uint e = b + 3u + uint(SPT_MED_W * k);
    return med_value(vec3(REC[e], REC[e + 1u], REC[e + 2u]));
}
// as spt_med_leaving: the stretch ending on tri leaves the medium on top, whose colour is not
// known yet, so the estimate is not applied to it
bool med_leaving(uint b, uint tri, vec3 dir) {
    int k = med_top(b, -1);
    if (k < 0) return false;
    uint e = b + 1u + uint(SPT_MED_W * k);
    if (!(REC[e + 2u] < 0.0) || uint(REC[e]) != mat(tri) || (mats(mat(tri) * 24u + 23u) & SPT_GF_LOBE) != 0u) return false;
    return dot(surf(tri, 0.0, 0.0).ng, dir) > 0.0;
}
void med_cross(uint b, int k, uint m, float ior, vec3 sigma) { // k < 0: enter, else leave entry k
    int n = int(REC[b]);
    if (k < 0) {
        if (n >= SPT_MED_MAX) {
            REC[b + uint(SPT_MED_NOTE)] = float(uint(REC[b + uint(SPT_MED_NOTE)]) | uint(SPT_NOTE_DEEP));
            return;
        }
        uint e = b + 1u + uint(SPT_MED_W * n);
        REC[e] = float(m);
        REC[e + 1u] = ior;
        REC[e + 2u] = sigma.x; REC[e + 3u] = sigma.y; REC[e + 4u] = sigma.z;
        REC[b] = float(n + 1);
    } else {
        for (int a = 1 + SPT_MED_W * k; a < 1 + SPT_MED_W * (n - 1); a++) REC[b + uint(a)] = REC[b + uint(a + SPT_MED_W)];
        REC[b] = float(n - 1);
    }
}

void med_note(uint b, uint note) { REC[b + uint(SPT_MED_NOTE)] = float(uint(REC[b + uint(SPT_MED_NOTE)]) | note); }
struct MedSurf { int left, top; bool through; float outer; bool crossed; }; // SptMedSurf
MedSurf med_surface(uint b, uint m, bool inside, float ior) {
    MedSurf f = MedSurf(-1, -1, false, 0.0, false);
    if (inside)
        for (f.left = int(REC[b]) - 1; f.left >= 0 && uint(REC[b + 1u + uint(SPT_MED_W * f.left)]) != m;) f.left--;
    f.top = med_top(b, f.left);
    if (f.top >= 0 && !(inside && f.left < 0)) {
        f.outer = med_ior(b, f.top);
        f.through = abs(ior - f.outer) < 1e-4 || med_prio(uint(REC[b + 1u + uint(SPT_MED_W * f.top)])) > med_prio(m);
    }
    f.crossed = !f.through && f.left >= 0 && med_top(b, -1) != f.left;
    return f;
}
// The flight and the surface step of a stretch of length t. The colour matters to the second if
// med_learns.
void med_flight(inout vec4 T, vec3 sigma, bool leaving, float t) { if (!leaving) T.xyz *= exp(-sigma * t); }
bool med_learns(uint b, int left, bool leaving) { return left >= 0 && (leaving || REC[b + 3u + uint(SPT_MED_W * left)] < 0.0); }
void med_learn(uint b, int left, bool leaving, vec3 sig, inout vec4 sigma, inout vec4 T, float t) {
    if (left < 0) return;
    const uint e = b + 3u + uint(SPT_MED_W * left);
    if (REC[e] < 0.0) { REC[e] = sig.x; REC[e + 1u] = sig.y; REC[e + 2u] = sig.z; }
    if (leaving) { sigma.xyz = sig; T.xyz *= exp(-sig * t); }
}
void med_pass(uint b, bool inside, int left, uint m, float ior, vec3 sigma) {
    if (!(inside && left < 0)) med_cross(b, left, m, ior, sigma);
}
