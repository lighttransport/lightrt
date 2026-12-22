/-
  Exact test vectors for lrt_ribbon_strip_hit (tests/test_ribbon_lean_vectors.c):

    strip p0 p1 p2 w0 w1 org dir  t u v

  `org + t dir = C(u) + v w(u)` holds exactly, `dir × w(u) ≠ 0`; the kernel,
  given the window [t - 1/1024, t + 1/1024], must return t, u, v (LightRT.Ribbon
  `strip_iff`). Rays with a second root or a nearly tangent one are left out.
  Numbers are printed as numerator/denominator.
-/
import LightRT.Ribbon.Strip

open LightRT.Ribbon V3

def rnd (s : UInt64) : UInt64 × Int :=
  let s := s * 6364136223846793005 + 1442695040888963407
  (s, ((s >>> 33) % 65).toNat - 32)

def q (x : ℚ) : String := s!"{x.num}/{x.den}"
def qv (v : V3 ℚ) : String := s!"{q v.x} {q v.y} {q v.z}"

def main : IO Unit := do
  let mut s : UInt64 := 20261222
  let mut n := 0
  while n < 3000 do
    let mut a : Array ℚ := #[]
    for _ in [0:21] do
      let (s1, x) := rnd s
      s := s1
      a := a.push ((x : ℚ) / 32)
    let v := fun k => (⟨a[k]!, a[k + 1]!, a[k + 2]!⟩ : V3 ℚ)
    let p0 := v 0; let p1 := v 3; let p2 := v 6
    let w0 := smul (1 / 4) (v 9); let w1 := smul (1 / 4) (v 12)
    let d := v 15
    let u : ℚ := (a[18]! + 1) * 15 / 32 + 1 / 32
    let vv : ℚ := a[19]! * 15 / 16
    let t : ℚ := 2 + a[20]!
    let w := width w0 w1 u
    let o := sub (add (axis p0 p1 p2 u) (smul vv w)) (smul t d)
    let k := fun x => det3 (sub (axis p0 p1 p2 x) o) d (width w0 w1 x)
    if k u ≠ 0 then throw (IO.userError "strip_iff violated")
    let nn := dot (cross d w) (cross d w)
    -- well separated, transversal root
    let h : ℚ := 1 / 256
    let kp := k (u + h); let km := k (u - h)
    if nn > 1 / 1024 ∧ kp * km < 0 ∧ |kp - km| > 1 / 4096 then
      n := n + 1
      IO.println s!"strip {qv p0} {qv p1} {qv p2} {qv w0} {qv w1} {qv o} {qv d} {q t} {q u} {q vv}"
