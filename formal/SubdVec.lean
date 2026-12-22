/-
  Test-vector generator for the subd kernel (tests/test_subd_lean_vectors.c).
  Evaluates the definitions of LightRT/Subd/Bezier.lean exactly over ℚ:

    crop  p0 p1 p2 p3 s t  r0 r1 r2 r3      lrt_subd_crop_curve
    bsp   b0 b1 b2 b3      z0 z1 z2 z3      tsd::BsplineToBezier
    root  y0 y1 y2 y3  k                    exact sign change of bez y in
                                            [k/64, (k+1)/64]: the C hull clip
                                            range must cover it (no missed root,
                                            Bezier.lean clip_*_sound)

    clip  y00 .. y33  t0 t1  u              clipRange (tol = 1/1024) of a patch
                                            (row by row) with an exact zero at
                                            clip parameter u: lrt_subd_clip_range
                                            must return the same range, which
                                            covers u (ClipRange.lean
                                            clipRange_sound)

  Numbers are printed as `num/den`. Usage: lake exe subdvec > subd_vectors.txt
-/
import LightRT.Subd.ClipRange

open LightRT.Subd

def lcg (s : Nat) : Nat := (s * 6364136223846793005 + 1442695040888963407) % 2 ^ 64

/-- Rational in [-1, 1] with denominator 1024 (exact in binary32). -/
def rnd (s : Nat) : Nat × ℚ :=
  let s' := lcg s
  (s', ((((s' / 2 ^ 33) % 2049 : Nat) : ℚ) - 1024) / 1024)

/-- Rational in [0, 1] with denominator 256. -/
def rnd01 (s : Nat) : Nat × ℚ :=
  let s' := lcg s
  (s', (((s' / 2 ^ 33) % 257 : Nat) : ℚ) / 256)

def q (x : ℚ) : String := s!"{x.num}/{x.den}"

def sgn (x : ℚ) : Int := if x > 0 then 1 else if x < 0 then -1 else 0

def main : IO Unit := do
  let mut s : Nat := 20151204
  -- crop vectors
  for _ in [0:2000] do
    let (s1, p0) := rnd s; let (s2, p1) := rnd s1; let (s3, p2) := rnd s2
    let (s4, p3) := rnd s3; let (s5, a) := rnd01 s4; let (s6, b) := rnd01 s5
    s := s6
    let lo := min a b
    let hi := max a b
    let r := crop p0 p1 p2 p3 lo hi
    IO.println s!"crop {q p0} {q p1} {q p2} {q p3} {q lo} {q hi} {q r.1} {q r.2.1} {q r.2.2.1} {q r.2.2.2}"
  -- B-spline -> Bezier
  for _ in [0:500] do
    let (s1, b0) := rnd s; let (s2, b1) := rnd s1; let (s3, b2) := rnd s2
    let (s4, b3) := rnd s3
    s := s4
    let z := bsplineToBezier b0 b1 b2 b3
    IO.println s!"bsp {q b0} {q b1} {q b2} {q b3} {q z.1} {q z.2.1} {q z.2.2.1} {q z.2.2.2}"
  -- roots: brackets of exact sign changes on a 64-cell grid
  for _ in [0:3000] do
    let (s1, y0) := rnd s; let (s2, y1) := rnd s1; let (s3, y2) := rnd s2
    let (s4, y3) := rnd s3
    s := s4
    for k in [0:64] do
      let f0 := bez y0 y1 y2 y3 ((k : ℚ) / 64)
      let f1 := bez y0 y1 y2 y3 (((k + 1 : Nat) : ℚ) / 64)
      if sgn f0 * sgn f1 ≤ 0 then
        IO.println s!"root {q y0} {q y1} {q y2} {q y3} {k}"
  -- patches with an exact zero at (i/8, j/8); half of them twisted
  for n in [0:3000] do
    let mut a : Array ℚ := #[]
    for _ in [0:16] do
      let (s1, x) := rnd s
      s := s1
      a := a.push (((x * 16).floor : ℚ) / 16)
    if n % 2 = 1 then
      -- saddle-like: rows 0,1 rise, rows 2,3 fall
      for r in [0:4] do
        for c in [0:4] do
          let d : ℚ := (2 * (c : ℚ) - 3) / 4 * (if r < 2 then 1 else -1)
          a := a.set! (4 * r + c) (a[4 * r + c]! / 8 + d)
    let (s1, x) := rnd01 s
    let (s2, z) := rnd01 s1
    s := s2
    let u : ℚ := ((x * 8).floor : ℚ) / 8
    let v : ℚ := ((z * 8).floor : ℚ) / 8
    let b := a
    let y0 : Fin 4 → Fin 4 → ℚ := fun r c => b[4 * r.val + c.val]!
    let row := fun r : Fin 4 => bez (y0 r 0) (y0 r 1) (y0 r 2) (y0 r 3) u
    let c0 := bez (row 0) (row 1) (row 2) (row 3) v
    let y : Fin 4 → Fin 4 → ℚ := fun r c => y0 r c - c0
    match clipRange y (1 / 1024) with
    | none => throw (IO.userError "clipRange undefined on a patch with a zero")
    | some (t0, t1) =>
      let ys := String.intercalate " " (((List.range 16).map fun k => q (b[k]! - c0)))
      IO.println s!"clip {ys} {q t0} {q t1} {q u}"
