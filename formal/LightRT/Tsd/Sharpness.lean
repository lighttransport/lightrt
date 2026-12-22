/-
  LightUSD tinysubdiv: semi-sharp crease decay (DecrementSharpness,
  ChaikinChildEdgeSharpness) and the blend weight of a vertex whose rule changes.
-/
import Mathlib.Algebra.Order.Archimedean.Basic
import Mathlib.Algebra.Order.Floor.Semiring
import Mathlib.Algebra.BigOperators.Group.Finset.Basic
import Mathlib.Algebra.Order.BigOperators.Group.Finset
import Mathlib.Algebra.Order.Archimedean.Real.Basic
import Mathlib.Tactic

namespace LightRT.Tsd

noncomputable def decay (s : ℝ) : ℝ := if 10 ≤ s then 10 else if 1 < s then s - 1 else 0

theorem decay_nonneg (s : ℝ) : 0 ≤ decay s := by
  unfold decay; split_ifs <;> linarith

theorem decay_eq {s : ℝ} (h : s < 10) : decay s = max (s - 1) 0 := by
  unfold decay
  rw [ite_eq_right (not_le.2 h)]
  split_ifs with h1
  · rw [max_eq_left (by linarith)]
  · rw [max_eq_right (by linarith [not_lt.1 h1])]

theorem decay_iterate {s : ℝ} (h : s < 10) (h0 : 0 ≤ s) (k : ℕ) :
    decay^[k] s = max (s - k) 0 := by
  induction k with
  | zero => simp [h0]
  | succ k ih =>
    rw [Function.iterate_succ_apply', ih]
    have hk : (0 : ℝ) ≤ k := Nat.cast_nonneg k
    rw [decay_eq (max_lt (by linarith) (by norm_num))]
    push_cast
    rcases le_total (s - k) 0 with h1 | h1
    · rw [max_eq_right h1, max_eq_right (by norm_num), max_eq_right (by linarith)]
    · rw [max_eq_left h1]; congr 1; ring

/-- A semi-sharp crease is smooth after `⌈s⌉` levels ... -/
theorem decay_ceil {s : ℝ} (h : s < 10) (h0 : 0 ≤ s) : decay^[⌈s⌉₊] s = 0 := by
  rw [decay_iterate h h0, max_eq_right]
  linarith [Nat.le_ceil s]

/-- ... and not before. -/
theorem decay_pos {s : ℝ} (h : s < 10) (h0 : 0 ≤ s) {k : ℕ} (hk : k < ⌈s⌉₊) :
    0 < decay^[k] s := by
  rw [decay_iterate h h0]
  exact lt_max_of_lt_left (by linarith [Nat.lt_ceil.1 hk])

theorem decay_infinite (k : ℕ) : decay^[k] 10 = 10 := by
  induction k with
  | zero => rfl
  | succ k ih => rw [Function.iterate_succ_apply', ih]; norm_num [decay]

/-- Chaikin: edge `i` among the semi-sharp edges `J` at the vertex. -/
noncomputable def chaikin {ι : Type*} [DecidableEq ι] (J : Finset ι) (s : ι → ℝ) (i : ι) : ℝ :=
  max ((if 1 < J.card then 3 / 4 * s i + 1 / 4 * ((∑ j ∈ J, s j - s i) / ((J.card : ℝ) - 1))
        else s i) - 1) 0

theorem chaikin_nonneg {ι : Type*} [DecidableEq ι] (J : Finset ι) (s : ι → ℝ) (i : ι) :
    0 ≤ chaikin J s i := le_max_right _ _

/-- Chaikin sharpness falls by 1 per level relative to the sharpest edge at the
vertex, so it also vanishes, after `⌈m⌉` levels at the latest. -/
theorem chaikin_le {ι : Type*} [DecidableEq ι] {J : Finset ι} {s : ι → ℝ} {i : ι} (hi : i ∈ J)
    {m : ℝ} (hm : ∀ j ∈ J, s j ≤ m) : chaikin J s i ≤ max (m - 1) 0 := by
  unfold chaikin
  refine max_le_max (sub_le_sub_right ?_ 1) le_rfl
  have hsi := hm i hi
  split_ifs with h
  · have hc : (0 : ℝ) < (J.card : ℝ) - 1 := by
      have : (1 : ℝ) < J.card := by exact_mod_cast h
      linarith
    have hsum : ∑ j ∈ J, s j - s i ≤ ((J.card : ℝ) - 1) * m := by
      rw [← Finset.sum_erase_add J s hi]
      have := Finset.sum_le_card_nsmul (J.erase i) s m (fun j hj => hm j (Finset.mem_of_mem_erase hj))
      rw [Finset.card_erase_of_mem hi, nsmul_eq_mul, Nat.cast_sub (by omega)] at this
      push_cast at this
      linarith
    have : (∑ j ∈ J, s j - s i) / ((J.card : ℝ) - 1) ≤ m := by
      rw [div_le_iff₀ hc]; linarith
    linarith
  · exact hsi

/-- Blend weight of a vertex whose rule changes: the clamped mean of the
sharpnesses that vanish at this level (0 when there are none). -/
noncomputable def blendWeight {ι : Type*} (J : Finset ι) (s : ι → ℝ) : ℝ :=
  min ((∑ j ∈ J, s j) / J.card) 1

theorem blendWeight_mem {ι : Type*} {J : Finset ι} {s : ι → ℝ} (h : ∀ j ∈ J, 0 ≤ s j) :
    0 ≤ blendWeight J s ∧ blendWeight J s ≤ 1 :=
  ⟨le_min (div_nonneg (Finset.sum_nonneg h) (Nat.cast_nonneg _)) zero_le_one, min_le_right _ _⟩

end LightRT.Tsd
