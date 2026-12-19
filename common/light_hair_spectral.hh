// LightHairBSDF: a biophysical, spectral hair fiber BSDF on top of the MaterialX chiang_hair_bsdf lobes.
//
// Inputs are biological: eumelanin and pheomelanin concentrations (d'Eon et al. 2011 units), an optional
// dye absorption spectrum, a medulla (radius fraction, scattering, melanin share) and cortex air voids
// (grey hair). The absorption is a spectrum, sigma_a(nm) = c_eu E(nm) + c_ph P(nm) + dye(nm), evaluated at
// each wavelength. Lengths are in fiber radii, as Chiang's sigma_a.
//
// Lobes at the hit offset h (lightusd-assets hair/, reports/fit.md):
//   R, TT, TRT, TRRT+: chiang_hair_bsdf's M_p and N_p, with the attenuations of Chiang et al. 2016 computed
//     from the pass transmittance t. Every internal pass of a circular fiber has the same chord, so its
//     medulla part is exact geometry: 2 sqrt(m^2 - sin^2 gamma_t) / cos theta_t.
//   S (new): the light the medulla and voids scatter, A_S = rho_m Im + rho_c Ic. Im and Ic are the light
//     first scattered there (exact per pass, summed over passes as (1 - f) sigma / (1 - f t)). rho_m and
//     rho_c are escape probabilities in [0, 1] fitted to a fiber Monte Carlo (RMS 0.017 of the lobe energy
//     over 768 cases). Its shape is M_S = 1/2 (uniform over the sphere) and
//     N_S = (1 + k cos phi) / (2 pi), k = 0.349 (toward the light).
// Energy: per pass sigma + t <= 1, so sum A_p + Im + Ic <= 1 and every rho <= 1 (Lean
// MtlxSpec.Extension.LightHairBsdf). The no-medulla, no-void, no-dye case is chiang_hair_bsdf with
// absorption sigma_a(nm) (light_hair_spectral_test checks it against hair_chiang::chiangEval).
#pragma once

#include <cmath>
#include <initializer_list>

#include "common/hair_chiang.hh"

namespace lightrt_common {
namespace light_hair {

#include "common/light_hair_tables.inc"

using hair_chiang::kPi;
using hair_chiang::Vec3d;

struct Params {
  hair_chiang::Params base;     // ior, per-lobe roughness, cuticle (tints and absorption unused)
  double eumelanin = 1.0;       // concentration (d'Eon units: 1 = sigma_a 0.697 per radius at 550 nm)
  double pheomelanin = 0.2;
  double dye[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};  // added absorption per radius at 380, 430, ..., 780 nm
  double medulla = 0.0;         // medulla radius fraction m, [0, 0.9]
  double medulla_scatter = 20;  // medulla scattering per radius
  double medulla_melanin = 0.2; // medulla absorption as a share of the cortex absorption
  double voids = 0.0;           // cortex void scattering per radius (grey hair)
  double g = 0.4;               // anisotropy of the scatterers
  double aspect = 1.0;          // cross-section aspect b in (0, 1] at equal area (1: round, chiang_hair_bsdf)
  bool facet_shifts = false;    // cuticle shifts calibrated to tilted facets instead of chiang_hair_bsdf's
};

// Internal Fresnel of an elliptical fiber (lightusd-assets hair/reports/fit_ellipse.md): internal reflections
// happen at steeper angles, f2 = min(1, f + K (1 - b)^Q (1 + R sin^2 theta_o) (1 - f)); f2 = f when round.
inline double internalFresnel(const Params &p, double f, double so) {
  const double b = std::fmin(1.0, std::fmax(0.3, p.aspect));
  if (b >= 1.0) return f;
  return std::fmin(1.0, f + LH_ECC_K * std::pow(1.0 - b, (double)LH_ECC_Q) * (1.0 + LH_ECC_R * so * so) * (1.0 - f));
}

// Longitudinal shift of lobe k (theta_i^p - theta_i): chiang_hair_bsdf's (2 - 3k) alpha, or with facet_shifts
// scaled by factors fitted to tilted cuticle facets (hair/reports/cuticle_tilt.md), from theta_o.
inline double lobeShiftP(const Params &p, int k, double alpha, double co) {
  if (k == 3) return 0.0;
  double s = 1.0;
  if (p.facet_shifts) {
    const double gc = 1.0 / std::fmax(co, 0.05) - 1.0;
    s = k == 0 ? LH_TILT_R : k == 1 ? LH_TILT_TT0 + LH_TILT_TT1 * gc : LH_TILT_TRT0 + LH_TILT_TRT1 * gc;
  }
  return (2.0 - 3.0 * k) * alpha * s;
}

inline double pigmentE(double nm) { return LH_EU_550 * std::pow(nm / 550.0, (double)LH_EU_EXP); }
inline double pigmentP(double nm) { return LH_PH_550 * std::pow(nm / 550.0, (double)LH_PH_EXP); }

// sigma_a per fiber radius at wavelength nm
inline double sigmaA(const Params &p, double nm) {
  double d = std::fmin(400.0, std::fmax(0.0, nm - 380.0)) / 50.0;
  int i = (int)d; if (i > 7) i = 7;
  double f = d - i, dye = p.dye[i] * (1 - f) + p.dye[i + 1] * f;
  return std::fmax(0.0, p.eumelanin) * pigmentE(nm) + std::fmax(0.0, p.pheomelanin) * pigmentP(nm) +
         std::fmax(0.0, dye);
}

// rational Beer-Lambert stand-in used by the escape fits, in (0, 1], decreasing
inline double pade(double x) { return 1.0 / (1.0 + x + 0.5 * x * x + x * x * x / 6.0); }

// Lobe energies at one wavelength: a[0..3] for R, TT, TRT, TRRT+ and a[4] for S.
// f: Fresnel at the entry, f2: at internal events (f when round), cg = cos gamma_t, sg = sin gamma_t,
// cosT = cos theta_t.
inline void lobeEnergies(const Params &p, double sa, double f, double f2, double cg, double sg, double cosT,
                         double a[5]) {
  const double m = std::fmin(0.9, std::fmax(0.0, p.medulla));
  const double mus_m = std::fmax(0.0, p.medulla_scatter), mus_c = std::fmax(0.0, p.voids);
  const double sa_m = std::fmax(0.0, p.medulla_melanin) * sa, g = std::fmin(0.95, std::fmax(0.0, p.g));
  const double L = 2.0 * cg / cosT, Lm = 2.0 * std::sqrt(std::fmax(0.0, m * m - sg * sg)) / cosT;
  const double Lc = std::fmax(0.0, L - Lm);
  auto seg = [](double mus, double mua, double len, double &T) {
    const double mut = mus + mua;
    T = std::exp(-mut * len);
    return mut > 0.0 ? mus / mut * (1.0 - T) : 0.0;
  };
  double T1, T2, T3;
  const double s1 = seg(mus_c, sa, Lc / 2, T1), s2 = seg(mus_m, sa_m, Lm, T2), s3 = seg(mus_c, sa, Lc / 2, T3);
  const double t = T1 * T2 * T3, sig_m = T1 * s2, sig_c = s1 + T1 * T2 * s3;
  const double oneF = 1.0 - f, oneF2 = 1.0 - f2, d = 1.0 - f2 * t;
  a[0] = f;
  a[1] = oneF * oneF2 * t;
  a[2] = oneF * f2 * oneF2 * t * t;
  a[3] = d > 0.0 ? oneF * f2 * f2 * oneF2 * t * t * t / d : 0.0;
  const double k = d > 0.0 ? oneF / d : 0.0;
  const double vm = sa_m + mus_m > 0.0 ? std::sqrt(sa_m / (sa_m + mus_m * (1.0 - g))) : 1.0;
  const double rho_m = pade(LH_A1 * sa * (1.0 - m) + LH_A2 * sa) * (1.0 - vm) / (1.0 + LH_A3 * vm);
  const double rho_c = pade(LH_B1 * sa / std::sqrt(sa + LH_B2 * mus_c * (1.0 - g) + 1e-12));
  a[4] = rho_m * k * sig_m + rho_c * k * sig_c;
}

// Per-hit geometry shared by every wavelength (the chiangEval frame).
struct Geo {
  bool ok = false;
  double so, co, thetaI, phi, gammaO, gammaT, f, f2, cosT;
  double m[4], nAz[3], nS;
  Vec3d ex, ey;
};

inline Geo geometry(const Params &p, const Vec3d &T, const Vec3d &N, const Vec3d &Wo) {
  using namespace hair_chiang;
  Geo G;
  G.so = dot(Wo, T);
  G.co = std::sqrt(std::fmax(0.0, 1.0 - G.so * G.so));
  if (G.co < 1e-9) return G;
  G.ex = scale(sub(Wo, scale(T, G.so)), 1.0 / G.co);
  G.ey = cross(T, G.ex);
  Vec3d n = sub(N, scale(T, dot(N, T)));
  const double nl = std::sqrt(dot(n, n));
  if (nl < 1e-12) return G;
  n = scale(n, 1.0 / nl);
  if (dot(n, G.ex) < 0.0) n = scale(n, -1.0);
  const double h = std::fmax(-1.0, std::fmin(1.0, -dot(n, G.ey)));
  const double eta = p.base.ior;
  G.gammaO = std::asin(h);
  const double etaP = std::sqrt(std::fmax(0.0, eta * eta - G.so * G.so)) / G.co;
  G.gammaT = std::asin(std::fmax(-1.0, std::fmin(1.0, h / etaP)));
  const double sinT = G.so / eta;
  G.cosT = std::sqrt(std::fmax(0.0, 1.0 - sinT * sinT));
  G.f = fresnel(eta, G.co * std::cos(G.gammaO));
  G.f2 = internalFresnel(p, G.f, G.so);
  G.ok = true;
  return G;
}

// Direction-dependent factors for Wi; false if Wi is degenerate.
inline bool directional(const Params &p, Geo &G, const Vec3d &T, const Vec3d &Wi) {
  using namespace hair_chiang;
  const double si = dot(Wi, T);
  const double ci = std::sqrt(std::fmax(0.0, 1.0 - si * si));
  if (ci < 1e-12) return false;
  G.thetaI = std::asin(std::fmax(-1.0, std::fmin(1.0, si)));
  G.phi = std::atan2(dot(Wi, G.ey), dot(Wi, G.ex));
  const double alpha = kPi * p.base.cuticle - kPi / 2.0;
  const double v[4] = {p.base.vR, p.base.vTT, p.base.vTRT, p.base.vTRT};
  const double sc[3] = {p.base.sR, p.base.sTT, p.base.sTRT};
  double ti[4];
  for (int k = 0; k < 4; ++k) ti[k] = G.thetaI + lobeShiftP(p, k, alpha, G.co);
  for (int k = 0; k < 4; ++k) G.m[k] = longitudinal(v[k], std::sin(ti[k]), std::cos(ti[k]), G.so, G.co);
  for (int k = 0; k < 3; ++k) {
    const double Phi = 2.0 * k * G.gammaT - 2.0 * G.gammaO + k * kPi;
    G.nAz[k] = trimmedLogistic(wrapPi(G.phi - Phi), sc[k] * std::sqrt(kPi / 8.0));
  }
  G.nS = (1.0 + LH_AZ_K * std::cos(G.phi)) / (2.0 * kPi);
  return true;
}

// BCSDF times |cos theta_i| (chiangEval's convention) at wavelength nm, for prepared G.
inline double evalAt(const Params &p, const Geo &G, double nm) {
  double a[5];
  lobeEnergies(p, sigmaA(p, nm), G.f, G.f2, std::cos(G.gammaT), std::sin(G.gammaT), G.cosT, a);
  double acc = a[3] * G.m[3] / (2.0 * kPi);
  for (int k = 0; k < 3; ++k) acc += a[k] * G.m[k] * G.nAz[k];
  return acc + a[4] * 0.5 * G.nS;
}

// Values at n wavelengths (the spectral renderer's lanes).
inline void evalSpectral(const Params &p, const Vec3d &T, const Vec3d &N, const Vec3d &Wi, const Vec3d &Wo,
                         const double *nm, int n, double *out) {
  for (int i = 0; i < n; ++i) out[i] = 0.0;
  Geo G = geometry(p, T, N, Wo);
  if (!G.ok || !directional(p, G, T, Wi)) return;
  for (int i = 0; i < n; ++i) out[i] = evalAt(p, G, nm[i]);
}

// Linear sRGB of the spectral value under D65 white (81 wavelengths): for an RGB light transport.
inline void evalRGB(const Params &p, const Vec3d &T, const Vec3d &N, const Vec3d &Wi, const Vec3d &Wo,
                    double rgb[3]) {
  rgb[0] = rgb[1] = rgb[2] = 0.0;
  Geo G = geometry(p, T, N, Wo);
  if (!G.ok || !directional(p, G, T, Wi)) return;
  for (int j = 0; j < 81; ++j) {
    const double v = evalAt(p, G, 380.0 + 5.0 * j);
    for (int c = 0; c < 3; ++c) rgb[c] += LH_RGB_W[j][c] * v;
  }
}

// ---- sampling: lobe by its energy at 450 / 550 / 650 nm, then chiangSample's per-lobe laws; S: sin theta
// uniform in [-1, 1] (M_S cos theta = cos theta / 2), phi from (1 + k cos phi) / 2 pi by Newton ----
struct Setup {
  Geo G;
  double w[5] = {0, 0, 0, 0, 0};
  bool ok = false;
};

inline Setup setup(const Params &p, const Vec3d &T, const Vec3d &N, const Vec3d &Wo) {
  Setup st;
  st.G = geometry(p, T, N, Wo);
  if (!st.G.ok) return st;
  double sum = 0.0;
  for (double nm : {450.0, 550.0, 650.0}) {
    double a[5];
    lobeEnergies(p, sigmaA(p, nm), st.G.f, st.G.f2, std::cos(st.G.gammaT), std::sin(st.G.gammaT), st.G.cosT, a);
    for (int k = 0; k < 5; ++k) st.w[k] += a[k];
  }
  for (int k = 0; k < 5; ++k) sum += st.w[k];
  if (!(sum > 0.0)) return st;
  for (int k = 0; k < 5; ++k) st.w[k] /= sum;
  st.ok = true;
  return st;
}

inline double pdf(const Params &p, const Setup &st, const Vec3d &T, const Vec3d &Wi) {
  if (!st.ok) return 0.0;
  Geo G = st.G;
  if (!directional(p, G, T, Wi)) return 0.0;
  const double si = std::fmax(-1.0, std::fmin(1.0, hair_chiang::dot(Wi, T)));
  const double ci = std::sqrt(std::fmax(0.0, 1.0 - si * si));
  const double alpha = kPi * p.base.cuticle - kPi / 2.0;
  const double v[4] = {p.base.vR, p.base.vTT, p.base.vTRT, p.base.vTRT};
  double acc = 0.0;
  for (int k = 0; k < 4; ++k) {
    if (st.w[k] <= 0.0) continue;
    const double tp = G.thetaI + lobeShiftP(p, k, alpha, G.co);
    if (std::fabs(tp) > kPi / 2.0) continue;
    const double mm = hair_chiang::longitudinal(v[k], std::sin(tp), std::cos(tp), G.so, G.co);
    acc += st.w[k] * mm * std::cos(tp) * (k < 3 ? G.nAz[k] : 1.0 / (2.0 * kPi)) / ci;
  }
  return acc + st.w[4] * 0.5 * G.nS;  // S: density cos(theta)/2 * N_S per d theta d phi = N_S / 2 per sr
}

inline bool sample(const Params &p, const Setup &st, const Vec3d &T, double u0, double u1, double u2,
                   double u3, Vec3d &Wi, double &pdfOut) {
  pdfOut = 0.0;
  if (!st.ok) return false;
  int k = 0;
  double acc = st.w[0];
  while (k < 4 && u0 >= acc) acc += st.w[++k];
  const Geo &G = st.G;
  double thetaI, phi;
  if (k < 4) {
    const double alpha = kPi * p.base.cuticle - kPi / 2.0;
    const double vv[4] = {p.base.vR, p.base.vTT, p.base.vTRT, p.base.vTRT};
    const double v = vv[k];
    const double cosD = 1.0 + v * std::log(u1 + (1.0 - u1) * std::exp(-2.0 / v));
    const double sinD = std::sqrt(std::fmax(0.0, 1.0 - cosD * cosD));
    const double sinTp = -cosD * G.so + sinD * std::cos(2.0 * kPi * u2) * G.co;
    const double tp = std::asin(std::fmax(-1.0, std::fmin(1.0, sinTp)));
    thetaI = tp - lobeShiftP(p, k, alpha, G.co);
    if (std::fabs(thetaI) >= kPi / 2.0) return false;
    if (k < 3) {
      const double sc[3] = {p.base.sR, p.base.sTT, p.base.sTRT};
      const double s = sc[k] * std::sqrt(kPi / 8.0);
      auto cdf = [s](double x) { return 1.0 / (1.0 + std::exp(-x / s)); };
      const double lo = cdf(-kPi), span = cdf(kPi) - lo;
      double x = -s * std::log(1.0 / (u3 * span + lo) - 1.0);
      x = std::fmax(-kPi, std::fmin(kPi, x));
      phi = hair_chiang::wrapPi(2.0 * k * G.gammaT - 2.0 * G.gammaO + k * kPi + x);
    } else {
      phi = 2.0 * kPi * u3 - kPi;
    }
  } else {
    thetaI = std::asin(std::fmax(-1.0, std::fmin(1.0, 2.0 * u1 - 1.0)));
    // CDF (phi + pi + k sin phi) / (2 pi) = u3, monotone for |k| < 1
    const double target = 2.0 * kPi * u3 - kPi;
    phi = target;
    for (int it = 0; it < 30; ++it) {
      const double fphi = phi + LH_AZ_K * std::sin(phi) - target;
      phi -= fphi / (1.0 + LH_AZ_K * std::cos(phi));
      phi = std::fmax(-kPi, std::fmin(kPi, phi));
    }
  }
  const double ct = std::cos(thetaI), st_ = std::sin(thetaI);
  Wi = {st_ * T.x + ct * (std::cos(phi) * G.ex.x + std::sin(phi) * G.ey.x),
        st_ * T.y + ct * (std::cos(phi) * G.ex.y + std::sin(phi) * G.ey.y),
        st_ * T.z + ct * (std::cos(phi) * G.ex.z + std::sin(phi) * G.ey.z)};
  pdfOut = pdf(p, st, T, Wi);
  return pdfOut > 0.0;
}

// Presets: concentrations after d'Eon et al. 2011 / Chiang et al. 2016 (melanin 8 black ... 0.3 blond).
inline Params preset(const char *name) {
  Params p;
  auto is = [name](const char *s) { const char *a = name, *b = s; while (*a && *a == *b) { ++a; ++b; } return *a == *b; };
  if (is("black"))       { p.eumelanin = 8.0;  p.pheomelanin = 0.4; }
  else if (is("brown"))  { p.eumelanin = 1.3;  p.pheomelanin = 0.25; }
  else if (is("auburn")) { p.eumelanin = 0.6;  p.pheomelanin = 1.2; }
  else if (is("blond"))  { p.eumelanin = 0.3;  p.pheomelanin = 0.1;  p.medulla = 0.25; }
  else if (is("red"))    { p.eumelanin = 0.15; p.pheomelanin = 2.0; }
  else if (is("grey"))   { p.eumelanin = 0.02; p.pheomelanin = 0.0;  p.medulla = 0.35; p.medulla_scatter = 40; p.voids = 3.0; }
  else if (is("dyed"))   { p.eumelanin = 0.3;  p.pheomelanin = 0.1;
                           const double d[9] = {0.2, 0.3, 0.9, 1.4, 1.1, 0.4, 0.05, 0.02, 0.02};  // violet-ish dye
                           for (int i = 0; i < 9; ++i) p.dye[i] = d[i]; }
  return p;
}

}  // namespace light_hair
}  // namespace lightrt_common
