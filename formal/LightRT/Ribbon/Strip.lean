/-
  `lrt_ribbon_strip_hit`: the flat strip `S(u, v) = C(u) + v w(u)`, `w` linear.

  * `strip_cubic`: the kernel's four coefficients are `((C(u) - O) × d) · w(u)`.
  * `strip_iff`: where `d × w(u) ≠ 0`, the ray meets the strip's line at `u` in
    exactly one `(t, v)`, exactly when `u` is a root, and `(t, v)` is what the
    kernel recovers.
  * `strip_degenerate`: where `d ∥ w(u)`, every such `u` is a root and carries
    no `(t, v)`; the kernel skips it (the ray runs along the strip's width).
  * `strip_bounds`: the padded control hull contains the strip.
-/
import LightRT.Ribbon.Basic

namespace LightRT.Ribbon
open V3
variable {K : Type*} [Field K]

def width (w0 w1 : V3 K) (u : K) : V3 K := add w0 (smul u (sub w1 w0))

/-- `(Co × d) · w`, `Co = C(u) - O`. -/
def det3 (Co d w : V3 K) : K := dot (cross Co d) w

theorem strip_cubic (p0 p1 p2 w0 w1 O d : V3 K) (u : K) :
    let q0 := cross (sub p0 O) d
    let q1 := cross (smul 2 (sub p1 p0)) d
    let q2 := cross (add (sub p0 (smul 2 p1)) p2) d
    let dw := sub w1 w0
    det3 (sub (axis p0 p1 p2 u) O) d (width w0 w1 u) =
      dot q0 w0 + (dot q1 w0 + dot q0 dw) * u + (dot q2 w0 + dot q1 dw) * u ^ 2 +
        dot q2 dw * u ^ 3 := by
  simp only [det3, axis, width, V3.add, V3.sub, smul, dot, cross]; ring

theorem frame_identity (Co d w : V3 K) :
    smul (dot (cross d w) (cross d w)) Co =
      add (smul (det3 Co d w) (cross d w))
        (sub (smul (dot (cross Co w) (cross d w)) d) (smul (dot (cross Co d) (cross d w)) w)) := by
  ext <;> simp only [det3, V3.add, V3.sub, smul, dot, cross] <;> ring

/-- Ray and strip line at one `u`: `O + t d = C + v w`. -/
theorem strip_iff {O d C w : V3 K} (hn : dot (cross d w) (cross d w) ≠ 0) (t v : K) :
    add O (smul t d) = add C (smul v w) ↔
      det3 (sub C O) d w = 0 ∧
        t = dot (cross (sub C O) w) (cross d w) / dot (cross d w) (cross d w) ∧
        v = dot (cross (sub C O) d) (cross d w) / dot (cross d w) (cross d w) := by
  constructor
  · intro h
    have hx := congrArg V3.x h
    have hy := congrArg V3.y h
    have hz := congrArg V3.z h
    simp only [V3.add, smul] at hx hy hz
    have cx : C.x = O.x + t * d.x - v * w.x := by linear_combination -hx
    have cy : C.y = O.y + t * d.y - v * w.y := by linear_combination -hy
    have cz : C.z = O.z + t * d.z - v * w.z := by linear_combination -hz
    refine ⟨?_, ?_, ?_⟩
    · simp only [det3, V3.sub, dot, cross, cx, cy, cz]; ring
    · rw [eq_div_iff hn]; simp only [V3.sub, dot, cross, cx, cy, cz]; ring
    · rw [eq_div_iff hn]; simp only [V3.sub, dot, cross, cx, cy, cz]; ring
  · rintro ⟨h0, rfl, rfl⟩
    have f := frame_identity (sub C O) d w
    rw [h0] at f
    set N := dot (cross d w) (cross d w) with hN
    set T := dot (cross (sub C O) w) (cross d w)
    set Vv := dot (cross (sub C O) d) (cross d w)
    have hx := congrArg V3.x f
    have hy := congrArg V3.y f
    have hz := congrArg V3.z f
    simp only [V3.add, V3.sub, smul, zero_mul, zero_add] at hx hy hz
    ext <;> simp only [V3.add, smul] <;> field_simp
    · linear_combination -hx
    · linear_combination -hy
    · linear_combination -hz

theorem strip_degenerate {Co d w : V3 K} (h : cross d w = ⟨0, 0, 0⟩) : det3 Co d w = 0 := by
  have e : det3 Co d w = dot Co (cross d w) := by simp only [det3, dot, cross]; ring
  rw [e, h]; simp [dot]

/-- One coordinate of the strip: `|w0|, |w1| ≤ r` in that coordinate. -/
theorem strip_bounds {a b c w0 w1 lo hi r u v : ℝ} (hu : 0 ≤ u) (hu1 : u ≤ 1) (hv : |v| ≤ 1)
    (ha : lo ≤ a ∧ a ≤ hi) (hb : lo ≤ b ∧ b ≤ hi) (hc : lo ≤ c ∧ c ≤ hi) (h0 : |w0| ≤ r)
    (h1 : |w1| ≤ r) :
    let s := (1 - u) ^ 2 * a + (2 * u * (1 - u) * b + u ^ 2 * c) + v * (w0 + u * (w1 - w0))
    lo - r ≤ s ∧ s ≤ hi + r := by
  intro s
  have hw : |w0 + u * (w1 - w0)| ≤ r := by
    rw [abs_le] at h0 h1 ⊢
    constructor <;> nlinarith
  have hvw : |v * (w0 + u * (w1 - w0))| ≤ r := by
    rw [abs_mul]
    exact (mul_le_of_le_one_left (abs_nonneg _) hv).trans hw
  have hc := bern2_mem hu hu1 ha hb hc
  rw [abs_le] at hvw
  constructor <;> simp only [s] <;> linarith [hc.1, hc.2, hvw.1, hvw.2]

end LightRT.Ribbon
