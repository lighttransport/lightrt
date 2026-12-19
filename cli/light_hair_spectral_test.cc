// LightHairBSDF (common/light_hair_spectral.hh) checks:
//  1. without medulla, voids and dye it is chiang_hair_bsdf with absorption sigma_a(nm) (hair_chiang::chiangEval);
//  2. per-wavelength furnace: the integral of the value over the sphere is at most 1 (uniform-sphere MC);
//  3. sampling: the mean of value / pdf over sample() equals the uniform-sphere integral;
//  4. pigments: sigma_a grows with each pigment; presets give the expected colour order.
#include "common/light_hair_spectral.hh"

#include <cmath>
#include <cstdio>
#include <random>

using namespace lightrt_common;
using light_hair::Params;
using hair_chiang::Vec3d;

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { ++fails; std::printf("FAIL line %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static Vec3d sphere(std::mt19937_64 &r) {
  std::uniform_real_distribution<double> U(0, 1);
  double z = 2 * U(r) - 1, ph = 2 * hair_chiang::kPi * U(r), s = std::sqrt(1 - z * z);
  return {s * std::cos(ph), s * std::sin(ph), z};
}

int main() {
  std::mt19937_64 rng(7);
  std::uniform_real_distribution<double> U(0, 1);
  const Vec3d T{0, 0, 1};
  // 1. Chiang regression
  double worst = 0;
  for (int k = 0; k < 2000; ++k) {
    Params p;
    p.eumelanin = 3 * U(rng); p.pheomelanin = 2 * U(rng); p.base.cuticle = 0.45 + 0.1 * U(rng);
    Vec3d Wo = sphere(rng), Wi = sphere(rng);
    double hh = 2 * U(rng) - 1;
    Vec3d N{std::sqrt(1 - hh * hh), hh, 0};
    double nm = 380 + 400 * U(rng), v;
    light_hair::evalSpectral(p, T, N, Wi, Wo, &nm, 1, &v);
    hair_chiang::Params c = p.base;
    double sa = light_hair::sigmaA(p, nm);
    c.absorption[0] = c.absorption[1] = c.absorption[2] = sa;
    double ref[3];
    hair_chiang::chiangEval(c, T, N, Wi, Wo, ref);
    double e = std::fabs(v - ref[0]) / std::fmax(1e-6, std::fabs(ref[0]));
    if (e > worst) worst = e;
  }
  CHECK(worst < 1e-12, "no medulla: differs from chiangEval by %g relative", worst);
  std::printf("chiang regression: worst relative difference %.3g\n", worst);
  // 2 + 3. furnace and sampling, with medulla and voids
  double maxalb = 0, worst_ratio = 0;
  for (int k = 0; k < 24; ++k) {
    Params p = light_hair::preset(k % 3 == 0 ? "grey" : k % 3 == 1 ? "blond" : "brown");
    p.medulla = 0.4 * U(rng); p.voids = k % 2 ? 4 * U(rng) : 0; p.medulla_scatter = 50 * U(rng);
    if (k % 3 == 1) p.aspect = 0.5 + 0.5 * U(rng);   // eccentric fibers
    if (k % 4 == 2) p.facet_shifts = true;           // facet-calibrated cuticle shifts
    Vec3d Wo = sphere(rng);
    double hh = 2 * U(rng) - 1;
    Vec3d N{std::sqrt(1 - hh * hh), hh, 0};
    double nm = 400 + 300 * U(rng);
    const int n = 400000;
    double sumU = 0, sumU2 = 0, sumS = 0;
    for (int i = 0; i < n; ++i) {
      Vec3d Wi = sphere(rng);
      double v; light_hair::evalSpectral(p, T, N, Wi, Wo, &nm, 1, &v);
      double x = v * 4 * hair_chiang::kPi;
      sumU += x; sumU2 += x * x;
    }
    auto st = light_hair::setup(p, T, N, Wo);
    for (int i = 0; i < n; ++i) {
      Vec3d Wi; double pdf;
      if (!light_hair::sample(p, st, T, U(rng), U(rng), U(rng), U(rng), Wi, pdf)) continue;
      double v; light_hair::evalSpectral(p, T, N, Wi, Wo, &nm, 1, &v);
      sumS += v / pdf;
    }
    double mu = sumU / n, sd = std::sqrt(std::fmax(0.0, sumU2 / n - mu * mu) / n), ms = sumS / n;
    if (mu > maxalb) maxalb = mu;
    CHECK(mu < 1 + 4 * sd, "furnace: directional albedo %g (+-%g) > 1", mu, sd);
    double r = std::fabs(ms - mu) / (4 * sd + 0.01 * mu + 1e-4);
    if (r > worst_ratio) worst_ratio = r;
    CHECK(std::fabs(ms - mu) < 4 * sd + 0.01 * mu + 1e-4, "sampling: E[f/pdf] %g vs uniform %g (+-%g)", ms, mu, sd);
  }
  std::printf("furnace: largest directional albedo %.4f; sampling within %.2f of its tolerance\n", maxalb, worst_ratio);
  // 4. pigments and presets
  Params a, b; a.eumelanin = 1; b.eumelanin = 1.5;
  for (double nm = 380; nm <= 780; nm += 5) CHECK(light_hair::sigmaA(b, nm) > light_hair::sigmaA(a, nm), "eumelanin not monotone");
  const char *order[] = {"black", "brown", "blond"};
  double prev = -1;
  for (const char *n : order) {
    Params p = light_hair::preset(n);
    double s = light_hair::sigmaA(p, 550);
    CHECK(prev < 0 || s < prev, "%s not lighter than the previous preset", n);
    prev = s;
  }
  Params red = light_hair::preset("red");
  CHECK(light_hair::sigmaA(red, 650) < 0.5 * light_hair::sigmaA(red, 450), "red hair absorbs red light");
  std::printf("%d failures\n", fails);
  return fails != 0;
}
