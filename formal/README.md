# LightRT formal verification (Lean 4 + Mathlib)

This directory contains Lean 4 specifications of ray-tracing primitives over ℝ³: slab ray/AABB, Möller–Trumbore, Woop watertight, and BVH. It also contains a floating-point rounding model and robustness theorems, plus a **C → Lean bridge** that ties the specifications to the real `lightrt_c_tri.c`.

- `tools/c2lean.py` translates the scalar kernels into the MiniC deep embedding (`LightRT/C/Gen.lean`).
- MiniC runs IEEE binary32 bit-exactly (`LightRT/FP/Binary32.lean`).
- `tools/cdiff.py` checks that compiled C, MiniC and the Lean reference agree.

The plan, status, `sorry` count, review checklist and milestones are in [PLAN.md](PLAN.md).

```sh
make formal                                   # from the repo root: everything below
cd formal && lake exe cache get && lake build # specs + proofs (~1 min incremental)
python3 tools/c2lean.py --check               # Gen.lean matches lightrt_c_tri.c
python3 tools/cdiff.py --n 20000              # C == MiniC == Lean reference, bit-exact
python3 tools/cdiff.py --search-miss --n 200000   # slab false-miss search (+ inflated fix)
sh tools/count_sorry.sh; python3 tools/check_axioms.py
```

Requirements:
- elan, with the toolchain pinned in `lean-toolchain`
- `clang`, used for the AST, the layout probe, and cdiff with ASan/UBSan
- Python 3

MiniC, the logic files and `c2lean.py` were ported from tinygltf's `formal/` (MIT).

## BVH builder checks

Run `python3 tools/bvhcheck.py` from this directory. The dump includes
the original triangle count after scene generation, the spatial-split
policy and the reported wide depth. The validator checks preorder node
allocation, contiguous leaf blocks, fanout, depth and reachable IDs before
comparing rays. Object splits must preserve the input permutation. Spatial
splits may duplicate a triangle but must still cover every input ID.
The driver tests a leaf root, missing and repeated IDs, an invalid block
reference, understated depth and a skewed split with three levels left.

- `LightRT/BVH/Builder.lean` proves the remaining-depth budget for
  `tri_bounded_split` and derives the stack bound from the checked shape.
  `runAnyB_inputs` relates bounded any-hit to the original input IDs under
  containment, conservative box tests and consistent hit decisions per ID.
- `LightRT/BVH/Collapse.lean` models replacing an internal slot with its
  left child and appending the right child. Every such expansion preserves
  the primitive multiset and containment and keeps children strictly below
  the binary root in height. The choice of surface-area heuristic is free.

The Woop dump carries all nine original vertex words per input. For every
live slot, including spatial copies, `checkCopies` checks those words at
the stored ID. `input_coverage` combines this check with ID coverage and
a per-ray certificate. Every computed input hit has a reference with
the same ID and distance whose entire box path passes. This permits
clipped copies on other paths. The theorem assumes valid node indices
and the same leaf function on the stored words. Dump decoding and the
C per-slot results are trusted. The checks validate individual builder
outputs and do not prove the C implementation correct for all inputs.

### Exact geometry of spatial copies

`BVH/Spatial.lean` generalizes the geometry check to every ray for each
accepted Woop dump. `builder_sound` combines the shape, node index,
input ID and vertex word checks with a certificate for each input box.
It proves a stack bound and a path to the original triangle for every
exact half-open ray hit. Each path includes all ancestor boxes. A single
copy need not enclose the whole triangle.

The checker partitions the input AABB at faces of the candidate boxes.
Each closed cell needs one complete path enclosing it. All coordinates
are decoded as exact rationals. A failed check may reflect incomplete
coverage of empty space in the AABB. The condition is sufficient.
The checker rejects nonfinite data and the regression suite removes
part of a root slot in two spatial scenes without changing any IDs.

`split32_refines` connects unsigned division, subtraction and the masked
32-bit shift to the natural-number split model for depths below 96.
`split32_children` derives the child capacity bounds. The C depth test
exercises every depth including 63 and 64 and counts up to UINT32_MAX.
These results concern the arithmetic model and accepted C outputs.
They do not prove that every C execution produces an accepted output.

Unconditional original segment coverage is false. In
`EntryPrune.guard_counterexample` the ray can end at 1/8, before the
box at 1/4, while the leaf returns zero. The driver requires the
checker to flag this ray on both BVH4 and BVH8. The normal robust and
Woop replay sets require zero uncovered rays. The driver also rejects
a one-bit vertex mutation and swapped source rows.

## Closest-hit stack comparisons

For CPU triangle traversal with slab inflation, a queued raw entry is
discarded only when it is strictly greater than
`max(limit, fl(limit * TRI_SLAB_K))`. Raw Woop traversal uses the
original ray endpoint as the limit. MT uses the current best. The leaf still accepts only
`tmin ≤ t < best`. In the coplanar regression (seed 1, 500 triangles,
SAH BVH4, scene 3, ray 42 counting from one), the box entry rounds to
one while a leaf returns the binary32 word `0x3f7ffffe`. Comparing the
entry directly against one used to discard that leaf. Exact-nearest
traversal retains its separate lower-bound key comparison.

`Flat.runWith_spec` and `Flat.runBWith_eq` separate the pop policy from
the leaf test. `BVH/EntryPrune.lean` proves that a box passing the inflated
slab test at the current distance survives the pop. Its `run_root` theorem
uses the checked builder shape and capacity. It assumes containment,
conservative box decisions for computed leaf hits and an entry bounded
by the inflated hit distance. The geometric slab theorem alone cannot
establish these conditions for arbitrary rounded triangle hits or clipped
spatial references.

For raw Woop keys, `guard_counterexample` refutes the old 32u relative
margin in binary32. With gradual underflow the projected area is one
subnormal unit and the weighted depth at 1/4 rounds to zero. An earlier
hit at 1/8 then hides a smaller computed hit. `wtcheck` reproduces this
in BVH4 and BVH8 for single-hit and multi-hit queries.

With inflation enabled these walks use the original segment for child
tests and raw stack keys. This can cost more node visits. In the bounded
closest-hit model `fixed_candidates` proves that candidate enumeration
is independent of leaf outcomes. Given original segment coverage and
the usual tree and capacity invariants, `segment_root` proves the same
distance as folding over all leaves without any bound on the error in
their returned distances. This does not guarantee geometric accuracy
of a rounded hit or coverage by the original segment.

Run `python3 tools/bvhcheck.py --jobs 4` to replay up to four builds
concurrently. The default is one. Robust MT distances and the Woop
single-hit and first multi-hit distances are regression checks on the
test vectors. The optional high-precision path uses separate arithmetic
and its disagreement count is diagnostic.

## Lower-endpoint early exit

`-DLRT_TRI_EARLY_TMIN` enables an optional closest-hit exit after a
leaf in scalar, SSE BVH4 and AVX2 BVH8 traversal. `EntryPrune.floor_stop`
proves the distance is unchanged for any remaining candidate list with
accepted distances at least tmin. Strict leaf comparisons preserve the
first winner at a tie. Multi-hit queries must still collect other hits.

Build `tools/wtcheck.c` with the flags in its header, using `-O2`, with
and without the option. Run both binaries with `--bench-floor` for
20,000 rays at each endpoint over 512 overlapping layers. The benchmark
checks the winner and distance and reports CPU time. The control rays
start below the first layer and pay for the extra comparison. The
option stays off by default.

## FP64 triangle traversal

`wtcheck` compares `lrt_tri_intersect1_hp` against a direct scan over the
stored blocks using the same FP64 leaf kernel. A different hit flag or
nearest distance fails the test. The separate comparison against the
FP32 traversal is diagnostic. Rounding at vertices and edges can change
the answer even when both traversals match their own leaf scans.

Both root and child entry distances remain in double on the stack.
Separate reference and distance arrays occupy 12 KiB for 1,024 entries,
up from 8 KiB. With inflation enabled, a pop uses the same inclusive
margin as `tri_slab_hp`. The leaf still enforces the open upper endpoint.
`EntryPrune.hp_endpoint` and `hp_tiny_interval` check concrete rounding
witnesses for the old narrowing step. They do not model all FP64 leaf
operations or prove cross-precision equivalence.
