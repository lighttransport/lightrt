/-
  LightUSD tinysubdiv (tsd-kernel.hh): every refined point is a convex
  combination of parent points. Stated as membership in any convex set that
  contains the inputs; for a one-point set this says that the weights sum to 1.
-/
import Mathlib.Analysis.Convex.Combination
import Mathlib.Analysis.SpecialFunctions.Trigonometric.Basic

namespace LightRT.Tsd

variable {E : Type*} [AddCommGroup E] [Module ℝ E]

/-- `ComputeFaceChild`: the centroid. -/
noncomputable def faceChild {n : ℕ} (p : Fin n → E) : E := (1 / n : ℝ) • ∑ i, p i

/-- Edge child before crease blending: `vw` on the ends, `fw` on the centroids. -/
noncomputable def edgeSmooth (fw : ℝ) (p0 p1 f0 f1 : E) : E :=
  ((1 - 2 * fw) / 2) • (p0 + p1) + fw • (f0 + f1)

/-- Face weight of the smooth-triangle rule (`tri0`, `tri1`: the face is a triangle). -/
noncomputable def faceWeight (tri0 tri1 : Bool) : ℝ :=
  ((if tri0 then 47 / 100 else 1 / 4) + (if tri1 then 47 / 100 else 1 / 4)) / 2

/-- Fractional crease: blend towards `b` by `k`. -/
def blend (k : ℝ) (a b : E) : E := (1 - k) • a + k • b

/-- Smooth vertex child, valence `n`: `e` are the neighbours, `f` the centroids. -/
noncomputable def vertSmooth {n : ℕ} (v : E) (e f : Fin n → E) : E :=
  ((n - 2) / n : ℝ) • v + (1 / (n * n) : ℝ) • ∑ i, e i + (1 / (n * n) : ℝ) • ∑ i, f i

/-- Crease vertex child. -/
noncomputable def vertCrease (v a b : E) : E := (3 / 4 : ℝ) • v + (1 / 8 : ℝ) • a + (1 / 8 : ℝ) • b

/-- Loop's interior edge child. -/
noncomputable def loopEdge (p0 p1 q0 q1 : E) : E :=
  (3 / 8 : ℝ) • (p0 + p1) + (1 / 8 : ℝ) • (q0 + q1)

noncomputable def loopBeta (n : ℕ) : ℝ := 1 / 4 * Real.cos (2 * Real.pi / n) + 3 / 8
noncomputable def loopWeight (n : ℕ) : ℝ := (5 / 8 - loopBeta n ^ 2) / n

/-- Loop's smooth vertex child. -/
noncomputable def loopVert {n : ℕ} (v : E) (e : Fin n → E) : E :=
  (1 - n * loopWeight n) • v + loopWeight n • ∑ i, e i

variable {S : Set E}

theorem faceChild_mem (hS : Convex ℝ S) {n : ℕ} (hn : 0 < n) {p : Fin n → E}
    (hp : ∀ i, p i ∈ S) : faceChild p ∈ S := by
  unfold faceChild
  rw [Finset.smul_sum]
  refine hS.sum_mem (fun _ _ => by positivity) ?_ (fun i _ => hp i)
  have : (n : ℝ) ≠ 0 := by positivity
  simp [this]

theorem blend_mem (hS : Convex ℝ S) {k : ℝ} (h0 : 0 ≤ k) (h1 : k ≤ 1) {a b : E}
    (ha : a ∈ S) (hb : b ∈ S) : blend k a b ∈ S :=
  hS ha hb (by linarith) h0 (by ring)

theorem mid_mem (hS : Convex ℝ S) {a b : E} (ha : a ∈ S) (hb : b ∈ S) :
    (1 / 2 : ℝ) • (a + b) ∈ S := by
  have := blend_mem hS (k := 1 / 2) (by norm_num) (by norm_num) ha hb
  have h : blend (1 / 2) a b = (1 / 2 : ℝ) • (a + b) := by unfold blend; module
  rwa [h] at this

theorem faceWeight_bounds (a b : Bool) : 0 ≤ faceWeight a b ∧ 2 * faceWeight a b ≤ 1 := by
  cases a <;> cases b <;> norm_num [faceWeight]

theorem edgeSmooth_mem (hS : Convex ℝ S) (t0 t1 : Bool) {p0 p1 f0 f1 : E}
    (h0 : p0 ∈ S) (h1 : p1 ∈ S) (g0 : f0 ∈ S) (g1 : f1 ∈ S) :
    edgeSmooth (faceWeight t0 t1) p0 p1 f0 f1 ∈ S := by
  obtain ⟨a, b⟩ := faceWeight_bounds t0 t1
  have := blend_mem hS (k := 2 * faceWeight t0 t1) (by linarith) b
    (mid_mem hS h0 h1) (mid_mem hS g0 g1)
  convert this using 1
  unfold edgeSmooth blend; module

/-- The whole Catmull-Clark interior edge rule, crease sharpness `s` included. -/
theorem edgeChild_mem (hS : Convex ℝ S) (t0 t1 : Bool) {s : ℝ} (hs : 0 ≤ s) {p0 p1 f0 f1 : E}
    (h0 : p0 ∈ S) (h1 : p1 ∈ S) (g0 : f0 ∈ S) (g1 : f1 ∈ S) :
    blend (min s 1) (edgeSmooth (faceWeight t0 t1) p0 p1 f0 f1) ((1 / 2 : ℝ) • (p0 + p1)) ∈ S :=
  blend_mem hS (le_min hs zero_le_one) (min_le_right _ _) (edgeSmooth_mem hS t0 t1 h0 h1 g0 g1)
    (mid_mem hS h0 h1)

theorem vertSmooth_mem (hS : Convex ℝ S) {n : ℕ} (hn : 2 ≤ n) {v : E} {e f : Fin n → E}
    (hv : v ∈ S) (he : ∀ i, e i ∈ S) (hf : ∀ i, f i ∈ S) : vertSmooth v e f ∈ S := by
  have n0 : (0 : ℝ) < n := by positivity
  have n2 : (2 : ℝ) ≤ n := by exact_mod_cast hn
  have hm := mid_mem hS (faceChild_mem hS (by omega) he) (faceChild_mem hS (by omega) hf)
  have := blend_mem hS (k := 2 / n) (by positivity) ((div_le_one n0).2 n2) hv hm
  convert this using 1
  unfold vertSmooth blend faceChild
  match_scalars <;> field_simp

theorem vertCrease_mem (hS : Convex ℝ S) {v a b : E} (hv : v ∈ S) (ha : a ∈ S) (hb : b ∈ S) :
    vertCrease v a b ∈ S := by
  have := blend_mem hS (k := 1 / 4) (by norm_num) (by norm_num) hv (mid_mem hS ha hb)
  convert this using 1
  unfold vertCrease blend; module

theorem loopEdge_mem (hS : Convex ℝ S) {p0 p1 q0 q1 : E}
    (h0 : p0 ∈ S) (h1 : p1 ∈ S) (g0 : q0 ∈ S) (g1 : q1 ∈ S) : loopEdge p0 p1 q0 q1 ∈ S := by
  have := blend_mem hS (k := 1 / 4) (by norm_num) (by norm_num)
    (mid_mem hS h0 h1) (mid_mem hS g0 g1)
  convert this using 1
  unfold loopEdge blend; module

theorem loopBeta_sq (n : ℕ) : loopBeta n ^ 2 ≤ 25 / 64 := by
  have h1 := Real.cos_le_one (2 * Real.pi / n)
  have h2 := Real.neg_one_le_cos (2 * Real.pi / n)
  unfold loopBeta; nlinarith

theorem loopWeight_bounds {n : ℕ} (hn : 0 < n) :
    0 < loopWeight n ∧ n * loopWeight n = 5 / 8 - loopBeta n ^ 2 := by
  have n0 : (0 : ℝ) < n := by positivity
  have := loopBeta_sq n
  exact ⟨div_pos (by linarith) n0, by unfold loopWeight; field_simp⟩

theorem loopVert_mem (hS : Convex ℝ S) {n : ℕ} (hn : 0 < n) {v : E} {e : Fin n → E}
    (hv : v ∈ S) (he : ∀ i, e i ∈ S) : loopVert v e ∈ S := by
  have n0 : (n : ℝ) ≠ 0 := by positivity
  obtain ⟨h0, h1⟩ := loopWeight_bounds hn
  have := blend_mem hS (k := n * loopWeight n) (by positivity)
    (by nlinarith [sq_nonneg (loopBeta n)]) hv (faceChild_mem hS hn he)
  convert this using 1
  unfold loopVert blend faceChild
  match_scalars <;> field_simp

/-- Weights sum to 1: constant data stays constant. -/
theorem vertSmooth_const {n : ℕ} (hn : 2 ≤ n) (c : E) :
    vertSmooth c (fun _ : Fin n => c) (fun _ => c) = c :=
  vertSmooth_mem (convex_singleton c) hn rfl (fun _ => rfl) (fun _ => rfl)

end LightRT.Tsd
