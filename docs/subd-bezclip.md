# lrt_subd: direct ray tracing of subdivision surfaces

Ray / bicubic Bezier patch intersection by Bezier clipping, after
T. Tejima, M. Fujita, T. Matsuoka, *Direct Ray Tracing of Full-Featured
Subdivision Surfaces with Bezier Clipping*, JCGT 4(1), 2015
(<https://www.jcgt.org/published/0004/01/04/>). An independent C11 rewrite of
the paper's method; the reference code (`code.zip` on the JCGT page) was used
as the behavioural reference, not vendored.

Memory is O(patches): 16 control points per patch plus a BVH over patches.
Nothing is tessellated; the intersection is computed per ray.

## Pipeline

1. **Patch table** (LightUSD `src/tsd/tsd-patch.cc`, `tsd::BuildPatchTable`):
   feature-adaptive Catmull-Clark isolation with USD semantics (boundary
   interpolation, creases, corners, holes, triangle rule). Emits regular,
   boundary and corner B-spline patches (missing points mirrored), converted to
   Bezier with a bireversal-invariant `BsplineToBezier`, and end caps fitted to
   limit samples two levels deeper. Semi-sharp creases are isolated until their
   sharpness has decayed (`crease_isolation_level`, default = `isolation_level`).
   Each patch carries transition-edge bits (edges shared with a patch of
   another depth).
2. **Scene** (`lightrt_c_subd.c`): binary BVH over patch boxes (2 patches per
   leaf, as the paper's BC2), 32-byte nodes; the node/ref/patch arrays are the
   GPU image (`lrt_subd_scene_image`).
3. **Kernel** (`lightrt_subd_kernel.h`, portable C11, no recursion or dynamic
   memory): rays are transformed into a ray frame (+z along the ray); each patch
   is clipped alternately in u and v.

## Kernel, as in the paper (Algorithm 1)

| Item | Value |
| --- | --- |
| Clipping starts after | 4 split levels (`LRT_SUBD_CLIP_START_LEVEL`, reference `isClip`) |
| Split instead of clip when the kept fraction is | >= 0.4 (`LRT_SUBD_SPLIT_RATIO`) |
| Clipped range widened by | 1/32 of the sub-range (`LRT_SUBD_UV_EPS`) |
| Max clip level | 16 by default (paper kMaxLevel), cap 32 |
| Leaf test | 3x3 bilinear patches of the converged control net, z re-evaluated on the cubic |
| Cropping | reversal-invariant blossom form (paper Fig. 6) |
| Transition edges | conservative retry on the four half-domain children (Sec. 3.4.3) |

## Departures from the reference (robustness)

* **Hull clip range.** The reference's `scanConvex`/`xCheck` walk can pick an
  edge that is not on the hull and return a range that excludes the root
  (e.g. y = (-0.396, -0.014, 0.209, 0.834): root 0.378, range [0.322, 0.354]).
  `lrt_subd_hull_range` uses the exact form: the hull meets the axis in
  [min, max] of the axis crossings of all opposite-sign point pairs (plus
  points on the axis). Found by the Lean vectors.
* **Clip range of a patch.** `lrt_subd_clip_range` takes the hull of all 16
  points against the band, through the polygons of the per-column minima and
  maxima. Until 2026-12-22 it took the union of the four rows' own ranges,
  which loses hits when rows cross the axis in opposite directions (saddles,
  folded patches): 131 of 40000 known hits on random twisted patches in
  `test_lightrt_c_subd`, 0 with the hull. The earlier proof assumed all rows
  have the same sign beyond the range.
* **Leaf depth.** The depth re-evaluated on the cubic is checked against
  [zmin, zmax] again, so a farther hit never replaces a nearer one.
* **Rounding margins.** Bounds use `max(eps*1e-3, 2^-18 * |ray-space xy|,
  2^-19 * max(|scene bounds|, |org|))`. The clip uses a band |y| <= m/2 and
  convergence `eps + 2m`. The largest error of rotation plus crop measured on
  1.6M random patches (camera distance 0 to 10^4) is 7.4e-7 of the scene scale:
  below the bound margin (2^-19 = 1.9e-6), and 6.1e-7 in x and y, below the
  band (9.5e-7; the former m/4 = 4.8e-7 was not). Without this, two
  patches sharing an edge can both reject a ray through it (numerical cracks),
  and edge roots converge only linearly.

## Backends

| Backend | Source | Parity vs CPU |
| --- | --- | --- |
| CPU | `lightrt_c_subd.c` | reference |
| HIP | `lightrt_c_subd_gpu.cu` (`hipcc -x hip -ffp-contract=off`) | bit-exact |
| CUDA | same file (`nvcc --fmad=false`) | bit-exact |
| Vulkan compute | `vk/shaders/subd_trace.comp` + `subd_kernel.glsl` | same hit/miss; ties on shared edges |
| Vulkan ray query | same shader, `-DLRT_SUBD_RTX`: one procedural AABB per BVH leaf | same hit/miss; ties on shared edges |

The GLSL port marks every ordered float expression `precise`, but GLSL division
and sqrt are not correctly rounded, so on Vulkan a ray through a shared patch
edge may report the neighbour patch at the same t.

## Tests

```
make subd_test                 # CPU vs dense tessellation; watertight sheet
make subd_lean_vectors_test    # kernel vs exact Lean vectors (crop, no missed root)
make subd_hip_test  && ./lightrt_c_subd_hip_test [patches.bin ...]
make subd_cuda_test && ./lightrt_c_subd_cuda_test [patches.bin ...]
make subd_vk_test   && ./lightrt_c_subd_vk_test [patches.bin ...]
```

`patches.bin`: `uint32 n`, `n*48` floats, `n` transition bytes.

## Formal validation

* Lean (`formal/LightRT/Subd/Bezier.lean`, 0 sorry):
  * `crop_reparam`, `crop_ends`, `crop_reverse`: the kernel's crop is exact
    reparameterisation and reversal-invariant.
  * `bspline_to_bezier`: the conversion is the same polynomial.
  * Convex-hull bounds and `crop_bounds`: sub-patch boxes are conservative.
  * `clip_right_sound`, `clip_left_sound`: a curve above a line has no root
    beyond it (`patch_clip_right_sound`: a patch whose rows all lie on the same
    side).
* Lean (`formal/LightRT/Subd/ClipRange.lean`): the range the kernel computes.
  * `clipRange_sound`: a patch value within the band at (u, v) puts u inside
    `lrt_subd_clip_range`, whatever the signs of the control values.
  * `rowUnion_unsound`: the former per-row union is `[1/2, 1/2]` on a saddle
    that vanishes at u = 0.
* Lean (`formal/LightRT/Subd/ClipLoop.lean`): the loop of `lrt_subd_clip`, in
  exact arithmetic, for any rotation / convergence / clip-start choices.
  * `run_covers`: a hit always ends up inside an accepted leaf rectangle.
  * `run_terminates`, `run_stack`: it ends, with at most max_level + 1 pending
    entries (stack size 40 for level 32).
  * Not covered: float rounding (the margins above are measured, not proven)
    and the bilinear leaf test.
* `formal/SubdVec.lean` (`lake exe subdvec`) evaluates the model exactly over Q
  and writes `tests/subd_lean_vectors.txt`.
* Rocq (`formal/rocq/subd/ClipRange.v`): the four cases of the clip range (both
  ends, lower and upper polygon) by a separating line, independent of the Lean
  proof, and the saddle.
* Rocq (`formal/rocq/subd/Bezier.v`, `make` with the `lattix-rocq` switch, no
  Admitted): an independent proof of crop reparameterisation and reversal,
  convex hull for curve and patch, sub-patch bounds, and clip soundness.
