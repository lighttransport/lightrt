// LightBSDF spectral (EXT-004): GLSL port of examples/mtlxrender/lightbsdf_spectral.h.
// Include lightbsdf.glsl first. One wavelength per colour channel of the RGB code (all three
// carry nm.x when the index disperses); see the C header for the model.

#define SP_LAMBDA_MIN 380.0
#define SP_LAMBDA_MAX 780.0

// A spectrum8 is two vec4: lo = c0..c3, hi = c4..c7.
#include "skin.glsl"
struct LbsParams {
  float base_weight; vec4 base_lo, base_hi; float base_metalness;
  float specular_weight, specular_roughness, specular_ior; vec3 specular_b, specular_c;
  float transmission_weight; vec4 trans_lo, trans_hi; float transmission_depth;
  float subsurface_weight; vec4 sss_lo, sss_hi;
  float coat_weight; vec4 coat_lo, coat_hi; float coat_roughness, coat_ior; vec3 coat_b, coat_c;
  bool thin_walled, compensate;
  float fluor_yield; vec4 ex_lo, ex_hi, em_lo, em_hi;
  LbsSkin skin; // skin.weight = 0: off
  float fluor_norm;
  float film_weight, film_ior, film_thickness; // thin film on the glass interface, nm; 0 = off
};

void sp_s8_basis(float x, out vec4 tlo, out vec4 thi) {
  float t0 = 1.0, t1 = x, t2 = 2.0 * x * t1 - t0, t3 = 2.0 * x * t2 - t1;
  float t4 = 2.0 * x * t3 - t2, t5 = 2.0 * x * t4 - t3, t6 = 2.0 * x * t5 - t4, t7 = 2.0 * x * t6 - t5;
  tlo = vec4(t0, t1, t2, t3); thi = vec4(t4, t5, t6, t7);
}
float sp_s8_dot(vec4 lo, vec4 hi, vec4 tlo, vec4 thi, float lo_c, float hi_c) {
  return max(lo_c, min(hi_c, dot(lo, tlo) + dot(hi, thi)));
}
float sp_s8_eval(vec4 lo, vec4 hi, float nm, float lo_c, float hi_c) {
  if (!(nm >= SP_LAMBDA_MIN && nm <= SP_LAMBDA_MAX)) return 0.0;
  vec4 tlo, thi;
  sp_s8_basis(cos(3.14159265358979323846 * (nm - SP_LAMBDA_MIN) * 0.0025), tlo, thi);
  return sp_s8_dot(lo, hi, tlo, thi, lo_c, hi_c);
}

bool sp_sellmeier_on(vec3 b) { return b.x != 0.0 || b.y != 0.0 || b.z != 0.0; }
float sp_sellmeier(vec3 b, vec3 c, float nm) {
  float l = nm * 1e-3, l2 = l * l, n2 = 1.0;
  for (int i = 0; i < 3; ++i) { float d = l2 - c[i]; if (d != 0.0) n2 += b[i] * l2 / d; }
  return n2 > 0.0 ? sqrt(n2) : 0.0;
}
float lbs_index(float scalar, vec3 b, vec3 c, float nm) { return sp_sellmeier_on(b) ? sp_sellmeier(b, c, nm) : scalar; }
bool lbs_dispersive(LbsParams p) {
  return sp_sellmeier_on(p.specular_b) || sp_sellmeier_on(p.coat_b) || (p.transmission_weight > 0.0 && p.film_weight > 0.0 && p.film_thickness > 0.0);
}

// The RGB parameter block for wavelengths nm (channel i holds nm[i], or nm.x when dispersive).
LbParams lbs_lane_params(LbsParams p, vec3 nm) {
  bool disp = lbs_dispersive(p);
  vec3 bc = vec3(0.0), tc = vec3(0.0), sc = vec3(0.0), cc = vec3(0.0);
  for (int i = 0; i < 3; ++i) {
    float l = disp ? nm.x : nm[i];
    if (!(l >= SP_LAMBDA_MIN && l <= SP_LAMBDA_MAX)) continue;
    vec4 tlo, thi;
    sp_s8_basis(cos(3.14159265358979323846 * (l - SP_LAMBDA_MIN) * 0.0025), tlo, thi);
    bc[i] = sp_s8_dot(p.base_lo, p.base_hi, tlo, thi, 0.0, 1.0);
    tc[i] = sp_s8_dot(p.trans_lo, p.trans_hi, tlo, thi, 0.0, 1.0);
    sc[i] = sp_s8_dot(p.sss_lo, p.sss_hi, tlo, thi, 0.0, 1.0);
    if (p.skin.weight > 0.0) {
      float w = lbs_skin_c01(p.skin.weight);
      sc[i] = (1.0 - w) * sc[i] + w * lbs_skin_albedo(p.skin, l);
    }
    cc[i] = sp_s8_dot(p.coat_lo, p.coat_hi, tlo, thi, 0.0, 1.0);
  }
  return LbParams(p.base_weight, bc, p.base_metalness, p.specular_weight, p.specular_roughness,
      lbs_index(p.specular_ior, p.specular_b, p.specular_c, nm.x), p.transmission_weight, tc,
      p.transmission_depth, p.subsurface_weight, sc, p.coat_weight, cc, p.coat_roughness,
      lbs_index(p.coat_ior, p.coat_b, p.coat_c, nm.x), p.thin_walled, p.compensate,
      LB_FILM(p.film_weight, p.film_ior, p.film_thickness, nm.x),
#ifdef LB_OPAQUE_FILM
      p.skin.weight > 0.0 ? vec3(0.0) : (disp ? nm.xxx : nm), vec3(0.0), vec3(0.0), LB_EMPTY_STACK,
#endif
      0.0);
}

float lbs_absorb(LbsParams p, float nm) {
  return p.fluor_yield > 0.0 ? sp_s8_eval(p.ex_lo, p.ex_hi, nm, 0.0, 1.0) : 0.0;
}
vec3 lbs_absorb3(LbsParams p, vec3 nm) {
  bool disp = lbs_dispersive(p);
  return vec3(lbs_absorb(p, nm.x), lbs_absorb(p, disp ? nm.x : nm.y), lbs_absorb(p, disp ? nm.x : nm.z));
}
// Diffuse and subsurface cosine lobe, value * cos, per channel; wi in the view's side frame.
vec3 lbs_diffuse_cos(LbState s, vec3 wi) {
  if (!(wi.z > 0.0)) return vec3(0.0);
  LbWeights iw = lb_weights(s.p, wi.z);
  return min(s.w.coat_through * s.w.diffuse, iw.coat_through * iw.diffuse) * (wi.z / LB_PI);
}

/* Strip certificates bound Schlick black by 1/(1+4 alpha) for any alpha in [1/64, 1]. White is
 * bounded by one. For alpha < 5/64 the certified extension covers mu in [1/16384, 11/128] and
 * takes the larger of the previous guard pass and the direct strip pass; larger alpha fades the
 * extra pass out over the original overlap [1/16384, 1/32] (lightbsdf_spectral.h). */
float lbs_strip_pass(float a, float f0, float mu, float pass) {
  if (mu < 1.0/16384.0) return pass;
  float x = 4.0 * a;
  float strip = (1.0 - f0) * (x / (1.0 + x));
  bool ext = a < 5.0/64.0 && mu <= 11.0/128.0;
  if (!ext && mu >= 1.0/32.0) return pass;
  if (!ext && mu <= 1.0/64.0) return strip;
  float raw = f0 * lb_a_raw(a, mu) + (1.0 - f0) * lb_b_raw(a, mu);
  float previous = max(0.0, 1.0 - max(9.0 - 512.0 * mu, raw));
  if (ext) return max(previous, strip);
  return max(previous, min(2.0 - 64.0 * mu, strip));
}
// Interface F0 of the skin surface (lightbsdf_spectral.h lbs_skin_f0).
float lbs_skin_f0(LbParams p) {
  float sw = lb_clamp01(p.specular_weight);
  float ns = lb_ior(p.specular_ior);
  float f0 = lb_f0(ns);
  float cw = lb_clamp01(p.coat_weight);
  if (cw > 0.0) {
    float nc = lb_ior(p.coat_ior);
    float r = (nc - ns) / (nc + ns);
    f0 = (1.0 - cw) * f0 + cw * (r * r);
  }
  return sw * f0;
}
float lbs_skin_pass(LbParams p, LbState s, float mu) {
  float f0 = lbs_skin_f0(p);
  float pass = max(0.0, 1.0 - lb_albedo_upper(s.a, f0, mu));
  return lbs_strip_pass(s.a, f0, mu, pass);
}
// What the coat passes to the skin, tint included (lightbsdf_spectral.h lbs_coat_skin_through).
vec3 lbs_coat_skin_through(LbState s, float mu) {
  float cw = lb_clamp01(s.p.coat_weight);
  vec3 tint = vec3(1.0) - cw * (vec3(1.0) - lb_clamp013(s.p.coat_color));
  float u = lb_albedo_upper(s.ac, s.f0c, mu);
  bool strip_ext = s.ac < 5.0/64.0 && mu <= 11.0/128.0;
  if (mu < 1.0/16384.0 || (!strip_ext && mu >= 1.0/32.0)) return tint * max(0.0, 1.0 - cw * u);   // as lb_weights
  return tint * ((1.0 - cw) + cw * lbs_strip_pass(s.ac, s.f0c, mu, max(0.0, 1.0 - u)));
}
// What the skin angular factor removes from the cosine lobe (lightbsdf_spectral.h lbs_skin_ang_loss).
vec3 lbs_skin_ang_loss(LbsParams p, LbState s, vec3 wi, vec3 nm) {
  if (!(p.skin.weight > 0.0) || !(wi.z > 0.0)) return vec3(0.0);
  bool disp = lbs_dispersive(p);
  float m = lb_clamp01(s.p.metalness), tw = lb_clamp01(s.p.transmission_weight);
  float k = (1.0 - m) * (1.0 - tw) * lb_clamp01(s.p.subsurface_weight) * lbs_skin_c01(p.skin.weight);
  if (!(k > 0.0)) return vec3(0.0);
  LbWeights in_w = lb_weights(s.p, wi.z), normal = lb_weights(s.p, 1.0);
  vec3 ti = in_w.spec_through * in_w.coat_through;
  vec3 to = s.w.spec_through * s.w.coat_through;
  vec3 rho, g;
  for (int i=0; i<3; ++i) {
    vec2 tv = lbs_skin_tv(p.skin, disp ? nm.x : nm[i]);
    rho[i] = lbs_skin_albedo_tv(tv.x, tv.y);
    g[i] = lbs_skin_profile(tv.x, tv.y, rho[i], s.p.specular_roughness, wi.z, s.v.z);
  }
  vec3 old = min(k * rho * min(ti, to), min(s.w.diffuse * s.w.coat_through, in_w.diffuse * in_w.coat_through));
  ti = lbs_skin_pass(s.p, s, wi.z) * lbs_coat_skin_through(s, wi.z);
  to = lbs_skin_pass(s.p, s, s.v.z) * lbs_coat_skin_through(s, s.v.z);
  vec3 tn = lbs_skin_pass(s.p, s, 1.0) * normal.coat_through;
  return (old - k * min(min(ti, to), tn * rho * g)) * (wi.z / LB_PI);
}
// Skin angular loss, then the fluorescent absorption of what is left (lbs_lobe_sub).
vec3 lbs_lobe_sub(LbsParams p, LbState s, vec3 wi, vec3 nm) {
  vec3 loss = lbs_skin_ang_loss(p, s, wi, nm);
  vec3 a = p.fluor_yield > 0.0 ? lbs_absorb3(p, nm) : vec3(0.0);
  return loss + a * (lbs_diffuse_cos(s, wi) - loss);
}

// value * |cos| per wavelength and the sampling density; wo, wi in the outward-normal frame.
float lbs_eval(LbsParams p, vec3 wo, vec3 wi, vec3 nm, out vec3 value) {
  LbParams q = lbs_lane_params(p, nm);
  LbState s;
  value = vec3(0.0);
  if (!lb_prepare(q, wo, s)) return 0.0;
  if (s.inside) wi.z = -wi.z;
  float pdf = lb_eval_terms_mode(s, wi, value, true, true);
  if (p.fluor_yield > 0.0 || p.skin.weight > 0.0) value -= lbs_lobe_sub(p, s, wi, nm);
  return pdf;
}

bool lbs_sample(LbsParams p, vec3 wo, vec4 r, uint seed, vec3 nm, out vec3 wi, out vec3 weight,
                out float pdf, out bool transmitted, out bool delta) {
  LbParams q = lbs_lane_params(p, nm);
  if (!lb_sample_mode(q, true, wo, r, seed, wi, weight, pdf, transmitted, delta)) return false;
  if ((p.fluor_yield > 0.0 || p.skin.weight > 0.0) && !delta && !transmitted && pdf > 0.0) {
    LbState s;
    lb_prepare(q, wo, s);
    vec3 wl = wi;
    if (s.inside) wl.z = -wl.z;
    weight -= lbs_lobe_sub(p, s, wl, nm) / pdf;
  }
  return true;
}

// Emission density on the 1 nm cell containing nm; integrates to 1 over 380-780.
float lbs_fluor_emission(LbsParams p, float nm) {
  if (!(nm >= SP_LAMBDA_MIN && nm < SP_LAMBDA_MAX)) return 0.0;
  float c = SP_LAMBDA_MIN + floor(nm - SP_LAMBDA_MIN) + 0.5;
  return sp_s8_eval(p.em_lo, p.em_hi, c, 0.0, 1e30) * p.fluor_norm;
}
float lbs_fluor_kernel(LbsParams p, vec3 wo, vec3 wi, float nm_in, float nm_out) {
  if (!(p.fluor_yield > 0.0)) return 0.0;
  LbParams q = lbs_lane_params(p, vec3(nm_in));
  LbState s;
  if (!lb_prepare(q, wo, s)) return 0.0;
  if (s.inside) wi.z = -wi.z;
  return p.fluor_yield * lbs_fluor_emission(p, nm_out) * lbs_absorb(p, nm_in) * (lbs_diffuse_cos(s, wi) - lbs_skin_ang_loss(p, s, wi, vec3(nm_in))).x;
}
