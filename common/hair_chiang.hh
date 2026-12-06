// MaterialX 1.39 chiang_hair_bsdf — spec-exact four-lobe response.
//
// Standalone, header-only, double precision. This is the native counterpart of
// the Lean-verified HairSpec model (materialx-conformance, verif/lean/HairSpec):
// longitudinal M_p with I0, trimmed-logistic azimuth for R/TT/TRT and uniform
// TRRT+, dielectric Fresnel at cos(theta_o) cos(gamma_o), Beer transmittance with
// sin(theta_t) = sin(theta_o)/eta and the A_p chain incl. the TRRT+ geometric
// tail (MaterialX.PBRSpec.md L2379-2477).
//
// It is independent of the Marschner-style evalHair() in hair_bsdf.hh, which
// is NOT the MaterialX model. The conformance suite replays the HairSpec
// golden vectors against chiangResponse() (tests/lightrt_hair_replay.cc).
#pragma once

#include <cmath>

namespace lightrt_common {
namespace hair_chiang {

constexpr double kPi = 3.14159265358979323846;

// One evaluation point, in the HairSpec renderer parameterization.
struct Sample {
  double eta;          // fiber IOR
  double sigma;        // absorption coefficient (one channel)
  double vR, vTT, vTRT;  // longitudinal variances (TRRT+ shares vTRT)
  double s;            // azimuthal logistic scale
  double alpha;        // cuticle angle (radians, already remapped)
  double thetaI, thetaO;  // inclinations from the normal plane
  double gammaO, gammaT;  // azimuthal incidence / refracted angles
  double x;            // azimuth offset fed to the logistic (phi - Phi_p)
};

// Modified Bessel I0 by its power series (converges for every z).
inline double besselI0(double z) {
  const double a = z * z / 4.0;
  double term = 1.0, acc = 1.0;
  for (int k = 1; k < 400; ++k) {
    term *= a / (double(k) * double(k));
    acc += term;
    if (term < acc * 1e-17) break;
  }
  return acc;
}

// Unpolarized dielectric Fresnel reflectance (total internal reflection -> 1).
inline double fresnel(double eta, double c) {
  const double g2 = eta * eta + c * c - 1.0;
  if (g2 < 0.0) return 1.0;
  const double g = std::sqrt(g2);
  const double r = (g - c) / (g + c);
  const double q = (c * (g + c) - 1.0) / (c * (g - c) + 1.0);
  return 0.5 * r * r * (1.0 + q * q);
}

// Longitudinal scattering M_p.
inline double longitudinal(double v, double si, double ci, double so, double co) {
  return std::exp(-(si * so) / v) * besselI0(ci * co / v) /
         (2.0 * v * std::sinh(1.0 / v));
}

// Trimmed logistic on [-pi, pi].
inline double trimmedLogistic(double x, double s) {
  auto cdf = [s](double t) { return 1.0 / (1.0 + std::exp(-t / s)); };
  const double e = std::exp(-x / s);
  return e / (s * (1.0 + e) * (1.0 + e)) / (cdf(kPi) - cdf(-kPi));
}

// Four-lobe response for one channel.
inline double chiangResponse(const Sample &p) {
  const double so = std::sin(p.thetaO);
  const double co = std::cos(p.thetaO);
  const double sinT = so / p.eta;                    // PBRSpec L2457
  const double cosT = std::sqrt(1.0 - sinT * sinT);
  const double f = fresnel(p.eta, co * std::cos(p.gammaO));
  const double t = std::exp(-p.sigma * (2.0 * std::cos(p.gammaT) / cosT));
  const double oneF = 1.0 - f;

  const double a[4] = {f, oneF * oneF * t, oneF * oneF * f * t * t,
                       oneF * oneF * f * f * t * t * t / (1.0 - f * t)};
  const double v[4] = {p.vR, p.vTT, p.vTRT, p.vTRT};
  const double ti[4] = {p.thetaI + 2.0 * p.alpha, p.thetaI - p.alpha,
                        p.thetaI - 4.0 * p.alpha, p.thetaI};
  const double sp = p.s * std::sqrt(kPi / 8.0);
  const double n = trimmedLogistic(p.x, sp);

  double acc = 0.0;
  for (int k = 0; k < 4; ++k) {
    const double m = longitudinal(v[k], std::sin(ti[k]), std::cos(ti[k]), so, co);
    acc += a[k] * m * (k < 3 ? n : 1.0 / (2.0 * kPi));
  }
  return acc;
}

}  // namespace hair_chiang
}  // namespace lightrt_common
