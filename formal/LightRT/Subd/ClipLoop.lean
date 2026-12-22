/-
  The clip loop of the subd kernel (`lrt_subd_clip`): a depth-first work list
  of parameter rectangles, each rejected, accepted as a leaf, clipped to one
  child or halved into two.

  * `children_cover`, `run_covers`: a ray hit in the starting rectangle is
    never lost -- when the loop ends, some accepted leaf rectangle contains it.
  * `run_terminates`: the loop ends (levels only grow, and level `M` is a leaf).
  * `stack_le`: the work list never holds more than `M + 1` entries, so
    LRT_SUBD_CLIP_STACK = 40 suffices for LRT_SUBD_MAX_CLIP_LEVEL = 32 and the
    kernel's `sp + 2 > LRT_SUBD_CLIP_STACK` guard never drops work.

  Exact real arithmetic. The rotation, the "is converged" test and the choice
  of when to clip are arbitrary here, so the results hold for the kernel's.
  The kernel also shrinks `zmax` after a hit; that only discards hits farther
  than one already found and is not modelled.
-/
import LightRT.Subd.ClipRange

namespace LightRT.Subd

/-! ### Cropping a patch -/

/-- `crop` as a function of the control index. -/
def cropF (p : Fin 4 → ℝ) (s t : ℝ) : Fin 4 → ℝ :=
  let c := crop (p 0) (p 1) (p 2) (p 3) s t
  ![c.1, c.2.1, c.2.2.1, c.2.2.2]

/-- `lrt_subd_crop_patch`: rows (along u) first, then columns. -/
def cropP (y : Fin 4 → Fin 4 → ℝ) (u0 u1 v0 v1 : ℝ) : Fin 4 → Fin 4 → ℝ :=
  fun j i => cropF (fun k => cropF (y k) u0 u1 i) v0 v1 j

theorem patch_transpose (y : Fin 4 → Fin 4 → ℝ) (u v : ℝ) :
    patch (fun a b => y b a) v u = patch y u v := by
  simp only [patch, bez]; ring

theorem cropF_reparam (p : Fin 4 → ℝ) (s t x : ℝ) :
    bez (cropF p s t 0) (cropF p s t 1) (cropF p s t 2) (cropF p s t 3) x =
      bez (p 0) (p 1) (p 2) (p 3) ((1 - x) * s + x * t) :=
  crop_reparam (p 0) (p 1) (p 2) (p 3) s t x

theorem cropP_reparam (y : Fin 4 → Fin 4 → ℝ) (u0 u1 v0 v1 a b : ℝ) :
    patch (cropP y u0 u1 v0 v1) a b =
      patch y ((1 - a) * u0 + a * u1) ((1 - b) * v0 + b * v1) := by
  rw [← patch_transpose]
  have h : ∀ i, bez (cropP y u0 u1 v0 v1 0 i) (cropP y u0 u1 v0 v1 1 i)
      (cropP y u0 u1 v0 v1 2 i) (cropP y u0 u1 v0 v1 3 i) b =
      bez (cropF (y 0) u0 u1 i) (cropF (y 1) u0 u1 i) (cropF (y 2) u0 u1 i)
        (cropF (y 3) u0 u1 i) ((1 - b) * v0 + b * v1) := fun i =>
    cropF_reparam (fun k => cropF (y k) u0 u1 i) v0 v1 b
  have e : patch (fun a b => cropP y u0 u1 v0 v1 b a) b a =
      patch (fun a b => cropF (y b) u0 u1 a) ((1 - b) * v0 + b * v1) a := by
    simp only [patch, h]
  rw [e, patch_transpose (fun k i => cropF (y k) u0 u1 i)]
  simp only [patch, cropF_reparam]

/-! ### The loop -/

structure Entry where
  u0 : ℝ
  u1 : ℝ
  v0 : ℝ
  v1 : ℝ
  level : ℕ
  dirV : Bool

/-- `(u, v)` lies in the entry's rectangle. -/
def Entry.Covers (e : Entry) (u v : ℝ) : Prop :=
  ∃ a b : ℝ, (0 ≤ a ∧ a ≤ 1) ∧ (0 ≤ b ∧ b ≤ 1) ∧
    u = (1 - a) * e.u0 + a * e.u1 ∧ v = (1 - b) * e.v0 + b * e.v1

/-- Ray-space patch, ray interval, margins, and the kernel's free choices. -/
structure Loop where
  X : Fin 4 → Fin 4 → ℝ
  Y : Fin 4 → Fin 4 → ℝ
  Z : Fin 4 → Fin 4 → ℝ
  zmin : ℝ
  zmax : ℝ
  /-- bound margin (`m_eps`) and clip band (`0.5 m_eps`) -/
  m : ℝ
  tol : ℝ
  /-- widening of a clipped range (`LRT_SUBD_UV_EPS`) -/
  w : ℝ
  hm : 0 ≤ m
  htol : 0 ≤ tol
  hw : 0 ≤ w
  /-- in-plane rotation chosen per entry -/
  rot : Entry → ℝ × ℝ
  /-- converged (accept as a leaf) and "clipping allowed yet" -/
  conv : Entry → Bool
  clipOn : Entry → Bool
  /-- level cap -/
  M : ℕ

namespace Loop
variable (L : Loop)

/-- Rotated coordinates of the cropped patch (`tp`). -/
noncomputable def tx (e : Entry) : Fin 4 → Fin 4 → ℝ := cropP
  (fun j i => (L.rot e).1 * L.X j i + (L.rot e).2 * L.Y j i) e.u0 e.u1 e.v0 e.v1
noncomputable def ty (e : Entry) : Fin 4 → Fin 4 → ℝ := cropP
  (fun j i => -(L.rot e).2 * L.X j i + (L.rot e).1 * L.Y j i) e.u0 e.u1 e.v0 e.v1
noncomputable def tz (e : Entry) : Fin 4 → Fin 4 → ℝ := cropP L.Z e.u0 e.u1 e.v0 e.v1

/-- The bounds test: the margin-grown box misses the ray interval. -/
def Reject (e : Entry) : Prop :=
  (∀ j i, L.m < L.tx e j i) ∨ (∀ j i, L.tx e j i < -L.m) ∨
  (∀ j i, L.m < L.ty e j i) ∨ (∀ j i, L.ty e j i < -L.m) ∨
  (∀ j i, L.zmax + L.m < L.tz e j i) ∨ (∀ j i, L.tz e j i < L.zmin - L.m)

/-- The clip range of an entry, `none` = split. -/
noncomputable def range (e : Entry) : Option (ℝ × ℝ) :=
  if L.clipOn e then
    match clipRange (if e.dirV then fun a b => L.ty e b a else L.ty e) L.tol with
    | some r => if r.2 - r.1 < 2 / 5 then some r else none
    | none => none
  else none

/-- Sub-rectangle `[s, t]` of the entry along its direction, next level. -/
noncomputable def sub (e : Entry) (s t : ℝ) : Entry :=
  if e.dirV then
    { e with v0 := (1 - s) * e.v0 + s * e.v1, v1 := (1 - t) * e.v0 + t * e.v1,
             level := e.level + 1, dirV := !e.dirV }
  else
    { e with u0 := (1 - s) * e.u0 + s * e.u1, u1 := (1 - t) * e.u0 + t * e.u1,
             level := e.level + 1, dirV := !e.dirV }

noncomputable def children (e : Entry) : List Entry :=
  match L.range e with
  | some r => [sub e (max 0 (r.1 - L.w)) (min 1 (r.2 + L.w))]
  | none => [sub e 0 (1 / 2), sub e (1 / 2) 1]

open Classical in
/-- One iteration on (work list, accepted leaves). -/
noncomputable def step : List Entry × List Entry → List Entry × List Entry
  | ([], acc) => ([], acc)
  | (e :: st, acc) =>
    if L.Reject e then (st, acc)
    else if L.conv e = true ∨ L.M ≤ e.level then (st, e :: acc)
    else (L.children e ++ st, acc)

/-- A ray hit: on the ray (`x = y = 0`) inside the ray interval. -/
def Hit (u v : ℝ) : Prop :=
  patch L.X u v = 0 ∧ patch L.Y u v = 0 ∧ L.zmin ≤ patch L.Z u v ∧ patch L.Z u v ≤ L.zmax

theorem patch_lin (p q : Fin 4 → Fin 4 → ℝ) (c s u v : ℝ) :
    patch (fun j i => c * p j i + s * q j i) u v = c * patch p u v + s * patch q u v := by
  simp only [patch, bez]; ring

theorem patch_gt {y : Fin 4 → Fin 4 → ℝ} {c a b : ℝ} (h : ∀ j i, c < y j i) (ha : 0 ≤ a ∧ a ≤ 1)
    (hb : 0 ≤ b ∧ b ≤ 1) : c < patch y a b := by
  have r : ∀ j, c < bez (y j 0) (y j 1) (y j 2) (y j 3) a := fun j => by
    have := bez_pos (sub_pos.2 (h j 0)) (sub_pos.2 (h j 1)) (sub_pos.2 (h j 2))
      (sub_pos.2 (h j 3)) ha.1 ha.2
    have e := bez_partition a
    simp only [bez] at *
    nlinarith
  have := bez_pos (sub_pos.2 (r 0)) (sub_pos.2 (r 1)) (sub_pos.2 (r 2)) (sub_pos.2 (r 3)) hb.1 hb.2
  have e := bez_partition b
  unfold patch
  simp only [bez] at this e ⊢
  nlinarith

theorem patch_neg (y : Fin 4 → Fin 4 → ℝ) (a b : ℝ) :
    patch (fun j i => -y j i) a b = -patch y a b := by
  simp only [patch, bez]; ring

theorem patch_lt {y : Fin 4 → Fin 4 → ℝ} {c a b : ℝ} (h : ∀ j i, y j i < c) (ha : 0 ≤ a ∧ a ≤ 1)
    (hb : 0 ≤ b ∧ b ≤ 1) : patch y a b < c := by
  have := patch_gt (y := fun j i => -y j i) (c := -c) (fun j i => neg_lt_neg (h j i)) ha hb
  rw [patch_neg] at this
  linarith

variable {L}

/-- A covered hit survives the bounds test. -/
theorem not_reject {e : Entry} {u v : ℝ} (hc : e.Covers u v) (hh : L.Hit u v) : ¬ L.Reject e := by
  obtain ⟨a, b, ha, hb, rfl, rfl⟩ := hc
  obtain ⟨hx, hy, hz0, hz1⟩ := hh
  have ex : patch (L.tx e) a b = 0 := by
    rw [tx, cropP_reparam, patch_lin, hx, hy]; ring
  have ey : patch (L.ty e) a b = 0 := by
    rw [ty, cropP_reparam, patch_lin, hx, hy]; ring
  have ez : patch (L.tz e) a b = patch L.Z ((1 - a) * e.u0 + a * e.u1) ((1 - b) * e.v0 + b * e.v1) :=
    cropP_reparam ..
  have hm := L.hm
  rintro (h | h | h | h | h | h)
  · linarith [patch_gt h ha hb]
  · linarith [patch_lt h ha hb]
  · linarith [patch_gt h ha hb]
  · linarith [patch_lt h ha hb]
  · linarith [patch_gt h ha hb]
  · linarith [patch_lt h ha hb]

/-- A point at parameter `x ∈ [s, t]` of `[p, q]` lies in the sub-interval. -/
theorem sub_param {s t x : ℝ} (hs : s ≤ x) (ht : x ≤ t) (p q : ℝ) :
    ∃ a : ℝ, (0 ≤ a ∧ a ≤ 1) ∧ (1 - x) * p + x * q =
      (1 - a) * ((1 - s) * p + s * q) + a * ((1 - t) * p + t * q) := by
  rcases (hs.trans ht).lt_or_eq with h | h
  · have hd : 0 < t - s := by linarith
    refine ⟨(x - s) / (t - s), ⟨div_nonneg (by linarith) hd.le, (div_le_one hd).2 (by linarith)⟩, ?_⟩
    field_simp
    ring
  · have : x = s := le_antisymm (by linarith) hs
    exact ⟨0, ⟨le_rfl, zero_le_one⟩, by rw [this]; ring⟩

/-- **No child list loses a hit.** -/
theorem children_cover {e : Entry} {u v : ℝ} (hc : e.Covers u v) (hh : L.Hit u v) :
    ∃ c ∈ L.children e, c.Covers u v := by
  obtain ⟨a, b, ha, hb, hu, hv⟩ := hc
  -- the root's parameter along the entry's direction
  let x := if e.dirV then b else a
  have hx : 0 ≤ x ∧ x ≤ 1 := by unfold x; split <;> assumption
  have key : ∀ s t, s ≤ x → x ≤ t → (sub e s t).Covers u v := by
    intro s t hs ht
    unfold x at hs ht
    unfold sub
    split at hs <;> rename_i hd <;> simp only [hd, ite_true, ite_false, Bool.false_eq_true] at ht ⊢
    · obtain ⟨c, hc, he⟩ := sub_param hs ht e.v0 e.v1
      exact ⟨a, c, ha, hc, hu, hv.trans he⟩
    · obtain ⟨c, hc, he⟩ := sub_param hs ht e.u0 e.u1
      exact ⟨c, b, hc, hb, hu.trans he, hv⟩
  unfold children
  split
  · rename_i r hr
    refine ⟨_, List.mem_singleton.2 rfl, ?_⟩
    unfold range at hr
    split at hr
    · split at hr
      · rename_i r' hr'
        split at hr
        · obtain rfl := Option.some.inj hr
          have ey : patch (L.ty e) a b = 0 := by
            obtain ⟨h1, h2, -, -⟩ := hh
            rw [ty, cropP_reparam, ← hu, ← hv, patch_lin, h1, h2]; ring
          have hin : r'.1 ≤ x ∧ x ≤ r'.2 := by
            unfold x
            by_cases hd : e.dirV = true
            · simp only [hd, ite_true] at hr' ⊢
              obtain ⟨q, hq, h⟩ := clipRange_sound (tol := L.tol) (fun a b => L.ty e b a) hb.1 hb.2 ha.1 ha.2
                (by rw [patch_transpose, ey, abs_zero]; exact L.htol)
              rw [hr'] at hq
              obtain rfl := Option.some.inj hq
              exact h
            · simp only [hd, ite_false, Bool.false_eq_true] at hr' ⊢
              obtain ⟨q, hq, h⟩ := clipRange_sound (tol := L.tol) (L.ty e) ha.1 ha.2 hb.1 hb.2
                (by rw [ey, abs_zero]; exact L.htol)
              rw [hr'] at hq
              obtain rfl := Option.some.inj hq
              exact h
          have hw := L.hw
          exact key _ _ (max_le hx.1 (by linarith)) (le_min hx.2 (by linarith))
        · simp at hr
      · simp at hr
    · simp at hr
  · rcases le_total x (1 / 2) with h | h
    · exact ⟨_, by simp, key _ _ hx.1 h⟩
    · exact ⟨_, by simp, key _ _ h hx.2⟩

open Classical in
theorem step_cons (e : Entry) (st acc : List Entry) :
    L.step (e :: st, acc) = if L.Reject e then (st, acc)
      else if L.conv e = true ∨ L.M ≤ e.level then (st, e :: acc)
      else (L.children e ++ st, acc) := rfl

/-- A hit is covered by the work list or by an accepted leaf. -/
def Live (s : List Entry × List Entry) (u v : ℝ) : Prop :=
  (∃ e ∈ s.1, e.Covers u v) ∨ ∃ e ∈ s.2, e.Covers u v

theorem step_live {s : List Entry × List Entry} {u v : ℝ} (hh : L.Hit u v) (h : Live s u v) :
    Live (L.step s) u v := by
  obtain ⟨st, acc⟩ := s
  cases st with
  | nil => exact h
  | cons e st =>
    rcases h with ⟨f, hf, hc⟩ | ⟨f, hf, hc⟩
    · rcases List.mem_cons.1 hf with rfl | hf
      · rw [step_cons]
        rw [ite_eq_right (not_reject hc hh)]
        split
        · exact Or.inr ⟨f, by simp, hc⟩
        · obtain ⟨c, hm, hcc⟩ := children_cover hc hh
          exact Or.inl ⟨c, List.mem_append_left _ hm, hcc⟩
      · rw [step_cons]
        split
        · exact Or.inl ⟨f, hf, hc⟩
        · split
          · exact Or.inl ⟨f, hf, hc⟩
          · exact Or.inl ⟨f, List.mem_append_right _ hf, hc⟩
    · rw [step_cons]
      split
      · exact Or.inr ⟨f, hf, hc⟩
      · split
        · exact Or.inr ⟨f, List.mem_cons_of_mem _ hf, hc⟩
        · exact Or.inr ⟨f, hf, hc⟩

/-- Every entry has at most `level` entries below it. -/
def StackOK (M : ℕ) : List Entry → Prop
  | [] => True
  | e :: st => st.length ≤ e.level ∧ e.level ≤ M ∧ StackOK M st

theorem sub_level (e : Entry) (s t : ℝ) : (sub e s t).level = e.level + 1 := by
  unfold sub; split <;> rfl

theorem step_stackOK {s : List Entry × List Entry} (h : StackOK L.M s.1) :
    StackOK L.M (L.step s).1 := by
  obtain ⟨st, acc⟩ := s
  cases st with
  | nil => exact h
  | cons e st =>
    obtain ⟨h1, h2, h3⟩ := h
    rw [step_cons]
    split
    · exact h3
    · split
      · exact h3
      · rename_i hl
        have hlt : e.level < L.M := not_le.1 fun hh => hl (Or.inr hh)
        unfold children
        split
        · simp only [List.singleton_append, StackOK, sub_level]
          exact ⟨by omega, by omega, h3⟩
        · simp only [List.cons_append, List.nil_append, StackOK, sub_level, List.length_cons]
          exact ⟨by omega, by omega, by omega, by omega, h3⟩

/-- **Stack bound**: at most `M + 1` entries. -/
theorem stack_le {M : ℕ} {st : List Entry} (h : StackOK M st) : st.length ≤ M + 1 := by
  cases st with
  | nil => simp
  | cons e st => obtain ⟨h1, h2, -⟩ := h; simp only [List.length_cons]; omega

/-- Remaining work. -/
def work (M : ℕ) (st : List Entry) : ℕ := (st.map fun e => 3 ^ (M - e.level)).sum

theorem step_work {e : Entry} {st acc : List Entry} :
    work L.M (L.step (e :: st, acc)).1 < work L.M (e :: st) := by
  have hp : 0 < 3 ^ (L.M - e.level) := by positivity
  rw [step_cons]
  split
  · simp only [work, List.map_cons, List.sum_cons]; omega
  · split
    · simp only [work, List.map_cons, List.sum_cons]; omega
    · rename_i hl
      have hlt : e.level < L.M := not_le.1 fun hh => hl (Or.inr hh)
      have he : 3 ^ (L.M - e.level) = 3 * 3 ^ (L.M - (e.level + 1)) := by
        rw [← pow_succ']; congr 1; omega
      have hq : 0 < 3 ^ (L.M - (e.level + 1)) := by positivity
      unfold children
      split <;> simp only [work, List.map_append, List.map_cons, List.map_nil, List.sum_append,
        List.sum_cons, List.sum_nil, sub_level, he] <;> omega

/-- **Termination**: the work list is empty after at most `work` steps. -/
theorem run_terminates : ∀ (n : ℕ) (s : List Entry × List Entry), work L.M s.1 ≤ n →
    (L.step^[n] s).1 = []
  | 0, ([], _), _ => rfl
  | 0, (e :: st, _), h => by
    have hp : 0 < 3 ^ (L.M - e.level) := by positivity
    simp only [work, List.map_cons, List.sum_cons] at h; omega
  | n + 1, ([], acc), _ => by
    rw [Function.iterate_succ_apply]
    exact run_terminates n _ (by simp [step, work])
  | n + 1, (e :: st, acc), h => by
    rw [Function.iterate_succ_apply]
    have h' : work L.M (e :: st) ≤ n + 1 := h
    exact run_terminates n _ (Nat.lt_succ_iff.1 (step_work.trans_le h'))

/-- The kernel's start: the whole domain at level 0. -/
def start : Entry := ⟨0, 1, 0, 1, 0, false⟩

/-- **The clip loop finds every hit**: after `3 ^ M` steps the work list is
empty and an accepted leaf rectangle contains the hit. -/
theorem run_covers {u v : ℝ} (hu : 0 ≤ u ∧ u ≤ 1) (hv : 0 ≤ v ∧ v ≤ 1) (hh : L.Hit u v) :
    (L.step^[3 ^ L.M] ([start], [])).1 = [] ∧
      ∃ e ∈ (L.step^[3 ^ L.M] ([start], [])).2, e.Covers u v := by
  have h0 : (L.step^[3 ^ L.M] ([start], [])).1 = [] :=
    run_terminates _ _ (by simp [work, start])
  have hl : ∀ n, Live (L.step^[n] ([start], [])) u v := by
    intro n
    induction n with
    | zero => exact Or.inl ⟨start, by simp, u, v, hu, hv, by simp [start], by simp [start]⟩
    | succ n ih => rw [Function.iterate_succ_apply']; exact step_live hh ih
  refine ⟨h0, ?_⟩
  rcases hl (3 ^ L.M) with ⟨e, he, -⟩ | h
  · rw [h0] at he; simp at he
  · exact h

/-- The work list never exceeds `M + 1` entries. -/
theorem run_stack (n : ℕ) : (L.step^[n] ([start], [])).1.length ≤ L.M + 1 := by
  refine stack_le ?_
  induction n with
  | zero => exact ⟨by simp, by simp [start], trivial⟩
  | succ n ih => rw [Function.iterate_succ_apply']; exact step_stackOK ih

end Loop

end LightRT.Subd
