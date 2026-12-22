/-
  LightUSD tinysubdiv (tsd-limit.cc): the closed-form limit positions. Refining
  the one-ring once leaves them unchanged, for every valence, and the vertex
  converges to them geometrically.
-/
import LightRT.Tsd.Masks
import Mathlib.Analysis.SpecificLimits.Normed
import Mathlib.Data.ZMod.Basic

namespace LightRT.Tsd

open Finset

variable {E : Type*} [AddCommGroup E] [Module ℝ E]

/-- One-ring of an interior vertex: neighbours `e k`, and `f k` diagonal in the
quad between `e k` and `e (k+1)`. -/
structure Ring (n : ℕ) (E : Type*) where
  v : E
  e : ZMod n → E
  f : ZMod n → E

variable {n : ℕ} [NeZero n]

/-- Catmull-Clark on the one-ring; the refined ring has the same shape. -/
noncomputable def Ring.refine (r : Ring n E) : Ring n E :=
  let c := fun k => (1 / 4 : ℝ) • (r.v + r.e k + r.f k + r.e (k + 1))
  { v := ((n - 2) / n : ℝ) • r.v + (1 / (n * n) : ℝ) • ∑ k, r.e k + (1 / (n * n) : ℝ) • ∑ k, c k
    e := fun k => (1 / 4 : ℝ) • (r.v + r.e k) + (1 / 4 : ℝ) • (c k + c (k - 1))
    f := c }

noncomputable def Ring.limit (r : Ring n E) : E :=
  (1 / (n * (n + 5)) : ℝ) • (((n * n : ℝ)) • r.v + (4 : ℝ) • ∑ k, r.e k + ∑ k, r.f k)

omit [Module ℝ E] in
theorem sum_shift (g : ZMod n → E) (a : ZMod n) : ∑ k, g (k + a) = ∑ k, g k :=
  Equiv.sum_comp (Equiv.addRight a) g

theorem sum_f (r : Ring n E) :
    ∑ k, r.refine.f k = (1 / 4 : ℝ) • ((n : ℝ) • r.v + (2 : ℝ) • ∑ k, r.e k + ∑ k, r.f k) := by
  simp only [Ring.refine, ← smul_sum, sum_add_distrib, sum_shift r.e 1, sum_const, card_univ,
    ZMod.card, ← Nat.cast_smul_eq_nsmul ℝ]
  module

theorem sum_e (r : Ring n E) :
    ∑ k, r.refine.e k = (1 / 4 : ℝ) • ((n : ℝ) • r.v + ∑ k, r.e k + (2 : ℝ) • ∑ k, r.refine.f k) := by
  have h : ∑ k, r.refine.f (k - 1) = ∑ k, r.refine.f k := by
    simpa [sub_eq_add_neg] using sum_shift r.refine.f (-1)
  have : ∀ k, r.refine.e k = (1 / 4 : ℝ) • (r.v + r.e k) + (1 / 4 : ℝ) • (r.refine.f k + r.refine.f (k - 1)) :=
    fun _ => rfl
  simp only [this, sum_add_distrib, ← smul_sum, h, sum_const, card_univ, ZMod.card,
    ← Nat.cast_smul_eq_nsmul ℝ]
  module

theorem refine_v (r : Ring n E) :
    r.refine.v = ((n - 2) / n : ℝ) • r.v + (1 / (n * n) : ℝ) • ∑ k, r.e k
      + (1 / (n * n) : ℝ) • ∑ k, r.refine.f k := rfl

theorem limit_refine (r : Ring n E) : r.refine.limit = r.limit := by
  have n0 : (n : ℝ) ≠ 0 := NeZero.ne _
  unfold Ring.limit
  rw [sum_e, refine_v, sum_f]
  match_scalars <;> field_simp <;> ring

/-! ### Convergence -/

section Normed
variable {E : Type*} [NormedAddCommGroup E] [NormedSpace ℝ E]

/-- Deviations of the vertex and of the mean neighbour from the limit. -/
noncomputable def Ring.a (r : Ring n E) : E := r.v - r.limit
noncomputable def Ring.b (r : Ring n E) : E := (1 / n : ℝ) • ∑ k, r.e k - r.limit

theorem a_refine (r : Ring n E) :
    r.refine.a = (3 / 4 - 7 / (4 * n) : ℝ) • r.a + (1 / (2 * n) : ℝ) • r.b := by
  have n0 : (n : ℝ) ≠ 0 := NeZero.ne _
  have n5 : (n : ℝ) + 5 ≠ 0 := by positivity
  unfold Ring.a Ring.b
  rw [limit_refine, refine_v, sum_f]
  unfold Ring.limit
  match_scalars <;> field_simp <;> ring

theorem b_refine (r : Ring n E) : r.refine.b = ((3 - n) / 8 : ℝ) • r.a := by
  have n0 : (n : ℝ) ≠ 0 := NeZero.ne _
  have n5 : (n : ℝ) + 5 ≠ 0 := by positivity
  unfold Ring.a Ring.b
  rw [limit_refine, sum_e, sum_f]
  unfold Ring.limit
  match_scalars <;> field_simp <;> ring

noncomputable def Ring.dev (r : Ring n E) : ℝ := max ‖r.a‖ (4 / n * ‖r.b‖)

theorem dev_refine (hn : 3 ≤ n) (r : Ring n E) : r.refine.dev ≤ 7 / 8 * r.dev := by
  have n3 : (3 : ℝ) ≤ n := by exact_mod_cast hn
  have n0 : (0 : ℝ) < n := by linarith
  have ha : ‖r.a‖ ≤ r.dev := le_max_left _ _
  have hb : 4 / n * ‖r.b‖ ≤ r.dev := le_max_right _ _
  have hd : 0 ≤ r.dev := (norm_nonneg _).trans ha
  refine max_le ?_ ?_
  · rw [a_refine]
    refine (norm_add_le _ _).trans ?_
    rw [norm_smul, norm_smul, Real.norm_eq_abs, Real.norm_eq_abs,
      abs_of_pos (by positivity : (0 : ℝ) < 1 / (2 * n))]
    have h7 : 7 / (4 * (n : ℝ)) ≤ 3 / 4 := by rw [div_le_iff₀ (by positivity)]; linarith
    have h7' : 0 < 7 / (4 * (n : ℝ)) := by positivity
    rw [abs_of_nonneg (by linarith)]
    have e : 1 / (2 * (n : ℝ)) * ‖r.b‖ = 1 / 8 * (4 / n * ‖r.b‖) := by ring
    rw [e]
    have : (3 / 4 - 7 / (4 * (n : ℝ))) * ‖r.a‖ ≤ 3 / 4 * r.dev :=
      mul_le_mul (by linarith) ha (norm_nonneg _) (by norm_num)
    linarith
  · rw [b_refine, norm_smul, Real.norm_eq_abs, abs_of_nonpos (by linarith)]
    have e : 4 / (n : ℝ) * (-((3 - n) / 8) * ‖r.a‖) = (1 / 2 - 3 / (2 * n)) * ‖r.a‖ := by
      field_simp; ring
    rw [e]
    have : 0 < 3 / (2 * (n : ℝ)) := by positivity
    nlinarith [norm_nonneg r.a]

/-- The Catmull-Clark vertex converges to the closed-form limit, valence ≥ 3. -/
theorem vertex_tendsto (hn : 3 ≤ n) (r : Ring n E) :
    Filter.Tendsto (fun k => (Ring.refine^[k] r).v) Filter.atTop (nhds r.limit) := by
  have hl : ∀ k, (Ring.refine^[k] r).limit = r.limit := by
    intro k; induction k with
    | zero => rfl
    | succ k ih => rw [Function.iterate_succ_apply', limit_refine, ih]
  have hd : ∀ k, (Ring.refine^[k] r).dev ≤ (7 / 8) ^ k * r.dev := by
    intro k; induction k with
    | zero => simp
    | succ k ih =>
      rw [Function.iterate_succ_apply', pow_succ]
      refine (dev_refine hn _).trans ?_
      linarith [mul_le_mul_of_nonneg_left ih (by norm_num : (0 : ℝ) ≤ 7 / 8)]
  rw [tendsto_iff_norm_sub_tendsto_zero]
  refine squeeze_zero (fun _ => norm_nonneg _) (g := fun k => (7 / 8 : ℝ) ^ k * r.dev) (fun k => ?_) ?_
  · have := (le_max_left _ _ : ‖(Ring.refine^[k] r).a‖ ≤ _).trans (hd k)
    rwa [Ring.a, hl] at this
  · simpa using (tendsto_pow_atTop_nhds_zero_of_lt_one (r := (7 / 8 : ℝ)) (by norm_num) (by norm_num)).mul_const r.dev

end Normed

/-! ### Creases and Loop -/

/-- Crease (and boundary) vertex: limit `(4 v + a + b) / 6`. -/
theorem crease_limit_refine (v a b : E) :
    (1 / 6 : ℝ) • ((4 : ℝ) • vertCrease v a b + (1 / 2 : ℝ) • (v + a) + (1 / 2 : ℝ) • (v + b))
      = (1 / 6 : ℝ) • ((4 : ℝ) • v + a + b) := by
  unfold vertCrease; module

/-- The deviation shrinks by 1/4 per level. -/
theorem crease_contracts (v a b : E) :
    vertCrease v a b - (1 / 6 : ℝ) • ((4 : ℝ) • v + a + b)
      = (1 / 4 : ℝ) • (v - (1 / 6 : ℝ) • ((4 : ℝ) • v + a + b)) := by
  unfold vertCrease; module

noncomputable def loopLimitWeight (n : ℕ) : ℝ := 1 / (3 / (8 * loopWeight n) + n)
noncomputable def loopLimit (v : E) (e : ZMod n → E) : E :=
  (1 - n * loopLimitWeight n) • v + loopLimitWeight n • ∑ k, e k
noncomputable def loopV (v : E) (e : ZMod n → E) : E :=
  (1 - n * loopWeight n) • v + loopWeight n • ∑ k, e k
noncomputable def loopE (v : E) (e : ZMod n → E) (k : ZMod n) : E :=
  loopEdge v (e k) (e (k - 1)) (e (k + 1))

theorem loop_sum (v : E) (e : ZMod n → E) :
    ∑ k, loopE v e k = (3 / 8 * n : ℝ) • v + (5 / 8 : ℝ) • ∑ k, e k := by
  have h : ∑ k, e (k - 1) = ∑ k, e k := by simpa [sub_eq_add_neg] using sum_shift e (-1)
  simp only [loopE, loopEdge, sum_add_distrib, ← smul_sum, sum_shift e 1, h, sum_const, card_univ,
    ZMod.card, ← Nat.cast_smul_eq_nsmul ℝ]
  module

theorem loopLimitWeight_eq : 3 / 8 * loopLimitWeight n = loopWeight n * (1 - n * loopLimitWeight n) := by
  have hw := (loopWeight_bounds (NeZero.pos n)).1
  have : (0 : ℝ) < 3 + n * (8 * loopWeight n) := by positivity
  unfold loopLimitWeight
  field_simp
  ring

theorem loop_limit_refine (v : E) (e : ZMod n → E) :
    loopLimit (loopV v e) (loopE v e) = loopLimit v e := by
  have h := loopLimitWeight_eq (n := n)
  unfold loopLimit
  rw [loop_sum]
  unfold loopV
  match_scalars
  · linear_combination (n : ℝ) * h
  · linear_combination -h

/-- Loop's deviation shrinks by `β² ≤ 25/64` per level. -/
theorem loop_contracts (v : E) (e : ZMod n → E) :
    loopV v e - loopLimit v e = (loopBeta n ^ 2) • (v - loopLimit v e) := by
  have h := loopLimitWeight_eq (n := n)
  have hb := (loopWeight_bounds (NeZero.pos n)).2
  have hb' : loopBeta n ^ 2 = 5 / 8 - n * loopWeight n := by linarith
  rw [hb']
  unfold loopV loopLimit
  match_scalars
  · linear_combination (n : ℝ) * h
  · linear_combination -h

end LightRT.Tsd
