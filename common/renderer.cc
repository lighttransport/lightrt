// Shared CPU renderer implementation.
#include "common/renderer.hh"
#include "common/sss.hh"
#include "common/sss_render.hh"
#include "common/hair_bsdf.hh"
#include "common/light_hair_spectral.hh"

#include <algorithm>
#include <cmath>
#include <random>

namespace lightrt_common {

// Resolve material for triangle, curve, and point hits.
static const scene::MaterialData& resolveMaterial(const scene::Scene& scene,
                                                  const scene::HitInfo& hit) {
  static const scene::MaterialData kDefaultMat;
  if (hit.instance_id == lightrt::kInvalidIndex) return kDefaultMat;

  const auto& inst = scene.instances[hit.instance_id];
  if (hit.point_id != lightrt::kInvalidIndex &&
      inst.point_mesh_id != lightrt::kInvalidIndex) {
    const auto& pb = scene.point_meshes[inst.point_mesh_id];
    if (hit.point_id < pb.point_material_ids.size()) {
      int32_t mid = pb.point_material_ids[hit.point_id];
      if (mid >= 0 && static_cast<size_t>(mid) < scene.materials.size())
        return scene.materials[static_cast<size_t>(mid)];
    }
    if (pb.default_material_id >= 0 &&
        static_cast<size_t>(pb.default_material_id) < scene.materials.size())
      return scene.materials[static_cast<size_t>(pb.default_material_id)];
    return kDefaultMat;
  }
  if (hit.curve_id != lightrt::kInvalidIndex && inst.curve_mesh_id != lightrt::kInvalidIndex) {
    // Curve hit
    const auto& cb = scene.curve_meshes[inst.curve_mesh_id];
    if (hit.curve_id < cb.curve_material_ids.size()) {
      int32_t mid = cb.curve_material_ids[hit.curve_id];
      if (mid >= 0 && static_cast<size_t>(mid) < scene.materials.size())
        return scene.materials[static_cast<size_t>(mid)];
    }
    if (cb.default_material_id >= 0 &&
        static_cast<size_t>(cb.default_material_id) < scene.materials.size())
      return scene.materials[static_cast<size_t>(cb.default_material_id)];
    return kDefaultMat;
  }

  if (inst.mesh_id != lightrt::kInvalidIndex) {
    const auto& mesh = scene.meshes[inst.mesh_id];
    if (hit.triangle_id < mesh.tri_material_ids.size()) {
      int32_t mat_id = mesh.tri_material_ids[hit.triangle_id];
      if (mat_id >= 0 && static_cast<size_t>(mat_id) < scene.materials.size())
        return scene.materials[static_cast<size_t>(mat_id)];
    }
    if (mesh.default_material_id >= 0 &&
        static_cast<size_t>(mesh.default_material_id) < scene.materials.size())
      return scene.materials[static_cast<size_t>(mesh.default_material_id)];
  }
  return kDefaultMat;
}

// Bilinear image sample with repeat wrap
static lightrt::Vec3 sampleImage(const scene::ImageData& img, float u, float v) {
  u = u - std::floor(u);
  v = v - std::floor(v);
  float fx = u * img.width - 0.5f;
  float fy = v * img.height - 0.5f;
  int x0 = static_cast<int>(std::floor(fx));
  int y0 = static_cast<int>(std::floor(fy));
  float sx = fx - x0;
  float sy = fy - y0;
  auto fetch = [&](int x, int y) -> lightrt::Vec3 {
    x = ((x % img.width) + img.width) % img.width;
    y = ((y % img.height) + img.height) % img.height;
    size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
    return lightrt::Vec3(img.pixels[idx], img.pixels[idx + 1], img.pixels[idx + 2]);
  };
  lightrt::Vec3 c00 = fetch(x0, y0), c10 = fetch(x0 + 1, y0);
  lightrt::Vec3 c01 = fetch(x0, y0 + 1), c11 = fetch(x0 + 1, y0 + 1);
  return (c00 * (1 - sx) + c10 * sx) * (1 - sy) + (c01 * (1 - sx) + c11 * sx) * sy;
}

static float sampleImageChannel(const scene::ImageData& img, float u, float v, int ch) {
  u = u - std::floor(u);
  v = v - std::floor(v);
  float fx = u * img.width - 0.5f;
  float fy = v * img.height - 0.5f;
  int x0 = static_cast<int>(std::floor(fx));
  int y0 = static_cast<int>(std::floor(fy));
  float sx = fx - x0;
  float sy = fy - y0;
  auto fetch = [&](int x, int y) -> float {
    x = ((x % img.width) + img.width) % img.width;
    y = ((y % img.height) + img.height) % img.height;
    return img.pixels[(static_cast<size_t>(y) * img.width + x) * 4 + ch];
  };
  return (fetch(x0, y0) * (1 - sx) + fetch(x0 + 1, y0) * sx) * (1 - sy)
       + (fetch(x0, y0 + 1) * (1 - sx) + fetch(x0 + 1, y0 + 1) * sx) * sy;
}

// Compute TBN-perturbed normal from a normal map texture.
static lightrt::Vec3 applyNormalMap(const scene::Scene& scene,
                                    const scene::HitInfo& hit,
                                    const lightrt::Vec3& N_world,
                                    float tex_u, float tex_v) {
  const auto& inst = scene.instances[hit.instance_id];
  const auto& mesh = scene.meshes[inst.mesh_id];
  const auto& mat_data = resolveMaterial(scene, hit);

  if (mat_data.normal_tex_id < 0 ||
      static_cast<size_t>(mat_data.normal_tex_id) >= scene.images.size())
    return N_world;
  if (mesh.tri_uvs.empty() || hit.triangle_id * 6 + 5 >= mesh.tri_uvs.size())
    return N_world;

  lightrt::Vec3 tn = sampleImage(scene.images[mat_data.normal_tex_id], tex_u, tex_v);
  tn = tn * 2.0f - lightrt::Vec3(1.0f, 1.0f, 1.0f);
  tn = tn.normalize();

  const auto& tris = mesh.bvh.getTriangles();
  const auto& tri = tris[hit.triangle_id];
  lightrt::Vec3 e1 = tri.v1 - tri.v0;
  lightrt::Vec3 e2 = tri.v2 - tri.v0;

  size_t ub = hit.triangle_id * 6;
  float du1 = mesh.tri_uvs[ub + 2] - mesh.tri_uvs[ub + 0];
  float dv1 = mesh.tri_uvs[ub + 3] - mesh.tri_uvs[ub + 1];
  float du2 = mesh.tri_uvs[ub + 4] - mesh.tri_uvs[ub + 0];
  float dv2 = mesh.tri_uvs[ub + 5] - mesh.tri_uvs[ub + 1];

  float det = du1 * dv2 - du2 * dv1;
  if (std::abs(det) < 1e-8f) return N_world;
  float inv_det = 1.0f / det;

  lightrt::Vec3 T_local = (e1 * dv2 - e2 * dv1) * inv_det;
  lightrt::Vec3 T_world = scene::transformNormal(inst.inv_transform, T_local);
  T_world = (T_world - N_world * N_world.dot(T_world)).normalize();
  lightrt::Vec3 B_world = N_world.cross(T_world);

  return (T_world * tn.x + B_world * tn.y + N_world * tn.z).normalize();
}

static scene::MaterialData resolveMaterialTextured(const scene::Scene& scene,
                                                   const scene::HitInfo& hit) {
  scene::MaterialData mat = resolveMaterial(scene, hit);

  const auto& mesh = scene.meshes[scene.instances[hit.instance_id].mesh_id];
  if (mesh.tri_uvs.empty()) return mat;
  if (hit.triangle_id * 6 + 5 >= mesh.tri_uvs.size()) return mat;

  float w = 1.0f - hit.u - hit.v;
  size_t uv_base = hit.triangle_id * 6;
  float tex_u = mesh.tri_uvs[uv_base + 0] * w +
                mesh.tri_uvs[uv_base + 2] * hit.u +
                mesh.tri_uvs[uv_base + 4] * hit.v;
  float tex_v = mesh.tri_uvs[uv_base + 1] * w +
                mesh.tri_uvs[uv_base + 3] * hit.u +
                mesh.tri_uvs[uv_base + 5] * hit.v;

  if (mat.base_color_tex_id >= 0 &&
      static_cast<size_t>(mat.base_color_tex_id) < scene.images.size())
    mat.base_color = sampleImage(scene.images[mat.base_color_tex_id], tex_u, tex_v);
  if (mat.metalness_tex_id >= 0 &&
      static_cast<size_t>(mat.metalness_tex_id) < scene.images.size())
    mat.base_metalness = sampleImageChannel(scene.images[mat.metalness_tex_id], tex_u, tex_v, 0);
  if (mat.roughness_tex_id >= 0 &&
      static_cast<size_t>(mat.roughness_tex_id) < scene.images.size())
    mat.specular_roughness = sampleImageChannel(scene.images[mat.roughness_tex_id], tex_u, tex_v, 0);
  if (mat.emissive_tex_id >= 0 &&
      static_cast<size_t>(mat.emissive_tex_id) < scene.images.size())
    mat.emission_color = sampleImage(scene.images[mat.emissive_tex_id], tex_u, tex_v);
  if (mat.opacity_tex_id >= 0 &&
      static_cast<size_t>(mat.opacity_tex_id) < scene.images.size())
    mat.opacity = sampleImageChannel(scene.images[mat.opacity_tex_id], tex_u, tex_v, 0);

  return mat;
}

// Fiber frame at a curve hit: tangent T and the outward normal N from the centerline (as the primary shading).
static bool curveFrame(const scene::Scene& scene, const scene::HitInfo& hit, const lightrt::Vec3& hit_pos,
                       const lightrt::Vec3& V, float ray_time, lightrt::Vec3& T, lightrt::Vec3& N) {
  if (hit.curve_id == lightrt::kInvalidIndex || hit.instance_id == lightrt::kInvalidIndex) return false;
  const auto& inst = scene.instances[hit.instance_id];
  if (inst.curve_mesh_id == lightrt::kInvalidIndex) return false;
  const lightrt::Curve& curve = scene.curve_meshes[inst.curve_mesh_id].curves[hit.curve_id];
  float xf[12];
  const float* tr = inst.transform;
  if (inst.has_motion && ray_time > 0.0f) {
    scene::lerp3x4(inst.transform, inst.transform_close, std::min(1.0f, ray_time), xf);
    tr = xf;
  }
  const lightrt::Vec3 pos = scene::transformPoint(tr, curve.evaluate(hit.curve_u, ray_time));
  T = scene::transformDir(tr, curve.evaluateTangent(hit.curve_u, ray_time)).normalize();
  lightrt::Vec3 d = hit_pos - pos;
  N = d - T * d.dot(T);
  const float l = N.length();
  if (l < 1e-8f)
    N = (std::abs(T.y) < 0.9f ? T.cross(lightrt::Vec3(0, 1, 0)) : T.cross(lightrt::Vec3(1, 0, 0))).normalize();
  else
    N = N * (1.0f / l);
  if (N.dot(V) < 0.0f) N = N * -1.0f;
  return true;
}

// Environment light reaching the primary hair vertex through a chain of other fibers. The ray (o, d) is the
// primary vertex's hair BSDF sample, already known to be blocked; thr is f / pdf of that sample. At each
// fiber vertex: environment sample with MIS, then a hair BSDF sample that either escapes (environment, MIS)
// or continues. Stops at a non-hair surface or after max_vertices.
template <class RNG>
static lightrt::Vec3 hairIndirect(const scene::Scene& scene, lightrt::Vec3 o, lightrt::Vec3 d, lightrt::Vec3 thr,
                                  uint32_t max_vertices, float ray_time, RNG& rng, uint32_t self_inst,
                                  uint32_t self_curve) {
  using shading::evalEnvmap; using shading::envmapPDF; using shading::misBalance; using shading::sampleEnvmap;
  std::uniform_real_distribution<float> U(0.0f, 1.0f);
  auto d3 = [](const lightrt::Vec3& v) { return hair_chiang::Vec3d{v.x, v.y, v.z}; };
  const float bias = 0.001f;
  lightrt::Vec3 acc(0.0f, 0.0f, 0.0f);
  float pdf_prev = 0.0f;
  for (uint32_t k = 0; k <= max_vertices; ++k) {
    // The hair BSDF already carries the light through its own fiber: skip the fiber the ray leaves.
    lightrt::Ray ray(o + d * bias, d);
    scene::HitInfo hit = scene::traceScene(scene, ray, ray_time);
    for (int skip = 0; skip < 8 && hit.instance_id == self_inst && hit.curve_id == self_curve &&
                       hit.curve_id != lightrt::kInvalidIndex; ++skip) {
      ray = lightrt::Ray(ray.origin + d * (hit.t + bias), d);
      hit = scene::traceScene(scene, ray, ray_time);
    }
    if (hit.instance_id == lightrt::kInvalidIndex) {
      if (k > 0) {   // a continuation escaped: environment with MIS against environment sampling
        const lightrt::Vec3 e = evalEnvmap(scene.envmap, d);
        const float w = misBalance(pdf_prev, envmapPDF(scene.envmap, d));
        acc = acc + lightrt::Vec3(thr.x * e.x, thr.y * e.y, thr.z * e.z) * w;
      }
      break;
    }
    if (k == max_vertices) break;
    const scene::MaterialData& mat = resolveMaterial(scene, hit);
    const lightrt::Vec3 P = ray.origin + d * hit.t, V = d * -1.0f;
    lightrt::Vec3 T, N;
    if (mat.hair_weight <= 0.01f || !curveFrame(scene, hit, P, V, ray_time, T, N)) break;
    const hair::HairParams hp = hair::HairParams::fromMaterial(mat);
    const hair_chiang::Params cp = hair::chiangParams(hp);
    const auto st = hair_chiang::chiangSetup(cp, d3(T), d3(N), d3(V));
    light_hair::Params lp;
    light_hair::Setup lst;
    if (mat.light_hair) {
      lp = *static_cast<const light_hair::Params*>(mat.light_hair);
      lp.base = cp;
      lst = light_hair::setup(lp, d3(T), d3(N), d3(V));
    }
    auto eval = [&](const lightrt::Vec3& L) {
      double f[3];
      if (mat.light_hair) light_hair::evalRGB(lp, d3(T), d3(N), d3(L), d3(V), f);
      else hair_chiang::chiangEval(cp, d3(T), d3(N), d3(L), d3(V), f);
      return lightrt::Vec3(float(f[0]), float(f[1]), float(f[2]));
    };
    auto hpdf = [&](const lightrt::Vec3& L) {
      return float(mat.light_hair ? light_hair::pdf(lp, lst, d3(T), d3(L)) : hair_chiang::chiangPdf(st, d3(T), d3(L)));
    };
    {   // environment sample
      float epdf = 0.0f;
      const lightrt::Vec3 L = sampleEnvmap(scene.envmap, U(rng), U(rng), epdf);
      if (epdf > 1e-8f && !scene::traceSceneAnyHit(scene, lightrt::Ray(P + L * bias, L), hit.instance_id,
                                                   hit.curve_id, ray_time)) {
        const lightrt::Vec3 f = eval(L), e = evalEnvmap(scene.envmap, L);
        const float w = misBalance(epdf, hpdf(L)) / epdf;
        acc = acc + lightrt::Vec3(thr.x * f.x * e.x, thr.y * f.y * e.y, thr.z * f.z * e.z) * w;
      }
    }
    hair_chiang::Vec3d wi;
    double sp = 0.0;
    const double u0 = U(rng), u1 = U(rng), u2 = U(rng), u3 = U(rng);
    if (!(mat.light_hair ? light_hair::sample(lp, lst, d3(T), u0, u1, u2, u3, wi, sp)
                         : hair_chiang::chiangSample(st, d3(T), u0, u1, u2, u3, wi, sp)) || sp <= 1e-8)
      break;
    const lightrt::Vec3 L = lightrt::Vec3(float(wi.x), float(wi.y), float(wi.z)).normalize();
    const lightrt::Vec3 f = eval(L);
    thr = lightrt::Vec3(thr.x * f.x, thr.y * f.y, thr.z * f.z) * (1.0f / float(sp));
    const float q = std::min(0.95f, std::max(thr.x, std::max(thr.y, thr.z)));   // Russian roulette
    if (k >= 2) {
      if (U(rng) >= q) break;
      thr = thr * (1.0f / q);
    }
    pdf_prev = float(sp);
    o = P;
    d = L;
    self_inst = hit.instance_id;
    self_curve = hit.curve_id;
  }
  return acc;
}

void renderFrame(const scene::Scene& scene,
                 const RenderSettings& settings,
                 const CameraView& camera,
                 std::vector<lightrt::RGB8>& image) {
  using namespace scene::shading;
  image.resize(settings.width * settings.height);

  bool has_lights = !scene.lights.empty();
  bool has_envmap = scene.envmap.valid();
  bool use_fallback = !has_lights && !has_envmap;

  lightrt::Vec3 fallback_light_dir = lightrt::Vec3(0.5f, 0.8f, 0.3f).normalize();

  uint32_t total_samples = settings.spp * settings.mblur_samples;
  if (total_samples == 0) total_samples = 1;

  lightrt::TaskSystem::parallelFor(
      0, settings.height,
      [&](uint32_t y_begin, uint32_t y_end) {
    for (uint32_t y = y_begin; y < y_end; ++y) {
      for (uint32_t x = 0; x < settings.width; x++) {
      float r_acc = 0.0f, g_acc = 0.0f, b_acc = 0.0f;

      uint32_t seed = y * settings.width + x;
      std::mt19937 rng(seed ^ 0x9e3779b9u);
      std::uniform_real_distribution<float> dist01(0.0f, 1.0f);

      for (uint32_t s = 0; s < total_samples; s++) {
        float jx = (total_samples > 1) ? dist01(rng) : 0.5f;
        float jy = (total_samples > 1) ? dist01(rng) : 0.5f;
        float u = (2.0f * (x + jx) / settings.width - 1.0f) * camera.half_width;
        float v = (1.0f - 2.0f * (y + jy) / settings.height) * camera.half_height;

        lightrt::Vec3 dir = (camera.direction + camera.right * u + camera.up * v).normalize();
        lightrt::Ray ray(camera.position, dir);

        float ray_time = 0.0f;
        if (settings.mblur_samples > 1) {
          const uint32_t temporal_sample = s % settings.mblur_samples;
          ray_time = (static_cast<float>(temporal_sample) + dist01(rng)) /
                     static_cast<float>(settings.mblur_samples);
        }

        scene::HitInfo hit = scene::traceScene(scene, ray, ray_time);

        lightrt::Vec3 color(0.0f, 0.0f, 0.0f);

        if (hit.instance_id == lightrt::kInvalidIndex) {
          if (has_envmap) {
            color = evalEnvmap(scene.envmap, dir);
          } else {
            color = lightrt::Vec3(0.118f, 0.118f, 0.157f);
          }
        } else {
          const auto& inst = scene.instances[hit.instance_id];
          lightrt::Vec3 N, V = dir * -1.0f;
          lightrt::Vec3 hit_pos = camera.position + dir * hit.t;

          // Gaussian splats carry emitted radiance rather than a surface
          // material. Evaluate their view-dependent SH color directly and
          // composite the peak ray density over the environment/background.
          if (hit.gaussian_id != lightrt::kInvalidIndex &&
              inst.gaussian_mesh_id != lightrt::kInvalidIndex) {
            scene::GaussianRadiance radiance =
                scene::traceGaussianRadiance(scene, ray, ray_time);
            lightrt::Vec3 background = has_envmap
                ? evalEnvmap(scene.envmap, dir)
                : lightrt::Vec3(0.118f, 0.118f, 0.157f);
            color = radiance.color + background * (1.0f - radiance.alpha);
            r_acc += color.x;
            g_acc += color.y;
            b_acc += color.z;
            continue;
          }

          lightrt::Vec3 fiber_T; // tangent (for hair BSDF)
          float bias = 0.001f;
          bool is_curve = (hit.curve_id != lightrt::kInvalidIndex);
          bool is_point = (hit.point_id != lightrt::kInvalidIndex);
          uint32_t hit_prim_id = is_point ? hit.point_id
                                : (is_curve ? hit.curve_id : hit.triangle_id);
          scene::MaterialData mat;

          if (is_point) {
            const scene::PointBLAS& pb = scene.point_meshes[inst.point_mesh_id];
            const lightrt::Sphere& point = pb.points[hit.point_id];
            lightrt::Vec3 local_hit = scene::transformPoint(inst.inv_transform, hit_pos);
            lightrt::Vec3 local_n = (local_hit - point.center).normalize();
            N = scene::transformNormal(inst.inv_transform, local_n).normalize();
            if (N.dot(V) < 0.0f) N = N * -1.0f;
            mat = resolveMaterial(scene, hit);
          } else if (is_curve) {
            // Curve hit — compute normal + tangent from the fiber
            const scene::CurveBLAS& cb = scene.curve_meshes[inst.curve_mesh_id];
            const lightrt::Curve& curve = cb.curves[hit.curve_id];
            float curve_transform[12];
            const float* active_transform = inst.transform;
            if (inst.has_motion && ray_time > 0.0f) {
              scene::lerp3x4(inst.transform, inst.transform_close,
                             std::min(1.0f, ray_time), curve_transform);
              active_transform = curve_transform;
            }
            lightrt::Vec3 pos = scene::transformPoint(
                active_transform, curve.evaluate(hit.curve_u, ray_time));
            fiber_T = scene::transformDir(
                active_transform,
                curve.evaluateTangent(hit.curve_u, ray_time)).normalize();
            // Fiber normal: direction from fiber centerline to hit point
            lightrt::Vec3 to_hit = (hit_pos - pos);
            N = to_hit - fiber_T * to_hit.dot(fiber_T);
            float nlen = N.length();
            if (nlen < 1e-8f) {
              // Fallback: use a vector perpendicular to tangent
              if (std::abs(fiber_T.y) < 0.9f)
                N = fiber_T.cross(lightrt::Vec3(0,1,0)).normalize();
              else
                N = fiber_T.cross(lightrt::Vec3(1,0,0)).normalize();
            } else {
              N = N * (1.0f / nlen);
            }
            // Ensure N points outward (away from incidence)
            if (N.dot(V) < 0.0f) N = N * -1.0f;
            // Resolve material (textured variant not needed for curves yet)
            mat = resolveMaterial(scene, hit);
            if (!curve.colors.empty())
              mat.base_color = curve.colorAt(hit.curve_u, ray_time);
          } else {
            // Triangle hit (existing path)
            const auto& mesh_blas = scene.meshes[inst.mesh_id];
            const auto& tris = mesh_blas.bvh.getTriangles();
            const auto& tri = tris[hit.triangle_id];

            lightrt::Vec3 local_n;
            if (!mesh_blas.tri_normals.empty() && hit.triangle_id * 9 + 8 < mesh_blas.tri_normals.size()) {
              size_t nb = hit.triangle_id * 9;
              float w = 1.0f - hit.u - hit.v;
              local_n = lightrt::Vec3(
                mesh_blas.tri_normals[nb + 0] * w + mesh_blas.tri_normals[nb + 3] * hit.u + mesh_blas.tri_normals[nb + 6] * hit.v,
                mesh_blas.tri_normals[nb + 1] * w + mesh_blas.tri_normals[nb + 4] * hit.u + mesh_blas.tri_normals[nb + 7] * hit.v,
                mesh_blas.tri_normals[nb + 2] * w + mesh_blas.tri_normals[nb + 5] * hit.u + mesh_blas.tri_normals[nb + 8] * hit.v
              ).normalize();
            } else {
              lightrt::Vec3 e1 = tri.v1 - tri.v0;
              lightrt::Vec3 e2 = tri.v2 - tri.v0;
              local_n = e1.cross(e2).normalize();
            }

            N = scene::transformNormal(inst.inv_transform, local_n).normalize();
            if (N.dot(V) < 0.0f) N = N * -1.0f;

            mat = resolveMaterialTextured(scene, hit);

            if (!mesh_blas.tri_uvs.empty() && hit.triangle_id * 6 + 5 < mesh_blas.tri_uvs.size()) {
              float w = 1.0f - hit.u - hit.v;
              size_t ub = hit.triangle_id * 6;
              float tu = mesh_blas.tri_uvs[ub + 0] * w + mesh_blas.tri_uvs[ub + 2] * hit.u + mesh_blas.tri_uvs[ub + 4] * hit.v;
              float tv = mesh_blas.tri_uvs[ub + 1] * w + mesh_blas.tri_uvs[ub + 3] * hit.u + mesh_blas.tri_uvs[ub + 5] * hit.v;
              N = applyNormalMap(scene, hit, N, tu, tv);
              if (N.dot(V) < 0.0f) N = N * -1.0f;
            }
          }

          if (mat.emission_luminance > 0.0f) {
            color = color + mat.emission_color * mat.emission_luminance;
          }

          const float sss_weight = (mat.subsurface_radius > 1e-8f)
                                     ? std::max(0.0f, std::min(1.0f, mat.subsurface_weight))
                                     : 0.0f;
          const float brdf_scale = 1.0f - sss_weight;

          if (use_fallback) {
            float ndl = std::max(0.0f, N.dot(fallback_light_dir));
            lightrt::Ray shadow_ray(hit_pos + N * bias, fallback_light_dir);
            bool in_shadow = scene::traceSceneAnyHit(scene, shadow_ray,
              hit.instance_id, hit_prim_id, ray_time);

            float ambient = 0.15f;
            float diffuse = in_shadow ? 0.0f : ndl * 0.85f;
            float shade = std::min(1.0f, ambient + diffuse);
            color = color + mat.base_color * shade;
          } else {
            constexpr float kTwoPi = 6.28318530718f;
            for (const auto& light : scene.lights) {
              lightrt::Vec3 L;
              float light_dist = 1e20f;
              float geom_factor = 1.0f;

              if (light.type == scene::LightData::Distant) {
                L = light.direction * -1.0f;
              } else if (light.type == scene::LightData::Point) {
                lightrt::Vec3 to_light = light.position - hit_pos;
                light_dist = to_light.length();
                if (light_dist < 1e-6f) continue;
                L = to_light * (1.0f / light_dist);
              } else if (light.type == scene::LightData::Sphere) {
                if (light.radius <= 0.0f) {
                  lightrt::Vec3 to_light = light.position - hit_pos;
                  light_dist = to_light.length();
                  if (light_dist < 1e-6f) continue;
                  L = to_light * (1.0f / light_dist);
                  geom_factor = 1.0f / (light_dist * light_dist);
                } else {
                  float u1 = dist01(rng);
                  float u2 = dist01(rng);
                  float z = 1.0f - 2.0f * u1;
                  float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
                  float phi = kTwoPi * u2;
                  lightrt::Vec3 normal(r * std::cos(phi), r * std::sin(phi), z);
                  lightrt::Vec3 sample_pos = light.position + normal * light.radius;
                  lightrt::Vec3 to_light = sample_pos - hit_pos;
                  light_dist = to_light.length();
                  if (light_dist < 1e-6f) continue;
                  L = to_light * (1.0f / light_dist);
                  float cos_emit = normal.dot(L * -1.0f);
                  if (cos_emit <= 0.0f) continue;
                  float sphere_area = 4.0f * 3.14159265f * light.radius * light.radius;
                  geom_factor = cos_emit * sphere_area / (light_dist * light_dist);
                }
              } else if (light.type == scene::LightData::Rect) {
                float u = dist01(rng) * 2.0f - 1.0f;
                float v = dist01(rng) * 2.0f - 1.0f;
                lightrt::Vec3 sample_pos =
                  light.position
                  + light.rect_axis_u * (u * light.rect_half_width)
                  + light.rect_axis_v * (v * light.rect_half_height);
                lightrt::Vec3 to_light = sample_pos - hit_pos;
                light_dist = to_light.length();
                if (light_dist < 1e-6f) continue;
                L = to_light * (1.0f / light_dist);
                float cos_emit = light.direction.dot(L * -1.0f);
                if (cos_emit <= 0.0f) continue;
                float rect_area = (light.rect_half_width * 2.0f) * (light.rect_half_height * 2.0f);
                geom_factor = cos_emit * rect_area / (light_dist * light_dist);
              } else {
                continue;
              }

              lightrt::Ray shadow_ray(hit_pos + N * bias, L, 0.0f, light_dist - bias);
              if (scene::traceSceneAnyHit(scene, shadow_ray, hit.instance_id,
                                          hit_prim_id, ray_time))
                continue;

              lightrt::Vec3 brdf_ndl;
              if (is_curve && mat.hair_weight > 0.01f) {
                lightrt_common::hair::HairParams hp = lightrt_common::hair::HairParams::fromMaterial(mat);
                if (mat.light_hair) {
                  lightrt_common::light_hair::Params lp = *static_cast<const lightrt_common::light_hair::Params*>(mat.light_hair);
                  lp.base = lightrt_common::hair::chiangParams(hp);
                  auto d3 = [](const lightrt::Vec3& v) { return lightrt_common::hair_chiang::Vec3d{v.x, v.y, v.z}; };
                  double f[3];
                  lightrt_common::light_hair::evalRGB(lp, d3(fiber_T.normalize()), d3(N), d3(L), d3(V), f);
                  brdf_ndl = lightrt::Vec3(float(f[0]), float(f[1]), float(f[2]));
                } else
                brdf_ndl = lightrt_common::hair::evalChiangHair(hp, fiber_T, N, L, V);
              } else {
                brdf_ndl = evalBRDF(N, V, L, mat);
              }
              lightrt::Vec3 light_contribution = light.color;
              if (light.type == scene::LightData::Point) {
                float inv_r2 = 1.0f / (light_dist * light_dist);
                light_contribution = light_contribution * inv_r2;
              } else if (light.type == scene::LightData::Sphere) {
                light_contribution = light_contribution * geom_factor;
              } else if (light.type == scene::LightData::Rect) {
                light_contribution = light_contribution * geom_factor;
              }

              color = color + lightrt::Vec3(
                brdf_ndl.x * light_contribution.x,
                brdf_ndl.y * light_contribution.y,
                brdf_ndl.z * light_contribution.z) * brdf_scale;
            }

            if (has_envmap && is_curve && mat.hair_weight > 0.01f) {
              // MaterialX Chiang hair under the environment: MIS between envmap
              // importance sampling and the matched Chiang sampler. Hair scatters
              // into both hemispheres, so there is no N.L gate; shadow rays are
              // offset along L.
              lightrt_common::hair::HairParams hp = lightrt_common::hair::HairParams::fromMaterial(mat);
              const lightrt_common::hair_chiang::Params cp = lightrt_common::hair::chiangParams(hp);
              auto d3 = [](const lightrt::Vec3& v) {
                return lightrt_common::hair_chiang::Vec3d{v.x, v.y, v.z};
              };
              const lightrt::Vec3 Tn = fiber_T.normalize();
              const auto st = lightrt_common::hair_chiang::chiangSetup(cp, d3(Tn), d3(N), d3(V));
              lightrt_common::light_hair::Params lp;
              lightrt_common::light_hair::Setup lst;
              if (mat.light_hair) {
                lp = *static_cast<const lightrt_common::light_hair::Params*>(mat.light_hair);
                lp.base = cp;
                lst = lightrt_common::light_hair::setup(lp, d3(Tn), d3(N), d3(V));
              }
              auto hpdf_of = [&](const lightrt::Vec3& L) {
                return mat.light_hair ? lightrt_common::light_hair::pdf(lp, lst, d3(Tn), d3(L))
                                      : lightrt_common::hair_chiang::chiangPdf(st, d3(Tn), d3(L));
              };
              auto shade = [&](const lightrt::Vec3& L, float pdf_self, float pdf_other, bool bsdf_sample) {
                lightrt::Ray shadow_ray(hit_pos + L * bias, L);
                if (scene::traceSceneAnyHit(scene, shadow_ray, hit.instance_id, hit_prim_id, ray_time)) {
                  if (bsdf_sample && settings.hair_bounces > 0) {   // blocked by a fiber: hair-to-hair path
                    double f[3];
                    if (mat.light_hair) lightrt_common::light_hair::evalRGB(lp, d3(Tn), d3(N), d3(L), d3(V), f);
                    else lightrt_common::hair_chiang::chiangEval(cp, d3(Tn), d3(N), d3(L), d3(V), f);
                    const lightrt::Vec3 thr(float(f[0] / pdf_self), float(f[1] / pdf_self), float(f[2] / pdf_self));
                    color = color + hairIndirect(scene, hit_pos, L, thr, settings.hair_bounces, ray_time, rng,
                                                         hit.instance_id, is_curve ? hit.curve_id : lightrt::kInvalidIndex) * brdf_scale;
                  }
                  return;
                }
                double f[3];
                if (mat.light_hair) lightrt_common::light_hair::evalRGB(lp, d3(Tn), d3(N), d3(L), d3(V), f);
                else lightrt_common::hair_chiang::chiangEval(cp, d3(Tn), d3(N), d3(L), d3(V), f);
                lightrt::Vec3 env_col = evalEnvmap(scene.envmap, L);
                float w = misBalance(pdf_self, pdf_other) / pdf_self;
                color = color + lightrt::Vec3(float(f[0]) * env_col.x * w,
                                              float(f[1]) * env_col.y * w,
                                              float(f[2]) * env_col.z * w) * brdf_scale;
              };
              {
                float env_pdf = 0.0f;
                lightrt::Vec3 L = sampleEnvmap(scene.envmap, dist01(rng), dist01(rng), env_pdf);
                if (env_pdf > 1e-8f)
                  shade(L, env_pdf, float(hpdf_of(L)), false);
              }
              {
                lightrt_common::hair_chiang::Vec3d wi;
                double hpdf = 0.0;
                const double u0 = dist01(rng), u1 = dist01(rng), u2 = dist01(rng), u3 = dist01(rng);
                if ((mat.light_hair ? lightrt_common::light_hair::sample(lp, lst, d3(Tn), u0, u1, u2, u3, wi, hpdf)
                                    : lightrt_common::hair_chiang::chiangSample(st, d3(Tn), u0, u1, u2, u3, wi, hpdf)) &&
                    hpdf > 1e-8) {
                  lightrt::Vec3 L = lightrt::Vec3(float(wi.x), float(wi.y), float(wi.z)).normalize();
                  shade(L, float(hpdf), envmapPDF(scene.envmap, L), true);
                }
              }
            } else if (has_envmap && mat.base_metalness > 0.5f && mat.specular_roughness < 0.05f) {
              float NdotV = std::max(0.0f, N.dot(V));
              float r0 = ((mat.specular_ior - 1.0f) / (mat.specular_ior + 1.0f));
              r0 = r0 * r0;
              lightrt::Vec3 F0(
                r0 + (mat.base_color.x - r0) * mat.base_metalness,
                r0 + (mat.base_color.y - r0) * mat.base_metalness,
                r0 + (mat.base_color.z - r0) * mat.base_metalness);
              float schlick = std::pow(1.0f - NdotV, 5.0f);
              lightrt::Vec3 F(
                F0.x + (1.0f - F0.x) * schlick,
                F0.y + (1.0f - F0.y) * schlick,
                F0.z + (1.0f - F0.z) * schlick);
              lightrt::Vec3 refl_d = (V * -1.0f + N * (2.0f * NdotV)).normalize();
              lightrt::Ray refl_ray(hit_pos + N * bias, refl_d);
              if (!scene::traceSceneAnyHit(scene, refl_ray, hit.instance_id, hit_prim_id, ray_time)) {
                lightrt::Vec3 env_col = evalEnvmap(scene.envmap, refl_d);
                color.x += F.x * env_col.x * brdf_scale;
                color.y += F.y * env_col.y * brdf_scale;
                color.z += F.z * env_col.z * brdf_scale;
              }
            } else if (has_envmap) {
              float alpha = std::max(0.001f, mat.specular_roughness * mat.specular_roughness);
              lightrt::Vec3 T, B;
              buildONB(N, T, B);

              {
                float env_pdf = 0.0f;
                lightrt::Vec3 L = sampleEnvmap(scene.envmap, dist01(rng), dist01(rng), env_pdf);
                float NdotL = N.dot(L);
                if (NdotL > 0.0f && env_pdf > 1e-8f) {
                  lightrt::Ray shadow_ray(hit_pos + N * bias, L);
                  if (!scene::traceSceneAnyHit(scene, shadow_ray, hit.instance_id,
                                               hit_prim_id, ray_time)) {
                    lightrt::Vec3 brdf_ndl = evalBRDF(N, V, L, mat);
                    lightrt::Vec3 env_col = evalEnvmap(scene.envmap, L);
                    lightrt::Vec3 H = (V + L).normalize();
                    float NdotH = std::max(0.0f, N.dot(H));
                    float VdotH = std::max(0.0f, V.dot(H));
                    float brdf_pdf = pdfGGX(NdotH, VdotH, alpha);
                    float p_spec = (mat.base_metalness >= 0.9f) ? 1.0f : 0.5f;
                    float p_diff = 1.0f - p_spec;
                    float combined_brdf_pdf = p_spec * brdf_pdf + p_diff * NdotL * kInvPi;
                    float w = misBalance(env_pdf, combined_brdf_pdf);
                    lightrt::Vec3 contrib(
                      brdf_ndl.x * env_col.x * w / env_pdf,
                      brdf_ndl.y * env_col.y * w / env_pdf,
                      brdf_ndl.z * env_col.z * w / env_pdf);
                    color = color + contrib * brdf_scale;
                  }
                }
              }

              {
                bool sample_diffuse = (mat.base_metalness < 0.9f) && (dist01(rng) < 0.5f);
                lightrt::Vec3 L;
                if (sample_diffuse) {
                  float r1 = dist01(rng), r2 = dist01(rng);
                  float cos_theta = std::sqrt(1.0f - r1);
                  float sin_theta = std::sqrt(r1);
                  float phi = 2.0f * kPi * r2;
                  lightrt::Vec3 local(sin_theta * std::cos(phi), sin_theta * std::sin(phi), cos_theta);
                  L = toWorld(local, N, T, B);
                } else {
                  lightrt::Vec3 H_local = sampleGGX(dist01(rng), dist01(rng), alpha);
                  lightrt::Vec3 H = toWorld(H_local, N, T, B);
                  L = V * -1.0f + H * (2.0f * V.dot(H));
                  L = L.normalize();
                }

                float NdotL = N.dot(L);
                if (NdotL > 0.0f) {
                  lightrt::Ray shadow_ray(hit_pos + N * bias, L);
                  if (!scene::traceSceneAnyHit(scene, shadow_ray, hit.instance_id,
                                               hit_prim_id, ray_time)) {
                    lightrt::Vec3 brdf_ndl = evalBRDF(N, V, L, mat);
                    lightrt::Vec3 env_col = evalEnvmap(scene.envmap, L);
                    lightrt::Vec3 H = (V + L).normalize();
                    float NdotH = std::max(0.0f, N.dot(H));
                    float VdotH = std::max(0.0f, V.dot(H));
                    float brdf_pdf = pdfGGX(NdotH, VdotH, alpha);
                    float p_spec = (mat.base_metalness >= 0.9f) ? 1.0f : 0.5f;
                    float p_diff = 1.0f - p_spec;
                    float combined_brdf_pdf = p_spec * brdf_pdf + p_diff * NdotL * kInvPi;
                    float env_pdf = envmapPDF(scene.envmap, L);
                    float w = misBalance(combined_brdf_pdf, env_pdf);
                    if (combined_brdf_pdf > 1e-8f) {
                      lightrt::Vec3 contrib(
                        brdf_ndl.x * env_col.x * w / combined_brdf_pdf,
                        brdf_ndl.y * env_col.y * w / combined_brdf_pdf,
                        brdf_ndl.z * env_col.z * w / combined_brdf_pdf);
                      color = color + contrib * brdf_scale;
                    }
                  }
                }
              }
            }

            if (sss_weight > 1e-4f) {
              sss_render::SSSResult sss_r = sss_render::randomWalkSSS(scene, hit_pos, N,
                                              hit.instance_id, mat, rng, dist01);
              if (sss_r.success) {
                const lightrt::Vec3& eN = sss_r.exit_normal;
                const lightrt::Vec3& eP = sss_r.exit_pos;
                const lightrt::Vec3& tp = sss_r.throughput;

                constexpr float kTwoPi = 6.28318530718f;
                for (const auto& light : scene.lights) {
                  lightrt::Vec3 Lex;
                  float ld = 1e20f;
                  float sss_geom = 1.0f;
                  if (light.type == scene::LightData::Distant) {
                    Lex = light.direction * -1.0f;
                  } else if (light.type == scene::LightData::Point) {
                    lightrt::Vec3 tl = light.position - eP;
                    ld = tl.length();
                    if (ld < 1e-6f) continue;
                    Lex = tl * (1.0f / ld);
                  } else if (light.type == scene::LightData::Sphere) {
                    if (light.radius <= 0.0f) {
                      lightrt::Vec3 tl = light.position - eP;
                      ld = tl.length();
                      if (ld < 1e-6f) continue;
                      Lex = tl * (1.0f / ld);
                      sss_geom = 1.0f / (ld * ld);
                    } else {
                      float u1 = dist01(rng);
                      float u2 = dist01(rng);
                      float z = 1.0f - 2.0f * u1;
                      float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
                      float phi = kTwoPi * u2;
                      lightrt::Vec3 normal(r * std::cos(phi), r * std::sin(phi), z);
                      lightrt::Vec3 sp = light.position + normal * light.radius;
                      lightrt::Vec3 tl = sp - eP;
                      ld = tl.length();
                      if (ld < 1e-6f) continue;
                      Lex = tl * (1.0f / ld);
                      float cos_emit = normal.dot(Lex * -1.0f);
                      if (cos_emit <= 0.0f) continue;
                      float sphere_area = 4.0f * 3.14159265f * light.radius * light.radius;
                      sss_geom = cos_emit * sphere_area / (ld * ld);
                    }
                  } else if (light.type == scene::LightData::Rect) {
                    float u = dist01(rng) * 2.0f - 1.0f;
                    float v = dist01(rng) * 2.0f - 1.0f;
                    lightrt::Vec3 sp = light.position
                      + light.rect_axis_u * (u * light.rect_half_width)
                      + light.rect_axis_v * (v * light.rect_half_height);
                    lightrt::Vec3 tl = sp - eP;
                    ld = tl.length();
                    if (ld < 1e-6f) continue;
                    Lex = tl * (1.0f / ld);
                    float cos_emit = light.direction.dot(Lex * -1.0f);
                    if (cos_emit <= 0.0f) continue;
                    float rect_area = (light.rect_half_width * 2.0f) *
                                      (light.rect_half_height * 2.0f);
                    sss_geom = cos_emit * rect_area / (ld * ld);
                  } else {
                    continue;
                  }

                  float NdotL_ex = std::max(0.0f, eN.dot(Lex));
                  if (NdotL_ex <= 0.0f) continue;

                  lightrt::Ray sh(eP + eN * bias, Lex, 0.0f, ld - bias);
                  if (scene::traceSceneAnyHit(scene, sh,
                        sss_r.exit_instance_id, sss_r.exit_triangle_id,
                        ray_time)) continue;

                  lightrt::Vec3 lc = light.color;
                  if (light.type == scene::LightData::Point)
                    lc = lc * (1.0f / (ld * ld));
                  else if (light.type == scene::LightData::Sphere)
                    lc = lc * sss_geom;
                  else if (light.type == scene::LightData::Rect)
                    lc = lc * sss_geom;

                  float lambert = NdotL_ex * kInvPi;
                  color = color + lightrt::Vec3(
                    lc.x * mat.base_color.x * lambert * tp.x,
                    lc.y * mat.base_color.y * lambert * tp.y,
                    lc.z * mat.base_color.z * lambert * tp.z) * sss_weight;
                }

                if (has_envmap) {
                  float env_pdf = 0.0f;
                  lightrt::Vec3 Lex = sampleEnvmap(scene.envmap,
                                                    dist01(rng), dist01(rng),
                                                    env_pdf);
                  float NdotL_ex = std::max(0.0f, eN.dot(Lex));
                  if (NdotL_ex > 0.0f && env_pdf > 1e-8f) {
                    lightrt::Ray sh(eP + eN * bias, Lex);
                    if (!scene::traceSceneAnyHit(scene, sh,
                          sss_r.exit_instance_id, sss_r.exit_triangle_id,
                          ray_time)) {
                      lightrt::Vec3 env_col = evalEnvmap(scene.envmap, Lex);
                      float lambert = NdotL_ex * kInvPi;
                      float lam_pdf = NdotL_ex * kInvPi;
                      float wm = misBalance(env_pdf, lam_pdf);
                      color = color + lightrt::Vec3(
                        env_col.x * mat.base_color.x * lambert * tp.x * wm / env_pdf,
                        env_col.y * mat.base_color.y * lambert * tp.y * wm / env_pdf,
                        env_col.z * mat.base_color.z * lambert * tp.z * wm / env_pdf) * sss_weight;
                    }
                  }

                  {
                    lightrt::Vec3 eT, eB;
                    buildONB(eN, eT, eB);
                    float r1 = dist01(rng), r2 = dist01(rng);
                    float cos_t = std::sqrt(1.0f - r1);
                    float sin_t = std::sqrt(r1);
                    float phi = 2.0f * kPi * r2;
                    lightrt::Vec3 local(sin_t * std::cos(phi), sin_t * std::sin(phi), cos_t);
                    lightrt::Vec3 Lex2 = toWorld(local, eN, eT, eB);
                    float NdotL2 = std::max(0.0f, eN.dot(Lex2));
                    if (NdotL2 > 0.0f) {
                      lightrt::Ray sh2(eP + eN * bias, Lex2);
                      if (!scene::traceSceneAnyHit(scene, sh2,
                            sss_r.exit_instance_id, sss_r.exit_triangle_id,
                            ray_time)) {
                        lightrt::Vec3 env_col2 = evalEnvmap(scene.envmap, Lex2);
                        float lam_pdf2 = NdotL2 * kInvPi;
                        float env_pdf2 = envmapPDF(scene.envmap, Lex2);
                        float wm2 = misBalance(lam_pdf2, env_pdf2);
                        if (lam_pdf2 > 1e-8f) {
                          float lambert2 = NdotL2 * kInvPi;
                          color = color + lightrt::Vec3(
                            env_col2.x * mat.base_color.x * lambert2 * tp.x * wm2 / lam_pdf2,
                            env_col2.y * mat.base_color.y * lambert2 * tp.y * wm2 / lam_pdf2,
                            env_col2.z * mat.base_color.z * lambert2 * tp.z * wm2 / lam_pdf2) * sss_weight;
                        }
                      }
                    }
                  }
                }
              }
            }

            if (mat.transmission_weight > 0.01f) {
              float NdotV_raw = N.dot(V);
              bool inside = NdotV_raw < 0.0f;
              lightrt::Vec3 fN = inside ? N * -1.0f : N;
              float cos_i = std::max(0.0f, fN.dot(V));

              float ior = mat.specular_ior > 1.0f ? mat.specular_ior : 1.5f;
              float eta = inside ? ior : (1.0f / ior);
              float r0 = (ior - 1.0f) / (ior + 1.0f);
              r0 = r0 * r0;
              float fresnel = r0 + (1.0f - r0) * std::pow(1.0f - cos_i, 5.0f);

              lightrt::Vec3 trans_col(0.0f, 0.0f, 0.0f);
              if (dist01(rng) < fresnel) {
                lightrt::Vec3 refl_d = (V * -1.0f + fN * (2.0f * cos_i)).normalize();
                lightrt::Ray refl_ray(hit_pos + fN * bias, refl_d);
                scene::HitInfo rh = scene::traceScene(scene, refl_ray, ray_time);
                if (rh.instance_id != lightrt::kInvalidIndex) {
                  trans_col = (rh.triangle_id != lightrt::kInvalidIndex)
                                  ? resolveMaterialTextured(scene, rh).base_color
                                  : resolveMaterial(scene, rh).base_color;
                } else if (has_envmap) {
                  trans_col = evalEnvmap(scene.envmap, refl_d);
                } else {
                  trans_col = lightrt::Vec3(0.118f, 0.118f, 0.157f);
                }
              } else {
                float sin2t = eta * eta * (1.0f - cos_i * cos_i);
                if (sin2t > 1.0f) {
                  lightrt::Vec3 refl_d = (V * -1.0f + fN * (2.0f * cos_i)).normalize();
                  if (has_envmap) trans_col = evalEnvmap(scene.envmap, refl_d);
                  else trans_col = lightrt::Vec3(0.118f, 0.118f, 0.157f);
                } else {
                  float cos_t = std::sqrt(1.0f - sin2t);
                  lightrt::Vec3 refr_d = (V * -1.0f) * eta + fN * (eta * cos_i - cos_t);
                  refr_d = refr_d.normalize();
                  lightrt::Ray refr_ray(hit_pos - fN * bias, refr_d);
                  scene::HitInfo rh = scene::traceScene(scene, refr_ray, ray_time);
                  if (rh.instance_id != lightrt::kInvalidIndex) {
                    trans_col = (rh.triangle_id != lightrt::kInvalidIndex)
                                    ? resolveMaterialTextured(scene, rh).base_color
                                    : resolveMaterial(scene, rh).base_color;
                  } else if (has_envmap) {
                    trans_col = evalEnvmap(scene.envmap, refr_d);
                  } else {
                    trans_col = lightrt::Vec3(0.118f, 0.118f, 0.157f);
                  }
                }
              }
              trans_col.x *= mat.transmission_color.x;
              trans_col.y *= mat.transmission_color.y;
              trans_col.z *= mat.transmission_color.z;
              color.x = color.x * (1.0f - mat.transmission_weight) + trans_col.x * mat.transmission_weight;
              color.y = color.y * (1.0f - mat.transmission_weight) + trans_col.y * mat.transmission_weight;
              color.z = color.z * (1.0f - mat.transmission_weight) + trans_col.z * mat.transmission_weight;
            }
          }
        }

        r_acc += color.x;
        g_acc += color.y;
        b_acc += color.z;
      }

      float inv_s = 1.0f / static_cast<float>(total_samples);
      float r = r_acc * inv_s;
      float g = g_acc * inv_s;
      float b = b_acc * inv_s;

      r = r / (r + 1.0f);
      g = g / (g + 1.0f);
      b = b / (b + 1.0f);

      r = std::pow(std::max(0.0f, r), 1.0f / 2.2f);
      g = std::pow(std::max(0.0f, g), 1.0f / 2.2f);
      b = std::pow(std::max(0.0f, b), 1.0f / 2.2f);

      uint8_t cr = static_cast<uint8_t>(std::min(255.0f, r * 255.0f));
      uint8_t cg = static_cast<uint8_t>(std::min(255.0f, g * 255.0f));
      uint8_t cb = static_cast<uint8_t>(std::min(255.0f, b * 255.0f));
      image[y * settings.width + x] = lightrt::RGB8(cr, cg, cb);
    }
    }
  }, 1);
}

} // namespace lightrt_common
