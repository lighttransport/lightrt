# spectral_pt — spectral path tracing of OBJ/MTL/EXR scenes

A small spectral path tracer for scenes made of `.obj` + `.mtl` + spectral
`.exr` files only (no USD, no MaterialX graph evaluation). Materials use the
spectral MTL extension of tinyobjloader
([`doc/spectral-mtl.md`](https://github.com/tinyobjloader/tinyobjloader)):

```
newmtl patch_13_BL
Kd 0.068 0.132 0.396                 # RGB fallback for classic readers
map_Kd_spectral colorchecker/13.BL.exr

newmtl lamp
Ke 1 1 1
Ke_spectral 380 5 0.43 0.45 ...      # spectral radiance, W sr^-1 m^-2 nm^-1
Ke_spectral_scale 10
```

## Integrator

- Hero-wavelength sampling: 4 wavelengths per path, uniform on 380–780 nm.
- Lambertian reflectors (two-sided), one-sided Lambertian emitters.
- Next-event estimation on emissive triangles (chosen by area × mean radiance)
  with power-heuristic MIS against BSDF sampling; Russian roulette from depth 3.
- Wavefront: each bounce sends one batch of closest-hit rays and one batch of
  shadow rays to a ray-query backend. Shading runs on the host and uses a
  counter-based RNG, so every backend renders the same paths.

Backends (`--backend`):

| Backend | Traversal | Notes |
| --- | --- | --- |
| `cpu`  | `lrt_tri_intersect1N` / `occluded1N`, OpenMP | default |
| `cuda` | `lrt_cuda_scene_trace` / `occluded`, resident scene | `make CUDA=1` |
| `vk`   | `lrt_vk_trace_scene` | `make VK=1`; re-uploads the BVH per batch (slow) |

Shading on the GPU (a CUDA / Vulkan shading kernel) is not done yet.

Outputs: `<prefix>.exr`, an emissive spectral EXR (80 bands of 5 nm centred at
382.5…777.5 nm, mean spectral radiance per band), and `<prefix>.ppm`
(CIE 1931 2° → linear sRGB, `--exposure`, sRGB OETF; a flat spectral radiance
of 1 maps to Y = 1).

## Build

```bash
(cd ../mtlxrender && ./vendor_deps.sh)   # tinyexr v3 sources (or set TINYEXR=)
make                                      # CPU          -> build/spectral_pt
make CUDA=1 VK=1                          # + CUDA, Vulkan -> build-cuda-vk/spectral_pt
```

`TINYOBJ` defaults to a sibling tinyobjloader checkout (`../../../tinyobjloader`)
and must contain `src/tobj_spectral.c`. `CUDA_ARCH` defaults to `sm_86`.

## ColorChecker scene

`scripts/make_colorchecker_scene.py` writes the 24 patches (0.9 m squares, 1 m
pitch) on a black frame in front of a grey backdrop, lit by a 3 m × 3 m area
light carrying a CIE illuminant, plus a `.cam` file:

```bash
python3 scripts/make_colorchecker_scene.py --tinyexr $TINYEXR_DIR \
    --physlight $PHYSLIGHT_DIR --out build/colorchecker --illuminant D65
./build/spectral_pt build/colorchecker/colorchecker.obj --spp 64 --out cc
```

- Patch reflectances: the 1 × 1 spectral EXRs of tinyexr's
  `data/colorchecker_spectral/` (401 bands, 380–780 nm), copied next to the `.mtl`.
- Illuminant (`--illuminant`): `D65` (from the CIE D-series components),
  `FL1`…`FL12` or `LED-B1`…`LED-V2`, from the CIE tables in
  lightusd-assets `physlight/` (CC BY-SA 4.0), peak-normalized and written inline
  as `Ke_spectral`. Generated scenes are not committed.

## Checks

`TINYEXR_DIR=... PHYSLIGHT_DIR=... ./run_checks.sh build-cuda-vk`:

1. `--check-uniform`: with `--uniform-light` the emitter fills the hemisphere
   above the chart, so each patch must reflect L = ρ(λ)·Lₑ(λ). The check
   compares the mean rendered band radiance over each patch's interior pixels
   with that prediction (pass: relative RMS < 2 % for all 24 patches). At 64 spp
   the worst patch is 1.2 %, at 256 spp 0.6 %: the error is Monte Carlo noise.
2. `--diff`: CPU against CUDA and Vulkan at the same seed. On an RTX 3070,
   CUDA is bit-identical to the CPU; Vulkan differs on 2 of 256 000 pixels
   (relative RMSE 3.4e-4), where fp32 traversal flips a hit at an edge.
