# spectral_pt — spectral path tracing of OBJ/MTL/EXR scenes

A small spectral path tracer for scenes made of `.obj` + `.mtl` + spectral
`.exr` files, or of an OBJ/glTF mesh and a MaterialX document (see
[MaterialX graphs](#materialx-graphs)). MTL materials use the spectral extension of tinyobjloader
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
`trace_bvh` pipeline. Each submit holds at most 64 iterations (four dispatches
each, separated by compute barriers), and fewer for large images with LightBSDF
surfaces, to stay clear of the driver's watchdog.
The SPIR-V is committed; after editing a shader run `vk/compile.sh` (needs
`glslc`). `vk/spt_shade.comp` is compiled into six shaders: three for camera paths and
the same three (`spt_light*`) for the particles of `--caustics`. Each hit is
shaded by one of the three: `spt_shade` (starting and ending paths, sky, skin and
Lambertian surfaces), `spt_shade_lb` (opaque LightBSDF surfaces) and
`spt_shade_glass` (glass, hair and the other lobes). A scene runs only those it
needs. `vk/spt_light.glsl` is the port of `spt_light.h`.

Roulette draws are multiples of 2⁻²⁴. A path survives when the draw is
strictly below q. CPU, CUDA and Vulkan divide surviving throughput by
ceil(q × 2²⁴) / 2²⁴, the fraction of draws that survive. This can change
later path weights and decisions even with thin films disabled.

Camera samples and light splats use half-open 5 nm bands. The last band
includes 780 nm because rounding can put the highest draw on that endpoint.
In three-lane packets, adding a rounded third can reach one just before
the ideal wrap. The camera, view and particle samplers keep those draws
at 780 nm. This affects grid index 11,184,810 in lane 1 and 5,592,405
in lane 2 (zero-based). The next draw in each lane wraps to 380 nm.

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

CMake builds the same targets (`spectral_pt`, `skin_mtl`, `skin_maps`, and
`bake_sky` when the sky sources are fetched), with the same flags:

```bash
cmake -S . -B build-cmake -DSPT_CUDA=ON -DSPT_VK=ON && cmake --build build-cmake -j
# or from the LightRT root, with the backends LightRT builds:
cmake -S ../.. -B build -DLIGHTRT_BUILD_SPECTRAL_PT=ON [-DLIGHTRT_BUILD_CUDA=ON -DLIGHTRT_BUILD_VK=ON]
```

`SPT_TINYOBJ_DIR` and `SPT_TINYEXR_DIR` default as above, and
`CMAKE_CUDA_ARCHITECTURES` defaults to 86. The CMake build renders
bit-identically to the Makefile build on CPU, CUDA and Vulkan, and
`run_checks.sh build-cmake` passes.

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

## Sun and sky (Prague Sky Model)

The sky is the Prague Sky Model (Wilkie et al. 2021, "A fitted radiance and
attenuation model for realistic atmospheres"; Vevoda et al. 2022), the
successor of Hošek & Wilkie 2012, "An analytic model for full spectral
sky-dome radiance". Code and dataset are Apache-2.0
([code](https://github.com/PetrVevoda/pragueskymodel),
[dataset](https://zenodo.org/records/19140728)); `sky/fetch_prague.sh` puts the
sources and the 103 MB ground-level dataset in `sky/deps/` (git-ignored).

`sky/bake_sky` evaluates the model once, offline, into the same file types as
the rest of the scene:

- `sky.exr`: emissive spectral lat-long (sky radiance without the sun);
  below the horizon each column repeats its horizon value,
- `sun.exr`: 1×1 emissive spectrum, solar radiance after atmospheric
  transmittance, for a uniform disc of half-angle 0.2667°,
- `<name>.env`: `envmap`, `env_constant <spectrum>`, `sun`,
  `sun_constant <spectrum>` (an inline sun radiance), `sun_dir`,
  `sun_half_angle`. spectral_pt
  reads `<scene>.env` next to the OBJ, or `--env file`.

Rays that escape add the sky radiance. Next-event estimation samples the sun
(a uniform cone), a lat-long sky map (a texel CDF weighted by mean radiance
times solid angle), or an area light by power, splitting the strategy
probability equally among the available ones. A 1x1 constant sky has no CDF
and is sampled only by BSDF rays. The ground dataset has 11 channels of 40 nm
(320–760 nm); the model interpolates them to the 5 nm grid.

```bash
sky/fetch_prague.sh && make sky
python3 scripts/make_colorchecker_scene.py --tinyexr $TINYEXR_DIR \
    --physlight $PHYSLIGHT_DIR --out build/sunsky --sunsky --mesh dragon.obj
./build/bake_sky --dataset sky/deps/PragueSkyModelDatasetGround.dat \
    --out build/sunsky --elevation 45 --azimuth 60 --visibility 50 --albedo 0.2 \
    --env-name colorchecker.env
./build/spectral_pt build/sunsky/colorchecker.obj --spp 64 --auto-exposure
```

`--sunsky` drops the lamp and backdrop, adds a 400 m × 400 m ground plane
(albedo 0.2, the value given to the sky model) and a camera pitched 30° down at
the chart, with the horizon at the top of its 60° field of view. Azimuth 0 puts the sun due south (+Z, behind the camera), where the
dragon hides its own shadow; azimuth 60 swings it 60° towards +X, so the
shadows of the dragon and the chart fall to the left.

A side view with a large dragon beside the chart, its shadow clear of the
patches (each patch within 0.7 % of the same view without the dragon; the
rest is skylight the dragon blocks):

```bash
python3 scripts/make_colorchecker_scene.py --tinyexr $TINYEXR_DIR \
    --physlight $PHYSLIGHT_DIR --out build/side --sunsky --mesh dragon.obj \
    --mesh-height 8.8 --mesh-rotate-y 90 --mesh-beside --pitch 20
./build/bake_sky --dataset sky/deps/PragueSkyModelDatasetGround.dat \
    --out build/side --elevation 45 --azimuth 45 --env-name colorchecker.env
./build/spectral_pt build/side/colorchecker.obj --w 1280 --h 720 --spp 256 \
    --auto-exposure
```

## Skin colour from the scan's colour map

`make skin` also builds `build/skin_maps`. Given `--albedo-map
skin/deps/Map-COL.jpg`, the generator resamples the map to 512x512 (set with
`--map-size`) and runs `skin_maps` on it:

```sh
python3 scripts/make_skin_scene.py --out /tmp/headm --albedo-map skin/deps/Map-COL.jpg
build/spectral_pt /tmp/headm/skin.obj --backend vk --depth 4096 --auto-exposure
```

How the colour becomes spectra (details in `skin/skin_maps.c`):

- **Fit:** each texel's linear colour is matched under D65 to the skin
  model's closed-form albedo (`../mtlxrender/skin.h`). The search runs over
  melanin 0.002-0.4 and blood 0.002-0.08 and picks the nearest match in log
  RGB. On this map the mean error is 0.057 in log RGB, about 6%.
- **Medium:** one homogeneous dermis for the whole head. Its blood fraction is
  the 1st percentile of the fitted values (`--blood-pct`, default 1).
- **Per-texel boundary layer:** the texel's melanin sets the epidermal
  transmittance, and its blood scales that transmittance by the change in the
  dermal reflectance, split over the two crossings. Both go into reflective
  spectral EXRs (`skin_bt.exr`, `skin_br.exr`). The material names them with
  `map_sss_boundary_transmittance_spectral` and
  `map_sss_boundary_reflectance_spectral`, looked up by the face's `vt`.
- **Exactness:** for a flat slab, under the closed form's own assumptions,
  each texel reflects exactly its fitted albedo.
- **Fine detail:** light spreads under the skin before it leaves, about
  1/σtr: 0.2–0.5 mm in blue and green, 2 mm in red. Light leaving under a dark
  detail narrower than that (a brow, stubble) entered partly through the
  bright skin around it, so splitting the attenuation evenly over the two
  crossings makes such details too faint, mainly in red. `make_skin_scene.py`
  therefore passes `--texel-mm` (the texel's size on the scaled scan, 1.55 mm
  at 512²) to `skin_maps`, which solves bt·(K∗bt) = R per wavelength. Here R
  is the attenuation wanted for the texel, and K mixes a delta (weight
  `--kernel-local`, 0.5) with a Gaussian of width 1/σtr. Smooth regions keep
  the even split, and fine detail gets more contrast. Check 11 calibrates and
  tests this; `--no-detail` turns it off.
- **Clipping:** blood below the medium's would need a transmittance above 1,
  which is clipped at 1. With the medium at the 1st percentile this affects
  0.3% of the texels; it was 2.6% at the 10th percentile.

`skin_maps --inline` also prints the first texel's boundary spectra as inline
`sss_boundary_transmittance_spectral` / `sss_boundary_reflectance_spectral`
lines, the exact equivalent of the map for a constant input. `make_skin_scene.py
--check-map` writes an 8×8 varying boundary map scene (`mapped/`) with four
slabs, and an identical scene whose four materials carry the inline spectra of
the four sampled texels (`inline/`). Both runs fix `--blood-ref 0.02` so the
medium and boundary spectra are identical. It also writes a diffuse quad whose
face interpolates UVs across the whole texture (`uv_mapped/`) and the same quad
split into per-texel materials (`uv_inline/`).

The scan splits its UVs at seams, so the generator keeps one UV per triangle
corner and subdivides them linearly. A dark line where the neck's UV island
ends is the map's own background showing through.

## LightBSDF surfaces

A material with any `lb_*` key is a spectral LightBSDF
(`../mtlxrender/lightbsdf_spectral.h`, with the diffraction lobes of
`lightbsdf_wave.h`) on every backend. Its base colour is the material's `Kd`
spectrum or map; the other parameters are constants or
[maps](#materialx-graphs):

| Key | Default | Meaning |
|---|---|---|
| `lb_metalness`, `lb_roughness`, `lb_specular`, `lb_ior` | 0, 0.3, 1, 1.5 | base and its dielectric highlight |
| `lb_coat`, `lb_coat_roughness`, `lb_coat_ior` | 0, 0, 1.6 | clear coat |
| `lb_ior_sellmeier`, `lb_coat_ior_sellmeier` | off | dispersion: B1 B2 B3 C1 C2 C3 (µm²) |
| `lb_wave`, `lb_wave_height`, `lb_wave_length` | 0, 27, 1000 | diffraction of an uncoated pure metal: weight, RMS height and correlation length (nm) |
| `lb_coat_wave`, `lb_coat_wave_height`, `lb_coat_wave_length` | 0, 20, 1000 | the same for a coat on a non-metal |
| `lb_wave_length_v`, `lb_coat_wave_length_v` | 0 | [brushed](#brushed-metal) surfaces: correlation length across the first one; 0 means equal |
| `lb_wave_rotation` | 0 | turns the brushing direction in the surface; 1 is a full turn |
| `lb_wave_all_orders` | 0 | 1: all scattering orders |
| `lb_wave_fine_height`, `lb_wave_fine_length` | 0, 0 | a second, [finer height field](#fine-roughness) of a pure metal (nm); needs all orders |
| `lb_transmission`, `lb_transmission_color` | 0, white | [glass](#glass): weight, and colour as RGB or as `nm:value` pairs |
| `lb_transmission_depth` | 0 | distance at which light inside has that colour; 0 tints at the surface |
| `lb_thin_walled` | 0 | 1: a sheet without an inside |
| `lb_metal_nk` | absent | filename of measured metal optical constants |
| `lb_thin_film_thickness`, `lb_thin_film_ior`, `lb_thin_film_weight` | 0, 1.4, 1 | a film below the coat, thickness in nm |

```
newmtl etched
Kd_spectral 380 400 0.55 0.95
lb_metalness 1
lb_wave 1
lb_wave_height 120
lb_wave_length 3000
lb_wave_all_orders 1
```

In a scene with such a material every path carries three wavelengths instead of
four, and one after it meets a dispersive surface. The mirror part of a
diffracting surface is a delta lobe that only bounce rays find, including the
sun's disc. Fluorescence and LightBSDF's skin diffusion are not
supported (in MTL or MaterialX); `sss_*` keys cannot be combined with `lb_*`. A 512×512 image with 64
samples of an all-orders metal takes 1.5 s on Vulkan (RTX 3070) and 13.8 s on
a 32-thread CPU.

### Brushed metal

```
newmtl brushed
Kd_spectral 380 400 0.55 0.95
lb_metalness 1
lb_wave 1
lb_wave_all_orders 1
lb_wave_height 213
lb_wave_length 336000
lb_wave_length_v 3500
```

`lb_wave_length` runs along the scratches and `lb_wave_length_v` across them;
light spreads mostly across. The axes are the direction of increasing u on the
surface and its perpendicular, turned by `lb_wave_rotation`; without uvs an
arbitrary fixed direction is used. In MaterialX the inputs are
`correlation_length_v_nm`, `coat_correlation_length_v_nm` and `wave_rotation`,
and all of them can be textured, for instance for circular brushing.

The numbers above were fitted to the reflection of a brushed steel sample
(Dong et al. 2015), not taken from its height maps: real scratches are not a
Gaussian surface, so the measured height and lengths do not predict the
highlight. Fitted, four samples match with an error of 0.13 to 0.26 of the
reflected light, against 1.6 to 1.7 with a single length. The mass of a stretched lobe above the horizon has no closed
form; an upper bound is used, which never adds light and in three test cases
loses at most 1 % more of it than the exact mass would.

### Fine roughness

One height and one length leave too little light far from the mirror direction on
measured aluminium. `lb_wave_fine_height` and `lb_wave_fine_length`
(`fine_height_rms_nm` and `fine_correlation_length_nm` in MaterialX) add a second,
independent height field, for instance 44 nm and 1400 nm on top of 1600 nm and
116000 nm. It needs `lb_wave_all_orders 1` and applies to metal only. The numbers
come from fits to reflected light: the height maps do not resolve that scale. The
length should be much shorter than the first one, because the wide lobes are not
convolved with the narrow ones.

### Glass

```
newmtl bottle
Kd 0.8 0.8 0.8
lb_transmission 1
lb_roughness 0.1
lb_transmission_color 0.3 0.8 0.5
lb_transmission_depth 0.5
```

- **Thick glass** needs a closed mesh wound outwards; the loader warns
  otherwise. Whether a ray is inside is decided at each hit from the winding.
  Rough surfaces use LightBSDF's random walk between microfacets, so they lose
  no energy. `mtlxrender` does that with `--energy-mode conservative`.
- **Thin walls** (`lb_thin_walled 1`, or the thin-walled input in MaterialX)
  are sheets: light passes straight through, spread by the roughness.
- **Dispersion** comes from `lb_ior_sellmeier`, or in MaterialX from the Abbe
  number of `open_pbr_surface` and `standard_surface`, fitted by a one-term
  Sellmeier curve (`../mtlxrender/dispersion.h`).
- **Use `--depth 32` or more.** The default of 8 cuts off long paths inside
  glass and darkens it.

**Measured metal** uses a complex index for the metallic part of the base.
For gold, place [the Johnson and Christy table](data/gold-johnson-christy.nk)
beside the OBJ and use the following MTL entries.

```
lb_metalness 1
lb_metal_nk gold-johnson-christy.nk
lb_thin_film_thickness 250
lb_thin_film_ior 2.2
```

On `lightbsdf_spectral_surface`, set the constant filename input `metal_nk`
relative to the MaterialX document. Each whitespace-separated row gives
wavelength in nm, real index n (1e-6 to 1e6) and extinction k (0 to 1e6).
Use strictly increasing positive wavelengths covering 380–780 nm. Lines
may contain # comments. The loader interpolates n and k linearly onto a
5 nm grid, then the shader interpolates at each sampled wavelength.

The table controls both bare and coated metal, including the bare share of
a partial film. The base colour still controls diffuse reflection. Without
a table the renderer derives metal optics from the base colour. Diffraction
and measured indices cannot be combined.

**Thin film** sits on the base under the coat. Use positive `lb_thin_film_thickness`
in nm. Weight and thickness default to 1 and 0 respectively. Either at zero
keeps the original response. MaterialX graphs can drive all three inputs at each hit. Weight is
clamped to [0, 1], index to [1, 3] and thickness to [0, 100000] nm.

For MTL use `map_lb_thin_film_weight`, `map_lb_thin_film_ior` and
`map_lb_thin_film_thickness`. The first image channel multiplies the
corresponding scalar before clamping. Set a thickness scale in nm, for
example `lb_thin_film_thickness 500` for a black-to-white range of 0–500 nm.
The same filtered values control film reflection and wavelength selection.

| Surface | Weight | Film index | Thickness |
|---|---|---|---|
| `lightbsdf_spectral_surface` | `thin_film_weight` | `thin_film_ior` | `thin_film_thickness_nm` in nm |
| `open_pbr_surface` | `thin_film_weight` | `thin_film_ior` | `thin_film_thickness` in µm |
| `standard_surface` | 1 | `thin_film_IOR` | `thin_film_thickness` in nm |
| `gltf_pbr` | `iridescence` | `iridescence_ior` | `iridescence_thickness` in nm |

On glass, a lossless film changes the probability of reflection and transmission.
Camera and caustic paths both select one wavelength at the first such event.
The surviving lane carries three times its previous power. A thin wall carries
one film interface, so `lb_ior` 1 gives a soap bubble.

All three backends also evaluate the film separately at each wavelength on metal
and opaque dielectric highlights. The metal's colour determines normal
reflectance (limited to 0.999). A fixed edge parameter of 0.65 selects one
possible complex index. This is an approximation for an unknown metal.
For plastic the largest normal reflectance over phase, plus 2 % of the
remaining energy and up to another 12.5 % of it below F0 0.04, sets a Schlick
ceiling. For F0 below 0.004 and normal maximum E between 0 and 0.25,
the renderer adds a further fraction of the remaining energy equal to
`0.125 * (1 - 250*F0) * clamp(min(12*E, 2 - 8*E), 0, 1)`. This reduces
clipping bias at the cost of less light for lower layers. Clipping can darken grazing
reflections. It keeps the diffuse and subsurface budgets conservative.
A film on an opaque base alone keeps all three wavelengths.

**Layer stacks** are available in MTL. Give up to four pairs of real
index (1–3) and thickness (0–100000 nm) for each stack, ordered from
the exterior toward its substrate. Each layer is lossless. The substrate
can be a dielectric or an absorbing metal. For example,

```
lb_metalness 1
lb_metal_nk gold-johnson-christy.nk
lb_film_stack 1.38 92 2.2 57 1.45 126 1.9 53
lb_coat 0.35
lb_coat_ior 1.5
lb_coat_film_stack 1.4 75
```

At grazing incidence a layer or lossless substrate with the same index
as the incident medium uses the incident normal wave number directly.
This avoids false total reflection when the squared cosine is too small
to survive subtraction from one. For nearby indices at cosines up to 0.5,
the stack factors the difference of squared indices before adding the
incident normal term. Other layers still contribute normally.
Lossless exits take the square root of the positive radicand directly.
Very small terminal amplitudes share a common scale before squaring.
For an absorbing substrate the complex modulus uses scaled components
at extreme magnitudes. Single-film metal reflectance uses the clipped
power ratio for every positive denominator, preserving transmission
at narrow resonances. A zero denominator still returns full reflection.

Near the critical angle, a rounded subtraction can put a layer on the
wrong side of total reflection. When the incident index exceeds the
layer or lossless exit index, both are in [1,3], the cosine is in
[2^-13,1) and the estimated squared normal wave number has magnitude
below 0.00001, the stack computes its sign using base-512 integer
arithmetic. This resolves cancellation for the supplied float inputs.
It cannot recover distinctions lost when preparing those inputs.

Zero thickness removes a layer. A single base layer uses the original
film evaluation. Use `lb_thin_film_weight` for the base stack and
`lb_coat` for the independently coated lobe. Stacks use constant indices
and thicknesses. Do not combine a base stack with a scalar thickness
or diffraction. Glass uses the layers in reverse order on exit. The
opaque dielectric and coat responses use a conservative Schlick cap
from the maximum normal amplitudes of the interfaces. There is no
coherent interference across the gap between the coat and the base.

**Nested glass**, such as a liquid in a bottle or ice in water, needs no
settings when the surfaces do not cross: each surface refracts against the
medium around it, absorption returns to that medium behind it, and a camera
may start inside. Radiance over the squared index is kept across each
refraction, so a camera or lamp inside glass gets the right brightness. Where
two meshes overlap, give the one that should win a higher priority:
`lb_priority 1` in the `.mtl`, a `priority` input on `lightbsdf_surface`, or
`--priority material=1`. The other's surfaces inside it are passed through.
Meshes of one priority that cross render wrongly, and the render says so.
Model a filled bottle this way, with the liquid reaching slightly into the
glass, not with two surfaces at the same place. Films at glass–glass and glass–liquid
interfaces use both bulk indices. A film can reflect even between matched
indices. A higher-priority surrounding medium still hides the surface.
A low-index layer can transmit an evanescent wave through a finite
thickness. Total internal reflection at the exit remains exact.

Limits:

- Light that a small lamp or the sun sends through *thick* glass is found only
  by chance, so caustics are noisy without `--caustics` (below). `--clamp` calms
  them but loses light. Skies and large lights converge normally, and thin walls
  are sampled directly.
- A lamp may be inside glass, such as a bulb in a globe; give it a closed mesh
  around it, or open air. The sun and the sky are outside all glass.
- A path keeps four media; a fifth is left out, and the render says in how many
  pixels that happened.
- A camera or lamp inside tinted glass has that glass's absorption from the
  start of the path. Where a texture or the position drives its colour, depth or
  scattering, the mean over the glass's surface stands in until the path meets
  that surface and takes the colour there; a stretch that ends on something else
  inside the glass keeps the mean.
- The camera's and lamps' media are found by a ray cast, so glass meshes must be
  closed with normals outward; an open or inside-out mesh puts the far side "in
  glass", and particles and camera paths then disagree. Loading such a mesh
  prints a warning.
- Light can stay inside thick glass for hundreds of bounces; raise `--depth` if
  its rim is dark.
- For a homogeneous medium specify one or both of the following MTL properties
  on thick glass with positive `lb_transmission`. Each is a nonnegative constant
  or wavelength curve in inverse scene units. A missing coefficient is zero.

  ```
  lb_absorption_coefficient 0.5
  lb_scattering_coefficient 380:0.25:h 500:0:h 600:2:h 780:2
  ```

  On an unmixed `lightbsdf_spectral_surface` the corresponding renderer inputs
  are `absorption_coefficient` and `scattering_coefficient` (constant strings or
  spectrum curves). Omit transmission colour and depth. Optional constant
  `transmission_scatter_anisotropy` controls the phase function. The coefficients
  use the 81-sample grid from 380 to 780 nm and follow the active glass priority.
  For a scattering maximum above four times the minimum, paths with three
  wavelengths keep only the first and triple its weight before the first flight
  in this material. This limits noise from repeated mixture weights.
  See `scripts/check_coefficients.py` for sky, slab and nested tests.
- Thick glass scatters inside where `transmission_scatter` is above 0 (OpenPBR honey,
  juice, opal; `spt_scatter.h`): scattering is `transmission_scatter / transmission_depth`
  and absorption what is left of the extinction that `transmission_color` gives, shifted
  up as OpenPBR has it if a channel would be negative. `transmission_scatter_anisotropy`
  is the g of a Henyey-Greenstein phase function. Paths draw the distance from the scattering
  at one of their wavelengths, weighted over all three. Limits: a scattering that varies over
  the surface is replaced by its mean there, with a warning; so is a varying anisotropy
  by its default; every scattering counts toward `--depth`; and lamps are not sampled at a scattering,
  so the glow of small ones inside cloudy glass is noisy. `--caustics` then takes it over from the
  camera paths, unless `--caustic-blur` is 0: a view path ends where it first scatters, and
  particles that scatter within a radius add their light there. The radius is at most a fifth
  of the mean distance between scatterings, which blurs the glow; next to a surface that the view ray
  does not cross it is up to 1.5 % too dark. LightBSDF takes no index below 1.05, so no such medium is free of a surface.
- A separate film on the coat, films with diffraction and films on the
  skin model are unsupported.
- `gltf_pbr`: glass absorbs by `attenuation_distance` and `attenuation_color`, and its Abbe number is
  20 / `dispersion`, as in glTF; a dispersion that varies is ignored with a warning. `base_color` does not
  tint the glass and `thickness` is not read: the mesh is thick glass.
- Glass cannot be combined with diffraction (`lb_wave`, `lb_coat_wave`).

A 512×512 image of a rough glass ball and block with 64 samples and
`--depth 32` takes 3.1 s on Vulkan (RTX 3070), against 1.9 s with an opaque
material, 6.6 s on CUDA limited to a quarter of the GPU, and 16.6 s on the CPU.

### Volumes

`--vdb file.vdb` puts an OpenVDB volume into the scene, up to eight of them; an OBJ is then
optional. It works on the CPU, CUDA and Vulkan. The options are those of `../mtlxrender` (`--vdb-density`,
`--vdb-color`, `--vdb-albedo`, `--vdb-g`, `--vdb-fire`, `--vdb-kelvin`, `--vdb-scale`,
`--vdb-center`, `--vdb-lamp`, ...) and belong to the last `--vdb`; `--vdb-mtlx` takes a MaterialX volume
shader such as `light_volume` or `light_volume_spectral` (see "Volume materials" there).

```bash
build/spectral_pt --vdb fire.vdb --vdb-fire 0.5 --vdb-kelvin 2200 --env sky.env \
    --w 1920 --h 1080 --spp 256 --backend cuda --out fire
```

The grid is stored as a tree of 8³ bricks with the largest value of each brick and of each
128³ node, so a ray crosses empty space quickly. Paths scatter any number of times
(`../mtlxrender/light_volume.h`: null-collision tracking of the path's three wavelengths,
ratio tracking for shadows); lamps, sun and sky are sampled at every scattering. Fire is
soot that absorbs and emits as a black body. The default `--depth` is 64 with a volume.

`--vram-mb` (default 1536) is the limit for grids and image together. If the grids do not
fit in 32 bits they are stored in 16, then in 8 bits, then at half the resolution, each
with a message. OpenVDB's `explosion.vdb` and `fire.vdb` together take 130 MB; at
1920×1080 the whole renderer used 1.25 GB of an RTX 3070.

Limits: volumes do not reach into thick glass or skin; `--caustics` is
switched off.

Fire lights the scene like a lamp: a table over cells of 2×2×2 voxels (coarser if memory is
short) holds each cell's light, less what the volumes absorb around it, and surfaces and
smoke sample it next to the other lights. Light that a path meets by itself is weighted
against that, so the image is the same with `--vdb-lamp 0`, only noisier: around `fire.vdb`
0.34 against 0.10 on the floor and 1.0 against 0.20 in smoke, relative and per pixel at
1024 samples, for up to twice the time (7 % more next to other lights). The part of a flame hidden in dense soot stays noisy.

### Caustics

`--caustics K` sends K particles per pixel from the lamps and the sun at thick
glass and mirrors, and connects every surface they reach to the camera
(`spt_light.h`). Each light path is drawn from one end only: the camera leaves
out exactly those that the particles draw. Off by default.

A caustic seen through thick glass or in a mirror cannot be connected to the camera.
There the camera's path stops at the first ordinary surface, and
collects the particles that land around that point. `--caustic-blur PIXELS` (default 2)
is the radius of that disc at K = 16; it shrinks with K^(-1/6). This part, and only
this, is slightly blurred, and dimmer along edges, where the disc hangs over; what the
camera sees directly stays sharp and unbiased. `--caustic-blur 0` turns it off: then
such caustics, and light from mirrors, stay with the camera and are noisy.
All particles of an iteration share three wavelengths, so each disc keeps three sums and
adds them to its pixel once, at the end.

Particles learn where to start: those of the first iterations show which lamps' and
casters' parts reach the image, and three quarters of the later ones start there, with
less weight, so nothing is biased. At `--caustics 32` a typical 8×8 block of six test
scenes has 1.1 to 1.45 times less noise for 1 to 31 % more time on CUDA. With
`--caustic-blur 0` most of the noise is the camera's, and little is gained.

A mirror is a metal of `lb_metalness` 1, or a clear thin wall, with a constant roughness
below 0.15, and if it has a coat, one as smooth. Other opaque surfaces are polished where
their specular lobe or coat has a roughness below 0.3: plastic, lacquer, or metal with a
textured roughness. There every bounce is judged by itself: within the sharp lobe
(tan² of the half vector below 16 α²) it counts as one by a mirror, else as one by an
ordinary surface. If the scene also has glass or mirrors, polished surfaces get at most a
quarter of the particles that are aimed at a surface, so a large floor does not starve them.

In a scene with a 1 cm lamp above a glass ball and block, 512 samples and K = 16
lower the noise of the brightest 8×8 block from 28.7 % to 5.1 %. In a scene of 400×300
pixels with a mirror and a pane, K = 16 adds 13 % to the time of 512 samples, and
K = 128 adds 77 % (Vulkan). In a room with a 6 cm lamp, 256 samples and K = 16 lower the
noise from the floor's reflection by a third (plastic) to two thirds (metal of roughness
0.2), for 10 to 20 % more time. Use K near a quarter of `--spp` when the caustic matters most.

These stay with the camera, as noisy as before:

- the lamp's own reflection on glass and mirrors,
- light from diffracting, anisotropic and partly transmitting surfaces,
- light that meets skin on its way,
- lamps whose emission comes from a material graph,
- skies, which need no particles.

With `--mipmaps`, particles read textures at the finest level. On CUDA and
Vulkan the particles' sums depend on the order of the threads, so two runs can
differ in the last bits.

## MaterialX graphs

```bash
spectral_pt mesh.glb --mtlx materials.mtlx --backend vk --out image     # or mesh.obj
```

Materials bind by name, as in `mtlxrender`. A LightBSDF surface is used as it
is; `standard_surface`, `open_pbr_surface`, `gltf_pbr`, `disney_principled` and
`UsdPreviewSurface` are converted to it, which drops sheen, specular
colour and opacity (a warning names what was ignored).

Each graph is compiled once (`spt_graph.c`) to a register program of four-word
instructions on 32 vec4 registers. A pass between trace and shade runs it at
every hit and writes the surface's parameters to a 90-float record that the
shading kernel reads. The interpreter is `spt_graph.h` on the CPU and CUDA and
`vk/spt_graph.comp` on Vulkan; `spt_graph_ops.h` is the instruction set.
Constant subgraphs are folded by the compiler. RGB textures are stored as 8-bit
RGBA, spectral ones as 8 floats per texel, in one buffer.

`--mipmaps` adds mip levels to graph and `map_lb_*` images (a third more
memory) and filters each lookup over the path's share of the pixel or of the
last bounce's lobe. That share shrinks with the sample count, so the image still
converges to the unfiltered one. The gain is modest, because most noise at few
samples comes from the wavelengths: 4 to 6 % less luminance error on a floor of
small high-contrast tiles, at no measurable cost in time. Textures whose
coordinates are not a linear function of the surface's uv, and `Kd` maps, are not
filtered. It is off by default; `mtlxrender --spectral` does not filter either.

In an `.mtl` file, `map_lb_<parameter> image.png` varies any single-valued
`lb_*` parameter: the image's first channel, times the `lb_*` value if that key
is present (so `lb_wave_height 150` sets the height of white in nm).
`map_lb_normal` is a tangent-space normal map.

Supported nodes: images (`image`, `tiledimage`, `hextiledimage`, `gltf_image`,
spectral textures), `normalmap`, geometry, math, matrices, conditionals, mixing
and compositing, colour and channel nodes, ramps, splits, shape patterns and all
noises. A node defined by a `nodedef` in the document with a `nodegraph` is
replaced by a copy of that graph, also inside other such nodes. `UsdUVTexture`,
`UsdTransform2d` and `UsdPrimvarReader` are built in the same way; the only primvar is
the texture coordinates, under their usual names (`st`, `uv`, `UVMap`, ...), and others
read as their fallback with a warning. `randomfloat` and `randomcolor` are supported.
Anything else stops with an error that names the node, such as `flake3d`,
`hextilednormalmap` and UDIMs.

`blackbody` is MaterialX's fit: a Rec. 709 colour of luminance 1 for 800 to 25000 K.
Connected straight to the emission colour of a surface or of a `uniform_edf`, with a
temperature that does not vary, it emits Planck's spectrum instead, of the same luminance.

`surface_unlit` is a black surface that emits; its transmission and opacity are ignored
with a warning. A `mix` of whole surfaces, also nested, draws one of the two at every hit
and emits their weighted mean. Thin and thick glass cannot be mixed, nor can the
`lightbsdf_*` surfaces.

### BSDF graphs

A `surface` node with a graph of BSDFs is supported: `mix`, `add`, `multiply`
and `layer` over diffuse, subsurface, translucent, sheen, conductor, dielectric
and generalized Schlick BSDFs, a volume's absorption under a dielectric, and uniform EDFs. Such
a graph is a weighted sum of layer stacks that LightBSDF has: a body, a
dielectric highlight and a coat. Each hit draws one stack at random, so the
image converges to the sum, with more noise than a single material. A surface
may also be the output of a `nodegraph`.

- LightBSDF's own rule shares the energy between layers, not MaterialX's
  albedo scaling, so layered materials differ slightly from other renderers.
- Four lobes are evaluated by MaterialX's formulas, since LightBSDF lacks them:
  `translucent_bsdf` (light samples come from both sides), `sheen_bsdf` in both
  modes, a `conductor_bsdf` with two roughness values, and `chiang_hair_bsdf`.
- The axes of a metal with two roughness values are the uv directions. MaterialX's formula
  scatters once and loses up to 43 % of the light (widths 0.15 and 0.9); a reciprocal
  term with a table of albedos, built at load, returns it (Kulla and Conty 2017). A white
  metal returns 99.1 % on average over 40000 random widths and views, less than 97 % in
  0.4 % of them (near-mirrors seen edge-on, 91 % at worst): the table is 0.011 too high on purpose,
  so that no metal returns more than it receives.
- Hair is a whole fibre seen from afar: light passes through the surface, so it suits
  ribbons, not closed tubes, whose far wall would scatter it again. The fibre is the
  texture's u direction; another `curve_direction` is ignored with a warning. A fibre
  that absorbs nothing returns all the light. MaterialX's GLSL divides by a further π, which its
  source marks as a deviation from the specification, and is darker by that factor.
- What lies below a sheen gets 1 − albedo(view), as in MaterialX: this is not
  reciprocal. The Conty-Kulla albedo is a fit that is up to 6 % too low in the
  tested cases, so that mode can return slightly more light than arrives.
- The BSDF graph translator still ignores films on opaque BSDF nodes. Other inputs ignored with a warning include diffuse roughness, sheen below another layer,
  anisotropic roughness of a dielectric or below a layer, the subsurface radius, the tint of a dielectric reflection, opacity.
- Errors: more than two dielectrics over a body, more than 16 stacks, a
  multiplied BSDF on top of a layer, a coloured, translucent or hair one below it,
  and `generalized_schlick_edf`.

### Textured emission

Emission that varies over a surface is sampled as a light. The loader estimates
how bright each triangle is, which only decides how often it is chosen; the
graph is then evaluated at the sampled point, so the estimate causes no error.
Lamps with few triangles and small bright spots stay noisy. `--mipmaps` does
not filter these lookups.

The pass adds 7 % to a 1024×1024 render of a textured metal on Vulkan and 22 %
on CUDA limited to a quarter of the GPU.

A normal map can reflect light below the geometric surface. `spectral_pt` drops
such a ray, `mtlxrender` follows it into the object; the bumpy brick example is
0.6 % darker here for that reason.

## Shading normals

Faces with OBJ `vn` indices are shaded with the interpolated vertex normal.
It is used for:

- the Lambertian cosine, next-event estimation and the cosine-weighted
  bounce;
- the Fresnel angle, reflection and refraction at a medium's boundary.

The geometric normal still decides which side a ray is on and sets the ray
offsets. A bounce or a light direction that the shading normal would send
through the actual surface is rejected. A reflection or refraction that would
cross it falls back to the geometric normal. Faces without `vn` use the face
normal, and those scenes render bit-identically to before. Shadow rays start
from the true, faceted surface, so a coarse mesh still shows a slightly
stepped shadow terminator. Check 8 (see Checks) covers this.

## Skin: subsurface scattering

A material with the `sss_*` keys of tinyobjloader's spectral `.mtl`
extension (`doc/spectral-mtl.md`, "Subsurface medium") fills its closed mesh
with a scattering medium. The renderer follows light inside with a spectral
random walk, the same code on CPU, CUDA and Vulkan:

- the surface is a dielectric of index `Ni`: Fresnel reflection, or
  refraction through a thin boundary layer (`sss_boundary_*`: an epidermis),
  which either transmits the light into the medium or scatters it back
  diffusely. With `Pr` > 0 the outer reflection is a GGX microfacet lobe
  (α = Pr², separable Smith G, Fresnel at the half vector). It is sampled from
  the visible normals and gets next-event estimation with MIS. Light that
  enters follows the same surface's single-scatter transmission lobe (Walter
  et al. 2007): refraction about a visible microfacet normal, weighted
  (1 − F)·G1(wt). The reflect/refract choice still uses F at the shading
  normal. To conserve energy, the transmitted side carries 1 − E(cos) in all,
  where E is the reflection lobe's directional albedo: the weight is
  (1 − E)/T times the lobe's own, with T the transmission lobe's albedo.
  Inside the medium the boundary reflects back with the same lobe at
  relative index 1/Ni, total internal reflection included: a visible
  microfacet is sampled and the light reflects back in with probability
  F(vh)·G1(wl), the sampler's own weight, or else leaves by the exit lobe
  above, as in the smooth case. All weights are 1, so a long walk's many boundary hits
  add no variance. Light that single-scatter GGX loses (a few % at α 0.3)
  leaves rather than reflecting back in. E and T are tabulated per material
  at load (32 cosines each, the mean of each sampler's weight over 128²
  strata), so the boundary conserves energy on both sides (check 10). Both lobes are checked against Walter's analytic formulas (check 13).
  On the torch-lit head (Pr 0.55) rough internal reflection lets about 10 %
  more light out than smooth total internal reflection did. A smooth
  reflection (Pr 0) cannot be light-sampled. A small torch
  seen in the skin's sheen after a diffuse bounce was therefore found only by
  chance: in the torch-lit head these caustic paths were the remaining
  fireflies. The head scene uses Pr 0.55 (`--roughness`); with it, `--clamp`
  changes no pixel;
- inside, the walk takes one free flight per iteration. The distance is
  sampled from one of the four wavelengths' σt, chosen uniformly, and weighted
  by the balance heuristic over all four (spectral MIS); scattering is
  Henyey–Greenstein;
- at the boundary the light is Fresnel-reflected back in or leaves. The exit
  point gets next-event estimation with the lobe (1 − R(cos)) cos / (πA): what
  the interface passes in that direction, with A = 2∫(1 − R(c)) c dc. R is the
  Fresnel reflectance, or the table E of a rough surface. The entering side
  carries the same 1 − R, so the boundary is reciprocal (check 15), and the
  lobe has unit mass, so it conserves energy. The direction inside is
  forgotten: this is the usual diffuse-exit approximation.

Walks are long (skin's red albedo per scattering event is about 0.997), so a
pixel whose path ends starts its next sample at once (path regeneration).
This also halves the time of ordinary scenes. The Vulkan backend submits 64
iterations at a time and reads back how many pixels are still tracing.

`skin/skin_mtl` writes the skin medium from the biophysical skin model of
`../mtlxrender/skin.h` (melanin, eumelanin share, epidermis thickness, blood
fraction, oxygenation; lightusd-assets `skin/`, calibrated on the NIST skin
reflectance set). The model gives:

- the dermis's absorption and reduced scattering, used with g = 0;
- the epidermis transmittance Te, applied at each crossing;
- the closed form's epidermal backscatter term B(1 − Te²)(1 − v)², as the
  boundary reflectance;
- the closed-form albedo, written as `Kd_spectral` for renderers without
  subsurface transport.

```bash
make skin && skin/fetch_head.sh
python3 scripts/make_skin_scene.py --out build/skin   # [--backlit] [--melanin 0.05 ...]
./build/spectral_pt build/skin/skin.obj --w 1280 --h 960 --spp 512 --depth 4096 \
    --backend vk --auto-exposure
```

The head is the "Infinite" 3D head scan by Lee Perry-Smith (CC BY 3.0, based
on a work at www.triplegangers.com), fetched from the three.js repository into
the git-ignored `skin/deps/`. It is a closed head-and-shoulders bust of 17.7k
triangles, scaled to 0.5 m. The generator subdivides it twice (Loop), for a
smooth silhouette, and writes area-weighted vertex normals (`vn`; `--flat`
leaves them out). Its colour and normal maps are not used: the skin is
uniform.

The scene is a dark room lit only by a 3 cm torch with CIE illuminant A, an
incandescent bulb, held 35 cm from the face. `--backlit` puts the torch behind
the ear instead. `--auto-exposure` ignores pixels that see an emitter
directly.

Checks (`--check-sss` on a 40 cm slab under a constant sky, seen straight down):

| Scene | Reference | Result (96×96, 128 spp) |
| --- | --- | --- |
| `--check-exact`: index-matched isotropic medium, albedo 0.5–0.995 across the spectrum | exact, 1 − H(1)√(1 − a) (Chandrasekhar's H-function) | 0.57 % RMS on CPU, CUDA and Vulkan; 1.1 % at 32 spp, so noise |
| `--check`: the skin medium | the skin model's closed-form albedo, a fit to Monte Carlo with other optics (g = 0.8, scattering epidermis) | 7.2 % RMS at 128 spp (7.1 % at 256 spp): 380–600 nm up to 10 % darker, 620–700 nm 5–7 % brighter (tolerance 10 %) |

`run_checks.sh` runs the exact check, the skin-medium check (10 % tolerance)
and the mapped-boundary/UV checks. One problem was found and fixed while
building this: a walk that started `eps` below the surface lost 2–3 % of the
reflectance. Inside a medium, the offset is now at most 1/1000 of the mean free
path.

Times on an RTX 3070 shared with another GPU process (head, 320×240, 16 spp):
CPU 16 s (16 threads), CUDA 8.0 s, Vulkan 2.0 s.

- **CUDA:** LightRT's device trace now has async entry points; spectral_pt
  enqueues all kernels and traces on the engine stream and synchronises only
  every 32nd resolve to read the active-pixel count (a 16×16 skin slab at
  2 spp, depth 4096 drops from 1.6 s to 0.36 s).
- **Vulkan:** 1280×960 at 512 spp takes 170 s.
- **Fireflies:** the remaining outliers come from paths that bounce off the room,
  reflect specularly off grazing skin, then hit the torch (a diffuse-specular
  light caustic); they are unbiased but rare and bright. Fresnel reflection is
  chosen with probability `q = max(F, 1/4)` and weighted by `F / q` (with
  `(1 - F) / (1 - q)` on the transmitted side), which lowers the variance of
  narrow specular endpoints without bias. `--clamp V` caps indirect radiance
  that arrives through a specular bounce at `V` per band (default off, biased;
  `0.25` removes the head-scene outliers at 128 spp).

## Checks

`TINYEXR_DIR=... PHYSLIGHT_DIR=... ./run_checks.sh build-cuda-vk`:

1. `--check-uniform`: with `--uniform-light` the emitter fills the hemisphere
   above the chart, so each patch must reflect L = ρ(λ)·Lₑ(λ). The check
   compares the mean rendered band radiance over each patch's interior pixels
   with that prediction (pass: relative RMS < 2 % for all 24 patches). At 64 spp
   the worst patch is 1.2 %, at 256 spp 0.6 %: the error is Monte Carlo noise.
2. `--check-sunsky`: with `--sunsky --ground-only` (a bare ground seen from
   above) the ground must reflect a/π (E_sky + E_sun), with E_sky the exact
   cosine integral of the sky texels and E_sun = L_sun π sin²α cos θ_s. On
   CPU, CUDA and Vulkan: 0.21 % relative RMS at 64 spp, 0.10 % at 256 spp.
   The sun term alone converges as noise (0.14 %, 0.09 %, 0.04 % at 64, 256,
   1024 spp) once 1 − cos α is computed in double on the host; in float,
   cos(0.27°) loses about 0.3 % of 1 − cos α.
3. `--diff a.exr b.exr [tol]`: CPU against each GPU backend at the same seed.
   The optional tolerance is a relative RMSE (default `1e-2`; malformed or
   non-positive values exit 2). On an RTX 3070 (ColorChecker area-light scene,
   640×400, 16 spp, depth 8):

   | Backend | Time | rel RMSE vs CPU | Pixels differing > 1e-3 |
   | --- | --- | --- | --- |
   | `cpu` (4 threads) | 2.1 s | – | – |
   | `cuda` | 1.3 s | 3.2e-9 | 0 |
   | `vk` | 1.0 s | 2.2e-3 | 28 of 256 000 |

   CUDA shading is built with `--fmad=false` and matches the host up to float
   summation order. Vulkan differs where the GPU's `sin`/`cos`/`sqrt` move a
   bounce direction enough to change a hit. All three give the same 1.2 %
   worst patch on the uniform-light check at 64 spp.
4. `--check-sss` on `--check-exact`: the index-matched isotropic slab above,
   compared with Chandrasekhar's exact 1 − H(1)√(1 − a) (rel RMS < 1 %; 0.57 %
   at 96×96, 128 spp on CPU, CUDA and Vulkan).
5. `--check-sss` on `--check`: the 40 cm skin slab (Ni 1.4), compared with
   F(0) + the skin model's closed-form albedo (rel RMS < 10 %; 7.2 % at 96×96,
   128 spp on CPU, CUDA and Vulkan).
6. Mapped skin boundary layer and UV interpolation: `make_skin_scene.py
   --check-map` writes a varying 8×8 boundary map scene with four slabs
   sampling four distinct texels, and an identical scene whose four materials
   carry those texels' inline boundary spectra (both runs fix `--blood-ref
   0.02`). It also writes a diffuse quad whose single face interpolates UVs
   across all 8×8 texels (`uv_mapped/`) and the same quad split into per-texel
   materials (`uv_inline/`). `run_checks.sh` renders both pairs at 64×64, 16
   spp, depth 4096 on each available backend and compares each with `--diff
   ... 1e-6`. Both pairs are identical (rel RMSE 0 on CPU, CUDA and Vulkan); a
   wrong texel lookup, UV flip or per-material boundary mismatch fails the
   check.
7. Constant boundary map: `make_skin_scene.py --check-map-const` writes one
   slab whose UVs span a constant 8×8 boundary map (`const_mapped/`), so the
   lookups cross every texel edge, and the same slab with that colour's
   boundary layer inline (`const_inline/`). Rendered and compared like 6
   (`--diff ... 1e-6`): identical on CPU, CUDA and Vulkan.
8. `--check-normals` on `scripts/make_sphere_scene.py`: a 24×48 UV sphere
   (Lambertian, Kd 0.8) lit only by the sun (`sun_constant` in the `.env`). On
   interior sphere pixels with cos θ > 0.3, the radiance must be
   a/π · L_sun π sin²α · cos θ, with θ taken from the true normal (pixel-centre
   camera ray against the analytic sphere). With `vn`: 0.21 % RMS at 64 spp
   (tolerance 1 %). The same sphere with `--flat` (no `vn`): 3.1 %.
   `run_checks.sh` requires the flat sphere to *fail*, which shows that the
   shading normals are actually used. Same results on CPU, CUDA and Vulkan.
9. Rough skin reflection: `make_skin_scene.py --check-rough 0.55` writes the
   slab as a purely absorbing medium (Ni 1.4, σs = 0, `Pr 0.55`), so only the
   outer GGX reflection returns. `--check-sss` compares this with the lobe's
   directional albedo at normal incidence, integrated in `main.c`. 0.67 % RMS
   at 128 spp on CPU, CUDA and Vulkan (tolerance 1 %). At 1024 spp the result
   is 0.33 %, the same floor as the smooth slab (0.31 %).
10. Rough furnace: `--check-furnace PR` writes a closed 2 cm cube of a lossless
    medium (Ni 1.4) under a constant sky, which must return the sky
    (`--check-sss` furnace mode, 1 %). The cube is rendered smooth and with
    `Pr 0.55`, and the mean ratio of the two (printed by `--diff`) must be
    within 1.5e-3 of 1. Without the 1 − E weighting the ratio was 0.99696.
    The smooth render is exact; the rough one spreads about 4e-4 between
    seeds at 256 spp (2.5e-4 at 1024 spp, mean 1.0002 over six seeds), so
    the limit is about 3σ.
11. Fine colour detail: `scripts/check_map_detail.py` maps 1- and 3-texel
    dark stripes (1 mm texels) onto a flat skin slab. Red stripes must keep
    the dark/bright ratio of two uniform maps within 6 %, and 3-texel
    green/blue stripes within 3 %. A 1-texel green stripe is 6 % lighter from
    bilinear filtering alone and is reported but not checked. With the
    `--texel-mm` split, red is −0.3 % (1 texel) and −3.4 % (3 texels); with the
    plain square-root split it is +5.2 % on 3-texel stripes and fails.
12. Head import UV orientation: `scripts/check_uv_orientation.py` writes a
    `.glb` of a flat square whose texcoords follow the scan's convention (v = 0
    at the bottom row of the map). It renders the square through
    `make_skin_scene.py --head --albedo-map --front-camera` with a two-tone map
    and again with the map flipped vertically. The dark half must show where
    the map puts it: the upper/lower half luminance ratios must be below 0.8.
    They are 0.33/0.27; reintroducing the old v flip gives 3.0/3.7 and fails.
    No scan asset is needed.
13. Rough transmission lobe: `spectral_pt --check-btdf` bins the weighted
    samples of `spt_ggx_refract` (1024² strata) over 18 θ × 16 φ cells and
    compares them with Walter's analytic BTDF integrated over each cell. It
    covers α 0.1, 0.3 and 0.6 and cos θv 1, 0.7 and 0.3, at η 1.4. The L1
    distance must stay under 2 % and the totals within 0.5 %; the results are
    ≤ 0.34 % and ≤ 0.07 %. The earlier direction-only sampler gives up to
    11 % at grazing incidence and would fail. The same check bins
    `spt_ggx_sample` at relative index 1/1.4 (reflection from inside, with
    total internal reflection) against Walter's BRDF: L1 ≤ 1.1 %, albedo
    within 0.06 %.
14. Rough exit direction: `spectral_pt --check-exit` runs `spt_k_shade` on
    2²¹ paths that reach a rough boundary from inside (α 0.1, 0.3 and 0.6, four
    incidence angles) and bins the directions that leave into 10 × 8 cells of
    equal probability; χ² must stay within 5σ. It caught the internal
    microfacet sample sharing its random numbers with the exit bounce, which
    a furnace cannot see: χ²/dof was 17 to 13,000, and is about 1 now. The
    mean weight of the exit lobe over the cosine pdf must be 1 within 2e-3.
15. Reciprocal boundary: `spectral_pt --check-swap` lights a boundary layer that
    only scatters back with a tiny sun and swaps view and light, for α 0, 0.1
    and 0.3 and six pairs of angles. The results agree to 0.01 %. The Lambertian
    exit used before differed by up to 93 % (cos 0.98 against 0.12).
16. LightBSDF vertex: `spectral_pt --check-lb` runs `spt_k_shade` on one vertex
    under a varying sky for ten materials and three angles. The light-sampled
    part and the bounce part must each match direct integration, the albedo
    must not exceed 1, and the sun must appear in a mirror. Worst error 0.13 %.
    Reusing a random number, giving the mirror a MIS weight, or missing the sun
    each makes it fail.
    `spectral_pt --check-lobes` does the same for the translucent, sheen,
    anisotropic and hair lobes of BSDF graphs, under a sky on both sides; worst error 0.15 %.
17. LightBSDF images: `scripts/check_lb_mtlx.py` renders eleven materials between
    a bright and a dark wall here and with `mtlxrender --spectral` (set
    `MTLXRENDER`). 16×16-pixel blocks agree within 0.75 % RMS at 256 samples
    and the means within 0.03 % (tolerance 1 % RMS).
18. The same materials under an area light, a sky map and a sun in a mirror
    direction, CUDA and Vulkan against the CPU (rel RMSE < 1e-2).
19. Graph nodes: `spectral_pt --check-nodes <backend>` compiles 1429 of the 1485
    Lean node vectors of materialx-conformance without constant folding and runs them on the backend, within each vector's tolerance
    (worst 0.26 of it). The others have no value. It
    caught Vulkan's built-in `sin`, which is inaccurate for large angles.
20. Whole graphs: `spectral_pt --check-graph <mesh> <mtlx> <backend>` compares
    every parameter at 131072 random surface points with `mtlxrender`'s
    evaluator: at most 2e-7 on the CPU, 3e-7 on CUDA and 7e-6 on Vulkan
    (limits 1e-5 and 1e-3). Set `MATERIALX_RESOURCES` to MaterialX's `resources`.
21. Graph images: `scripts/check_mtlx_graph.py` renders brass, wood, marble,
    hex-tiled onyx, a textured diffracting metal and a surface glowing through a
    pattern here and with `mtlxrender --spectral`: 0.49 to 0.64 % RMS on 16×16 blocks at 256 samples (limit 1 %), brick 1.28 % (limit
    2 %, see above).

22. Glass: `spectral_pt --check-glass <backend>`. A constant sky seen through
    lossless glass spheres and cubes comes back within 0.5 %; an absorbing plate
    matches the closed form with internal reflections within 0.47 %; a prism
    bends each wavelength within 0.03° of Snell's law; at one vertex, light
    sampling plus bounces match bounces alone in 24 cases. On every backend,
    7000 surface events through the nested-glass media stack decide and leave
    what the Lean model says, including which surfaces report crossing meshes, and
    5000 stretches are absorbed as it says (`generated/nested_media.inc` and `media_absorb.inc`, written by
    materialx-conformance's `mtlxspec-ext-gen`; Vulkan replays them through
    `vk/spt_media_check.comp`, which includes the shaders' own `vk/spt_media.glsl`).
23. Glass images: `scripts/check_glass_mtlx.py` against `mtlxrender --spectral
    --energy-mode conservative`: 0.52 to 0.58 % RMS on 16×16 blocks for clear,
    tinted, rough, mixed and thin glass, 0.93 % for dispersive glass, 0.57 % for
    MaterialX's unmodified chess set (limit 1 %). With a lamp and a sun, CUDA and
    Vulkan match the CPU (rel RMSE < 1e-2).
    Glass with a film and a soap bubble are two of the cases (0.63 and 0.60 %).
    `scripts/check_thin_film.py`: a soap bubble under a constant sky keeps the
    sky's mean (−0.16 %), thick glass the same mean with and without a film, and
    a flat film's reflectance matches a computation from complex amplitudes
    within 0.81 % per 50 nm. Thick glass without a film falls 0.53 % short of a
    constant sky at roughness 0 and `--depth 32`, and 0.36 % at 0.3: that is light
    still inside when the path ends. At `--depth 1024` a sphere with flat faces
    returns the sky (0.000 %), one with smooth normals 0.07 % less. Clear glass is
    not rouletted, which would make finite renders dark at its rim.
    The worst absolute band errors for a flat metal and
    plastic were 0.0010 and 0.0003. Their white spheres returned 98.58 % and
    90.98 % of the sky. Pass `--baseline PATH` to compare the decoded spectral
    pixels of six film-disabled materials against an earlier executable.
    `--check-glass BACKEND phase` compares 106,920 one-way optical turns
    and their sine and cosine with double references on CPU, CUDA and
    Vulkan. It includes an intentionally incorrect cosine. The comparison
    allows for storing the reference as float. The Lean bounds apply to
    separately rounded operations on prepared inputs. CUDA builds disable
    FMA contraction and the GLSL polynomial uses precise intermediates.
    These tests sample backend behavior without assuming exact shader division.
    `--check-glass cpu film` checks all 32 combinations of transmission,
    film weight, thickness and two Sellmeier flags. `scripts/check_caustics.py`
    checks 250 and 430 nm films against a forced single-wavelength reference
    on the receiver over eight seeds and eight wavelength bands. The 430 nm
    case uses a thickness map against a scalar reference.
    `scripts/check_film_optics.py` compares bare, coated and partly coated
    gold at normal and oblique incidence with a double-precision transfer
    matrix integrated directly over the source measurements. The absolute
    error limit is 0.01 per 50 nm band. It also checks MTL against MaterialX,
    CUDA and Vulkan against CPU, and rejection of malformed tables.
24. Mip levels: `scripts/check_mipmaps.py` renders that floor with 1, 4 and 16
    samples, which must be closer to a 4096-sample image with `--mipmaps` than
    without, and with 4096, where both must agree (mean within 0.1 %).

25. BSDF graphs: `scripts/check_bsdf_graphs.py`. Six graphs with one stack equal
    the same `open_pbr_surface` bit for bit, and a node defined in the document
    equals its graph written out; six mixtures equal the weighted sum
    of their parts (mean within 0.4 %, 8×8 blocks within 2 %); a coloured factor
    scales the light. Under a constant sky a white translucent ball returns the
    sky, and sheen over white what its albedo and the base predict (mean within
    0.2 %). CUDA and Vulkan match the CPU on four graphs with the new lobes.
26. Textured lamps: `scripts/check_emission.py` lights a floor and a wall with a
    checkered lamp of two sizes, and again with the lamp built from tiles of
    constant emission: means within 0.5 %, and on 16×16 blocks no further apart
    than two images of the tiles with different seeds.
27. Surface nodes: `scripts/check_surface_nodes.py`. USD texture nodes, an unlit
    surface and a connection without an output name equal the same material
    written out, bit for bit; `randomcolor` and the hair nodes equal constants
    computed in Python (1e-7), and so does `blackbody` as a colour. Where its temperature
    varies it follows `mtlxrender` (2e-6), and as an emission Planck's law (each
    50 nm's share of the light within 0.3 %). Three mixes of surfaces equal the weighted sums of their
    parts (mean within 0.4 %, 8×8 blocks within 2 %). CUDA and Vulkan match the CPU on
    hair and on a mix with glass (rel RMSE < 1e-2).
28. Caustics: `scripts/check_caustics.py` compares `--caustics` with path tracing
    over several seeds in ten scenes, most of them built so that path tracing
    converges as well: same mean within four standard errors + 0.1 %, and no 8×8 blocks
    that stand out. CUDA and Vulkan match the CPU. One scene is lit through a
    coated slab at a grazing angle, one by a mirror alone, two by polished surfaces, one of
    them with a varying roughness, and one shows the caustic in a mirror and through a pane, with dispersive glass and a diffracting metal.
    It reports a missing shading-normal factor, a reflection counted at both ends, a
    wrong density, a lamp counted at both ends, a coat whose two directions are
    swapped, a view path without its colour, and wrong weights where a wavelength or a
    mirror lobe was drawn. On polished surfaces it reports sharp bounces counted at both ends
    or at a view point, and a wrong density of the sharp lobe or of its share of particles. It misses a grid that does not tell two cells with the same
    slot apart, which is too rare to show.

29. Volumes: `scripts/check_volumes.py` (set `LRT_VDB_SAMPLES` to the folder of OpenVDB's
    sample files). A cloud that only scatters is invisible under a constant sky, in a
    glowing box and around a glass ball (mean within 0.5 %). Smoke, coloured smoke and
    fire agree with `mtlxrender --spectral` (16×16 blocks within 1 %), CUDA and Vulkan with
    the CPU (rel RMSE < 1e-2), grids in 16 and 8 bits
    with those in 32, and a `light_volume_spectral` whose extinction steps between
    wavelengths with grey volumes, band by band (within 1 %). What a fire lights is as
    bright with lamp samples as without them (within 3 %), with less than 0.6 of the noise.

30. Scattering inside glass: `scripts/check_scatter.py`. Glass that scatters but does not
    absorb vanishes under a uniform sky, also rough, anisotropic, nested, around a mirror ball and with
    the camera or a lamp inside (within 0.3 %). A deep slab returns what Chandrasekhar's H
    function and the Fresnel surface give, for albedo 0.3 and 0.9 and by thirds of the spectrum
    for a coloured medium (0.7 %). A ball equals one of the subsurface random walk with g = 0
    and 0.7 (0.5 %), and an image under a lamp is the same with and without `--caustics` (1.5 %; 3 % with the camera inside).
    The glow of a small lamp has less than a third of the noise with view points in the glass.

materialx-conformance's `scripts/check-spectral-pt-graphs.py` runs a checker
proved in Lean on the compiler's output: the register program writes what the
value graph says, whatever the operations compute.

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
