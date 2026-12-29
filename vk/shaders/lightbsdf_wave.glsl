// EXT-006 wave diffraction: GLSL port of examples/mtlxrender/{lightbsdf_wave,wave_lobes}.h.
// Include lightbsdf.glsl and lightbsdf_spectral.glsl first. See the C headers for the model.
#include "wave_lobes_tables.glsl"

struct LbsWave {
  float wave_weight, height_rms_nm, correlation_length_nm;
  float coat_wave_weight, coat_height_rms_nm, coat_correlation_length_nm;
  float all_orders;
  float correlation_length_v_nm, coat_correlation_length_v_nm; // brushed: along local y; 0 = the same
  float fine_height_rms_nm, fine_correlation_length_nm; // metal, all orders: a second, finer height field; 0 = none
};

// 1 - exp(-x); GLSL has no expm1, so its Taylor series to x^7 below 0.25 (truncation < 1e-9)
float lbs_wave_mass(float x) {
  if (x < 0.25) return x * (1.0 + x * (-1.0 / 2.0 + x * (1.0 / 6.0 + x * (-1.0 / 24.0 + x * (1.0 / 120.0
                       + x * (-1.0 / 720.0 + x * (1.0 / 5040.0)))))));
  return 1.0 - exp(-x);
}

int lbs_wl_row(float g, out float f) {
  float x = g > 0.0 ? (log(g) - LBS_WL_LOG_GMIN) / LBS_WL_LOG_STEP : 0.0;
  x = min(max(x, 0.0), float(LBS_WL_NG - 1));
  int i = min(int(x), LBS_WL_NG - 2);
  f = x - float(i);
  return i;
}
float lbs_wl_share(int i, float f, int j) {
  return ((1.0 - f) * lbs_wl_tab[i * LBS_WL_N + j] + f * lbs_wl_tab[(i + 1) * LBS_WL_N + j]) * (1.0 / 65536.0);
}
float lbs_wl_within(int j, float r) {
  float d = r * r / (1.0 + r * r), y = 1.0 - d;
  return lbs_wl_n[j] > 1.0 ? d * (2.0 - d) * (1.0 + y * y) : d;
}
float lbs_wl_disc(int j, float s, float mu) {
  return lbs_wl_within(j, s * (1.0 + sqrt(max(0.0, 1.0 - mu * mu))) / lbs_wl_c[j]);
}
// Outward allowances shared with wave_lobes.h. Use tangent coordinates even
// for round lobes because the prepared cosine has a grazing floor.
float lbs_wl_circle(int j, float s, float m) {
  if (!(s >= 1.0/65536.0 && s <= 4096.0)) return 1.0;
  float r = s / lbs_wl_c[j], a = lbs_wl_c[j] / s;
  a *= a;
  float b = a - m, si = 1.0 / sqrt(b * b + 4.0 * a), x = b * si, y = (a + m) * si, w = 4.0 * a * si * si;
  float h = 0.5 * (x > 0.0 ? w / (1.0 + x) : 1.0 - x);
  float mass = lbs_wl_n[j] > 1.0
    ? h + w * (0.5 * y + 0.25 * x - w * (0.0625 * y + (1.0 - m) * (0.375 * x + 0.125 * y - 0.15625 * w * y))) : h;
  return min(1.0, mass + (1.0/16384.0)*min(1.0,4.0*r*r));
}
float lbs_wl_half(int j, float x) {
  float u = x / sqrt(1.0 + x * x), w = u * u;
  return lbs_wl_n[j] > 1.0 ? 1.09375 * u * (1.0 + w * (-1.0 + w * (0.6 - w * (1.0 / 7.0)))) : 0.5 * u;
}
float lbs_wl_strip(int j, float s, float o) { // between the tangents of the disc at offset o
  float k = s / lbs_wl_c[j], u = k*(1.0+1.0/65536.0);
  float near_x = u*max(0.0,1.0-o+1.0/524288.0), far_x = u*(1.0+o+1.0/524288.0);
  return lbs_wl_half(j,near_x)+lbs_wl_half(j,far_x)+(1.0/16384.0)*min(1.0,k);
}
float lbs_wl_need_g(float g, int j) {
  float scale = g < 0.0078125 ? g * 128.0 : 1.0;
  uint b = floatBitsToUint(min(max(g, 0.0078125), 4096.0)) - 0x3C000000u;
  int i = min(int(b >> 21), LBS_WL_NEED - 2);
  float f = float(int(b - (uint(i) << 21))) * (1.0 / 2097152.0);
  float lo = lbs_wl_need[i * LBS_WL_N + j], hi = lbs_wl_need[(i + 1) * LBS_WL_N + j];
  return scale * (lo + f * (hi - lo));
}
float lbs_wl_budget(vec3 v, float k, float s, out float beta[LBS_WL_N], out float disc[LBS_WL_N]) {
  float mu = v.z, m = clamp(1.0 - (v.x*v.x + v.y*v.y) + 1.0/1048576.0, 0.0, 1.0);
  float st = sqrt(max(0.0, 1.0 - mu * mu)), sum = 0.0, g0 = 2.0 * k * mu;
  for (int j = 0; j < LBS_WL_N; ++j) {
    float b = lbs_wl_need_g(g0 * g0, j);
    for (int e = -1; e <= 1; e += 2) {
      float t = min(1.0, abs(st + float(e) * 0.5 * lbs_wl_c[j] / s));
      float g = k * (mu + sqrt(max(0.0, 1.0 - t * t)));
      b = max(b, lbs_wl_need_g(g * g, j));
    }
    beta[j] = b;
    sum += b * lbs_wl_circle(j, s, m);
  }
  float total = 0.0;
  for (int j = 0; j < LBS_WL_N; ++j) {
    beta[j] = sum > 0.0 ? beta[j] / sum : 0.0;
    disc[j] = lbs_wl_disc(j, s, mu);
    total += beta[j] * disc[j];
  }
  return total;
}
// lbs_wl_budget2: the budget of a brushed surface
float lbs_wl_budget2(vec3 v, float k, vec2 s, out float beta[LBS_WL_N], out float disc[LBS_WL_N]) {
  float st = sqrt(v.x * v.x + v.y * v.y), sum = 0.0, sm = max(s.x, s.y);
  vec2 e = st > 0.0 ? v.xy / st : vec2(1.0, 0.0), w = e / s, av = abs(v.xy), q = s / sm * v.xy;
  float se = 1.0 / sqrt(w.x * w.x + w.y * w.y);
  w = s * (1.0 + av);
  float reach = min(sm * (1.0 + st), sqrt(w.x * w.x + w.y * w.y)), mq = clamp(1.0 - (q.x*q.x + q.y*q.y) + 1.0/262144.0, 0.0, 1.0);
  for (int j = 0; j < LBS_WL_N; ++j) {
    float h = 0.5 * lbs_wl_c[j] / se, b = 0.0;
    for (int i = 0; i < 5; ++i) {
      float t = i == 0 ? st : i == 1 ? st + h : st - (i == 2 ? 0.25 : i == 3 ? 1.0 : 2.0) * h;
      t = clamp(t, 0.0, 1.0);
      float g = k * (v.z + (i > 0 ? sqrt(1.0 - t * t) : v.z));
      b = max(b, lbs_wl_need_g(g * g, j));
    }
    beta[j] = b;
    float mass = 1.0;
    if (min(s.x,s.y) >= 1.0/65536.0 && sm <= 4096.0) {
      mass = min(lbs_wl_circle(j, sm, mq), min(lbs_wl_strip(j, s.x, av.x), lbs_wl_strip(j, s.y, av.y)));
      if (st > 1.0/1048576.0) mass = min(mass,lbs_wl_strip(j,se,st));
    }
    sum += b * mass;
  }
  float total = 0.0;
  for (int j = 0; j < LBS_WL_N; ++j) {
    beta[j] = sum > 0.0 ? beta[j] / sum : 0.0;
    disc[j] = lbs_wl_within(j, reach / lbs_wl_c[j]);
    total += beta[j] * disc[j];
  }
  return total;
}
float lbs_wl_budgets(vec3 v, float k, vec2 s, out float beta[LBS_WL_N], out float disc[LBS_WL_N]) {
  return s.x == s.y ? lbs_wl_budget(v, k, s.x, beta, disc) : lbs_wl_budget2(v, k, s, beta, disc);
}
float lbs_wl_density2(int j, vec2 s, vec2 q) {
  vec2 a = s / lbs_wl_c[j], y = a * q;
  float x = 1.0 + y.x * y.x + y.y * y.y, d = x * x;
  if (lbs_wl_n[j] > 1.0) d = d * d * x;
  return lbs_wl_n[j] * a.x * a.y / (LB_PI * d);
}
float lbs_wl_density(int j, float s, float q2) {
  float a = s / lbs_wl_c[j], x = 1.0 + a * a * q2, d = x * x;
  if (lbs_wl_n[j] > 1.0) d = d * d * x;
  return lbs_wl_n[j] * a * a / (LB_PI * d);
}
float lbs_wl_radius(int j, float s, float disc, float u) {
  float x = u * disc, y = 1.0 - x;
  if (lbs_wl_n[j] > 1.0) { float a = sqrt(y), b = sqrt(a); x /= (1.0 + a) * (1.0 + b); y = b; }
  return lbs_wl_c[j] / s * sqrt(x / y);
}

bool lbs_wave_is_coat(LbsParams p) { return p.base_metalness == 0.0 && p.coat_weight > 0.0; }
float lbs_wave_mix(LbsParams p, LbsWave w, vec3 v) {
  if (v.z <= 0.0 || p.transmission_weight > 0.0 || p.fluor_yield > 0.0) return 0.0;
  bool c = lbs_wave_is_coat(p);
  if (!c && (p.base_metalness != 1.0 || p.coat_weight > 0.0)) return 0.0;
  float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
  float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm;
  if (!(h >= 0.0 && h <= 1e6 && l > 0.0 && l <= 1e6)) return 0.0;
  l = c ? w.coat_correlation_length_v_nm : w.correlation_length_v_nm;
  if (!(l >= 0.0 && l <= 1e6)) return 0.0;
  return lb_clamp01(c ? w.coat_wave_weight : w.wave_weight);
}
vec2 lbs_wave_lengths(LbsWave w, bool c) {
  float l = c ? w.coat_correlation_length_nm : w.correlation_length_nm;
  float v = c ? w.coat_correlation_length_v_nm : w.correlation_length_v_nm;
  return vec2(l, v > 0.0 ? v : l);
}
// Probability of the wave proposal; a coat leaves half of the samples to the EXT-004 sampler.
float lbs_wave_pick(LbsParams p, float t) { return p.base_metalness == 0.0 ? 0.5 * t : t; }
bool lbs_wave_fine(LbsWave w, bool c) {
  return !c && w.all_orders != 0.0 && w.fine_height_rms_nm > 0.0 && w.fine_height_rms_nm <= 1e6
      && w.fine_correlation_length_nm > 0.0 && w.fine_correlation_length_nm <= 1e6;
}
// The fine lobes' part of a direction's budget
float lbs_wave_fine_share(float mu, float k, float kf, float s) {
  float st = sqrt(max(0.0, 1.0 - mu * mu)), t = max(0.0, st - 1.0 / s), z = mu + sqrt(1.0 - t * t);
  float g = k * z, f = kf * z;
  g *= g; f *= f;
  return g + f > 0.0 ? lbs_wave_mass(f) / lbs_wave_mass(g + f) : 0.0;
}
vec3 lbs_wave_budget(LbState s, float mu) {
  float u = lb_clamp01(s.p.coat_weight) * lb_albedo_upper(s.ac, s.f0c, mu);
  return lb_clamp013(min(vec3(u), vec3(1.0) - lbs_coat_skin_through(s, mu)));
}
// Mass of the mirror direction; also the residual budget left to the continuous part.
vec3 lbs_wave_coherent(LbsParams p, LbsWave w, LbState s, float mu, vec3 nm, out vec3 rest) {
  bool c = lbs_wave_is_coat(p);
  float cw = c ? lb_clamp01(s.p.coat_weight) : 1.0, h = c ? w.coat_height_rms_nm : w.height_rms_nm;
  if (lbs_wave_fine(w, c)) h = sqrt(h * h + w.fine_height_rms_nm * w.fine_height_rms_nm);
  vec3 b = c ? lbs_wave_budget(s, mu) : vec3(1.0), z = 4.0 * LB_PI * h * mu / nm, d;
  for (int i = 0; i < 3; ++i)
    d[i] = min(b[i], cw * lb_schlick(c ? s.f0c : lb_clamp01(s.p.base_color[i]), mu) * exp(-z[i] * z[i]));
  rest = b - d;
  return d;
}

// Adds the wave terms to lbs_eval's value and pdf. q: the parameters at the wavelengths nm.
float lbs_wave_terms_prepared(LbsParams p, LbsWave w, LbParams q, vec3 v, vec3 wi, vec3 nm, inout vec3 value, float pdf) {
  float t = lbs_wave_mix(p, w, v);
  if (t == 0.0 || wi.z <= 0.0) return pdf;
  LbState s;
  if (!lb_prepare(q, v, s)) return 0.0;
  if (lbs_dispersive(p)) nm = nm.xxx;
  bool c = lbs_wave_is_coat(p);
  float cw = c ? lb_clamp01(s.p.coat_weight) : 1.0;
  float h = c ? w.coat_height_rms_nm : w.height_rms_nm;
  vec2 l = lbs_wave_lengths(w, c);
  vec3 a = s.v + wi, halfv = lb_normalize(a);
  float vh = lb_clamp01(lb_dot(s.v, halfv)), old = 0.0, q2 = a.x * a.x + a.y * a.y;
  if (c && vh > 0.0)
    old = cw * lb_schlick(s.f0c, vh) * lb_mask(s.ac, s.v, wi.x, wi.y, wi.z) * lb_visible_d(s.ac, s.v, halfv) / (4.0 * vh);
  float tp = lbs_wave_pick(p, t);
  pdf *= 1.0 - tp;
  vec3 ro, ri, wave;
  bool fine = lbs_wave_fine(w, c);
  lbs_wave_coherent(p, w, s, s.v.z, nm, ro);
  lbs_wave_coherent(p, w, s, wi.z, nm, ri);
  for (int i = 0; i < 3; ++i) {
    float k = 2.0 * LB_PI * h / nm[i], z = k * a.z;
    vec2 r = l / nm[i];
    float fr = cw * lb_schlick(c ? s.f0c : lb_clamp01(s.p.base_color[i]), vh), raw = fr * lbs_wave_mass(z * z);
    if (w.all_orders != 0.0) {
      float sum = 0.0, pl = 0.0, total = 0.0, kf = 0.0, fo = 0.0, fi = 0.0;
      if (fine) {
        kf = 2.0 * LB_PI * w.fine_height_rms_nm / nm[i];
        fo = lbs_wave_fine_share(s.v.z, k, kf, w.fine_correlation_length_nm / nm[i]);
        fi = lbs_wave_fine_share(wi.z, k, kf, w.fine_correlation_length_nm / nm[i]);
      }
      for (int m = 0; m < (fine ? 2 : 1); ++m) { // the coarse lobes, then the fine ones
        float bo[LBS_WL_N], bn[LBS_WL_N], disc[LBS_WL_N], f, wo = 1.0, wn = 1.0;
        if (fine) {
          float x = kf * a.z;
          raw = fr * (m == 1 ? lbs_wave_mass(x * x) : exp(-x * x) * lbs_wave_mass(z * z));
          wo = m == 1 ? fo : 1.0 - fo; wn = m == 1 ? fi : 1.0 - fi;
          if (m == 1) { k = kf; z = x; r = vec2(w.fine_correlation_length_nm / nm[i]); }
        }
        lbs_wl_budgets(wi, k, r, bn, disc);
        total += wo * lbs_wl_budgets(s.v, k, r, bo, disc);
        int row = lbs_wl_row(z * z, f);
        for (int j = 0; j < LBS_WL_N; ++j) {
          if (!(bo[j] > 0.0)) continue;
          float pj = (r.x == r.y ? lbs_wl_density(j, r.x, q2) : lbs_wl_density2(j, r, a.xy)) * wi.z;
          pl += wo * bo[j] * pj;
          sum += pj * min(raw * lbs_wl_share(row, f, j), min(ro[i] * (wo * bo[j]), ri[i] * (wn * bn[j])));
        }
      }
      if (pl > 0.0) pdf += tp * pl / (6.0 * total);
      wave[i] = sum;
    } else {
      float den = 1.0 + (r.x == r.y ? r.x * r.x * q2 : r.x * r.x * a.x * a.x + r.y * r.y * a.y * a.y);
      float density = r.x * r.y * wi.z / (LB_PI * den * den);
      pdf += tp * density / 6.0;
      wave[i] = density * min(raw, min(ro[i], ri[i]));
    }
  }
  value = c ? max(vec3(0.0), value - old) + (1.0 - t) * old + t * wave : (1.0 - t) * value + t * wave;
  return pdf;
}

float lbs_wave_terms(LbsParams p, LbsWave w, vec3 v, vec3 wi, vec3 nm, inout vec3 value, float pdf) {
  if (lbs_wave_mix(p, w, v) == 0.0) return pdf;
  return lbs_wave_terms_prepared(p, w, lbs_lane_params(p, nm), v, wi, nm, value, pdf);
}

float lbs_wave_eval(LbsParams p, LbsWave w, vec3 v, vec3 wi, vec3 nm, out vec3 value) {
  float pdf = lbs_eval(p, v, wi, nm, value);
  return lbs_wave_terms(p, w, v, wi, nm, value, pdf);
}

bool lbs_wave_draw(LbsParams p, LbsWave w, vec3 v, float x, float y, float z, vec3 nm, out vec3 wi) {
  bool c = lbs_wave_is_coat(p);
  int lane = min(int(3.0 * z), 2);
  float n = lbs_dispersive(p) ? nm.x : nm[lane], r;
  vec2 l = lbs_wave_lengths(w, c), s = l / n;
  wi = vec3(0.0);
  if (w.all_orders != 0.0) {
    float beta[LBS_WL_N], disc[LBS_WL_N], e = 3.0 * z - float(lane);
    float k = 2.0 * LB_PI * (c ? w.coat_height_rms_nm : w.height_rms_nm) / n;
    float total = lbs_wl_budgets(v, k, s, beta, disc);
    if (lbs_wave_fine(w, c)) {
      float kf = 2.0 * LB_PI * w.fine_height_rms_nm / n, sf = w.fine_correlation_length_nm / n;
      float wf = lbs_wave_fine_share(v.z, k, kf, sf), bf[LBS_WL_N], df[LBS_WL_N];
      float coarse = (1.0 - wf) * total, tf = lbs_wl_budgets(v, kf, vec2(sf), bf, df);
      e *= coarse + wf * tf;
      if (e >= coarse && wf > 0.0) {
        e = (e - coarse) / wf;
        beta = bf; disc = df; s = l = vec2(sf);
      } else e /= 1.0 - wf;
    } else e *= total;
    int last = -1;
    for (int j = 0; j < LBS_WL_N; ++j) {
      if (!(beta[j] > 0.0)) continue;
      last = j;
      if (e < beta[j] * disc[j]) break;
      e -= beta[j] * disc[j];
    }
    if (last < 0) return false;
    r = lbs_wl_radius(last, s.x, disc[last], x);
  } else r = sqrt(x / (1.0 - x)) / s.x;
  float sn, cs;
  lb_sincos_turn(y, sn, cs); // GLSL sin and cos may be off by 2^-11
  float wx = -v.x + r * cs, wy = -v.y + r * sn * (l.x / l.y), zz = 1.0 - wx * wx - wy * wy;
  if (!(zz > 0.0)) return false;
  wi = vec3(wx, wy, sqrt(zz));
  return true;
}

bool lbs_wave_sample(LbsParams p, LbsWave w, vec3 v, vec4 r, uint seed, vec3 nm, out vec3 wi, out vec3 weight,
                     out float pdf, out bool transmitted, out bool delta) {
  float t = lbs_wave_mix(p, w, v), u = r.x;
  if (t == 0.0) return lbs_sample(p, v, r, seed, nm, wi, weight, pdf, transmitted, delta);
  float tm = t;
  t = lbs_wave_pick(p, t);
  if (u < 1.0 - t) {
    if (!lbs_sample(p, v, vec4(u / (1.0 - t), r.yzw), seed, nm, wi, weight, pdf, transmitted, delta)) return false;
  } else {
    u = (u - (1.0 - t)) / t;
    v = lb_normalize(v);
    transmitted = false;
    delta = u < 0.5;
    if (delta) {
      LbState s;
      vec3 rest;
      wi = vec3(-v.xy, v.z);
      pdf = t * 0.5;
      if (!lb_prepare(lbs_lane_params(p, nm), v, s)) return false;
      weight = 2.0 * tm / t * lbs_wave_coherent(p, w, s, s.v.z, lbs_dispersive(p) ? nm.xxx : nm, rest);
      return true;
    }
    weight = vec3(0.0); pdf = 0.0;
    if (!lbs_wave_draw(p, w, v, r.y, r.z, r.w, nm, wi)) return false;
  }
  pdf = lbs_wave_eval(p, w, v, wi, nm, weight);
  if (!(pdf > 0.0)) return false;
  weight /= pdf;
  return true;
}
