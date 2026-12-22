/-
  `lrt_ribbon_tube_hit` / `lrt_ribbon_tube_normal`.

  * `closest_cubic`: the kernel's cubic `g` is half the derivative of the
    squared distance between the axis and the ray's line, so its roots are the
    critical points of that distance.
  * `tube_normal`: along any motion of the point with its foot parameter `w`
    kept at `(P - C(w))·C'(w) = 0`, the rate of `|P - C(w)|² - r(w)²` is
    `2 (e - k C')·P'`, `k = r r' / (C'·C' - e·C'')`. So `e - k C'` is the
    gradient direction; `e` alone is right only for `r' = 0`.
  * `tube_bounds`: the padded control hull contains the tube.

  Not claimed: convergence of the kernel's Newton iteration to the first
  surface point. That is checked numerically (tests/test_lightrt_ribbon_kernel.c).
-/
import LightRT.Ribbon.Basic

namespace LightRT.Ribbon
open V3

theorem closest_cubic (q0 q1 q2 : V3 ℝ) (u : ℝ) :
    HasDerivAt (fun u => dot (add q0 (smul u (add q1 (smul u q2))))
        (add q0 (smul u (add q1 (smul u q2)))))
      (2 * (dot q0 q1 + (2 * dot q0 q2 + dot q1 q1) * u + 3 * dot q1 q2 * u ^ 2 +
        2 * dot q2 q2 * u ^ 3)) u := by
  have c : ∀ a b c : ℝ, HasDerivAt (fun u => a + u * (b + u * c)) (b + 2 * c * u) u := by
    intro a b c
    have h := ((hasDerivAt_id u).mul (((hasDerivAt_id u).mul_const c).const_add b)).const_add a
    simp only [id] at h
    exact h.congr_deriv (by ring)
  have hx := c q0.x q1.x q2.x
  have hy := c q0.y q1.y q2.y
  have hz := c q0.z q1.z q2.z
  have h := ((hx.mul hx).add (hy.mul hy)).add (hz.mul hz)
  refine (h.congr_deriv ?_).congr_of_eventuallyEq (Filter.Eventually.of_forall fun v => ?_)
  · simp only [dot]; ring
  · simp [dot, V3.add, smul]

/-- `P`, `C` as functions of a parameter `s`; `w s` is the foot parameter. All
derivatives at `s`: `P'`, `w' = ω`, `C'(w)`, `C''(w)`, `r'(w)`. -/
theorem tube_normal {P C C1 : ℝ → V3 ℝ} {r w : ℝ → ℝ} {s ω r1 : ℝ} {P1 C2 : V3 ℝ}
    (hPx : HasDerivAt (fun s => (P s).x) P1.x s) (hPy : HasDerivAt (fun s => (P s).y) P1.y s)
    (hPz : HasDerivAt (fun s => (P s).z) P1.z s) (hw : HasDerivAt w ω s)
    (hCx : HasDerivAt (fun u => (C u).x) (C1 (w s)).x (w s))
    (hCy : HasDerivAt (fun u => (C u).y) (C1 (w s)).y (w s))
    (hCz : HasDerivAt (fun u => (C u).z) (C1 (w s)).z (w s))
    (hDx : HasDerivAt (fun u => (C1 u).x) C2.x (w s))
    (hDy : HasDerivAt (fun u => (C1 u).y) C2.y (w s))
    (hDz : HasDerivAt (fun u => (C1 u).z) C2.z (w s))
    (hr : HasDerivAt r r1 (w s))
    (hfoot : ∀ s, dot (sub (P s) (C (w s))) (C1 (w s)) = 0)
    (hden : dot (C1 (w s)) (C1 (w s)) - dot (sub (P s) (C (w s))) C2 ≠ 0) :
    let e := sub (P s) (C (w s))
    let k := r (w s) * r1 / (dot (C1 (w s)) (C1 (w s)) - dot e C2)
    HasDerivAt (fun s => dot (sub (P s) (C (w s))) (sub (P s) (C (w s))) - r (w s) ^ 2)
      (2 * dot (sub e (smul k (C1 (w s)))) P1) s := by
  intro e k
  have ex := hPx.sub (hCx.comp s hw)
  have ey := hPy.sub (hCy.comp s hw)
  have ez := hPz.sub (hCz.comp s hw)
  have f := ((ex.mul (hDx.comp s hw)).add (ey.mul (hDy.comp s hw))).add (ez.mul (hDz.comp s hw))
  have f0 : HasDerivAt (fun s => dot (sub (P s) (C (w s))) (C1 (w s))) 0 s := by
    rw [show (fun s => dot (sub (P s) (C (w s))) (C1 (w s))) = fun _ => (0 : ℝ) from funext hfoot]
    exact hasDerivAt_const s 0
  have hω := f.unique (f0.congr_of_eventuallyEq (Filter.Eventually.of_forall fun v => by
    simp [dot, V3.sub, Function.comp]))
  have g := (((ex.mul ex).add (ey.mul ey)).add (ez.mul ez)).sub ((hr.comp s hw).pow 2)
  refine (g.congr_deriv ?_).congr_of_eventuallyEq (Filter.Eventually.of_forall fun v => by
    simp [dot, V3.sub, Function.comp])
  have h0 := hfoot s
  have hk : k * (dot (C1 (w s)) (C1 (w s)) - dot e C2) = r (w s) * r1 := div_mul_cancel₀ _ hden
  simp only [e, dot, V3.sub, smul, Function.comp, Pi.sub_apply] at h0 hk hω ⊢
  push_cast
  linear_combination (-2 * ω) * h0 + (2 * ω) * hk + (2 * k) * hω

/-- One coordinate of the tube: a point within `r(u)` of `C(u)`. -/
theorem tube_bounds {a b c lo hi r0 r1 r u x : ℝ} (hu : 0 ≤ u) (hu1 : u ≤ 1)
    (ha : lo ≤ a ∧ a ≤ hi) (hb : lo ≤ b ∧ b ≤ hi) (hc : lo ≤ c ∧ c ≤ hi) (h0 : r0 ≤ r)
    (h1 : r1 ≤ r)
    (hx : |x - ((1 - u) ^ 2 * a + (2 * u * (1 - u) * b + u ^ 2 * c))| ≤ r0 + u * (r1 - r0)) :
    lo - r ≤ x ∧ x ≤ hi + r := by
  have hr : r0 + u * (r1 - r0) ≤ r := by nlinarith
  have hc := bern2_mem hu hu1 ha hb hc
  rw [abs_le] at hx
  constructor <;> linarith [hc.1, hc.2, hx.1, hx.2]

end LightRT.Ribbon
