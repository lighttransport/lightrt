// LightBSDF (lightbsdf_surface, EXT-003): GLSL port of
// examples/mtlxrender/lightbsdf.h.
// Directions are in the local frame of the OUTWARD normal; wo.z < 0 is inside.

#define LB_PI 3.14159265358979323846
#define LB_MU_MIN 1e-4

// A thin film on the glass interface at one wavelength; all zero: no film.
struct LbStack { float n[4], d[4]; };
#define LB_EMPTY_STACK LbStack(float[4](0,0,0,0),float[4](0,0,0,0))
struct LbFilm {
  float weight, ior, thickness, nm;
#ifdef LB_OPAQUE_FILM
  LbStack layers;
  float outside, inside;
  int rev;
#endif
};
#ifdef LB_OPAQUE_FILM
#define LB_FILM(w,n,d,l) LbFilm(w,n,d,l,LB_EMPTY_STACK,0.0,0.0,0)
#else
#define LB_FILM(w,n,d,l) LbFilm(w,n,d,l)
#endif

struct LbParams {
  float base_weight; vec3 base_color; float metalness;
  float specular_weight, specular_roughness, specular_ior;
  float transmission_weight; vec3 transmission_color; float transmission_depth;
  float subsurface_weight; vec3 subsurface_color;
  float coat_weight; vec3 coat_color; float coat_roughness, coat_ior;
  bool thin_walled;
  bool compensate; // multiple scattering in thick glass
  LbFilm film;
#ifdef LB_OPAQUE_FILM
  vec3 film_nm, metal_n, metal_k;
  LbStack coat_layers;
#endif
  float outer_ior; // 0 = air     // on the glass interface only
};

float lb_clamp01(float x) { return x > 0.0 ? (x < 1.0 ? x : 1.0) : 0.0; }
vec3 lb_clamp013(vec3 x) { return vec3(lb_clamp01(x.x), lb_clamp01(x.y), lb_clamp01(x.z)); }
float lb_alpha(float r) { r = lb_clamp01(r); return max(r * r, 1.0 / 64.0); }
float lb_ior(float n) { return max(1.05, min(3.0, n)); }
float lb_f0(float n) { n = lb_ior(n); float r = (n - 1.0) / (n + 1.0); return r * r; }

float lb_ramp(float mu) { return max(0.0, min(1.0, 2.0 - 64.0 * mu)); }
float lb_a_raw(float a, float mu) {
  float t = max(0.0, a - 0.28);
  return 1.0 - 1.13 * (mu / (mu + 0.62)) * ((t * t) / (t + 0.075));
}
float lb_b_raw(float a, float mu) {
  float o = 1.0 - mu, o2 = o * o;
  float poly = 0.017 + 0.044 * o + 0.122 * o2;
  float scale = 0.74 * a + 7.7 * a * a;
  return poly + (1.16 * o2 * o2 * o) / (1.0 + scale / (mu + 0.087));
}
float lb_white_upper(float a, float mu) { return min(1.0, max(lb_ramp(mu), lb_a_raw(a, mu))); }
float lb_albedo_upper(float a, float f0, float mu) {
  return min(1.0, max(lb_ramp(mu), f0 * lb_a_raw(a, mu) + (1.0 - f0) * lb_b_raw(a, mu)));
}

struct LbWeights { vec3 coat_through; float spec_through, white_through; vec3 diffuse, metal_comp; };

#ifdef LB_OPAQUE_FILM
float lb_film_margin(float f0, float e) {
    float low = 0.125*max(0.0,1.0-25.0*f0);
    float window = lb_clamp01(min(12.0*e,2.0-8.0*e));
    return (0.02+low) + (0.125*max(0.0,1.0-250.0*f0))*window;
}
float lb_film_f0(float f0, float nf) {
  float t = sqrt(f0), n = (1.0+t)/(1.0-t);
  nf = max(1.0,nf);
  float a = (1.0-nf)/(1.0+nf), b = (nf-n)/(nf+n);
  float x = (a+b)/(1.0+a*b), y = (a-b)/(1.0-a*b);
  float e = max(x*x,y*y);
  float margin = lb_film_margin(f0,e);
  return e + margin * (1.0-e);
}
#endif
#ifdef LB_OPAQUE_FILM
/* Compose worst-case normal amplitude magnitudes from the substrate up. */
float lb_stack_cap(LbStack s, float f0) {
    float t = sqrt(f0), n = (1.0+t)/(1.0-t), a = 0.0;
    for (int j = 3; j >= 0; --j) {
        if (s.d[j] <= 0.0) continue;
        float b = abs((n-s.n[j])/(n+s.n[j]));
        a = (a+b)/(1.0+a*b);
        n = s.n[j];
    }
    float b = (n-1.0)/(n+1.0);
    a = (a+b)/(1.0+a*b);
    float margin = lb_film_margin(f0,a*a);
    return lb_clamp01(a*a+margin*(1.0-a*a));
}
#endif
float lb_coat_budget(LbParams p) {
  float r = lb_f0(p.coat_ior);
#ifdef LB_OPAQUE_FILM
  if ((FILMS & 4u) != 0u && p.coat_layers.d[0] > 0) return lb_stack_cap(p.coat_layers,r);
#endif
  return r;
}
float lb_spec_f0(LbParams p) {
  float f0 = lb_clamp01(p.specular_weight) * lb_f0(p.specular_ior);
#ifdef LB_OPAQUE_FILM
  if (FILMS != 0u && p.film.weight > 0.0 && p.film.thickness > 0.0 && p.film_nm.x > 0.0)
    return f0 + lb_clamp01(p.film.weight) * ((p.film.layers.d[0]>0 ? lb_stack_cap(p.film.layers,f0) : lb_film_f0(f0,p.film.ior)) - f0);
#endif
  return f0;
}

LbWeights lb_weights(LbParams p, float mu) {
  LbWeights w;
  float a = lb_alpha(p.specular_roughness), cw = lb_clamp01(p.coat_weight);
  float m = lb_clamp01(p.metalness), tw = lb_clamp01(p.transmission_weight);
  float ss = lb_clamp01(p.subsurface_weight);
  float coat_pass = max(0.0, 1.0 - cw * lb_albedo_upper(lb_alpha(p.coat_roughness), lb_coat_budget(p), mu));
  w.spec_through = max(0.0, 1.0 - lb_albedo_upper(a, lb_spec_f0(p), mu));
  w.white_through = max(0.0, 1.0 - lb_white_upper(a, mu));
  vec3 bc = lb_clamp013(p.base_color);
  w.coat_through = (vec3(1.0) - cw * (vec3(1.0) - lb_clamp013(p.coat_color))) * coat_pass;
  w.diffuse = (1.0 - m) * (1.0 - tw) * w.spec_through *
      ((1.0 - ss) * (lb_clamp01(p.base_weight) * bc) + ss * lb_clamp013(p.subsurface_color));
#ifdef LB_OPAQUE_FILM
  if ((FILMS & 2u) != 0u) {
    vec3 n = p.metal_n, k = p.metal_k;
    bc = mix(bc, ((n-1.0)*(n-1.0)+k*k)/((n+1.0)*(n+1.0)+k*k), greaterThan(n,vec3(0.0)));
  }
#endif
  w.metal_comp = m * w.white_through * bc;
  return w;
}

/* The walk kernels evaluate one operation at a time, in the order of lightbsdf.h:
 * built-in dot() and vector / scalar may round differently from the C code. */
float lb_dot(vec3 a, vec3 b) { precise float d = a.x * b.x + a.y * b.y + a.z * b.z; return d; }
vec3 lb_normalize(vec3 a) {
  precise float l = sqrt(lb_dot(a, a));
  precise vec3 n = vec3(a.x / l, a.y / l, a.z / l);
  return l > 0.0 ? n : vec3(0.0, 0.0, 1.0);
}

// sin(2 pi u), cos(2 pi u) for u in [0, 1]: bit for bit lb_sincos_turn of lightbsdf.h
// (LightBsdfTurnSinCos.lean proves both within 2^-20).
void lb_sincos_turn(float u, out float sn, out float cs) {
  precise float u4 = 4.0 * u;
  precise float kf = roundEven(u4);
  int q = int(kf) & 3;
  precise float r = (u4 - kf) * uintBitsToFloat(0x3fc90fdbu);
  precise float z = r * r;
  precise float p = uintBitsToFloat(0x2f309231u);
  p = uintBitsToFloat(0xb2d7322bu) + z * p;
  p = uintBitsToFloat(0x3638ef1du) + z * p;
  p = uintBitsToFloat(0xb9500d01u) + z * p;
  p = uintBitsToFloat(0x3c088889u) + z * p;
  p = uintBitsToFloat(0xbe2aaaabu) + z * p;
  p = uintBitsToFloat(0x3f800000u) + z * p;
  precise float s = r * p;
  precise float c = uintBitsToFloat(0xad49cba5u);
  c = uintBitsToFloat(0x310f76c7u) + z * c;
  c = uintBitsToFloat(0xb493f27eu) + z * c;
  c = uintBitsToFloat(0x37d00d01u) + z * c;
  c = uintBitsToFloat(0xbab60b61u) + z * c;
  c = uintBitsToFloat(0x3d2aaaabu) + z * c;
  c = uintBitsToFloat(0xbf000000u) + z * c;
  c = uintBitsToFloat(0x3f800000u) + z * c;
  if (q == 0) { sn = s; cs = c; }
  else if (q == 1) { sn = c; cs = -s; }
  else if (q == 2) { sn = -s; cs = -c; }
  else { sn = -c; cs = s; }
}
// The formula replayed by the Lean model (LightBsdfBitsHalf.lean). See lightbsdf.h for why it is not the default.
vec3 lb_half_lean(float a, vec3 v, float u, float w) {
  precise vec3 av = vec3(a * v.x, a * v.y, v.z);
  vec3 s = lb_normalize(av);
  precise float z = (1.0 - w) * (1.0 + s.z) - s.z;
  precise float r = sqrt(max(0.0, 1.0 - z * z));
  float sp, cp;
  lb_sincos_turn(u, sp, cp);
  precise vec3 h = vec3(r * cp + s.x, r * sp + s.y, z + s.z);
  precise vec3 g = vec3(a * h.x, a * h.y, max(h.z, 0.0));
  return lb_normalize(g);
}
// lb_half_stable of lightbsdf.h: no cancellation in 1 + s.z, 1 - z and z + s.z.
vec3 lb_half_stable(float a, vec3 v, float u, float w) {
  precise float px = a * v.x, py = a * v.y;
  precise float rho2 = px * px + py * py;
  precise float n2 = rho2 + v.z * v.z;
  if (!(n2 > 0.0)) return lb_half_lean(a, v, u, w);
  float n = sqrt(n2);
  precise float sx = px / n, sy = py / n, sz = v.z / n;
  precise float t, tp;
  if (v.z < 0.0) { tp = 1.0 - sz; t = rho2 / (n2 * tp); }
  else { t = 1.0 + sz; tp = rho2 / (n2 * t); }
  precise float r = sqrt(max(0.0, w * t * (2.0 * (1.0 - w) + w * tp)));
  precise float hz = (1.0 - w) * t;
  float sp, cp;
  lb_sincos_turn(u, sp, cp);
  precise vec3 h = vec3(fma(r, cp, sx), fma(r, sp, sy), hz);
  precise vec3 g = vec3(a * h.x, a * h.y, max(h.z, 0.0));
  return lb_normalize(g);
}
#ifdef LB_HALF_SWITCH
bool lb_half_lean_mode = false;  // the test shader replays the Lean vectors in some modes
vec3 lb_half(float a, vec3 v, float u, float w) {
  return lb_half_lean_mode ? lb_half_lean(a, v, u, w) : lb_half_stable(a, v, u, w);
}
#elif defined(LB_HALF_LEAN)
#define lb_half lb_half_lean
#else
#define lb_half lb_half_stable
#endif
vec3 lb_reflect(vec3 v, vec3 h) {
  precise float c = 2.0 * lb_dot(v, h);
  precise vec3 r = vec3(c * h.x - v.x, c * h.y - v.y, c * h.z - v.z);
  return r;
}
float lb_snell_k(float eta, float c) { return 1.0 - eta * eta * (1.0 - c * c); }
vec3 lb_refract(float eta, vec3 v, vec3 h) {
  precise float c = lb_dot(v, h);
  precise float s = eta * c - sqrt(max(0.0, lb_snell_k(eta, c)));
  precise vec3 t = vec3(s * h.x - eta * v.x, s * h.y - eta * v.y, s * h.z - eta * v.z);
  return t;
}
float lb_fresnel(float eta, float c) {
  float k = lb_snell_k(eta, c);
  if (k <= 0.0) return 1.0;
  float t = sqrt(k);
  float a = (eta * c - t) / (eta * c + t), b = (c - eta * t) / (c + eta * t);
  return (a * a + b * b) / 2.0;
}
float lb_schlick(float f0, float c) { float o = max(0.0, 1.0 - c), o2 = o * o; return f0 + (1.0 - f0) * (o2 * o2 * o); }
float lb_root(float a, float x, float y, float z) { return sqrt((a * x) * (a * x) + (a * y) * (a * y) + z * z); }
/* Below 1e-18 the weight is zero, as in lightbsdf.h (LB_CL_MIN). */
float lb_mask(float a, vec3 v, float lx, float ly, float cl) {
  if (cl < 1e-18) return 0.0;
  float rv = lb_root(a, v.x, v.y, v.z);
  return cl * (v.z + rv) / (v.z * lb_root(a, lx, ly, cl) + cl * rv);
}
float lb_visible_d(float a, vec3 v, vec3 h) {
  float t = h.x * h.x + h.y * h.y + a * a * h.z * h.z;
  float d = a * a / (LB_PI * t * t);
  float c = dot(v, h);
  return c > 0.0 ? d * c * 2.0 / (v.z + lb_root(a, v.x, v.y, v.z)) : 0.0;
}

#define LB_WALK_MAX 32

float lb_rng(inout uint state) {
  state = state * 747796405u + 2891336453u;
  uint r = ((state >> ((state >> 28) + 4u)) ^ state) * 277803737u;
  return float(((r >> 22) ^ r) >> 8) / 16777216.0;
}
float lb_lambda(float a, vec3 w) {
  float x = a * w.x / w.z, y = a * w.y / w.z;
  float r = sqrt(1.0 + x * x + y * y);
  return ((w.z > 0.0 ? r : -r) - 1.0) / 2.0;
}
// Own pow, bit for bit lb_pow of lightbsdf.h (LightBsdfPow*.lean prove its error bound).
float lb_log2(float x) {
  uint b = floatBitsToUint(x);
  int e = int(b - 0x3f3504f3u) >> 23;
  float m = uintBitsToFloat(b - (uint(e) << 23));
  // Vulkan allows 2.5 ulp for `/`; the Lean model needs the correctly rounded quotient, so the
  // reciprocal estimate is corrected with an exact residual.
  precise float n = m - 1.0, d = m + 1.0;
  precise float rc = 1.0 / d;
  precise float q0 = n * rc;
  precise float rem = fma(-q0, d, n);
  precise float s = fma(rem, rc, q0);
  precise float z = s * s;
  precise float p = uintBitsToFloat(0x3ea4258au);
  p = uintBitsToFloat(0x3ed30bb1u) + z * p;
  p = uintBitsToFloat(0x3f13bb63u) + z * p;
  p = uintBitsToFloat(0x3f76384fu) + z * p;
  p = uintBitsToFloat(0x4038aa3bu) + z * p;
  precise float r = float(e) + s * p;
  return r;
}
float lb_exp2(float t) {
  precise float kf = roundEven(t);
  int k = int(kf);
  precise float f = t - kf;
  precise float p = uintBitsToFloat(0x39218489u);
  p = uintBitsToFloat(0x3aaec3ffu) + f * p;
  p = uintBitsToFloat(0x3c1d955bu) + f * p;
  p = uintBitsToFloat(0x3d635847u) + f * p;
  p = uintBitsToFloat(0x3e75fdf0u) + f * p;
  p = uintBitsToFloat(0x3f317218u) + f * p;
  p = 1.0 + f * p;
  return p * uintBitsToFloat(uint(k + 127) << 23);
}
float lb_pow(float x, float y) {
  precise float t = y * lb_log2(max(x, 1.17549435e-38));
  return lb_exp2(max(-100.0, min(100.0, t)));
}
bool lb_film_on(LbFilm f) { return f.weight > 0.0 && f.thickness > 0.0 && f.nm > 0.0; }
float lb_airy(float r12, float r23, float sin2) {
  float a = r12 + r23, d = 1.0 + r12 * r23, b = 4.0 * r12 * r23 * sin2;
  float den = d * d - b;
  return den > 1e-12 ? (a * a - b) / den : 1.0;
}
// see lb_film_reflectance in lightbsdf.h
float lb_film_reflectance(float eta, float c, float nf, float d, float nm) {
  float n1 = eta > 1.0 ? eta : 1.0, n3 = eta > 1.0 ? 1.0 : 1.0 / eta;
  nf = max(1.0, nf);
  float q = n1 / nf, k2 = 1.0 - q * q * max(0.0, 1.0 - c * c), k3 = lb_snell_k(eta, c);
  if (k2 <= 0.0 || k3 <= 0.0) return 1.0;
  float c2 = sqrt(k2), c3 = sqrt(k3), turn = nf * d * c2 / nm, sp, cp;
  lb_sincos_turn(turn - floor(turn), sp, cp);
  float rs12 = (n1 * c - nf * c2) / (n1 * c + nf * c2), rs23 = (nf * c2 - n3 * c3) / (nf * c2 + n3 * c3);
  float rp12 = (nf * c - n1 * c2) / (nf * c + n1 * c2), rp23 = (n3 * c2 - nf * c3) / (n3 * c2 + nf * c3);
  return lb_clamp01(0.5 * (lb_airy(rs12, rs23, sp * sp) + lb_airy(rp12, rp23, sp * sp)));
}
#ifdef LB_OPAQUE_FILM
// Complex Airy power, with the same denominator guard and passive root as lightbsdf.h.
/* Avoid underflow of both squares in the complex normal wave. */
float lb_wave_mod(float x, float y) {
    float m = max(abs(x),abs(y));
    if (m > 0.0 && (m < 1.0e-18 || m > 1.0e18)) {
        x /= m; y /= m;
        return m*sqrt(x*x+y*y);
    }
    return sqrt(x*x+y*y);
}
float lb_airy_c(float r, float x, float y, float cs, float sn) {
  float a = x*cs-y*sn, b = x*sn+y*cs;
  float num = (r+a)*(r+a)+b*b, den = (1.0+r*a)*(1.0+r*a)+r*b*(r*b);
  return den > 0.0 ? lb_clamp01(num/den) : 1.0;
}
vec2 lb_metal_index(float r) {
  r = clamp(r,0.0,0.999);
  float t = sqrt(r);
  float n = 0.65*(1.0-r)/(1.0+r)+(1.0-0.65)*(1.0+t)/(1.0-t);
  float k = sqrt(max(0.0,(r*(n+1.0)*(n+1.0)-(n-1.0)*(n-1.0))/(1.0-r)));
  return vec2(n,k);
}
float lb_film_metal(vec2 index, float c, float nf, float d, float nm) {
  float n = index.x, k = index.y;
  nf = max(1.0,nf);
  c = lb_clamp01(c);
  float k2 = ((nf-1.0)*(nf+1.0)+c*c)/(nf*nf);
  if (!(k2 > 0.0)) return 1.0;
  float c2 = sqrt(k2), turn = nf*d*c2/nm, sp, cp;
  lb_sincos_turn(turn-floor(turn),sp,cp);
  float cs = 1.0-2.0*sp*sp, sn = 2.0*sp*cp;
  float er = n*n-k*k, ei = 2.0*n*k;
  float re = (n-1.0)*(n+1.0)-k*k+c*c;
  float hi = sqrt(0.5*(lb_wave_mod(re,ei)+abs(re)));
  float lo = hi > 0.0 ? 0.5*ei/hi : 0.0;
  float qr = re >= 0.0 ? hi : lo, qi = re >= 0.0 ? lo : hi;
  float a = nf*c2, den = (a+qr)*(a+qr)+qi*qi;
  if (!(den > 0.0)) return 1.0;
  float sum = lb_airy_c((c-a)/(c+a),(a*a-qr*qr-qi*qi)/den,-2.0*a*qi/den,cs,sn);
  vec2 u = vec2(er,ei)*c2, v = nf*vec2(qr,qi), x = u-v, y = u+v;
  den = dot(y,y);
  if (!(den > 0.0)) return 1.0;
  sum += lb_airy_c((nf*c-c2)/(nf*c+c2),dot(x,y)/den,(x.y*y.x-x.x*y.y)/den,cs,sn);
  return lb_clamp01(0.5*sum);
}
#endif

/* Normalize to the lower of the two bulk indices. Snell angles depend on
 * ratios, and scaling the thickness back preserves the optical length. */
LbFilm lb_glass_film(LbParams p, int rev) {
    LbFilm f = p.film;
#ifdef LB_OPAQUE_FILM
    if (f.layers.d[0] > 0.0) {
        f.outside = max(1.0,p.outer_ior);
        f.inside = max(1.0, min(3.0,p.specular_ior));
        f.rev = rev;
        return f;
    }
#endif

    if (p.outer_ior > 0.0 && lb_film_on(f)) {
        float scale = min(p.outer_ior, max(1.0, min(3.0, p.specular_ior)));
        f.ior /= scale;
        f.thickness *= scale;
    }
    return f;
}

/* Characteristic matrix for a lower-index layer, including the critical
 * limit. For an imaginary normal wave number divide by cosh to keep even
 * a thick tunnelling layer finite. s uses n*cos, p its dual cos/n. */
float lb_low_power(float a, float b, float q2, float cs, float sinc) {
    float u = (a-b)*cs, v = (a+b)*cs;
    float x = (q2-a*b)*sinc, y = (q2+a*b)*sinc;
    float den = v*v+y*y;
    return den > 0.0 ? (u*u+x*x)/den : 1.0;
}
float lb_low_film(float eta, float c, float nf, float d, float nm) {
    float k3 = lb_snell_k(eta, c);
    if (k3 <= 0.0 || c <= 0.0) return 1.0;
    float n1 = max(1.0, eta), n3 = max(1.0, 1.0/eta), c3 = sqrt(k3);
    float f2 = nf*nf, q2 = f2 - n1*n1*max(0.0, 1.0-c*c);
    float q = sqrt(abs(q2)), turn = q*d/nm, cs = 1.0, sinc = 2.0*LB_PI*d/nm;
    if (turn > 0.00001) {
        if (q2 < 0.0) {
            float e = exp(-4.0*LB_PI*turn);
            sinc = (1.0-e)/((1.0+e)*q);
        } else {
            float sn;
            lb_sincos_turn(turn-floor(turn), sn, cs);
            sinc = sn/q;
        }
    }
    float rs = lb_low_power(n1*c, n3*c3, q2, cs, sinc);
    float rp = lb_low_power(c/n1, c3/n3, q2/(f2*f2), cs, sinc*f2);
    return lb_clamp01(0.5*(rs+rp));
}

#ifdef LB_OPAQUE_FILM
/* At critical incidence recover (i*c)^2 - (i-n)*(i+n) exactly
 * before conversion to float. Indices use 23 fractional bits and c
 * uses 36. Base 512 keeps every convolution and carry in int32.
 * Distinct indices in [1,3] have critical cosine above 2^-13. */
float lb_critical_q2(float i, float n, float c, float approx) {
    if (!(i > n && n >= 1.0 && i <= 3.0 && c >= 0.0001220703125 && c < 1.0 &&
          abs(approx) < 0.00001)) return approx;
    int a = int(i * 8388608.0), b = int(n * 8388608.0);
    int x[3], y[4], p[7], z[14];
    for (int j = 0; j < 3; ++j) x[j] = (a >> (9*j)) & 511;
    for (int j = 3; j >= 0; --j) {
        c *= 512.0;
        y[j] = int(c);
        c -= float(y[j]);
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
    float value = 0.0;
    for (int j = 0; j < 14; ++j) {
        int digit = 512 + signum*z[j] + carry;
        carry = (digit >> 9) - 1;
        value = (value + float(digit & 511)) / 512.0;
    }
    return float(signum)*value*256.0;
}

/* Product of characteristic matrices [A,-iB;-iC,D]. For p use
 * the dual admittance q/n^2. Normalize after each layer, since a
 * common real factor cancels from the reflection amplitude. */
float lb_stack_power(LbStack layers, int rev, float n0, float n, float k, float c, float nm) {
    c = lb_clamp01(c);
    float t = n0*n0*(1.0-c*c);
    /* At grazing, factor the index difference before adding the small
     * normal term. Near normal incidence use the tangential form. */
    float normal2 = (n0*c)*(n0*c);
    float exit2 = c <= 0.5 ? (n-n0)*(n+n0)+normal2 : n*n-t;
    if (k == 0.0) exit2 = lb_critical_q2(n0,n,c,exit2);
    bool matched = k == 0.0 && n == n0;
    if (c <= 0.0 || (!matched && k == 0.0 && exit2 <= 0.0)) return 1.0;
    float er = n*n-k*k, ei = 2.0*n*k, re = k == 0.0 ? exit2 : c <= 0.5 ? exit2-k*k : er-t;
    float qr, qi;
    if (k == 0.0) {
        /* Squaring a small positive exit2 can discard the entire modulus. */
        qr = matched ? n0*c : sqrt(exit2);
        qi = 0.0;
    } else {
        float h = sqrt(0.5*(lb_wave_mod(re,ei)+abs(re)));
        float l = h > 0.0 ? 0.5*ei/h : 0.0;
        qr = re >= 0.0 ? h : l;
        qi = re >= 0.0 ? l : h;
    }
    float sum = 0.0;
    for (int pol = 0; pol < 2; ++pol) {
        float A = 1.0, B = 0.0, C = 0.0, D = 1.0;
        for (int j = 0; j < 4; ++j) {
            int i = rev != 0 ? 3-j : j;
            float d = layers.d[i];
            if (d <= 0.0) continue;
            float ni = layers.n[i], f2 = ni*ni;
            float q2 = c <= 0.5 || ni == n0 ? (ni-n0)*(ni+n0)+normal2 : f2-t;
            q2 = lb_critical_q2(n0,ni,c,q2);
            float q = sqrt(abs(q2));
            float turn = q*d/nm, u = 1.0, v = 2.0*LB_PI*d/nm;
            if (turn > 0.00001) {
                if (q2 < 0.0) {
                    float e = exp(-4.0*LB_PI*turn);
                    v = (1.0-e)/((1.0+e)*q);
                } else {
                    float sn;
                    lb_sincos_turn(turn-floor(turn), sn, u);
                    v = sn/q;
                }
            }
            float w = v*q2;
            if (pol != 0) { v *= f2; w /= f2; }
            float aa = A*u-B*w, bb = A*v+B*u, cc = C*u+D*w, dd = D*u-C*v;
            float scale = max(max(abs(aa),abs(bb)),max(abs(cc),abs(dd)));
            if (!(scale > 0.0)) return 1.0;
            A = aa/scale; B = bb/scale; C = cc/scale; D = dd/scale;
        }
        float a = n0*c, yr = qr, yi = qi;
        if (pol != 0) {
            a = c/n0;
            if (k == 0.0) {
                yr = matched ? a : qr/er;
            } else {
                float den = er*er+ei*ei;
                yr = (qr*er+qi*ei)/den;
                yi = (qi*er-qr*ei)/den;
            }
        }
        float x = a*(A+B*yi), y = -a*B*yr, z = D*yr, w = D*yi-C;
        /* Normalize tiny terminal amplitudes before squaring them. */
        float peak = max(max(abs(x),abs(y)),max(abs(z),abs(w)));
        if (peak > 0.0 && peak < 1.0e-18) {
            x /= peak; y /= peak; z /= peak; w /= peak;
        }
        float den = (x+z)*(x+z)+(y+w)*(y+w);
        sum += den > 0.0 ? lb_clamp01(((x-z)*(x-z)+(y-w)*(y-w))/den) : 1.0;
    }
    return 0.5*sum;
}
#endif
float lb_iface(LbFilm film, float eta, float c) {
  float f = lb_fresnel(eta, c);
  if (!lb_film_on(film)) return f;
#ifdef LB_OPAQUE_FILM
    if (film.layers.d[0] > 0.0) {
        float n0 = film.rev != 0 ? film.inside : film.outside;
        float n = film.rev != 0 ? film.outside : film.inside;
        float rstack = lb_stack_power(film.layers, film.rev, n0, n, 0.0, c, film.nm);
        return f + lb_clamp01(film.weight)*(rstack-f);
    }
#endif
  float r = film.ior < 1.0 ? lb_low_film(eta, c, film.ior, film.thickness, film.nm)
                              : lb_film_reflectance(eta, c, film.ior, film.thickness, film.nm);
  return f + lb_clamp01(film.weight) * (r - f);
}

// Random walk on the Smith microsurface; see lb_walk in lightbsdf.h.
bool lb_walk_film(float a, float eta, LbFilm film, vec3 v, uint seed, out vec3 wi, out int bounces, out int crossings) {
  vec3 w = -v;
  float u = 1.0;
  bool flipped = false;
  wi = vec3(0.0); bounces = 0; crossings = 0;
  for (;;) {
    if (w.z > 0.99999) break;
    if (w.z < -0.99999) {
      u *= lb_rng(seed);
    } else if (abs(w.z) > 1e-5) {
      float l = lb_lambda(a, w), r = lb_rng(seed);
      if (w.z > 0.0 && r > 1.0 - lb_pow(u, l)) break;
      u = min(1.0, u * lb_pow(max(1.0 - r, 1.0 / 16777216.0), -1.0 / l));
    }
    if (bounces == LB_WALK_MAX) return false;
    ++bounces;
    vec3 from = -w;
    float r1 = lb_rng(seed), r2 = lb_rng(seed);
    vec3 h = lb_half(a, from, r1, r2);
    if (lb_rng(seed) < lb_iface(film, eta, dot(from, h))) {
      w = lb_reflect(from, h);
    } else {
      vec3 t = lb_refract(eta, from, h);
      w = vec3(t.x, t.y, -t.z);
      u = 1.0 - u;
      eta = 1.0 / eta;
#ifdef LB_OPAQUE_FILM
            film.rev = 1-film.rev;
#endif
      flipped = !flipped;
      ++crossings;
    }
    w = lb_normalize(w);
  }
  if (bounces == 0) return false;
  wi = vec3(w.x, w.y, flipped ? -w.z : w.z);
  return true;
}
bool lb_walk(float a, float eta, vec3 v, uint seed, out vec3 wi, out int bounces, out int crossings) {
  return lb_walk_film(a, eta, LB_FILM(0.0, 0.0, 0.0, 0.0), v, seed, wi, bounces, crossings);
}

#define LB_COAT 0
#define LB_SPEC 1
#define LB_GLASS 2
#define LB_UP 3
#define LB_DOWN 4
#define LB_LOBES 5

struct LbState {
  LbParams p; LbWeights w; vec3 v; bool inside, walk;
  float a, ac, f0s, f0c, eta, back;
  float prob[LB_LOBES];
};

bool lb_prepare(LbParams p, vec3 wo, out LbState s) {
  s.p = p;
  s.inside = wo.z < 0.0;
  s.v = lb_normalize(vec3(wo.x, wo.y, abs(wo.z)));
  if (s.v.z < LB_MU_MIN) s.v.z = LB_MU_MIN;
  s.a = lb_alpha(p.specular_roughness);
  s.ac = lb_alpha(p.coat_roughness);
  s.f0s = lb_spec_f0(p);
  s.f0c = lb_coat_budget(p);
  float n = lb_ior(p.specular_ior);
  if (p.thin_walled && lb_film_on(p.film)) n = max(1.0, min(3.0, p.specular_ior)); // a soap bubble
  // between two media the ratio of their indices counts, which may be below 1
  if (p.outer_ior > 0.0) n = max(1.0 / 3.0, min(3.0, max(1.0, min(3.0, p.specular_ior)) / p.outer_ior));
  s.eta = s.inside && !p.thin_walled ? n : 1.0 / n;
  s.back = lb_iface(lb_glass_film(p, int(s.inside)), s.eta, s.v.z);
  s.w = lb_weights(p, s.v.z);
  s.walk = p.compensate && !p.thin_walled;
  float cw = lb_clamp01(p.coat_weight);
  float m = lb_clamp01(p.metalness), tw = lb_clamp01(p.transmission_weight);
  float below = dot(s.w.coat_through, vec3(1.0 / 3.0));
  float diff = dot(s.w.diffuse + s.w.metal_comp, vec3(1.0 / 3.0));
  float thin = p.thin_walled ? below * (1.0 - m) * tw * s.w.white_through : 0.0;
  s.prob[LB_COAT] = cw * lb_albedo_upper(s.ac, s.f0c, s.v.z);
  s.prob[LB_SPEC] = below * ((1.0 - m) * (1.0 - tw) * lb_albedo_upper(s.a, s.f0s, s.v.z) + m);
  s.prob[LB_GLASS] = below * (1.0 - m) * tw;
  s.prob[LB_UP] = below * diff + thin * s.back;
  s.prob[LB_DOWN] = thin * (1.0 - s.back);
  float sum = 0.0;
  for (int i = 0; i < LB_LOBES; ++i) sum += s.prob[i];
  if (!(sum > 0.0)) return false;
  for (int i = 0; i < LB_LOBES; ++i) s.prob[i] /= sum;
  return true;
}

// value * |cos| and the sampling density; wi in the frame of the view's side.
float lb_eval_terms_mode(LbState s, vec3 wi, out vec3 value, bool glass_on, bool reciprocal) {
  LbParams p = s.p;
  vec3 v = s.v;
  float cw = lb_clamp01(p.coat_weight);
  float m = lb_clamp01(p.metalness), tw = lb_clamp01(p.transmission_weight);
  float pdf = 0.0;
  value = vec3(0.0);
  if (wi.z > 0.0) {
    vec3 h = lb_normalize(v + wi);
    float voh = dot(v, h);
    if (voh <= 0.0) return 0.0;
    float lam = wi.z / LB_PI;
    float d = lb_visible_d(s.a, v, h) / (4.0 * voh);
    float dc = lb_visible_d(s.ac, v, h) / (4.0 * voh);
    float g = lb_mask(s.a, v, wi.x, wi.y, wi.z) * d;
    vec3 coat = vec3(cw * lb_schlick(s.f0c, voh) * lb_mask(s.ac, v, wi.x, wi.y, wi.z) * dc);
#ifdef LB_OPAQUE_FILM
    if ((FILMS & 4u) != 0u && cw>0 && p.coat_layers.d[0]>0 && p.film_nm.x>0)
      for (int j=0;j<3;++j) {
        float rc = lb_stack_power(p.coat_layers,0,1.0,lb_ior(p.coat_ior),0.0,voh,p.film_nm[j]);
        coat[j] = cw*min(rc,lb_schlick(s.f0c,voh))*lb_mask(s.ac,v,wi.x,wi.y,wi.z)*dc;
      }
#endif
    float f = lb_iface(lb_glass_film(p, int(s.inside)), s.eta, voh);
    float glass = (glass_on ? f * g : 0.0) + (p.thin_walled ? s.w.white_through * s.back * lam : 0.0);
    vec3 bc = lb_clamp013(p.base_color);
    vec3 cos_part = (s.w.diffuse + s.w.metal_comp) * lam;
    vec3 metal = vec3(lb_schlick(bc.x, voh), lb_schlick(bc.y, voh), lb_schlick(bc.z, voh));
    vec3 spec = vec3((1.0 - m) * (1.0 - tw) * lb_schlick(s.f0s, voh) * g) + m * metal * g;
#ifdef LB_OPAQUE_FILM
    bool coated = FILMS != 0u && lb_film_on(p.film) && p.film_nm.x > 0.0;
    if ((FILMS & 2u) != 0u && m > 0.0 && (!coated || p.film.weight < 1.0)) {
      for (int j = 0; j < 3; ++j)
        if (p.metal_n[j] > 0.0)
          metal[j] = lb_film_metal(vec2(p.metal_n[j],p.metal_k[j]),voh,1.0,0.0,550.0);
      spec = (1.0-m)*(1.0-tw)*lb_schlick(s.f0s,voh)*g + m*metal*g;
    }
    if (coated) {
      vec3 dielectric = vec3(lb_schlick(s.f0s, voh));
      float w = lb_clamp01(p.film.weight), nf = p.film.ior, d = p.film.thickness;
      float f0 = lb_clamp01(p.specular_weight)*lb_f0(p.specular_ior), t = sqrt(f0);
      bool stackOn = p.film.layers.d[0]>0;
      float cap = lb_schlick(stackOn ? lb_stack_cap(p.film.layers,f0) : lb_film_f0(f0,nf),voh);
      for (int j = 0; j < 3; ++j) {
        if (m < 1.0 && tw < 1.0) {
          float r = stackOn ? lb_stack_power(p.film.layers,0,1.0,(1.0+t)/(1.0-t),0.0,voh,p.film_nm[j]) : lb_film_reflectance((1.0-t)/(1.0+t),voh,nf,d,p.film_nm[j]);
          dielectric[j] = (1.0-w)*lb_schlick(f0,voh)+w*min(r,cap);
        }
        if (m > 0.0) {
          vec2 index = p.metal_n[j] > 0.0 ? vec2(p.metal_n[j],p.metal_k[j]) : lb_metal_index(bc[j]);
          metal[j] = (1.0-w)*metal[j]+w*(stackOn ? lb_stack_power(p.film.layers,0,1.0,index.x,index.y,voh,p.film_nm[j]) : lb_film_metal(index,voh,nf,d,p.film_nm[j]));
        }
      }
      spec = (1.0 - m) * (1.0 - tw) * dielectric * g + m * metal * g;
    }
#endif
    if (reciprocal) {
      LbWeights iw = lb_weights(p, wi.z);
      vec3 co = s.w.coat_through, ci = iw.coat_through;
      vec3 diffuse = min(co * s.w.diffuse, ci * iw.diffuse);
      vec3 mc = min(co * s.w.metal_comp, ci * iw.metal_comp);
      vec3 thin = p.thin_walled ? min(co * s.w.white_through * s.back,
                       ci * iw.white_through * lb_iface(lb_glass_film(p, int(s.inside)), s.eta, wi.z)) : vec3(0.0);
      vec3 beneath = spec + vec3(glass_on ? (1.0 - m) * tw * f * g : 0.0);
      value = vec3(coat) + min(co,ci) * beneath + (diffuse + mc + (1.0 - m) * tw * thin) * lam;
    } else
        value = vec3(coat) + s.w.coat_through * (spec + vec3((1.0 - m) * tw * glass) + cos_part);
    pdf = s.prob[LB_COAT] * dc + s.prob[LB_SPEC] * d + (glass_on ? s.prob[LB_GLASS] * f * d : 0.0) + s.prob[LB_UP] * lam;
  } else if (wi.z < 0.0) {
    float ci = -wi.z, val = 0.0, comp = 0.0, lam = ci / LB_PI;
    bool tint = p.thin_walled || p.transmission_depth <= 0.0;
    if (p.thin_walled) {
      vec3 h = lb_normalize(vec3(v.x + wi.x, v.y + wi.y, v.z + ci));
      float voh = dot(v, h);
      if (voh > 0.0) {
        float d = lb_visible_d(s.a, v, h) / (4.0 * voh);
        float f = lb_iface(lb_glass_film(p, int(s.inside)), s.eta, voh);
        val = (1.0 - f) * lb_mask(s.a, v, wi.x, wi.y, ci) * d;
        pdf = s.prob[LB_GLASS] * (1.0 - f) * d;
      }
      comp = s.w.white_through * (1.0 - s.back) * lam;
      pdf += s.prob[LB_DOWN] * lam;
    } else if (!s.walk) {
      float e = 1.0 / s.eta;
      vec3 raw = v + e * wi;
      float sgn = raw.z < 0.0 ? -1.0 : 1.0;
      vec3 h = sgn * lb_normalize(raw);
      float voh = dot(v, h), vih = dot(wi, h);
      if (voh > 0.0 && vih < 0.0) {
        float jac = e * e * -vih / ((voh + e * vih) * (voh + e * vih));
        float d = lb_visible_d(s.a, v, h) * jac;
        float f = lb_iface(lb_glass_film(p, int(s.inside)), s.eta, voh);
        val = (1.0 - f) * lb_mask(s.a, v, wi.x, wi.y, ci) * d;
        pdf = s.prob[LB_GLASS] * (1.0 - f) * d;
      }
    }
    vec3 t = tint ? lb_clamp013(p.transmission_color) : vec3(1.0);
    value = s.w.coat_through * (1.0 - m) * tw * t * (val + comp);
  }
  return pdf;
}

float lb_eval_local(LbState s, vec3 wi, out vec3 value) { return lb_eval_terms_mode(s, wi, value, true, false); }

// wo, wi in the outward-normal frame.
float lb_eval(LbParams p, vec3 wo, vec3 wi, out vec3 value) {
  LbState s;
  value = vec3(0.0);
  if (!lb_prepare(p, wo, s)) return 0.0;
  if (s.inside) wi.z = -wi.z;
  return lb_eval_local(s, wi, value);
}

// r.x picks the lobe, r.yz the direction, r.w reflection or refraction; seed
// drives the walk. delta: light sampling cannot produce it (MIS weight one).
bool lb_sample_mode(LbParams p, bool reciprocal, vec3 wo, vec4 r, uint seed, out vec3 wi, out vec3 weight,
               out float pdf, out bool transmitted, out bool delta) {
  wi = vec3(0.0); weight = vec3(0.0); pdf = 0.0; transmitted = false; delta = false;
  LbState s;
  if (!lb_prepare(p, wo, s)) return false;
  int lobe = 0;
  float acc = 0.0;
  for (int i = 0; i < LB_LOBES; ++i) {
    if (s.prob[i] <= 0.0) continue;
    lobe = i;
    acc += s.prob[i];
    if (r.x < acc) break;
  }
  vec3 l;
  if (s.walk && lobe == LB_GLASS) {
    int bounces, crossings;
    if (!lb_walk_film(s.a, s.eta, lb_glass_film(p, int(s.inside)), s.v, seed, l, bounces, crossings)) return false;
    l = lb_normalize(l);
    vec3 t = vec3(1.0);
    if (p.transmission_depth <= 0.0)
      for (int c = 0; c < crossings; ++c) t *= lb_clamp013(p.transmission_color);
    vec3 pass = s.w.coat_through;
    if (reciprocal && l.z > 0.0) pass = min(pass, lb_weights(p, l.z).coat_through);
    weight = pass * (1.0 - lb_clamp01(p.metalness)) *
             lb_clamp01(p.transmission_weight) * t / s.prob[LB_GLASS];
    transmitted = l.z < 0.0;
    delta = !(bounces == 1 && l.z > 0.0);
    pdf = s.prob[LB_GLASS];
    if (!delta) {
      vec3 value;
      pdf = lb_eval_local(s, l, value);
      if (!(pdf > 0.0)) return false;
    }
    if (s.inside) l.z = -l.z;
    wi = l;
    return true;
  }
  if (lobe == LB_UP || lobe == LB_DOWN) {
    float rr = sqrt(r.y), sp, cp;
    lb_sincos_turn(r.z, sp, cp);
    float z = sqrt(max(0.0, 1.0 - r.y));
    l = vec3(rr * cp, rr * sp, lobe == LB_UP ? z : -z);
  } else {
    vec3 h = lb_half(lobe == LB_COAT ? s.ac : s.a, s.v, r.y, r.z);
    l = lb_reflect(s.v, h);
    if (lobe == LB_GLASS && r.w >= lb_iface(lb_glass_film(p, int(s.inside)), s.eta, dot(s.v, h))) {
      if (p.thin_walled) l.z = -l.z;
      else l = lb_refract(s.eta, s.v, h);
      if (!(l.z < 0.0)) return false;
    } else if (!(l.z > 0.0)) {
      return false;
    }
  }
  l = lb_normalize(l);
  vec3 value;
  pdf = lb_eval_terms_mode(s, l, value, !s.walk, reciprocal);
  if (!(pdf > 0.0)) return false;
  weight = value / pdf;
  if (s.walk) { vec3 all; pdf = lb_eval_local(s, l, all); }
  transmitted = l.z < 0.0;
  if (s.inside) l.z = -l.z;
  wi = l;
  return true;
}

bool lb_sample(LbParams p, vec3 wo, vec4 r, uint seed, out vec3 wi, out vec3 weight,
               out float pdf, out bool transmitted, out bool delta) {
  return lb_sample_mode(p, false, wo, r, seed, wi, weight, pdf, transmitted, delta);
}
