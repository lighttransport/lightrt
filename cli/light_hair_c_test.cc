// The C port (examples/mtlxrender/light_hair.h, offset-h interface) against the C++ reference
// (common/light_hair_spectral.hh, shading-normal interface): values and pdfs at random geometry.
#include "common/light_hair_spectral.hh"
#include "examples/mtlxrender/light_hair.h"

#include <cmath>
#include <cstdio>
#include <random>

using namespace lightrt_common;
using hair_chiang::Vec3d;

int main() {
  std::mt19937_64 rng(3);
  std::uniform_real_distribution<double> U(0, 1);
  auto sphere = [&]() {
    double z = 2 * U(rng) - 1, ph = 2 * M_PI * U(rng), s = std::sqrt(1 - z * z);
    return Vec3d{s * std::cos(ph), s * std::sin(ph), z};
  };
  const char *names[] = {"black", "brown", "auburn", "blond", "red", "grey", "dyed"};
  double worst_v = 0, worst_p = 0;
  int n = 0;
  for (int k = 0; k < 20000; ++k) {
    light_hair::Params P = light_hair::preset(names[k % 7]);
    P.base.cuticle = 0.45 + 0.1 * U(rng);
    LhParams C;
    lh_default(&C);
    C.ior = P.base.ior; C.vR = P.base.vR; C.sR = P.base.sR; C.vTT = P.base.vTT; C.sTT = P.base.sTT;
    C.vTRT = P.base.vTRT; C.sTRT = P.base.sTRT; C.cuticle = P.base.cuticle;
    C.eumelanin = P.eumelanin; C.pheomelanin = P.pheomelanin;
    for (int i = 0; i < 9; ++i) C.dye[i] = P.dye[i];
    C.medulla = P.medulla; C.medulla_scatter = P.medulla_scatter; C.medulla_melanin = P.medulla_melanin;
    C.voids = P.voids; C.g = P.g;
    if (k % 5 == 1) { P.aspect = C.aspect = 0.5 + 0.5 * U(rng); }
    if (k % 7 == 3) { P.facet_shifts = true; C.facet_shifts = 1; }
    Vec3d T = sphere(), Wo = sphere(), Wi = sphere();
    double h = 2 * U(rng) - 1;
    // the C++ normal that gives offset h: N = ex sqrt(1 - h^2) - ey h
    double so = hair_chiang::dot(Wo, T), co = std::sqrt(1 - so * so);
    if (co < 1e-3) continue;
    Vec3d ex = hair_chiang::scale(hair_chiang::sub(Wo, hair_chiang::scale(T, so)), 1 / co), ey = hair_chiang::cross(T, ex);
    Vec3d N{ex.x * std::sqrt(1 - h * h) - ey.x * h, ex.y * std::sqrt(1 - h * h) - ey.y * h, ex.z * std::sqrt(1 - h * h) - ey.z * h};
    if (std::fabs(h) > 0.999) continue;
    double nm[3] = {380 + 400 * U(rng), 380 + 400 * U(rng), 380 + 400 * U(rng)}, ref[3];
    light_hair::evalSpectral(P, T, N, Wi, Wo, nm, 3, ref);
    auto st = light_hair::setup(P, T, N, Wo);
    double pref = light_hair::pdf(P, st, T, Wi);
    double t3[3] = {T.x, T.y, T.z}, o3[3] = {Wo.x, Wo.y, Wo.z}, i3[3] = {Wi.x, Wi.y, Wi.z};
    LhGeo G = lh_geometry(&C, t3, o3, h);
    float nmf[3] = {(float)nm[0], (float)nm[1], (float)nm[2]}, out[3];
    double pc = lh_eval(&C, &G, i3, nmf, 3, out);
    for (int i = 0; i < 3; ++i) {
      // the C port takes float wavelengths: compare at the same wavelength
      double r2; double nmi = (double)nmf[i];
      light_hair::evalSpectral(P, T, N, Wi, Wo, &nmi, 1, &r2);
      double e = std::fabs(out[i] - r2) / std::fmax(1e-4, std::fabs(r2));
      if (e > worst_v) worst_v = e;
    }
    double ep = std::fabs(pc - pref) / std::fmax(1e-4, std::fabs(pref));
    if (ep > worst_p) worst_p = ep;
    ++n;
  }
  std::printf("C port vs C++: %d cases, worst relative value %.3g (float output), pdf %.3g\n", n, worst_v, worst_p);
  int fail = !(worst_v < 1e-5 && worst_p < 1e-9);
  std::printf("%s\n", fail ? "FAIL" : "ok");
  return fail;
}
