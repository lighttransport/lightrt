/-
  Soundness of the clip range the subd kernel computes
  (`lrt_subd_clip_range` in lightrt_subd_kernel.h, `subd_clip_range` in GLSL).

  The kernel takes, per column `b` of the clip direction, the minimum and the
  maximum of the four rows' values (widened by the rounding band `tol`), and
  spans the axis crossings of these two polygons plus the domain ends inside
  the band. `clipRange_sound`: whenever the bicubic patch value at `(u, v)` in
  [0,1]² is within `tol` of zero, `u` lies in the computed range -- with no
  assumption on the signs of the control values.

  `rowUnion_unsound` records why the kernel does not take the union of the four
  rows' own ranges (its rule until 2026-12-22): rows crossing in opposite
  directions cancel outside that union, so a real hit is discarded.

  Definitions are generic over a linear ordered field, so SubdVec.lean runs
  them exactly over ℚ.
-/
import LightRT.Subd.Bezier

namespace LightRT.Subd

/-! ### Crossings of a weighted point set with the axis -/

/-- `c` is a point where a segment between two of the points `(x i, y i)` on
opposite sides crosses `y = 0`, or a point on the axis. -/
def IsCross {ι : Type*} (x y : ι → ℝ) (c : ℝ) : Prop :=
  (∃ i, y i = 0 ∧ c = x i) ∨
    ∃ i j, y i < 0 ∧ 0 < y j ∧ c = x i + (x j - x i) * (y i / (y i - y j))

/-- If a convex combination of the points is on or below the axis and a point
of maximal `x` is above it, some crossing is at or right of the combination. -/
theorem exists_cross_right {ι : Type*} [Fintype ι] (x y w : ι → ℝ)
    (hw : ∀ i, 0 ≤ w i) (hs : ∑ i, w i = 1) (hy : ∑ i, w i * y i ≤ 0)
    {k : ι} (hk : 0 < y k) (hkx : ∀ i, x i ≤ x k) :
    ∃ c, IsCross x y c ∧ ∑ i, w i * x i ≤ c := by
  classical
  by_contra hcon
  push Not at hcon
  set u := ∑ i, w i * x i with hu
  -- every nonpositive point is strictly left of `u`
  have hN : ∀ i, y i ≤ 0 → x i < u := by
    intro i hi
    rcases hi.lt_or_eq with h | h
    · have hc := hcon _ (Or.inr ⟨i, k, h, hk, rfl⟩)
      have hd : y i - y k < 0 := by linarith
      have hq : 0 ≤ y i / (y i - y k) := div_nonneg_of_nonpos h.le hd.le
      have := mul_nonneg (sub_nonneg.2 (hkx i)) hq
      linarith
    · exact hcon _ (Or.inl ⟨i, h, rfl⟩)
  -- every (nonpositive, positive) pair crosses strictly left of `u`
  have hP : ∀ i j, y i ≤ 0 → 0 < y j → 0 < y j * (u - x i) + y i * (x j - u) := by
    intro i j hi hj
    rcases hi.lt_or_eq with h | h
    · have hc := hcon _ (Or.inr ⟨i, j, h, hj, rfl⟩)
      have hd : 0 < y j - y i := by linarith
      have e : x i + (x j - x i) * (y i / (y i - y j)) =
          (x i * y j - x j * y i) / (y j - y i) := by
        have h1 : y i - y j ≠ 0 := by linarith
        have h2 : y j - y i ≠ 0 := by linarith
        field_simp
        ring
      rw [e, div_lt_iff₀ hd] at hc
      nlinarith
    · rw [h, zero_mul, add_zero]
      exact mul_pos hj (sub_pos.2 (hN i hi))
  -- split the sums by sign
  let N := Finset.univ.filter fun i => y i ≤ 0
  let P := Finset.univ.filter fun i => ¬ y i ≤ 0
  have split : ∀ f : ι → ℝ, ∑ i, f i = ∑ i ∈ N, f i + ∑ j ∈ P, f j := fun f =>
    (Finset.sum_filter_add_sum_filter_not Finset.univ (fun i => y i ≤ 0) f).symm
  have hx0 : ∑ i, w i * (u - x i) = 0 := by
    simp only [mul_sub, Finset.sum_sub_distrib, ← Finset.sum_mul, hs, one_mul]
    rw [← hu]; ring
  have hD : ∑ i ∈ N, w i * (u - x i) = ∑ j ∈ P, w j * (x j - u) := by
    have h := split fun i => w i * (u - x i)
    rw [hx0] at h
    have e : ∑ j ∈ P, w j * (x j - u) = -∑ j ∈ P, w j * (u - x j) := by
      rw [← Finset.sum_neg_distrib]
      exact Finset.sum_congr rfl fun j _ => by ring
    linarith
  have hY : ∑ i ∈ N, w i * y i + ∑ j ∈ P, w j * y j ≤ 0 := by rw [← split]; exact hy
  have hDnn : 0 ≤ ∑ i ∈ N, w i * (u - x i) := Finset.sum_nonneg fun i hi =>
    mul_nonneg (hw i) (sub_nonneg.2 (hN i (Finset.mem_filter.1 hi).2).le)
  have hdouble : ∑ i ∈ N, ∑ j ∈ P, w i * w j * (y j * (u - x i) + y i * (x j - u)) ≤ 0 := by
    have e : ∑ i ∈ N, ∑ j ∈ P, w i * w j * (y j * (u - x i) + y i * (x j - u)) =
        (∑ i ∈ N, w i * (u - x i)) * (∑ j ∈ P, w j * y j) +
          (∑ i ∈ N, w i * y i) * (∑ j ∈ P, w j * (x j - u)) := by
      rw [Finset.sum_mul_sum, Finset.sum_mul_sum, ← Finset.sum_add_distrib]
      refine Finset.sum_congr rfl fun i _ => ?_
      rw [← Finset.sum_add_distrib]
      exact Finset.sum_congr rfl fun j _ => by ring
    rw [e, ← hD]
    nlinarith
  have hterm : ∀ i ∈ N, ∀ j ∈ P,
      0 ≤ w i * w j * (y j * (u - x i) + y i * (x j - u)) := fun i hi j hj =>
    mul_nonneg (mul_nonneg (hw i) (hw j))
      (hP i j (Finset.mem_filter.1 hi).2 (not_le.1 (Finset.mem_filter.1 hj).2)).le
  -- so no weight can sit on both sides
  have hzero : ∀ i ∈ N, ∀ j ∈ P, w i * w j = 0 := by
    intro i hi j hj
    have h1 := (Finset.sum_eq_zero_iff_of_nonneg fun i hi =>
      Finset.sum_nonneg (hterm i hi)).1
        (le_antisymm hdouble (Finset.sum_nonneg fun i hi => Finset.sum_nonneg (hterm i hi))) i hi
    have h2 := (Finset.sum_eq_zero_iff_of_nonneg (hterm i hi)).1 h1 j hj
    exact (mul_eq_zero.1 h2).resolve_right
      (hP i j (Finset.mem_filter.1 hi).2 (not_le.1 (Finset.mem_filter.1 hj).2)).ne'
  by_cases hall : ∀ i ∈ N, w i = 0
  · -- all weight on positive points: the combination is positive
    have h0 : ∑ i ∈ N, w i * y i = 0 := Finset.sum_eq_zero fun i hi => by rw [hall i hi, zero_mul]
    have hnn : ∀ j ∈ P, 0 ≤ w j * y j := fun j hj =>
      mul_nonneg (hw j) (not_le.1 (Finset.mem_filter.1 hj).2).le
    have h1 : ∑ j ∈ P, w j * y j = 0 := le_antisymm (by linarith) (Finset.sum_nonneg hnn)
    have h2 : ∀ j ∈ P, w j = 0 := fun j hj =>
      (mul_eq_zero.1 ((Finset.sum_eq_zero_iff_of_nonneg hnn).1 h1 j hj)).resolve_right
        (not_le.1 (Finset.mem_filter.1 hj).2).ne'
    have := split w
    rw [hs, Finset.sum_eq_zero hall, Finset.sum_eq_zero h2] at this
    norm_num at this
  · -- some weight left of `u`: then none on positive points, and the mean is left of `u`
    push Not at hall
    obtain ⟨i, hi, hwi⟩ := hall
    have h2 : ∀ j ∈ P, w j = 0 := fun j hj => (mul_eq_zero.1 (hzero i hi j hj)).resolve_left hwi
    have h3 : ∑ j ∈ P, w j * (x j - u) = 0 :=
      Finset.sum_eq_zero fun j hj => by rw [h2 j hj, zero_mul]
    have h4 := (Finset.sum_eq_zero_iff_of_nonneg fun i hi =>
      mul_nonneg (hw i) (sub_nonneg.2 (hN i (Finset.mem_filter.1 hi).2).le)).1 (hD.trans h3) i hi
    rcases mul_eq_zero.1 h4 with h | h
    · exact hwi h
    · linarith [hN i (Finset.mem_filter.1 hi).2]

theorem IsCross.neg_y {ι : Type*} {x y : ι → ℝ} {c : ℝ} (h : IsCross x (fun i => -y i) c) :
    IsCross x y c := by
  rcases h with ⟨i, h, rfl⟩ | ⟨i, j, hi, hj, rfl⟩
  · exact Or.inl ⟨i, by simpa using h, rfl⟩
  · refine Or.inr ⟨j, i, by simpa using hj, by simpa using hi, ?_⟩
    have h1 : y j - y i ≠ 0 := by linarith
    have h2 : -y i - -y j ≠ 0 := by intro h; apply h1; linarith
    field_simp
    ring

theorem IsCross.neg_x {ι : Type*} {x y : ι → ℝ} {c : ℝ} (h : IsCross (fun i => -x i) y c) :
    IsCross x y (-c) := by
  rcases h with ⟨i, h, rfl⟩ | ⟨i, j, hi, hj, rfl⟩
  · exact Or.inl ⟨i, h, by ring⟩
  · exact Or.inr ⟨i, j, hi, hj, by ring⟩

/-! ### The kernel's range -/

section Defs
variable {α : Type*} [Field α] [LinearOrder α]

/-- Parameter of column `i`. -/
def col (i : Fin 4) : α := (i.val : α) / 3

/-- `lrt_subd_hull_range`'s candidates: control points on the axis and the
crossings of all segments joining points on opposite sides. -/
def crossings (y : Fin 4 → α) : List α :=
  ([0, 1, 2, 3] : List (Fin 4)).filterMap (fun i => if y i = 0 then some (col i) else none) ++
  ([(0, 1), (0, 2), (0, 3), (1, 2), (1, 3), (2, 3)] : List (Fin 4 × Fin 4)).filterMap
    (fun p => if (y p.1 < 0 ∧ 0 < y p.2) ∨ (0 < y p.1 ∧ y p.2 < 0) then
      some (col p.1 + (col p.2 - col p.1) * (y p.1 / (y p.1 - y p.2))) else none)

/-- Smallest and largest candidate; `none` when there is none. -/
def rangeOf : List α → Option (α × α)
  | [] => none
  | c :: cs => some (cs.foldl min c, cs.foldl max c)

/-- Per-column minimum over the rows, minus the band. -/
def colLo (y : Fin 4 → Fin 4 → α) (tol : α) (b : Fin 4) : α :=
  min (min (y 0 b) (y 1 b)) (min (y 2 b) (y 3 b)) - tol

/-- Per-column maximum over the rows, plus the band. -/
def colHi (y : Fin 4 → Fin 4 → α) (tol : α) (b : Fin 4) : α :=
  max (max (y 0 b) (y 1 b)) (max (y 2 b) (y 3 b)) + tol

/-- All candidates of `lrt_subd_clip_range`. -/
def clipCands (y : Fin 4 → Fin 4 → α) (tol : α) : List α :=
  crossings (colLo y tol) ++ crossings (colHi y tol) ++
    (if colLo y tol 0 ≤ 0 ∧ 0 ≤ colHi y tol 0 then [0] else []) ++
    (if colLo y tol 3 ≤ 0 ∧ 0 ≤ colHi y tol 3 then [1] else [])

/-- `lrt_subd_clip_range`: row `a`, column `b` (along the clip direction). -/
def clipRange (y : Fin 4 → Fin 4 → α) (tol : α) : Option (α × α) := rangeOf (clipCands y tol)

end Defs

theorem foldl_min_le {l : List ℝ} : ∀ {c a : ℝ}, a = c ∨ a ∈ l → l.foldl min c ≤ a := by
  induction l with
  | nil => intro c a h; simp only [List.not_mem_nil, or_false] at h; simp [h]
  | cons d l ih =>
    intro c a h
    simp only [List.foldl_cons]
    have base : l.foldl min (min c d) ≤ min c d := ih (Or.inl rfl)
    rcases h with rfl | h
    · exact base.trans (min_le_left _ _)
    · rcases List.mem_cons.1 h with rfl | h
      · exact base.trans (min_le_right _ _)
      · exact ih (Or.inr h)

theorem le_foldl_max {l : List ℝ} : ∀ {c a : ℝ}, a = c ∨ a ∈ l → a ≤ l.foldl max c := by
  induction l with
  | nil => intro c a h; simp only [List.not_mem_nil, or_false] at h; simp [h]
  | cons d l ih =>
    intro c a h
    simp only [List.foldl_cons]
    have base : max c d ≤ l.foldl max (max c d) := ih (Or.inl rfl)
    rcases h with rfl | h
    · exact (le_max_left _ _).trans base
    · rcases List.mem_cons.1 h with rfl | h
      · exact (le_max_right _ _).trans base
      · exact ih (Or.inr h)

theorem rangeOf_covers {l : List ℝ} {a b u : ℝ} (ha : a ∈ l) (hb : b ∈ l) (hau : a ≤ u)
    (hub : u ≤ b) : ∃ r, rangeOf l = some r ∧ r.1 ≤ u ∧ u ≤ r.2 := by
  cases l with
  | nil => simp at ha
  | cons c cs =>
    exact ⟨_, rfl, (foldl_min_le (List.mem_cons.1 ha)).trans hau,
      hub.trans (le_foldl_max (List.mem_cons.1 hb))⟩

theorem mem_crossings {y : Fin 4 → ℝ} {c : ℝ} (h : IsCross col y c) : c ∈ crossings y := by
  unfold crossings
  rw [List.mem_append]
  rcases h with ⟨i, h, rfl⟩ | ⟨i, j, hi, hj, rfl⟩
  · left
    exact List.mem_filterMap.2 ⟨i, by fin_cases i <;> simp, by simp [h]⟩
  · right
    have hij : i ≠ j := by rintro rfl; linarith
    rcases lt_or_gt_of_ne hij with hlt | hgt
    · refine List.mem_filterMap.2 ⟨(i, j), ?_, by simp [hi, hj]⟩
      revert hlt; fin_cases i <;> fin_cases j <;> simp
    · refine List.mem_filterMap.2 ⟨(j, i), ?_, ?_⟩
      · revert hgt; fin_cases i <;> fin_cases j <;> simp
      · have h1 : y j - y i ≠ 0 := by linarith
        have h2 : y i - y j ≠ 0 := by linarith
        simp only [hi, hj, and_self, or_true, ite_true, Option.some.injEq]
        field_simp
        ring

/-! ### Soundness -/

/-- Bernstein weights. -/
def bw (u : ℝ) : Fin 4 → ℝ := ![(1 - u) ^ 3, 3 * u * (1 - u) ^ 2, 3 * u ^ 2 * (1 - u), u ^ 3]

theorem bw_nonneg {u : ℝ} (h0 : 0 ≤ u) (h1 : u ≤ 1) (i : Fin 4) : 0 ≤ bw u i := by
  have : 0 ≤ 1 - u := by linarith
  fin_cases i <;> simp [bw] <;> positivity

theorem bw_sum (u : ℝ) : ∑ i, bw u i = 1 := by
  simp [bw, Fin.sum_univ_four]; ring

theorem bw_col (u : ℝ) : ∑ i, bw u i * col i = u := by
  simp [bw, col, Fin.sum_univ_four]; ring

/-- The control value of column `b` of the row combination at `v`. -/
def colAt (y : Fin 4 → Fin 4 → ℝ) (v : ℝ) (b : Fin 4) : ℝ := bez (y 0 b) (y 1 b) (y 2 b) (y 3 b) v

theorem patch_eq_cols (y : Fin 4 → Fin 4 → ℝ) (u v : ℝ) :
    patch y u v = ∑ b, bw u b * colAt y v b := by
  simp [patch, bez, bw, colAt, Fin.sum_univ_four]; ring

theorem col_le_three (i : Fin 4) : (col i : ℝ) ≤ col 3 := by
  fin_cases i <;> norm_num [col]

theorem col_zero_le (i : Fin 4) : (col 0 : ℝ) ≤ col i := by
  fin_cases i <;> norm_num [col]

/-- **The clip never discards a root.** If the patch value at `(u, v)` is
within the band, `clipRange` is defined and contains `u`. -/
theorem clipRange_sound (y : Fin 4 → Fin 4 → ℝ) {tol u v : ℝ} (hu0 : 0 ≤ u) (hu1 : u ≤ 1)
    (hv0 : 0 ≤ v) (hv1 : v ≤ 1) (hz : |patch y u v| ≤ tol) :
    ∃ r, clipRange y tol = some r ∧ r.1 ≤ u ∧ u ≤ r.2 := by
  obtain ⟨hz1, hz2⟩ := abs_le.1 hz
  have hw := bw_nonneg hu0 hu1
  have hsum := bw_sum u
  have hcol := bw_col u
  have hlo : ∑ b, bw u b * colLo y tol b ≤ 0 := by
    have h : ∑ b, bw u b * colLo y tol b ≤ ∑ b, bw u b * (colAt y v b - tol) :=
      Finset.sum_le_sum fun b _ => mul_le_mul_of_nonneg_left (by
        unfold colLo colAt
        refine sub_le_sub_right (le_bez_of_le ?_ ?_ ?_ ?_ hv0 hv1) _ <;> simp) (hw b)
    have e : ∑ b, bw u b * (colAt y v b - tol) = patch y u v - tol := by
      simp only [mul_sub, Finset.sum_sub_distrib, ← Finset.sum_mul, hsum, one_mul, patch_eq_cols]
    linarith
  have hhi : 0 ≤ ∑ b, bw u b * colHi y tol b := by
    have h : ∑ b, bw u b * (colAt y v b + tol) ≤ ∑ b, bw u b * colHi y tol b :=
      Finset.sum_le_sum fun b _ => mul_le_mul_of_nonneg_left (by
        unfold colHi colAt
        refine add_le_add_left (bez_le_of_le ?_ ?_ ?_ ?_ hv0 hv1) _ <;> simp) (hw b)
    have e : ∑ b, bw u b * (colAt y v b + tol) = patch y u v + tol := by
      simp only [mul_add, Finset.sum_add_distrib, ← Finset.sum_mul, hsum, one_mul, patch_eq_cols]
    linarith
  have hhi' : ∑ b, bw u b * -colHi y tol b ≤ 0 := by
    simp only [mul_neg, Finset.sum_neg_distrib]; linarith
  have hneg : ∑ b, bw u b * -(col b : ℝ) = -u := by
    simp only [mul_neg, Finset.sum_neg_distrib, hcol]
  -- a candidate at or right of `u`
  have hright : ∃ c ∈ clipCands y tol, u ≤ c := by
    unfold clipCands
    by_cases h3 : colLo y tol 3 ≤ 0 ∧ 0 ≤ colHi y tol 3
    · exact ⟨1, by simp [h3], hu1⟩
    · by_cases hl : colLo y tol 3 ≤ 0
      · have hh : 0 < -colHi y tol 3 := by
          have := not_le.1 fun h => h3 ⟨hl, h⟩
          linarith
        obtain ⟨c, hc, hcu⟩ := exists_cross_right col (fun b => -colHi y tol b) (bw u) hw hsum
          hhi' hh col_le_three
        exact ⟨c, by simp [mem_crossings hc.neg_y], hcol ▸ hcu⟩
      · obtain ⟨c, hc, hcu⟩ := exists_cross_right col (colLo y tol) (bw u) hw hsum hlo
          (not_le.1 hl) col_le_three
        exact ⟨c, by simp [mem_crossings hc], hcol ▸ hcu⟩
  -- and one at or left of it
  have hleft : ∃ c ∈ clipCands y tol, c ≤ u := by
    unfold clipCands
    have hx : ∀ i, -(col i : ℝ) ≤ -col 0 := fun i => neg_le_neg (col_zero_le i)
    by_cases h0 : colLo y tol 0 ≤ 0 ∧ 0 ≤ colHi y tol 0
    · exact ⟨0, by simp [h0], hu0⟩
    · by_cases hl : colLo y tol 0 ≤ 0
      · have hh : 0 < -colHi y tol 0 := by
          have := not_le.1 fun h => h0 ⟨hl, h⟩
          linarith
        obtain ⟨c, hc, hcu⟩ := exists_cross_right (fun i => -(col i : ℝ))
          (fun b => -colHi y tol b) (bw u) hw hsum hhi' hh hx
        rw [hneg] at hcu
        exact ⟨-c, by simp [mem_crossings hc.neg_y.neg_x], by linarith⟩
      · obtain ⟨c, hc, hcu⟩ := exists_cross_right (fun i => -(col i : ℝ)) (colLo y tol) (bw u)
          hw hsum hlo (not_le.1 hl) hx
        rw [hneg] at hcu
        exact ⟨-c, by simp [mem_crossings hc.neg_x], by linarith⟩
  obtain ⟨a, ha, hau⟩ := hleft
  obtain ⟨b, hb, hub⟩ := hright
  exact rangeOf_covers ha hb hau hub

/-! ### The former rule -/

/-- Union of the four rows' own ranges (the kernel's rule until 2026-12-22,
without the band). -/
def rowUnion {α : Type*} [Field α] [LinearOrder α] (y : Fin 4 → Fin 4 → α) : Option (α × α) :=
  rangeOf (crossings (y 0) ++ crossings (y 1) ++ crossings (y 2) ++ crossings (y 3))

/-- Two rows rising and two falling through `u = 1/2`. -/
def saddle {α : Type*} [Field α] : Fin 4 → Fin 4 → α :=
  ![![-3, -1, 1, 3], ![-3, -1, 1, 3], ![3, 1, -1, -3], ![3, 1, -1, -3]]

/-- The union of the rows' ranges is just `[1/2, 1/2]`, although the patch
vanishes at `(0, 1/2)`: that rule discards real roots. -/
theorem rowUnion_unsound :
    rowUnion (saddle : Fin 4 → Fin 4 → ℚ) = some (1 / 2, 1 / 2) ∧
      patch saddle 0 (1 / 2) = 0 := by
  constructor
  · decide +kernel
  · simp [patch, bez, saddle]; norm_num

end LightRT.Subd
