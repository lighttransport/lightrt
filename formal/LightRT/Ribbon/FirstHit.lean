/-
  lrt_ribbon_tube_hit (lightrt_ribbon_kernel.h): first hit of a round tube by
  subdivision of its axis. In the ray's frame the ray is the z axis and a piece
  of the axis has control points (x_i, y_i, z_i). This file proves that

  * the tests of `lrt_rib_piece` never leave out a piece that holds a surface
    point in front of the best hit (`out_of_reach`, `beside`, `behind`,
    `side_equation`, `no_root`, `far_needs_growth`);
  * the work list keeps every such point covered, so nothing nearer than the
    reported hit is left when it is empty (`Run.final`).

  In exact arithmetic; the kernel widens its bounds by `eps`. That Newton's
  result is the nearest point of a nearly straight piece is an assumption of
  `Step.solve`, checked numerically by tests/test_lightrt_ribbon_kernel.c.
-/
import Mathlib.Analysis.SpecialFunctions.Pow.NNReal
import Mathlib.Analysis.Real.Sqrt
import Mathlib.Tactic

namespace LightRT.Ribbon.FirstHit

/-! ### Bernstein bounds -/

def b2 (a b c t : ℝ) : ℝ := (1 - t) ^ 2 * a + 2 * t * (1 - t) * b + t ^ 2 * c
def b3 (a b c d t : ℝ) : ℝ :=
  (1 - t) ^ 3 * a + 3 * t * (1 - t) ^ 2 * b + 3 * t ^ 2 * (1 - t) * c + t ^ 3 * d
def b4 (a b c d e t : ℝ) : ℝ :=
  (1 - t) ^ 4 * a + 4 * t * (1 - t) ^ 3 * b + 6 * t ^ 2 * (1 - t) ^ 2 * c
    + 4 * t ^ 3 * (1 - t) * d + t ^ 4 * e

variable {t : ℝ}

theorem b2_ge {a b c m : ℝ} (h0 : 0 ≤ t) (h1 : t ≤ 1) (ha : m ≤ a) (hb : m ≤ b) (hc : m ≤ c) :
    m ≤ b2 a b c t := by
  have h := sub_nonneg.2 h1
  have e : b2 a b c t - m = (1 - t) ^ 2 * (a - m) + 2 * t * (1 - t) * (b - m) + t ^ 2 * (c - m) := by
    unfold b2; ring
  have ha := sub_nonneg.2 ha; have hb := sub_nonneg.2 hb; have hc := sub_nonneg.2 hc
  have : 0 ≤ b2 a b c t - m := by rw [e]; positivity
  linarith

theorem b3_ge {a b c d m : ℝ} (h0 : 0 ≤ t) (h1 : t ≤ 1) (ha : m ≤ a) (hb : m ≤ b) (hc : m ≤ c)
    (hd : m ≤ d) : m ≤ b3 a b c d t := by
  have h := sub_nonneg.2 h1
  have e : b3 a b c d t - m = (1 - t) ^ 3 * (a - m) + 3 * t * (1 - t) ^ 2 * (b - m)
      + 3 * t ^ 2 * (1 - t) * (c - m) + t ^ 3 * (d - m) := by unfold b3; ring
  have ha := sub_nonneg.2 ha; have hb := sub_nonneg.2 hb; have hc := sub_nonneg.2 hc
  have hd := sub_nonneg.2 hd
  have : 0 ≤ b3 a b c d t - m := by rw [e]; positivity
  linarith

theorem b4_ge {a b c d f m : ℝ} (h0 : 0 ≤ t) (h1 : t ≤ 1) (ha : m ≤ a) (hb : m ≤ b) (hc : m ≤ c)
    (hd : m ≤ d) (hf : m ≤ f) : m ≤ b4 a b c d f t := by
  have h := sub_nonneg.2 h1
  have e : b4 a b c d f t - m = (1 - t) ^ 4 * (a - m) + 4 * t * (1 - t) ^ 3 * (b - m)
      + 6 * t ^ 2 * (1 - t) ^ 2 * (c - m) + 4 * t ^ 3 * (1 - t) * (d - m) + t ^ 4 * (f - m) := by
    unfold b4; ring
  have ha := sub_nonneg.2 ha; have hb := sub_nonneg.2 hb; have hc := sub_nonneg.2 hc
  have hd := sub_nonneg.2 hd; have hf := sub_nonneg.2 hf
  have : 0 ≤ b4 a b c d f t - m := by rw [e]; positivity
  linarith

theorem b4_le {a b c d f m : ℝ} (h0 : 0 ≤ t) (h1 : t ≤ 1) (ha : a ≤ m) (hb : b ≤ m) (hc : c ≤ m)
    (hd : d ≤ m) (hf : f ≤ m) : b4 a b c d f t ≤ m := by
  have := b4_ge (a := -a) (b := -b) (c := -c) (d := -d) (f := -f) (m := -m) h0 h1
    (by linarith) (by linarith) (by linarith) (by linarith) (by linarith)
  have e : b4 (-a) (-b) (-c) (-d) (-f) t = -b4 a b c d f t := by unfold b4; ring
  linarith

/-! ### A piece of the tube -/

/-- Control points of a piece and the radii at its ends. -/
structure Piece where
  (x0 x1 x2 y0 y1 y2 z0 z1 z2 ra rb : ℝ)

namespace Piece
variable (p : Piece)

def x (t : ℝ) := b2 p.x0 p.x1 p.x2 t
def y (t : ℝ) := b2 p.y0 p.y1 p.y2 t
def z (t : ℝ) := b2 p.z0 p.z1 p.z2 t
def r (t : ℝ) := (1 - t) * p.ra + t * p.rb
/-- Half the derivatives. -/
def x' (t : ℝ) := (1 - t) * (p.x1 - p.x0) + t * (p.x2 - p.x1)
def y' (t : ℝ) := (1 - t) * (p.y1 - p.y0) + t * (p.y2 - p.y1)
def z' (t : ℝ) := (1 - t) * (p.z1 - p.z0) + t * (p.z2 - p.z1)

def q (t : ℝ) := p.r t ^ 2 - p.x t ^ 2 - p.y t ^ 2
def k (t : ℝ) := p.x t * p.x' t + p.y t * p.y' t

def dot (a b c d : ℝ) := a * c + b * d

/-- The kernel's coefficients of `q`. -/
theorem q_eq (t : ℝ) : p.q t = b4
    (p.ra * p.ra - dot p.x0 p.y0 p.x0 p.y0)
    (1 / 2 * p.ra * (p.ra + p.rb) - dot p.x0 p.y0 p.x1 p.y1)
    ((p.ra * p.ra + 4 * p.ra * p.rb + p.rb * p.rb - 2 * dot p.x0 p.y0 p.x2 p.y2
      - 4 * dot p.x1 p.y1 p.x1 p.y1) / 6)
    (1 / 2 * p.rb * (p.ra + p.rb) - dot p.x1 p.y1 p.x2 p.y2)
    (p.rb * p.rb - dot p.x2 p.y2 p.x2 p.y2) t := by
  simp only [q, r, x, y, b2, b4, dot]; ring

/-- The kernel's coefficients of `k`. -/
theorem k_eq (t : ℝ) : p.k t = b3
    (dot p.x0 p.y0 p.x1 p.y1 - dot p.x0 p.y0 p.x0 p.y0)
    ((dot p.x0 p.y0 p.x2 p.y2 - dot p.x0 p.y0 p.x1 p.y1
      + 2 * (dot p.x1 p.y1 p.x1 p.y1 - dot p.x0 p.y0 p.x1 p.y1)) / 3)
    ((2 * (dot p.x1 p.y1 p.x2 p.y2 - dot p.x1 p.y1 p.x1 p.y1)
      + dot p.x1 p.y1 p.x2 p.y2 - dot p.x0 p.y0 p.x2 p.y2) / 3)
    (dot p.x2 p.y2 p.x2 p.y2 - dot p.x1 p.y1 p.x2 p.y2) t := by
  simp only [k, x, y, x', y', b2, b3, dot]; ring

/-- The ray point (0, 0, s) lies on the tube, over the axis point at `t`. -/
structure Hit (t s : ℝ) : Prop where
  lo : 0 ≤ t
  hi : t ≤ 1
  dist : p.x t ^ 2 + p.y t ^ 2 + (s - p.z t) ^ 2 = p.r t ^ 2
  foot : (s - p.z t) * p.z' t = p.k t

variable {p} {s : ℝ}

theorem Hit.sq (h : p.Hit t s) : (s - p.z t) ^ 2 = p.q t := by
  have := h.dist; unfold q; linarith

/-- `qhi < 0`: the piece stays away from the ray. -/
theorem out_of_reach {qhi : ℝ} (hq : p.q t ≤ qhi) (h0 : qhi < 0) : ¬ p.Hit t s := fun h => by
  have := h.sq; nlinarith [sq_nonneg (s - p.z t)]

/-- All control points on one side of the ray, further than the radius along the
normal (nx, ny) of the chord; `s0` and `s1` are the kernel's values. -/
theorem beside {nx ny s0 s1 m rm : ℝ} (h2 : nx * p.x2 + ny * p.y2 = s0)
    (h0 : nx * p.x0 + ny * p.y0 = s0) (h1 : nx * p.x1 + ny * p.y1 = s1)
    (hside : (m ≤ s0 ∧ m ≤ s1) ∨ (m ≤ -s0 ∧ m ≤ -s1)) (hm : 0 ≤ m)
    (hfar : rm ^ 2 * (nx ^ 2 + ny ^ 2) < m ^ 2) (hr : p.r t ^ 2 ≤ rm ^ 2) : ¬ p.Hit t s := fun h => by
  have e : nx * p.x t + ny * p.y t = b2 s0 s1 s0 t := by
    simp only [x, y, b2]
    linear_combination (1 - t) ^ 2 * h0 + 2 * t * (1 - t) * h1 + t ^ 2 * h2
  have hle : m ^ 2 ≤ (nx * p.x t + ny * p.y t) ^ 2 := by
    rw [e]
    rcases hside with ⟨a, b⟩ | ⟨a, b⟩
    · exact pow_le_pow_left₀ hm (b2_ge h.lo h.hi a b a) 2
    · have := b2_ge h.lo h.hi a b a
      have e' : b2 (-s0) (-s1) (-s0) t = -b2 s0 s1 s0 t := by unfold b2; ring
      rw [e'] at this
      calc m ^ 2 ≤ (-b2 s0 s1 s0 t) ^ 2 := pow_le_pow_left₀ hm this 2
        _ = _ := by ring
  have cs : (nx * p.x t + ny * p.y t) ^ 2 ≤ (nx ^ 2 + ny ^ 2) * (p.x t ^ 2 + p.y t ^ 2) := by
    nlinarith [sq_nonneg (nx * p.y t - ny * p.x t)]
  have hd : p.x t ^ 2 + p.y t ^ 2 ≤ rm ^ 2 := by
    have := h.dist; nlinarith [sq_nonneg (s - p.z t)]
  nlinarith [mul_le_mul_of_nonneg_left hd (by positivity : 0 ≤ nx ^ 2 + ny ^ 2)]

/-- `lb`: no surface point of the piece is nearer. -/
theorem behind {zlo qhi : ℝ} (hz : zlo ≤ p.z t) (hq : p.q t ≤ qhi) (h : p.Hit t s) :
    zlo - Real.sqrt qhi ≤ s := by
  have : |s - p.z t| ≤ Real.sqrt qhi := Real.abs_le_sqrt (h.sq.le.trans hq)
  linarith [(abs_le.1 this).1]

/-- On the near side `k + z' sqrt q = 0`, on the far side `k - z' sqrt q = 0`. -/
theorem side_equation (h : p.Hit t s) :
    (s ≤ p.z t ∧ p.k t + p.z' t * Real.sqrt (p.q t) = 0) ∨
    (p.z t ≤ s ∧ p.k t - p.z' t * Real.sqrt (p.q t) = 0) := by
  have e : Real.sqrt (p.q t) = |s - p.z t| := by rw [← h.sq, Real.sqrt_sq_eq_abs]
  have f := h.foot
  rcases le_total s (p.z t) with hs | hs
  · left; refine ⟨hs, ?_⟩
    rw [e, abs_of_nonpos (by linarith)]; linarith
  · right; refine ⟨hs, ?_⟩
    rw [e, abs_of_nonneg (by linarith)]; linarith

/-- Bounds of `z' sqrt q` from `z'` in [dlo, dhi], `sqrt q` in [hlo, hhi]. -/
theorem product_bounds {d h dlo dhi hlo hhi : ℝ} (h1 : dlo ≤ d) (h2 : d ≤ dhi) (h3 : hlo ≤ h)
    (h4 : h ≤ hhi) (h5 : 0 ≤ hlo) :
    dlo * (if dlo < 0 then hhi else hlo) ≤ d * h ∧
    d * h ≤ dhi * (if 0 < dhi then hhi else hlo) := by
  have h0 := h5.trans h3
  constructor
  · split_ifs with c
    · exact (mul_le_mul_of_nonpos_left h4 c.le).trans (mul_le_mul_of_nonneg_right h1 h0)
    · exact (mul_le_mul_of_nonneg_left h3 (not_lt.1 c)).trans (mul_le_mul_of_nonneg_right h1 h0)
  · split_ifs with c
    · exact (mul_le_mul_of_nonneg_right h2 h0).trans (mul_le_mul_of_nonneg_left h4 c.le)
    · exact (mul_le_mul_of_nonneg_right h2 h0).trans (mul_le_mul_of_nonpos_left h3 (not_lt.1 c))

/-- When both side tests of the kernel fail, the piece has no surface point on
the ray. -/
theorem no_root {klo khi glo ghi : ℝ} (h : p.Hit t s) (hk0 : klo ≤ p.k t) (hk1 : p.k t ≤ khi)
    (hg0 : glo ≤ p.z' t * Real.sqrt (p.q t)) (hg1 : p.z' t * Real.sqrt (p.q t) ≤ ghi) :
    (s ≤ p.z t ∧ klo + glo ≤ 0 ∧ 0 ≤ khi + ghi) ∨
    (p.z t ≤ s ∧ klo - ghi ≤ 0 ∧ 0 ≤ khi - glo) := by
  rcases side_equation h with ⟨a, b⟩ | ⟨a, b⟩
  · exact .inl ⟨a, by linarith, by linarith⟩
  · exact .inr ⟨a, by linarith, by linarith⟩

/-- Where the ray enters the tube on the far side, the radius grows along it.
`den > 0`: the tube is not folded there; the outward normal is proportional to
`den (P - C) - r r' C'`. -/
theorem far_needs_growth {den r dr zd ez : ℝ} (hden : 0 < den) (hr : 0 < r)
    (hfar : 0 < ez) (henter : ez * den - r * dr * zd ≤ 0) : 0 < dr * zd := by
  have : 0 < ez * den := mul_pos hfar hden
  have h2 : 0 < r * (dr * zd) := by nlinarith
  exact (mul_pos_iff_of_pos_left hr).1 h2

end Piece

/-! ### The work list -/

/-- `H w s`: the ray meets the surface at distance `s`, axis parameter `w`. -/
structure State where
  todo : List (ℝ × ℝ)
  best : ℝ

def Covers (H : ℝ → ℝ → Prop) (σ : State) : Prop :=
  ∀ w s, H w s → s < σ.best → ∃ I ∈ σ.todo, I.1 ≤ w ∧ w ≤ I.2

inductive Step (H : ℝ → ℝ → Prop) : State → State → Prop
  /-- Left out by a test: no hit nearer than `best`. -/
  | drop {a b l best} (h : ∀ w s, a ≤ w → w ≤ b → H w s → best ≤ s) :
      Step H ⟨(a, b) :: l, best⟩ ⟨l, best⟩
  | split {a b l best} (m : ℝ) : Step H ⟨(a, b) :: l, best⟩ ⟨(a, m) :: (m, b) :: l, best⟩
  | swap {I J l best} : Step H ⟨I :: J :: l, best⟩ ⟨J :: I :: l, best⟩
  /-- A hit was found, here or elsewhere. -/
  | improve {l best best'} (h : best' ≤ best) : Step H ⟨l, best⟩ ⟨l, best'⟩
  /-- Newton: `best` is now at most the nearest hit of the piece. -/
  | solve {a b l best best'} (h : best' ≤ best)
      (hs : ∀ w s, a ≤ w → w ≤ b → H w s → best' ≤ s) : Step H ⟨(a, b) :: l, best⟩ ⟨l, best'⟩

theorem Step.covers {H : ℝ → ℝ → Prop} {σ τ : State} (h : Step H σ τ) (hc : Covers H σ) :
    Covers H τ := by
  intro w s hw hs
  cases h with
  | drop h =>
    obtain ⟨I, hI, h1, h2⟩ := hc w s hw hs
    rcases List.mem_cons.1 hI with rfl | hI
    · exact absurd hs (not_lt.2 (h w s h1 h2 hw))
    · exact ⟨I, hI, h1, h2⟩
  | split m =>
    obtain ⟨I, hI, h1, h2⟩ := hc w s hw hs
    rcases List.mem_cons.1 hI with rfl | hI
    · rcases le_total w m with hm | hm
      · exact ⟨_, List.mem_cons_self, h1, hm⟩
      · exact ⟨_, List.mem_cons_of_mem _ List.mem_cons_self, hm, h2⟩
    · exact ⟨I, List.mem_cons_of_mem _ (List.mem_cons_of_mem _ hI), h1, h2⟩
  | swap =>
    obtain ⟨K, hK, h1, h2⟩ := hc w s hw hs
    refine ⟨K, ?_, h1, h2⟩
    simp only [List.mem_cons] at hK ⊢; tauto
  | improve h => exact hc w s hw (lt_of_lt_of_le hs h)
  | solve h hs' =>
    obtain ⟨I, hI, h1, h2⟩ := hc w s hw (lt_of_lt_of_le hs h)
    rcases List.mem_cons.1 hI with rfl | hI
    · exact absurd hs (not_lt.2 (hs' w s h1 h2 hw))
    · exact ⟨I, hI, h1, h2⟩

/-- Started on the whole axis and run until the list is empty, the solver has
`best` at or before every hit. -/
theorem Run.final {H : ℝ → ℝ → Prop} (hH : ∀ w s, H w s → 0 ≤ w ∧ w ≤ 1) {b0 best : ℝ}
    (h : Relation.ReflTransGen (Step H) ⟨[(0, 1)], b0⟩ ⟨[], best⟩) :
    ∀ w s, H w s → best ≤ s := by
  have hc : Covers H ⟨[], best⟩ := by
    refine Relation.ReflTransGen.head_induction_on
      (motive := fun σ _ => Covers H σ → Covers H ⟨[], best⟩) h id (fun h1 _ ih hc => ih (h1.covers hc)) ?_
    intro w s hw _
    exact ⟨(0, 1), List.mem_cons_self, (hH w s hw).1, (hH w s hw).2⟩
  intro w s hw
  by_contra hs
  obtain ⟨I, hI, _⟩ := hc w s hw (not_le.1 hs)
  simp at hI

end LightRT.Ribbon.FirstHit
