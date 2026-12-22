/-
  Cubic → two quadratics (lusdview `SplitToQuadratics`), per coordinate:
  inner controls `a = p0 + 3/4 (p1 - p0)`, `b = p3 + 3/4 (p2 - p3)`, joint
  `m = (a + b) / 2`.

  * `split_mid`: the joint is the cubic at 1/2.
  * `split_left` / `split_right`: the exact error is `D t² (t - 1/2)` on the
    left half, `D (1-t)² (t - 1/2)` on the right, `D = p3 - 3 p2 + 3 p1 - p0`.
    (So the end tangents agree: the error has a double zero at each end.)
  * `split_joint`: tangent-continuous at the joint.
  * `split_error`: `|error| ≤ |D| / 54`, attained at `t = 1/3`
    (one quadratic: `√3/36 |D|`, 2.6 times as much).
-/
import Mathlib

namespace LightRT.Ribbon

noncomputable section

def cub (p0 p1 p2 p3 t : ℝ) : ℝ :=
  (1 - t) ^ 3 * p0 + 3 * t * (1 - t) ^ 2 * p1 + 3 * t ^ 2 * (1 - t) * p2 + t ^ 3 * p3
def quad (a b c t : ℝ) : ℝ := (1 - t) ^ 2 * a + 2 * t * (1 - t) * b + t ^ 2 * c

def innerA (p0 p1 : ℝ) : ℝ := p0 + 3 / 4 * (p1 - p0)
def innerB (p2 p3 : ℝ) : ℝ := p3 + 3 / 4 * (p2 - p3)
def joint (p0 p1 p2 p3 : ℝ) : ℝ := (innerA p0 p1 + innerB p2 p3) / 2
def third (p0 p1 p2 p3 : ℝ) : ℝ := p3 - 3 * p2 + 3 * p1 - p0

variable (p0 p1 p2 p3 t : ℝ)

theorem split_mid : joint p0 p1 p2 p3 = cub p0 p1 p2 p3 (1 / 2) := by
  simp only [joint, innerA, innerB, cub]; ring

theorem split_left : cub p0 p1 p2 p3 t - quad p0 (innerA p0 p1) (joint p0 p1 p2 p3) (2 * t) =
    third p0 p1 p2 p3 * (t ^ 2 * (t - 1 / 2)) := by
  simp only [joint, innerA, innerB, cub, quad, third]; ring

theorem split_right :
    cub p0 p1 p2 p3 t - quad (joint p0 p1 p2 p3) (innerB p2 p3) p3 (2 * t - 1) =
      third p0 p1 p2 p3 * ((1 - t) ^ 2 * (t - 1 / 2)) := by
  simp only [joint, innerA, innerB, cub, quad, third]; ring

/-- End tangents of the two pieces at the joint (both `2 ×` control leg). -/
theorem split_joint : joint p0 p1 p2 p3 - innerA p0 p1 = innerB p2 p3 - joint p0 p1 p2 p3 := by
  simp only [joint]; ring

theorem bump_le {t : ℝ} (h0 : 0 ≤ t) (h1 : t ≤ 1 / 2) : |t ^ 2 * (t - 1 / 2)| ≤ 1 / 54 := by
  rw [abs_le]
  constructor
  · nlinarith [mul_nonneg (sq_nonneg (t - 1 / 3)) (by linarith : (0 : ℝ) ≤ t + 1 / 6)]
  · nlinarith [mul_nonneg (sq_nonneg t) (by linarith : (0 : ℝ) ≤ 1 / 2 - t)]

theorem split_error (h0 : 0 ≤ t) (h1 : t ≤ 1) :
    |cub p0 p1 p2 p3 t -
      (if t ≤ 1 / 2 then quad p0 (innerA p0 p1) (joint p0 p1 p2 p3) (2 * t)
       else quad (joint p0 p1 p2 p3) (innerB p2 p3) p3 (2 * t - 1))| ≤
      |third p0 p1 p2 p3| / 54 := by
  have hD := abs_nonneg (third p0 p1 p2 p3)
  split_ifs with h
  · rw [split_left, abs_mul]
    nlinarith [mul_le_mul_of_nonneg_left (bump_le h0 h) hD]
  · rw [split_right, abs_mul]
    have e : (1 - t) ^ 2 * (t - 1 / 2) = -((1 - t) ^ 2 * ((1 - t) - 1 / 2)) := by ring
    rw [e, abs_neg]
    nlinarith [mul_le_mul_of_nonneg_left (bump_le (t := 1 - t) (by linarith)
      (by linarith [not_le.1 h])) hD]

/-- The bound is attained. -/
theorem split_error_sharp : |third p0 p1 p2 p3 * ((1 / 3 : ℝ) ^ 2 * (1 / 3 - 1 / 2))| =
    |third p0 p1 p2 p3| / 54 := by
  rw [abs_mul]; norm_num; ring

end

end LightRT.Ribbon
