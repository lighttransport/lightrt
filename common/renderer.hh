// Shared CPU renderer for CLI and viewer.
#pragma once

#include "common/scene.hh"
#include "lightrt.hh"

#include <cstdint>
#include <vector>

namespace lightrt_common {

struct RenderSettings {
  uint32_t width = 800;
  uint32_t height = 600;
  uint32_t spp = 1;
  uint32_t mblur_samples = 1;
  // Hair-to-hair indirect bounces under the environment map (0: direct light only, as before). A hair
  // BSDF sample blocked by another fiber continues through it with the same hair BSDF, environment
  // sampling and MIS, up to this many fiber vertices.
  uint32_t hair_bounces = 0;
};

struct CameraView {
  lightrt::Vec3 position;
  lightrt::Vec3 direction;
  lightrt::Vec3 right;
  lightrt::Vec3 up;
  float half_width = 1.0f;
  float half_height = 1.0f;
};

void renderFrame(const scene::Scene& scene,
                 const RenderSettings& settings,
                 const CameraView& camera,
                 std::vector<lightrt::RGB8>& image);

} // namespace lightrt_common
