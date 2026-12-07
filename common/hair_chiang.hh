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

// ---------------------------------------------------------------------------
// Geometric evaluation for the renderer (MaterialX chiang_hair_bsdf inputs).
// ---------------------------------------------------------------------------

struct Vec3d {
  double x, y, z;
};

inline double dot(const Vec3d &a, const Vec3d &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3d sub(const Vec3d &a, const Vec3d &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3d scale(const Vec3d &a, double k) { return {a.x * k, a.y * k, a.z * k}; }
inline Vec3d cross(const Vec3d &a, const Vec3d &b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

// Node inputs of chiang_hair_bsdf (PBRSpec L800-831). roughness = (v, s) per lobe;
// cuticle in [0, 1] (0.5 = no tilt), remapped to alpha = pi*c - pi/2.
struct Params {
  double tintR[3] = {1, 1, 1}, tintTT[3] = {1, 1, 1}, tintTRT[3] = {1, 1, 1};
  double ior = 1.55;
  double vR = 0.1, sR = 0.1, vTT = 0.05, sTT = 0.05, vTRT = 0.2, sTRT = 0.2;
  double cuticle = 0.5;
  double absorption[3] = {0, 0, 0};
};

// chiang_hair_roughness (PBRSpec L1292-1325): artist (l, a) -> per-lobe (v, s).
inline void roughnessFromArtist(double l, double a, double scaleTT, double scaleTRT,
                                Params &p) {
  const double r = 0.726 * l + 0.812 * l * l + 3.7 * std::pow(l, 20);
  const double v = r * r;
  const double s = 0.265 * a + 1.194 * a * a + 5.372 * std::pow(a, 22);
  p.vR = v;                          p.sR = s;
  p.vTT = scaleTT * scaleTT * v;     p.sTT = s;
  p.vTRT = scaleTRT * scaleTRT * v;  p.sTRT = s;
}

// Wrap an angle to [-pi, pi].
inline double wrapPi(double a) {
  a = std::fmod(a + kPi, 2.0 * kPi);
  if (a < 0.0) a += 2.0 * kPi;
  return a - kPi;
}

// BCSDF times |cos theta_i| (the integrand weight the light loop multiplies by
// radiance), for unit fiber tangent T, shading normal N, Wi toward the light and
// Wo toward the camera. gamma_o comes from the hit offset h = sin(gamma_o), read
// from the normal's azimuth relative to Wo (PBRSpec L2389); gamma_t from
// sin(gamma_o) = eta' sin(gamma_t) (L2420-2423). Writes three channels.
inline void chiangEval(const Params &p, const Vec3d &T, const Vec3d &N, const Vec3d &Wi,
                       const Vec3d &Wo, double out[3]) {
  out[0] = out[1] = out[2] = 0.0;
  const double so = dot(Wo, T), si = dot(Wi, T);
  const double co = std::sqrt(std::fmax(0.0, 1.0 - so * so));
  const double ci = std::sqrt(std::fmax(0.0, 1.0 - si * si));
  if (co < 1e-9 || ci < 1e-12) return;
  const double thetaI = std::asin(std::fmax(-1.0, std::fmin(1.0, si)));

  // Azimuth frame in the normal plane: x along Wo's projection, y = T x x.
  const Vec3d ex = scale(sub(Wo, scale(T, so)), 1.0 / co);
  const Vec3d ey = cross(T, ex);
  const double phi = std::atan2(dot(Wi, ey), dot(Wi, ex));  // phi_i - phi_o, phi_o = 0

  Vec3d n = sub(N, scale(T, dot(N, T)));
  const double nl = std::sqrt(dot(n, n));
  if (nl < 1e-12) return;
  n = scale(n, 1.0 / nl);
  if (dot(n, ex) < 0.0) n = scale(n, -1.0);  // the visible side of the fiber
  // Specular R must exit at phi = 2 * azimuth(n) = -2 gamma_o, so h = -n.y.
  const double h = std::fmax(-1.0, std::fmin(1.0, -dot(n, ey)));
  const double gammaO = std::asin(h);
  const double eta = p.ior;
  const double etaP = std::sqrt(std::fmax(0.0, eta * eta - so * so)) / co;
  const double gammaT = std::asin(std::fmax(-1.0, std::fmin(1.0, h / etaP)));

  const double sinT = so / eta;
  const double cosT = std::sqrt(std::fmax(0.0, 1.0 - sinT * sinT));
  const double f = fresnel(eta, co * std::cos(gammaO));
  const double oneF = 1.0 - f;
  const double alpha = kPi * p.cuticle - kPi / 2.0;  // [0,1] -> [-pi/2, pi/2] (GLSL remap)

  const double v[4] = {p.vR, p.vTT, p.vTRT, p.vTRT};
  const double sc[3] = {p.sR, p.sTT, p.sTRT};
  const double ti[4] = {thetaI + 2.0 * alpha, thetaI - alpha, thetaI - 4.0 * alpha, thetaI};
  double m[4], nAz[4];
  for (int k = 0; k < 4; ++k)
    m[k] = longitudinal(v[k], std::sin(ti[k]), std::cos(ti[k]), so, co);
  for (int k = 0; k < 3; ++k) {
    const double Phi = 2.0 * k * gammaT - 2.0 * gammaO + k * kPi;
    nAz[k] = trimmedLogistic(wrapPi(phi - Phi), sc[k] * std::sqrt(kPi / 8.0));
  }
  nAz[3] = 1.0 / (2.0 * kPi);
  const double *tint[4] = {p.tintR, p.tintTT, p.tintTRT, p.tintTRT};

  for (int c = 0; c < 3; ++c) {
    const double t = std::exp(-p.absorption[c] * (2.0 * std::cos(gammaT) / cosT));
    const double a[4] = {f, oneF * oneF * t, oneF * oneF * f * t * t,
                         oneF * oneF * f * f * t * t * t / (1.0 - f * t)};
    double acc = 0.0;
    for (int k = 0; k < 4; ++k) acc += tint[k][c] * a[k] * m[k] * nAz[k];
    out[c] = acc;
  }
}

}  // namespace hair_chiang
}  // namespace lightrt_common
