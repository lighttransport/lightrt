/-
  Vectors and the quadratic axis of `lightrt_ribbon_kernel.h`, by components.
-/
import Mathlib

namespace LightRT.Ribbon

@[ext] structure V3 (K : Type*) where
  x : K
  y : K
  z : K

variable {K : Type*} [Field K]

namespace V3
def add (a b : V3 K) : V3 K := ⟨a.x + b.x, a.y + b.y, a.z + b.z⟩
def sub (a b : V3 K) : V3 K := ⟨a.x - b.x, a.y - b.y, a.z - b.z⟩
def smul (s : K) (a : V3 K) : V3 K := ⟨s * a.x, s * a.y, s * a.z⟩
def dot (a b : V3 K) : K := a.x * b.x + a.y * b.y + a.z * b.z
def cross (a b : V3 K) : V3 K :=
  ⟨a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x⟩
end V3
open V3

/-- `c0 + c1 u + c2 u²` with the kernel's coefficients of a quadratic Bézier. -/
def axis (p0 p1 p2 : V3 K) (u : K) : V3 K :=
  add p0 (add (smul u (smul 2 (sub p1 p0)))
    (smul (u ^ 2) (add (sub p0 (smul 2 p1)) p2)))

theorem axis_bernstein (p0 p1 p2 : V3 K) (u : K) :
    axis p0 p1 p2 u =
      add (smul ((1 - u) ^ 2) p0) (add (smul (2 * u * (1 - u)) p1) (smul (u ^ 2) p2)) := by
  ext <;> simp only [axis, V3.add, V3.sub, smul] <;> ring

/-- `lrt_rib_no_root`: four Bernstein coefficients of one strict sign leave no
root in `[0, 1]`. -/
theorem no_root_pos {c0 c1 c2 c3 u : ℝ} (h0 : 0 < c0) (h1 : 0 < c0 + c1 / 3)
    (h2 : 0 < c0 + 2 * c1 / 3 + c2 / 3) (h3 : 0 < c0 + c1 + c2 + c3)
    (hu : 0 ≤ u) (hu1 : u ≤ 1) : 0 < c0 + c1 * u + c2 * u ^ 2 + c3 * u ^ 3 := by
  have hv : 0 ≤ 1 - u := by linarith
  have e : c0 + c1 * u + c2 * u ^ 2 + c3 * u ^ 3 =
      (1 - u) ^ 3 * c0 + 3 * u * (1 - u) ^ 2 * (c0 + c1 / 3) +
        3 * u ^ 2 * (1 - u) * (c0 + 2 * c1 / 3 + c2 / 3) + u ^ 3 * (c0 + c1 + c2 + c3) := by ring
  rw [e]
  rcases hu.eq_or_lt with h | h
  · subst h; simpa using h0
  · have := mul_pos (pow_pos h 3) h3
    have := mul_nonneg (pow_nonneg hv 3) h0.le
    have := mul_nonneg (mul_nonneg (mul_nonneg (by norm_num : (0 : ℝ) ≤ 3) hu) (pow_nonneg hv 2)) h1.le
    have := mul_nonneg (mul_nonneg (mul_nonneg (by norm_num : (0 : ℝ) ≤ 3) (pow_nonneg hu 2)) hv) h2.le
    linarith

theorem no_root_neg {c0 c1 c2 c3 u : ℝ} (h0 : c0 < 0) (h1 : c0 + c1 / 3 < 0)
    (h2 : c0 + 2 * c1 / 3 + c2 / 3 < 0) (h3 : c0 + c1 + c2 + c3 < 0)
    (hu : 0 ≤ u) (hu1 : u ≤ 1) : c0 + c1 * u + c2 * u ^ 2 + c3 * u ^ 3 < 0 := by
  have := no_root_pos (c0 := -c0) (c1 := -c1) (c2 := -c2) (c3 := -c3) (u := u)
    (by linarith) (by linarith) (by linarith) (by linarith) hu hu1
  linarith

/-- The axis stays in the coordinate interval of its control points
(`lrt_ribbon_bounds`). -/
theorem bern2_mem {a b c lo hi u : ℝ} (hu : 0 ≤ u) (hu1 : u ≤ 1) (ha : lo ≤ a ∧ a ≤ hi)
    (hb : lo ≤ b ∧ b ≤ hi) (hc : lo ≤ c ∧ c ≤ hi) :
    lo ≤ (1 - u) ^ 2 * a + (2 * u * (1 - u) * b + u ^ 2 * c) ∧
      (1 - u) ^ 2 * a + (2 * u * (1 - u) * b + u ^ 2 * c) ≤ hi := by
  have h1 : 0 ≤ (1 - u) ^ 2 := sq_nonneg _
  have h2 : 0 ≤ 2 * u * (1 - u) := mul_nonneg (by linarith) (by linarith)
  have h3 : 0 ≤ u ^ 2 := sq_nonneg _
  constructor <;>
    nlinarith [mul_le_mul_of_nonneg_left ha.1 h1, mul_le_mul_of_nonneg_left hb.1 h2,
      mul_le_mul_of_nonneg_left hc.1 h3, mul_le_mul_of_nonneg_left ha.2 h1,
      mul_le_mul_of_nonneg_left hb.2 h2, mul_le_mul_of_nonneg_left hc.2 h3]

end LightRT.Ribbon
