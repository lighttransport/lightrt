// Biophysical skin albedo (EXT-004 "skin"): GLSL copy of examples/mtlxrender/skin.h, same formulas and clamps.
#include "skin_tables.glsl"
struct LbsSkin { float weight, melanin, eumelanin, epidermis, blood, oxygen; };
float lbs_skin_c01(float x) { return x > 0.0 ? (x < 1.0 ? x : 1.0) : 0.0; }
float lbs_skin_blood(float nm, float sat) {
  float d = min(400.0, max(0.0, nm - 380.0));
  int i = min(int(d / 5.0), 79);
  float f = (d - 5.0 * float(i)) / 5.0;
  float o2 = LBS_SKIN_HBO2[i] * (1.0 - f) + LBS_SKIN_HBO2[i + 1] * f;
  float hb = LBS_SKIN_HB[i] * (1.0 - f) + LBS_SKIN_HB[i + 1] * f;
  return sat * o2 + (1.0 - sat) * hb;
}
// packaging (1 - e^-x) / x; GLSL has no expm1, so below 0.5 its Taylor series to x^8 (truncation < 1.1e-8)
float lbs_skin_pack(float x) {
  if (x < 0.5) return 1.0 + x * (-1.0 / 2.0 + x * (1.0 / 6.0 + x * (-1.0 / 24.0 + x * (1.0 / 120.0 + x * (-1.0 / 720.0
                     + x * (1.0 / 5040.0 + x * (-1.0 / 40320.0 + x * (1.0 / 362880.0))))))));
  return (1.0 - exp(-x)) / x;
}
// the factors that depend on the wavelength only (checked at every float nm by tests/skin_glsl_exhaustive_vk)
float lbs_skin_base(float nm) { return 7.84e8 * pow(nm, -3.255); }
float lbs_skin_eum(float nm) { return 6.6e11 * pow(nm, -3.33); }
float lbs_skin_pheo(float nm) { return (1.0 / 3.0) * 6.6e11 * pow(500.0, -3.33) * pow(nm / 500.0, -2.5); }
float lbs_skin_musp(float nm) { return LBS_SKIN_COEF[6] * pow(nm / 500.0, -1.3); }
float lbs_skin_albedo_tv(float tau, float v) {
  float te = 1.0 / (1.0 + tau + 0.5 * tau * tau + tau * tau * tau * (1.0 / 6.0));
  float rd = LBS_SKIN_COEF[1] * (1.0 - v) / (1.0 + LBS_SKIN_COEF[2] * v + LBS_SKIN_COEF[3] * v * v);
  float t2 = te * te, w = (1.0 - v) * (1.0 - v);
  return lbs_skin_c01(t2 * rd + LBS_SKIN_COEF[4] * (1.0 - t2) * w);
}
float lbs_skin_albedo(LbsSkin s, float nm) {
  float fm = max(0.002, min(0.40, s.melanin)), eu = lbs_skin_c01(s.eumelanin);
  float de = max(10.0, min(150.0, s.epidermis)) * 1e-4;
  float fb = max(0.002, min(0.08, s.blood)), sat = max(0.5, min(1.0, s.oxygen));
  float base = lbs_skin_base(nm), eum = lbs_skin_eum(nm), pheo = lbs_skin_pheo(nm);
  float mua_e = fm * (eu * eum + (1.0 - eu) * pheo) + (1.0 - fm) * base;
  float bl = lbs_skin_blood(nm, sat);
  bl *= lbs_skin_pack(bl * LBS_SKIN_COEF[7]);
  float mua_d = fb * bl + (1.0 - fb) * LBS_SKIN_COEF[5] * base;
  float musp_d = lbs_skin_musp(nm);
  return lbs_skin_albedo_tv(LBS_SKIN_COEF[0] * de * mua_e, sqrt(mua_d / (mua_d + musp_d)));
}

// Angular factor of the skin lobe, f(mu) = (1 - a (1 - mu)^10) / (1 - a / 66) (skin.h lbs_skin_angular).
const float LBS_SKIN_ANG_A = 0.671;
float lbs_skin_angular(float mu) {
  float x = 1.0 - lbs_skin_c01(mu), x2 = x * x, x4 = x2 * x2;
  return (1.0 - LBS_SKIN_ANG_A * x4 * x4 * x2) * (1.0 / (1.0 - LBS_SKIN_ANG_A / 66.0));
}
