// Spectral helpers (EXT-004): GLSL port of examples/mtlxrender/spectral.h (tables and the
// colour / uplift functions) and examples/mtlxrender/dispersion.h (Abbe number as Sellmeier).
// The tables are the ones of examples/mtlxrender/spectral_tables.inc (generated there by
// scripts/spectral-uplift-tables.py from the CIE 1931 2-degree observer and CIE D65).
// Include lightbsdf.glsl and lightbsdf_spectral.glsl first (sp_s8_eval), and declare the
// SpectralScene SSBO before this file: 401 wavelength CDF values on the 400 1-nm cells, 400
// illuminant values (white Y = 1), and a flag (1 when the illuminant table is present).

const float VKSP_LAMBDA_MIN = 380.0;
const float VKSP_LAMBDA_MAX = 780.0;
const float VKSP_YBAR_INTEGRAL = 106.856639;
// sc_illum_scale(SC_D65, 0): the D65 table normalised so that a flat radiance 1 gives Y = 1
// under the hero-set estimator.
const float VKSP_D65_SCALE = 0.010112033464;

const vec3 VKSP_UPLIFT[8] = vec3[8](vec3(0.429845904, 0.243406675, 0.326747421), vec3(-0.544011242, 0.107106676, 0.436904566), vec3(0.0555606116, -0.396265921, 0.340705309), vec3(0.216290903, -0.341260505, 0.124969602), vec3(0.0220040413, 0.0268424048, -0.0488464462), vec3(-0.0741769456, 0.148891414, -0.0747144688), vec3(-0.0260503027, 0.0536541354, -0.0276038327), vec3(0.00886584539, -0.00833120236, -0.000534643034));
const vec3 VKSP_CMF[81] = vec3[81](
  vec3(0.001368, 3.9e-05, 0.006450001),
  vec3(0.002236, 6.4e-05, 0.01054999),
  vec3(0.004243, 0.00012, 0.02005001),
  vec3(0.00765, 0.000217, 0.03621),
  vec3(0.01431, 0.000396, 0.06785001),
  vec3(0.02319, 0.00064, 0.1102),
  vec3(0.04351, 0.00121, 0.2074),
  vec3(0.07763, 0.00218, 0.3713),
  vec3(0.13438, 0.004, 0.6456),
  vec3(0.21477, 0.0073, 1.0390501),
  vec3(0.2839, 0.0116, 1.3856),
  vec3(0.3285, 0.01684, 1.62296),
  vec3(0.34828, 0.023, 1.74706),
  vec3(0.34806, 0.0298, 1.7826),
  vec3(0.3362, 0.038, 1.77211),
  vec3(0.3187, 0.048, 1.7441),
  vec3(0.2908, 0.06, 1.6692),
  vec3(0.2511, 0.0739, 1.5281),
  vec3(0.19536, 0.09098, 1.28764),
  vec3(0.1421, 0.1126, 1.0419),
  vec3(0.09564, 0.13902, 0.8129501),
  vec3(0.05795001, 0.1693, 0.6162),
  vec3(0.03201, 0.20802, 0.46518),
  vec3(0.0147, 0.2586, 0.3533),
  vec3(0.0049, 0.323, 0.272),
  vec3(0.0024, 0.4073, 0.2123),
  vec3(0.0093, 0.503, 0.1582),
  vec3(0.0291, 0.6082, 0.1117),
  vec3(0.06327, 0.71, 0.07824999),
  vec3(0.1096, 0.7932, 0.05725001),
  vec3(0.1655, 0.862, 0.04216),
  vec3(0.2257499, 0.9148501, 0.02984),
  vec3(0.2904, 0.954, 0.0203),
  vec3(0.3597, 0.9803, 0.0134),
  vec3(0.4334499, 0.9949501, 0.008749999),
  vec3(0.5120501, 1.0, 0.005749999),
  vec3(0.5945, 0.995, 0.0039),
  vec3(0.6784, 0.9786, 0.002749999),
  vec3(0.7621, 0.952, 0.0021),
  vec3(0.8425, 0.9154, 0.0018),
  vec3(0.9163, 0.87, 0.001650001),
  vec3(0.9786, 0.8163, 0.0014),
  vec3(1.0263, 0.757, 0.0011),
  vec3(1.0567, 0.6949, 0.001),
  vec3(1.0622, 0.631, 0.0008),
  vec3(1.0456, 0.5668, 0.0006),
  vec3(1.0026, 0.503, 0.00034),
  vec3(0.9384, 0.4412, 0.00024),
  vec3(0.8544499, 0.381, 0.00019),
  vec3(0.7514, 0.321, 0.0001),
  vec3(0.6424, 0.265, 4.999999e-05),
  vec3(0.5419, 0.217, 3e-05),
  vec3(0.4479, 0.175, 2e-05),
  vec3(0.3608, 0.1382, 1e-05),
  vec3(0.2835, 0.107, 0.0),
  vec3(0.2187, 0.0816, 0.0),
  vec3(0.1649, 0.061, 0.0),
  vec3(0.1212, 0.04458, 0.0),
  vec3(0.0874, 0.032, 0.0),
  vec3(0.0636, 0.0232, 0.0),
  vec3(0.04677, 0.017, 0.0),
  vec3(0.0329, 0.01192, 0.0),
  vec3(0.0227, 0.00821, 0.0),
  vec3(0.01584, 0.005723, 0.0),
  vec3(0.01135916, 0.004102, 0.0),
  vec3(0.008110916, 0.002929, 0.0),
  vec3(0.005790346, 0.002091, 0.0),
  vec3(0.004109457, 0.001484, 0.0),
  vec3(0.002899327, 0.001047, 0.0),
  vec3(0.00204919, 0.00074, 0.0),
  vec3(0.001439971, 0.00052, 0.0),
  vec3(0.0009999493, 0.0003611, 0.0),
  vec3(0.0006900786, 0.0002492, 0.0),
  vec3(0.0004760213, 0.0001719, 0.0),
  vec3(0.0003323011, 0.00012, 0.0),
  vec3(0.0002348261, 8.48e-05, 0.0),
  vec3(0.0001661505, 6e-05, 0.0),
  vec3(0.000117413, 4.24e-05, 0.0),
  vec3(8.307527e-05, 3e-05, 0.0),
  vec3(5.870652e-05, 2.12e-05, 0.0),
  vec3(4.150994e-05, 1.499e-05, 0.0)
);
const float VKSP_D65[81] = float[81](
  49.9755, 52.3118, 54.6482, 68.7015,
  82.7549, 87.1204, 91.486, 92.4589,
  93.4318, 90.057, 86.6823, 95.7736,
  104.865, 110.936, 117.008, 117.41,
  117.812, 116.336, 114.861, 115.392,
  115.923, 112.367, 108.811, 109.082,
  109.354, 108.578, 107.802, 106.296,
  104.79, 106.239, 107.689, 106.047,
  104.405, 104.225, 104.046, 102.023,
  100.0, 98.1671, 96.3342, 96.0611,
  95.788, 92.2368, 88.6856, 89.3459,
  90.0062, 89.8026, 89.5991, 88.6489,
  87.6987, 85.4936, 83.2886, 83.4939,
  83.6992, 81.863, 80.0268, 80.1207,
  80.2146, 81.2462, 82.2778, 80.281,
  78.2842, 74.0027, 69.7213, 70.6652,
  71.6091, 72.979, 74.349, 67.9765,
  61.604, 65.7448, 69.8856, 72.4863,
  75.087, 69.3398, 63.5927, 55.0054,
  46.4182, 56.6118, 66.8054, 65.0941,
  63.3828
);

// sp_s8_from_rgb: linear Rec.709 colour -> spectrum8 (lo = c0..c3, hi = c4..c7).
void vksp_s8_from_rgb(vec3 rgb, out vec4 lo, out vec4 hi) {
  float c0 = dot(VKSP_UPLIFT[0], rgb), c1 = dot(VKSP_UPLIFT[1], rgb);
  float c2 = dot(VKSP_UPLIFT[2], rgb), c3 = dot(VKSP_UPLIFT[3], rgb);
  float c4 = dot(VKSP_UPLIFT[4], rgb), c5 = dot(VKSP_UPLIFT[5], rgb);
  float c6 = dot(VKSP_UPLIFT[6], rgb), c7 = dot(VKSP_UPLIFT[7], rgb);
  lo = vec4(c0, c1, c2, c3);
  hi = vec4(c4, c5, c6, c7);
}

// sc_illum(SC_D65) at the 1 nm cell holding nm, times the white-Y normalisation (tab_at).
float vksp_d65(float nm) {
  float c = VKSP_LAMBDA_MIN + clamp(floor(nm - VKSP_LAMBDA_MIN), 0.0, 399.0) + 0.5;
  float u = (c - VKSP_LAMBDA_MIN) * 0.2;
  int j = min(int(u), 79);
  float f = u - float(j);
  return (VKSP_D65[j] + f * (VKSP_D65[j + 1] - VKSP_D65[j])) * VKSP_D65_SCALE;
}

// Layout of the SpectralScene binding (binding 12, declared before this include): the wavelength
// density CDF over the 400 1-nm cells (401 values), the scene illuminant on the 400 cells
// (white Y = 1), and a flag: 1 when an illuminant table was supplied.
const uint VKSP_SCENE_CDF = 0u;
const uint VKSP_SCENE_ILLUM = 401u;
const uint VKSP_SCENE_FLAG = 801u;

// tab_at of the scene illuminant: the supplied 400-cell table when present, else D65.
float vksp_illum(float nm) {
  if (specScene[VKSP_SCENE_FLAG] > 0.5) {
    int c = int(clamp(floor(nm - VKSP_LAMBDA_MIN), 0.0, 399.0));
    return specScene[VKSP_SCENE_ILLUM + uint(c)];
  }
  return vksp_d65(nm);
}

// wl_invert (wavelength_sampler.h): inverse CDF on the 400 1-nm cells; f in [0,1). The cell
// mass serves as the density per nm (cells are 1 nm wide).
float vksp_wl_invert(float f, out float pdf) {
  int lo = 0, hi = 399;
  while (lo < hi) {
    int mid = (lo + hi + 1) >> 1;
    if (specScene[VKSP_SCENE_CDF + uint(mid)] <= f) lo = mid; else hi = mid - 1;
  }
  float c0 = specScene[VKSP_SCENE_CDF + uint(lo)];
  float c1 = specScene[VKSP_SCENE_CDF + uint(lo) + 1u];
  float m = c1 - c0;
  float t = clamp(m > 0.0 ? (f - c0) / m : 0.5, 0.0, 0.999999);
  pdf = m;
  return VKSP_LAMBDA_MIN + float(lo) + t;
}

// wl_hero: the hero set for u in [0,1): nm lanes and their densities (per nm). The CDF read is
// the defensive mixture p = 0.8 q + 0.2/400 built by the host, or uniform when none was given.
void vksp_hero(float u, out vec3 nm, out vec3 pdf) {
  float p0, p1, p2;
  nm = vec3(vksp_wl_invert(fract(u), p0), vksp_wl_invert(fract(u + 1.0 / 3.0), p1),
            vksp_wl_invert(fract(u + 2.0 / 3.0), p2));
  pdf = vec3(p0, p1, p2);
}

// sp_cmf: CIE 1931 2-degree observer at nm (5 nm table, linear).
vec3 vksp_cmf(float nm) {
  float u = (nm - VKSP_LAMBDA_MIN) * 0.2;
  if (!(u >= 0.0 && u <= 80.0)) return vec3(0.0);
  int j = min(int(u), 79);
  float f = u - float(j);
  return mix(VKSP_CMF[j], VKSP_CMF[j + 1], f);
}

// sp_xyz_to_rgb.
vec3 vksp_xyz_to_rgb(vec3 xyz) {
  return vec3(3.2404542 * xyz.x - 1.5371385 * xyz.y - 0.4985314 * xyz.z,
              -0.9692660 * xyz.x + 1.8760108 * xyz.y + 0.0415560 * xyz.z,
              0.0556434 * xyz.x - 0.2040259 * xyz.y + 1.0572252 * xyz.z);
}

// pt_spectral lift: radiance of the RGB colour under the scene illuminant at the three
// wavelengths (D65 when no illuminant table was supplied). A flat colour (rgb, rgb, rgb) lifts
// to a flat spectrum, so white stays white.
vec3 vksp_lift(vec3 rgb, vec3 nm) {
  float m = max(rgb.x, max(rgb.y, rgb.z));
  if (!(m > 0.0)) return vec3(0.0);
  vec3 in3 = max(rgb, vec3(0.0)) / m;
  vec4 lo, hi;
  vksp_s8_from_rgb(in3, lo, hi);
  return m * vec3(sp_s8_eval(lo, hi, nm.x, 0.0, 1.0) * vksp_illum(nm.x),
                  sp_s8_eval(lo, hi, nm.y, 0.0, 1.0) * vksp_illum(nm.y),
                  sp_s8_eval(lo, hi, nm.z, 0.0, 1.0) * vksp_illum(nm.z));
}

// lb_sellmeier_from_abbe (dispersion.h): nd at 587.56 nm, Abbe number V. All zero: no dispersion.
#define VKSP_LD2 (0.58756 * 0.58756)
#define VKSP_LF2 (0.48613 * 0.48613)
#define VKSP_LC2 (0.65627 * 0.65627)
float vksp_abbe_spread(float nd, float C) {
  float B = (nd * nd - 1.0) * (VKSP_LD2 - C) / VKSP_LD2;
  return sqrt(1.0 + B * VKSP_LF2 / (VKSP_LF2 - C)) - sqrt(1.0 + B * VKSP_LC2 / (VKSP_LC2 - C));
}
void vksp_sellmeier_from_abbe(float nd, float V, out vec3 b, out vec3 c) {
  b = vec3(0.0);
  c = vec3(0.0);
  if (!(V > 0.0) || !(nd > 1.0)) return;
  float want = (nd - 1.0) / V, lo = 0.0, hi = 0.13;
  for (int i = 0; i < 40; ++i) {
    float m = 0.5 * (lo + hi);
    if (vksp_abbe_spread(nd, m) < want) lo = m; else hi = m;
  }
  b.x = (nd * nd - 1.0) * (VKSP_LD2 - hi) / VKSP_LD2;
  c.x = hi;
}

// ---- fluorescence transport (port of examples/mtlxrender/lightbsdf_spectral.h and
// pathtrace_spec.c: lbs_prepare, lbs_absorb, lbs_lobe_cos, fluor_phi, fluor_branch_prob,
// fluor_exc_cos, fluor_sample). Include lightbsdf.glsl and lightbsdf_spectral.glsl first. ----

// lbs_prepare: fluor_norm = 1 / sum of the emission over the 400 one-nm cells, so that
// lbs_fluor_emission(nm) is a density that integrates to 1 over 380-780 nm.
void vksp_fluor_prepare(inout LbsParams p) {
  p.fluor_norm = 0.0;
  if (!(p.fluor_yield > 0.0)) return;
  float sum = 0.0;
  for (int i = 0; i < 400; ++i)
    sum += sp_s8_eval(p.em_lo, p.em_hi, SP_LAMBDA_MIN + float(i) + 0.5, 0.0, 1e30);
  p.fluor_norm = sum > 0.0 ? 1.0 / sum : 0.0;
}

// Probability of the wavelength-changing branch at a vertex (fluor_branch_prob): depends on the
// average excitation so weakly absorbing dyes stay near the elastic path.
float vksp_fluor_branch_prob(LbsParams p) {
  if (!(p.fluor_yield > 0.0)) return 0.0;
  float sum = 0.0;
  for (int j = 0; j < 80; ++j)
    sum += sp_s8_eval(p.ex_lo, p.ex_hi, SP_LAMBDA_MIN + 5.0 * float(j) + 2.5, 0.0, 1.0);
  float a = sum / 80.0;
  if (!(a > 0.0)) return 0.0;
  float y = p.fluor_yield;
  float q = y * a / (y * a + (1.0 - a) + 1e-6);
  return clamp(q, 0.02, 0.5);
}

// a(l) times the diffuse lobe value * cos at incident wavelength l (fluor_exc_cos: lbs_lobe_cos
// is lbs_diffuse_cos minus the skin angular loss, and the skin is off here).
float vksp_fluor_exc_cos(LbsParams p, vec3 wo, vec3 wi, float nm) {
  float a = lbs_absorb(p, nm);
  if (!(a > 0.0)) return 0.0;
  LbParams q = lbs_lane_params(p, vec3(nm));
  LbState s;
  if (!lb_prepare(q, wo, s)) return 0.0;
  if (s.inside) wi.z = -wi.z;
  return a * lbs_diffuse_cos(s, wi).x;
}

// The wavelength-changing term for one light direction of RGB radiance lightRgb, lifted to
// D65: Phi = sum over 80 five-nm cells of yield a(l) lobe_cos(l) L(l) (fluor_phi). Lane i
// then emits lbs_fluor_emission(lane_i) * Phi.
float vksp_fluor_phi(LbsParams p, vec3 wo, vec3 wi, vec3 lightRgb) {
  if (!(p.fluor_yield > 0.0)) return 0.0;
  float phi = 0.0;
  for (int j = 0; j < 80; ++j) {
    float lam = SP_LAMBDA_MIN + 5.0 * float(j) + 2.5;
    float exc = vksp_fluor_exc_cos(p, wo, wi, lam);
    if (!(exc > 0.0)) continue;
    phi += 5.0 * p.fluor_yield * exc * vksp_lift(lightRgb, vec3(lam)).x;
  }
  return phi;
}

// Sample the indirect wavelength-changing kernel K = yield E(l_out) a(l_in) lobe_cos(l_in, wi)
// (fluor_sample): wi is cosine distributed in the outward-normal frame (density wi.z / pi),
// l_in is drawn from the 80 five-nm cells weighted by a(l) lobe_cos(l). weight is the shared
// scalar part before E(l_out); pdfDir returns the density of wi.
bool vksp_fluor_sample(LbsParams p, vec3 wo, float u1, float u2, float u3, float u4,
                       out vec3 wi, out float nmIn, out float weight, out float pdfDir) {
  wi = vec3(0.0);
  nmIn = 0.0;
  weight = 0.0;
  float r = sqrt(clamp(u1, 0.0, 1.0)), phi = 6.283185307179586 * u2;
  wi = vec3(r * cos(phi), r * sin(phi), sqrt(max(0.0, 1.0 - u1)));
  pdfDir = wi.z / 3.14159265358979323846;
  if (!(pdfDir > 0.0)) return false;
  float w[80];
  float total = 0.0;
  for (int j = 0; j < 80; ++j) {
    w[j] = 5.0 * vksp_fluor_exc_cos(p, wo, wi, SP_LAMBDA_MIN + 5.0 * float(j) + 2.5);
    total += w[j];
  }
  if (!(total > 0.0)) return false;
  float rsel = clamp(u3, 0.0, 1.0) * total, acc = 0.0;
  int j = 79;
  for (int k = 0; k < 80; ++k) {
    acc += w[k];
    if (rsel < acc) { j = k; break; }
  }
  if (!(w[j] > 0.0)) return false;
  float lIn = SP_LAMBDA_MIN + 5.0 * float(j) + 5.0 * clamp(u4, 0.0, 1.0);
  float exc = vksp_fluor_exc_cos(p, wo, wi, lIn);
  float pdfL = w[j] / (5.0 * total); // per nm
  if (!(exc > 0.0) || !(pdfL > 0.0)) return false;
  nmIn = lIn;
  weight = p.fluor_yield * exc / (pdfDir * pdfL);
  return true;
}
