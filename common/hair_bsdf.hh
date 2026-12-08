// Marschner-style hair BSDF — R/TT/TRT lobes with longitudinal + azimuthal scattering.
// References:
//   [Marschner03] Marschner et al. "Light Scattering from Human Hair Fibers", SIGGRAPH 2003
//   [Chiang16]    Chiang et al. "A Practical and Controllable Hair BSDF", SIGGRAPH 2016
//   [d'Eon11]     d'Eon et al. "An Energy-Conserving Hair Reflectance Model", EG 2011
#pragma once

#include "lightrt.hh"
#include "common/materials.hh"
#include "common/hair_chiang.hh"
#include <cmath>
#include <algorithm>

namespace lightrt_common {
namespace hair {

static constexpr float kPi = 3.14159265358979323846f;
static constexpr float kInvPi = 1.0f / kPi;

// ---------------------------------------------------------------------------
// Hair material parameters extracted from OpenPBRMaterial.
// ---------------------------------------------------------------------------
struct HairParams {
  float roughness_longitudinal;  // Gaussian sigma along fiber
  float roughness_azimuthal;     // Gaussian sigma around fiber
  float ior;                     // fiber IOR (~1.55 for hair)
  float cuticle_angle;           // cuticle tilt in degrees (~3° for human hair)
  lightrt::Vec3 absorption;      // per-channel Beer absorption
  lightrt::Vec3 color;           // base hair color (for diffuse fallback)
  lightrt::Vec3 tintR{1, 1, 1}, tintTT{1, 1, 1}, tintTRT{1, 1, 1};
  float lobeRoughness[6] = {0.1f, 0.1f, 0.05f, 0.05f, 0.2f, 0.2f};
  bool lobeRoughnessSet = false;

  static HairParams fromMaterial(const MaterialData& mat) {
    HairParams p;
    p.roughness_longitudinal = mat.hair_roughness_longitudinal;
    p.roughness_azimuthal    = mat.hair_roughness_azimuthal;
    p.ior                    = mat.hair_ior;
    p.cuticle_angle          = mat.hair_cuticle_angle;
    p.absorption             = mat.hair_absorption;
    p.color                  = mat.hair_color;
    p.tintR = mat.hair_tint_R;
    p.tintTT = mat.hair_tint_TT;
    p.tintTRT = mat.hair_tint_TRT;
    for (int k = 0; k < 6; ++k) p.lobeRoughness[k] = mat.hair_lobe_roughness[k];
    p.lobeRoughnessSet = mat.hair_lobe_roughness_set;
    return p;
  }
};

// ---------------------------------------------------------------------------
// Angle utilities — convert between unit vectors and the Marschner angular
// parameterization (theta = angle from fiber tangent plane, phi = azimuth).
// ---------------------------------------------------------------------------

// Compute incident/outgoing theta and phi given the fiber tangent T and
// the shading normal N (N . T = 0, outward-facing).
// Returns (theta, phi) in radians.
inline void computeAngles(const lightrt::Vec3& T,   // fiber tangent
                          const lightrt::Vec3& N,   // fiber normal (perp to T)
                          const lightrt::Vec3& V,   // view direction (toward camera)
                          float& theta, float& phi) {
  // Project V onto the fiber plane (T, B) where B = N.cross(T)
  lightrt::Vec3 B = T.cross(N).normalize();
  float vT = V.dot(T);
  float vN = V.dot(N);
  float vB = V.dot(B);
  // Theta: angle from the plane perpendicular to T
  // sin(theta) = projection onto T
  float len = std::sqrt(vN*vN + vB*vB);
  theta = std::atan2(vT, len);
  // Phi: azimuth in the (N,B) plane
  phi = std::atan2(vB, vN);
}

// ---------------------------------------------------------------------------
// Longitudinal scattering — Gaussian in theta.
// ---------------------------------------------------------------------------

// Normalized Gaussian with mean mu and standard deviation sigma.
inline float gaussian(float x, float mu, float sigma) {
  float d = (x - mu) / sigma;
  return std::exp(-0.5f * d * d) / (sigma * std::sqrt(2.0f * kPi));
}

// Longitudinal scattering function M_lobe(theta) — centered Gaussian.
inline float longitudinal(float theta, float roughness) {
  float sigma = std::max(roughness, 0.001f);
  return gaussian(theta, 0.0f, sigma);
}

// Sample longitudinal scattering direction.
// Returns sampled theta_delta (deviation from perfect specular).
inline float sampleLongitudinal(float roughness, float xi1, float xi2) {
  float sigma = std::max(roughness, 0.001f);
  // Box-Muller for Gaussian
  float r = std::sqrt(-2.0f * std::log(std::max(1e-7f, xi1)));
  float theta = r * std::cos(2.0f * kPi * xi2) * sigma;
  return theta;
}

// PDF of longitudinal scattering.
inline float longitudinalPDF(float theta, float roughness) {
  return longitudinal(theta, roughness);
}

// ---------------------------------------------------------------------------
// Azimuthal scattering — elliptical Gaussian in phi.
// Each lobe (R/TT/TRT) has a different center (phi_half) and width.
// ---------------------------------------------------------------------------

// Azimuthal scattering: Gaussian around phi_half with given width.
inline float azimuthal(float phi, float phi_half, float roughness) {
  float sigma = std::max(roughness, 0.001f);
  return gaussian(phi, phi_half, sigma);
}

// Sample azimuthal scattering.
inline float sampleAzimuthal(float phi_half, float roughness, float xi1, float xi2) {
  float sigma = std::max(roughness, 0.001f);
  // Box-Muller Gaussian
  float r = std::sqrt(-2.0f * std::log(std::max(1e-7f, xi1)));
  float phi = phi_half + r * std::cos(2.0f * kPi * xi2) * sigma;
  // Wrap to [-pi, pi]
  while (phi > kPi) phi -= 2.0f * kPi;
  while (phi < -kPi) phi += 2.0f * kPi;
  return phi;
}

// ---------------------------------------------------------------------------
// Fresnel for hair: use Schlick approximation with the given IOR.
// Returns reflectivity for unpolarized light at angle cos_theta.
// ---------------------------------------------------------------------------
inline float fresnelReflectance(float cos_theta, float ior) {
  // Schlick approximation
  float r0 = (ior - 1.0f) / (ior + 1.0f);
  r0 = r0 * r0;
  return r0 + (1.0f - r0) * std::pow(std::max(0.0f, 1.0f - cos_theta), 5.0f);
}

// ---------------------------------------------------------------------------
// Absorption through fiber: Beer-Lambert.
// chord_length depends on lobe and azimuthal angle.
// ---------------------------------------------------------------------------
inline lightrt::Vec3 beerAbsorption(const lightrt::Vec3& sigma_a, float distance) {
  return lightrt::Vec3(
    std::exp(-sigma_a.x * distance),
    std::exp(-sigma_a.y * distance),
    std::exp(-sigma_a.z * distance));
}

// Approximate chord length through a cylindrical fiber for a given lobe
// and azimuthal angle phi (in radians from the lobe center).
inline float chordLength(int lobe, float cos_gamma) {
  // R: external reflection, no transmission — chord = 0
  // TT: refracts through, chord proportional to cos(gamma)
  // TRT: reflects internally, longer chord
  // gamma = asin(sin(phi) / ior) internally
  float c = std::max(0.0f, cos_gamma);
  if (lobe == 0) return 0.0f;           // R
  if (lobe == 1) return 2.0f * c;       // TT
  return 4.0f * c;                       // TRT
}

// ---------------------------------------------------------------------------
// Lobe probability for importance sampling.
// Based on roughness — smooth hair has stronger R, rough hair diffuses.
// ---------------------------------------------------------------------------
inline float lobeProbability(int lobe, float roughness) {
  // Roughness-dependent lobe probabilities
  float r = std::max(roughness, 0.01f);
  if (lobe == 0) return 0.5f - 0.2f * r;      // R
  if (lobe == 1) return 0.3f + 0.1f * r;      // TT
  return 0.2f + 0.1f * r;                       // TRT
}

// ---------------------------------------------------------------------------
// Hair BSDF evaluation.
//
// Given the fiber shading frame (T = tangent, N = fiber normal orthogonal to T),
// incident direction Wi (toward light), and outgoing direction Wo (toward camera),
// evaluate the hair BSDF contribution.
//
// Returns the BSDF value (spectral).
// ---------------------------------------------------------------------------
inline lightrt::Vec3 evalHair(const HairParams& params,
                               const lightrt::Vec3& T,   // fiber tangent
                               const lightrt::Vec3& N,   // fiber normal (perpendicular to T)
                               const lightrt::Vec3& Wi,  // incident (toward light)
                               const lightrt::Vec3& Wo)  // outgoing (toward camera)
{
  // Compute angular parameterization
  float theta_i, phi_i, theta_o, phi_o;
  computeAngles(T, N, Wi, theta_i, phi_i);
  computeAngles(T, N, Wo, theta_o, phi_o);

  float theta_h = (theta_o + theta_i) * 0.5f;  // half-angle longitude
  float phi_diff = phi_o - phi_i;               // azimuthal difference

  // Lobe centers (azimuthal offset)
  float gamma = params.cuticle_angle * kPi / 180.0f;
  float phi_centers[3] = {0.0f, kPi, 2.0f * gamma};
  // Longitudinal shift
  float theta_shift[3] = {0.0f, 0.0f, gamma * 0.5f};

  lightrt::Vec3 result(0.0f, 0.0f, 0.0f);

  for (int lobe = 0; lobe < 3; lobe++) {
    // Longitudinal scattering
    float theta_mu = theta_h - theta_shift[lobe];
    float long_val = longitudinal(theta_o - theta_mu, params.roughness_longitudinal);

    // Azimuthal scattering
    float azim_val = azimuthal(phi_diff - phi_centers[lobe], 0.0f, params.roughness_azimuthal);

    // Fresnel at the fiber surface
    float cos_theta_d = std::cos(theta_h);
    float F = fresnelReflectance(cos_theta_d, params.ior);

    // Geometric term
    float geom = 1.0f / (4.0f * std::abs(std::cos(theta_h) * std::cos(theta_h)));

    // Absorption (beer's law through fiber)
    float cos_gamma = std::cos(phi_diff * 0.5f);
    float chord = chordLength(lobe, cos_gamma);
    float r_fiber = 1.0f;  // unit radius, scale handled by geometry
    lightrt::Vec3 beer = beerAbsorption(params.absorption, chord * r_fiber);

    // Lobe contribution
    float lobe_contrib = (lobe == 0) ? F             // R: Fresnel reflection
                       : (lobe == 1) ? (1.0f - F) * (1.0f - F)  // TT: transmit in, transmit out
                       :               (1.0f - F) * F * (1.0f - F);  // TRT: T-R-T

    lightrt::Vec3 contrib(
      lobe_contrib * long_val * azim_val * geom * beer.x,
      lobe_contrib * long_val * azim_val * geom * beer.y,
      lobe_contrib * long_val * azim_val * geom * beer.z);

    // Clamp to avoid fireflies
    contrib.x = std::min(contrib.x, 100.0f);
    contrib.y = std::min(contrib.y, 100.0f);
    contrib.z = std::min(contrib.z, 100.0f);

    result.x += contrib.x;
    result.y += contrib.y;
    result.z += contrib.z;
  }

  return result;
}

// ---------------------------------------------------------------------------
// MaterialX chiang_hair_bsdf path (default for hair materials).
//
// LightRT's material stores artist-facing roughness, IOR, the cuticle tilt in
// degrees and sigma_a. They map onto the MaterialX node inputs through
// chiang_hair_roughness (scale_TT = 0.5, scale_TRT = 2 defaults) and
// cuticle = 0.5 + degrees/180 (so alpha = degrees in radians).
// ---------------------------------------------------------------------------
inline hair_chiang::Params chiangParams(const HairParams& hp) {
  hair_chiang::Params p;
  hair_chiang::roughnessFromArtist(hp.roughness_longitudinal, hp.roughness_azimuthal,
                                   0.5, 2.0, p);
  if (hp.lobeRoughnessSet) {
    p.vR = hp.lobeRoughness[0];   p.sR = hp.lobeRoughness[1];
    p.vTT = hp.lobeRoughness[2];  p.sTT = hp.lobeRoughness[3];
    p.vTRT = hp.lobeRoughness[4]; p.sTRT = hp.lobeRoughness[5];
  }
  const lightrt::Vec3 *tints[3] = {&hp.tintR, &hp.tintTT, &hp.tintTRT};
  double *dst[3] = {p.tintR, p.tintTT, p.tintTRT};
  for (int k = 0; k < 3; ++k) {
    dst[k][0] = tints[k]->x; dst[k][1] = tints[k]->y; dst[k][2] = tints[k]->z;
  }
  p.ior = hp.ior;
  p.cuticle = 0.5 + hp.cuticle_angle / 180.0;
  p.absorption[0] = hp.absorption.x;
  p.absorption[1] = hp.absorption.y;
  p.absorption[2] = hp.absorption.z;
  return p;
}

// BCSDF * |cos theta_i| of the MaterialX Chiang model, in LightRT's frame.
inline lightrt::Vec3 evalChiangHair(const HairParams& params,
                                    const lightrt::Vec3& T, const lightrt::Vec3& N,
                                    const lightrt::Vec3& Wi, const lightrt::Vec3& Wo) {
  auto d = [](const lightrt::Vec3& v) { return hair_chiang::Vec3d{v.x, v.y, v.z}; };
  double out[3];
  hair_chiang::chiangEval(chiangParams(params), d(T.normalize()), d(N), d(Wi.normalize()),
                          d(Wo.normalize()), out);
  return lightrt::Vec3(float(out[0]), float(out[1]), float(out[2]));
}

// ---------------------------------------------------------------------------
// Hair BSDF sampling, matched to evalChiangHair.
//
// Draws Wi with hair_chiang::chiangSample (lobe by tinted attenuation, exact
// M_p, trimmed logistic N_p) and returns it with its solid-angle pdf and
// bsdf_val = evalChiangHair(Wi, Wo) (BCSDF * |cos theta_i|), so
// bsdf_val / pdf is the path weight. Returns false (pdf = 0) when the tilted
// sample leaves the sphere. The legacy Marschner evalHair has no sampler.
// ---------------------------------------------------------------------------
inline bool sampleHair(const HairParams& params,
                       const lightrt::Vec3& T, const lightrt::Vec3& N,
                       const lightrt::Vec3& Wo,
                       float xi0, float xi1, float xi2, float xi3,
                       lightrt::Vec3& Wi, float& pdf, lightrt::Vec3& bsdf_val) {
  auto d = [](const lightrt::Vec3& v) { return hair_chiang::Vec3d{v.x, v.y, v.z}; };
  pdf = 0.0f;
  bsdf_val = lightrt::Vec3(0.0f, 0.0f, 0.0f);
  const hair_chiang::Vec3d Tn = d(T.normalize());
  const auto st = hair_chiang::chiangSetup(chiangParams(params), Tn, d(N), d(Wo.normalize()));
  hair_chiang::Vec3d wi;
  double hpdf = 0.0;
  if (!hair_chiang::chiangSample(st, Tn, xi0, xi1, xi2, xi3, wi, hpdf) || !(hpdf > 0.0))
    return false;
  Wi = lightrt::Vec3(float(wi.x), float(wi.y), float(wi.z)).normalize();
  pdf = float(hpdf);
  bsdf_val = evalChiangHair(params, T, N, Wi, Wo);
  return true;
}

// ---------------------------------------------------------------------------
// Simple diffuse fallback (for non-hair shading)
// ---------------------------------------------------------------------------
inline lightrt::Vec3 evalDiffuse(const lightrt::Vec3& albedo,
                                  const lightrt::Vec3& N,
                                  const lightrt::Vec3& L) {
  float NdotL = std::max(0.0f, N.dot(L));
  return albedo * (NdotL * kInvPi);
}

} // namespace hair
} // namespace lightrt_common
