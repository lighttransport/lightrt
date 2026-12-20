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
- Wavefront: per bounce, a closest-hit batch, a shading pass, a shadow-ray
  batch and a resolve pass. One path per pixel per pass, so accumulation needs
  no atomics, and a counter-based RNG gives every backend the same paths.

The shading kernels are written once in `spt_kernel.h` (C11, also compiled
by nvcc) and ported line for line to GLSL in `vk/spt_shade.comp`; keep the two
in step.

Backends (`--backend`):

| Backend | Shading | Traversal | Build |
| --- | --- | --- | --- |
| `cpu`        | host (OpenMP) | `lrt_tri_intersect1N` / `occluded1N` | default |
| `cuda`       | CUDA (`spt_cuda.cu`) | `lrt_cuda_scene_{trace,occluded}_device` | `make CUDA=1` |
| `vk`         | Vulkan (`vk/spt_shade.comp`) | LightRT `trace_bvh.comp` on the same buffers | `make VK=1` |
| `cuda-trace` | host | `lrt_cuda_scene_trace` (resident scene) | `make CUDA=1` |
| `vk-trace`   | host | `lrt_vk_trace_scene` (re-uploads the BVH per batch, slow) | `make VK=1` |

With `cuda` and `vk` the path state, rays, hits and accumulators stay in
device memory for the whole render (device-local on Vulkan); only the final
accumulators are read back. `spt_vk.c` includes `lightrt_c_vk.c`, as LightRT's
own Vulkan tests do, to use its buffer and pipeline helpers and its
`trace_bvh` pipeline. The whole render (per pass, raygen plus four dispatches
per bounce, separated by compute barriers) is one command buffer and one
submit. On a GPU that also drives a display, a long render can exceed the
driver's watchdog; render fewer samples per run there.
The SPIR-V is committed (`vk/spt_shade.spv.h`); after editing the shader run
`vk/compile.sh` (needs `glslc`).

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
2. `--diff`: CPU against each GPU backend at the same seed. On an RTX 3070
   (ColorChecker area-light scene, 640×400, 16 spp, depth 8):

   | Backend | Time | rel RMSE vs CPU | Pixels differing > 1e-3 |
   | --- | --- | --- | --- |
   | `cpu` (4 threads) | 2.1 s | – | – |
   | `cuda` | 1.3 s | 3.2e-9 | 0 |
   | `vk` | 1.0 s | 2.2e-3 | 28 of 256 000 |

   CUDA shading is built with `--fmad=false` and matches the host up to float
   summation order. Vulkan differs where the GPU's `sin`/`cos`/`sqrt` move a
   bounce direction enough to change a hit. All three give the same 1.2 %
   worst patch on the uniform-light check at 64 spp.

## Vulkan validation

`vk` and `vk-trace` run clean under the Khronos validation layer (1.4.341)
with core and synchronization validation:

```bash
VK_LOADER_LAYERS_ENABLE='*validation' \
VK_KHRONOS_VALIDATION_VALIDATE_SYNC=1 \
VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=1 \
./build-cuda-vk/spectral_pt scene.obj --backend vk
```

The last setting is required: without it, synchronization validation does not
model the buffers a compute shader reads and writes through descriptors, and a
build with every barrier between dispatches removed reports nothing. With it,
that build reports 20 hazards (read-after-write and write-after-read) and the
real one none.

One gap remains: this layer version reports no hazard between two consecutive
dispatches of the same pipeline, not even a write-after-write. The barrier
between passes (resolve, then the next pass's raygen, both `spt_shade`) is
therefore not checked by validation; it is needed because raygen overwrites
the path state that resolve reads.
