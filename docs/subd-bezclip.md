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
* **Rounding margins.** Bounds use `max(eps*1e-3, 2^-18 * |ray-space xy|,
  2^-19 * max(|scene bounds|, |org|))`. The clip uses a band |y| <= m/4 (union of
  the hull crossings of y = +-m/4), and convergence `eps + 2m`. Without this, two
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
  * `clip_right_sound`, `clip_left_sound`, `patch_clip_right_sound`: one clip
    step never discards a root (curve and tensor-product patch, including the
    union over the four curves).
  * `formal/SubdVec.lean` (`lake exe subdvec`) evaluates the model exactly over
    Q and writes `tests/subd_lean_vectors.txt`.
* Rocq (`formal/rocq/subd/Bezier.v`, `make` with the `lattix-rocq` switch, no
  Admitted): an independent proof of crop reparameterisation and reversal,
  convex hull for curve and patch, sub-patch bounds, and clip soundness.
