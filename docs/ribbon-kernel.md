# Quadratic ribbon segments (`lightrt_ribbon_kernel.h`)

One C header, included by the CPU tests and by CUDA and HIP programs, with the
ray tests for one quadratic Bezier segment:

| Function | Surface |
| --- | --- |
| `lrt_ribbon_tube_hit` | round tube, radius linear in u, closed by end spheres |
| `lrt_ribbon_strip_hit` | flat strip C(u) + v w(u), v in [-1, 1], w linear |
| `lrt_ribbon_*_normal` | normal from the hit point and u alone |
| `lrt_ribbon_bounds`, `lrt_ribbon_tmin` | box and self-intersection distance |

GLSL ports mirror it (lusdview `vk/shaders/raytrace.comp`).

* **Scale.** The cubic's coefficients are normalized before solving. They are of
  order length^2, and the former absolute tolerances dropped the roots of short
  segments: at 1e-4 units, 87% of the tube hits. `lightrt_c_tri.c`
  (`tri_poly_roots_01`) had the same defect and fix.
* **Tapered tubes.** The normal is `e - r r' C' / (C'.C' - e.C'')`, `e = P - C`.
  `e` alone is off by about the slope of the radius.
* **Glancing rays** along bent tubes: Newton runs up to 8 steps and stops when
  converged. About 0.1% of random rays still miss or land on a farther part.

## Tests

```
make ribbon_test           # brute-force double references, exact Lean vectors
make ribbon_lean_vectors   # regenerate the vectors (needs Lean)
make rocq                  # Rocq proofs of the subd and ribbon parts
```

## Formal validation

* Lean `formal/LightRT/Ribbon/` (0 sorry):
  * `Strip.lean`: the cubic's coefficients; a ray meets the strip line at u iff
    u is a root, with exactly the recovered (t, v), when `dir x w(u) != 0`.
  * `Tube.lean`: the cubic is the derivative of the squared ray-axis distance;
    the tapered normal is the surface gradient.
  * `Basic.lean`: the Bernstein no-root test. Both: the boxes contain the
    segment.
  * `Split.lean`: a cubic split into two quadratics is within |D|/54 of it, D the
    third difference (sharp), and tangent-continuous.
* Rocq `formal/rocq/ribbon/Ribbon.v`: the strip and the boxes, independently.
* Not proven: that Newton reaches the first surface point of the tube, and
  float rounding. Both are covered by the numeric tests only.
