// bake_sky.cc - bake the Prague Sky Model (Wilkie et al. 2021, Vevoda et al.
// 2022; successor of Hosek & Wilkie 2012) into spectral EXRs for spectral_pt.
//
//   bake_sky --dataset PragueSkyModelDatasetGround.dat --out DIR
//            [--elevation 45] [--azimuth 0] [--visibility 50] [--albedo 0.2]
//            [--width 512] [--env-name sky.env]
//
// Writes, in DIR:
//   sky.exr  emissive spectral lat-long (width x width/2), sky radiance without
//            the sun, W sr^-1 m^-2 nm^-1, 81 bands 380..780 nm; below the
//            horizon each column repeats its horizon radiance (the scene is
//            expected to have its own ground)
//   sun.exr  1x1 emissive spectrum: solar radiance after atmospheric
//            transmittance, for the uniform solar disc
//   sky.env  envmap / sun / sun_dir / sun_half_angle, read by spectral_pt
//            (--env-name: spectral_pt picks up <scene>.env next to the OBJ)
//
// Scene axes: Y up, the sun's azimuth 0 points to +Z (due south: a noon sun
// in front of a chart facing +Z). Model axes are Z up: m = (s.z, s.x, s.y).
// Lat-long: u = atan2(d.x, -d.z) / 2pi + 0.5, v = acos(d.y) / pi (row 0 = zenith).
#include <array> // before PragueSkyModel.h, which uses std::array without including it
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "PragueSkyModel.h"
#include "exr.h"

namespace {

constexpr int kBands = 81;
constexpr double kPi = 3.14159265358979323846;
constexpr double kSunHalfAngle = 0.004654793; // PragueSkyModel SUN_RADIUS

PragueSkyModel::Vector3 to_model(double x, double y, double z) {
    return PragueSkyModel::Vector3(z, x, y);
}

bool save(const std::string &path, int w, int h, const std::vector<float> &planes) {
    float wl[kBands];
    for (int b = 0; b < kBands; b++) wl[b] = 380.0f + 5.0f * (float)b;
    exr_image img;
    std::memset(&img, 0, sizeof img);
    if (exr_spectral_setup_emissive(nullptr, w, h, kBands, wl, planes.data(),
                                    "W.m^-2.sr^-1.nm^-1", &img) != EXR_SUCCESS)
        return false;
    bool ok = exr_save_to_file(path.c_str(), &img, EXR_COMPRESSION_ZIP) == EXR_SUCCESS;
    exr_image_free(&img);
    return ok;
}

} // namespace

int main(int argc, char **argv) {
    std::string dataset, out;
    double elev_deg = 45.0, azim_deg = 0.0, visibility = 50.0, albedo = 0.2;
    int width = 512;
    std::string env_name = "sky.env";
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--dataset") dataset = argv[i + 1];
        else if (a == "--out") out = argv[i + 1];
        else if (a == "--elevation") elev_deg = atof(argv[i + 1]);
        else if (a == "--azimuth") azim_deg = atof(argv[i + 1]);
        else if (a == "--visibility") visibility = atof(argv[i + 1]);
        else if (a == "--albedo") albedo = atof(argv[i + 1]);
        else if (a == "--width") width = atoi(argv[i + 1]);
        else if (a == "--env-name") env_name = argv[i + 1];
        else { fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
    }
    if (dataset.empty() || out.empty() || width < 8) {
        fprintf(stderr, "usage: bake_sky --dataset FILE --out DIR [--elevation deg] [--azimuth deg]\n"
                        "                [--visibility km] [--albedo a] [--width px]\n");
        return 2;
    }
    PragueSkyModel model;
    try {
        model.initialize(dataset);
    } catch (const std::exception &e) {
        fprintf(stderr, "%s: %s\n", dataset.c_str(), e.what());
        return 1;
    }
    const PragueSkyModel::AvailableData av = model.getAvailableData();
    /* getAvailableData reports elevations in degrees */
    printf("dataset: elevation %.1f..%.1f deg, visibility %.1f..%.1f km, albedo %.2f..%.2f, "
           "%d channels from %.0f nm (%.0f nm wide)\n",
           av.elevationMin, av.elevationMax, av.visibilityMin,
           av.visibilityMax, av.albedoMin, av.albedoMax, av.channels, av.channelStart,
           av.channelWidth);

    const double el = elev_deg * kPi / 180.0, az = azim_deg * kPi / 180.0;
    const PragueSkyModel::Vector3 origin(0.0, 0.0, 0.0);
    // sun direction in scene axes (inverse of to_model)
    const double mx = cos(az) * cos(el), my = sin(az) * cos(el), mz = sin(el);
    const double sun[3] = {my, mz, mx};

    const int w = width, h = width / 2;
    std::vector<float> sky((size_t)kBands * w * h, 0.0f);
#pragma omp parallel for schedule(dynamic, 4)
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            double theta = kPi * (y + 0.5) / h, phi = 2 * kPi * ((x + 0.5) / w - 0.5);
            double dx = sin(theta) * sin(phi), dy = cos(theta), dz = -sin(theta) * cos(phi);
            if (dy < 1e-3) {
                /* Below the horizon: repeat the radiance just above it, so rays
                 * that pass a finite ground plane's edge see the horizon, not
                 * black. A scene is expected to have its own ground. */
                double r = sqrt((1.0 - 1e-6) / (dx * dx + dz * dz));
                dx *= r; dz *= r; dy = 1e-3;
            }
            PragueSkyModel::Parameters p = model.computeParameters(
                origin, to_model(dx, dy, dz), el, az, visibility, albedo);
            for (int b = 0; b < kBands; b++)
                sky[(size_t)b * w * h + (size_t)y * w + x] =
                    (float)model.skyRadiance(p, 380.0 + 5.0 * b);
        }
    }
    std::vector<float> sunrad(kBands);
    PragueSkyModel::Parameters ps = model.computeParameters(
        origin, to_model(sun[0], sun[1], sun[2]), el, az, visibility, albedo);
    for (int b = 0; b < kBands; b++) sunrad[b] = (float)model.sunRadiance(ps, 380.0 + 5.0 * b);

    if (!save(out + "/sky.exr", w, h, sky) || !save(out + "/sun.exr", 1, 1, sunrad)) {
        fprintf(stderr, "failed to write EXRs to %s\n", out.c_str());
        return 1;
    }
    FILE *f = fopen((out + "/" + env_name).c_str(), "w");
    if (!f) return 1;
    fprintf(f, "# Prague Sky Model: elevation %g deg, azimuth %g deg, visibility %g km, albedo %g\n",
            elev_deg, azim_deg, visibility, albedo);
    fprintf(f, "envmap sky.exr\nsun sun.exr\nsun_dir %.9g %.9g %.9g\nsun_half_angle %.9g\n",
            sun[0], sun[1], sun[2], kSunHalfAngle);
    fclose(f);
    printf("wrote %s/{sky.exr,sun.exr,%s}: sun dir (%.3f %.3f %.3f), sun 550 nm %.4g, "
           "zenith sky 550 nm %.4g\n",
           out.c_str(), env_name.c_str(), sun[0], sun[1], sun[2], sunrad[34],
           sky[(size_t)34 * w * h + (size_t)0 * w + w / 2]);
    return 0;
}
