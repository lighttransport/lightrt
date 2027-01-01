import LightRT.BVH.Builder
import LightRT.Robust.Slab
import LightRT.C.Ref

/-! Popping raw slab entries in the inflated CPU triangle traversal. -/
namespace LightRT.BVH.EntryPrune
open LightRT.FP LightRT.Geom LightRT.Robust LightRT.C LightRT.FP.Binary32

/-- Binary32 mirror of tri_entry_pruned for a raw inflated-slab key. -/
def skip (entry best : Ref.F) : Bool :=
  ltBits (Ref.fmax best (mulBits best Ref.slabK)) entry

/-- Coplanar regression: entry rounds to 1, but the leaf t is two steps
    below it. The old pop rejected the leaf before its strict test. -/
theorem coplanar :
    leBits 0x3f800000 0x3f800000 = true ∧
    skip 0x3f800000 0x3f800000 = false ∧
    skip 0x3f800000 0x3f7fffff = false ∧
    ltBits 0x3f7ffffe 0x3f7fffff = true ∧
    ltBits 0x3f800000 0x3f800000 = false ∧
    skip 0x3f800006 0x3f800000 = true := by decide +kernel

/-- The root and child keys in wtcheck's first fp64 regression are exactly
    representable in binary64. Storing the key in binary32 used to discard
    a hit strictly before the far endpoint. -/
theorem hp_endpoint :
    let t : ℚ := 1 - 1 / 2^26
    t < 1 ∧ rne t = 1 ∧ t < t + 1 / 2^53 ∧ t + 1 / 2^53 < rne t := by
  decide +kernel

/-- The raw entry at (1 - 1/4) / 2^148 lies halfway between the two
    smallest positive binary32 subnormals. Rounding it first loses the
    leaf even with the inflated pop limit. For this binade the binary64
    spacing is 2^-201. Round the inflated limit on that grid. -/
theorem hp_tiny_interval :
    let t : ℚ := 3 / 2^150
    let best := t + 1 / 2^201
    let k : ℚ := 1 + 5 / 2^23
    let far := (roundEven (best * k * 2^201) : ℚ) / 2^201
    t < best ∧ rne t = 1 / 2^148 ∧ best * k < 1 / 2^148 ∧
      max best far < rne t ∧ t ≤ max best far := by
  decide +kernel

/-- A queued box that passes the slab test at the *current* best cannot
    be discarded at pop. This also covers a closer hit since the push:
    the entry calculation is independent of the far limit. -/
theorem retained (R : RoundingModel) (K entry far best : ℝ) (hk : 0 ≤ K)
    (pass : entry ≤ R.mul (min far best) K) :
    ¬ max best (R.mul best K) < entry := by
  exact not_lt_of_ge (pass.trans (le_max_of_le_right
    (R.mono (mul_le_mul_of_nonneg_right (min_le_right far best) hk))))

/-- The existing conservative slab theorem extends through the stack
    comparison. This concerns geometric hits in the shortened segment. -/
theorem hit_retained (R : RoundingModel) (r : Ray) (b : Box) (K : ℝ)
    (hd : ∀ i, r.d i ≠ 0) (htmin : 0 ≤ r.tmin)
    (hu : 6 * R.u < 1) (hK : InflationOK R.u K) (hk : 0 ≤ K)
    (hrange : SlabInRange R r b K) (hit : HitsBox r b) :
    ¬ max r.tmax (R.mul r.tmax K) <
      max (max (fpNear R r b 0) (fpNear R r b 1)) (max (fpNear R r b 2) r.tmin) := by
  have pass := slab_no_false_miss R r b K hd htmin hu hK hrange hit
  unfold fpSlab at pass
  rw [← min_assoc] at pass
  exact retained R K _ _ _ hk pass

/-- Raw Woop search limit. The outer max extends the C rule to
    nonrepresentable incumbents for the abstract traversal loop. -/
noncomputable def searchLimit (R : RoundingModel) (tmax best : ℝ) : ℝ :=
  if best < tmax then max best (min tmax (R.fl (best + R.mul |best| (1 / 524288))))
  else best

theorem searchLimit_wide (R : RoundingModel) (tmax best : ℝ) :
    best ≤ searchLimit R tmax best := by
  unfold searchLimit
  split
  · exact le_max_left _ _
  · exact le_rfl

theorem searchLimit_cap (R : RoundingModel) {tmax best : ℝ} (h : best ≤ tmax) :
    searchLimit R tmax best ≤ tmax := by
  unfold searchLimit
  split
  · exact max_le h (min_le_left _ _)
  · exact h

theorem searchLimit_eq (R : RoundingModel) {tmax best : ℝ}
    (hb : R.Repr best) (h : best < tmax) :
    searchLimit R tmax best = min tmax (R.fl (best + R.mul |best| (1 / 524288))) := by
  rw [searchLimit, ite_eq_left h]
  apply max_eq_right
  refine le_min h.le ?_
  have hp : 0 ≤ R.mul |best| (1 / 524288) := R.fl_nonneg (by positivity)
  exact (show R.fl best = best from hb).symm.le.trans (R.mono (le_add_of_nonneg_right hp))

/-- Closest-hit result with the inflated stack rule. The entry may exceed
    the returned primitive distance up to the same rounded far bound used
    in the slab test. C1 still requires a conservative test for the leaf's
    computed hit, including any error in the leaf itself. -/
theorem run_root {B α : Type} {inside : α → B → Prop} {sub : B → B → Prop}
    (F : Flat B α) (hw : F.WF inside sub)
    (mono : ∀ p b b', inside p b' → sub b' b → inside p b)
    (width blocks depth cap : ℕ) (shape : F.checkShape width blocks depth F.root = true)
    (space : 1 + (width - 1) * depth ≤ cap)
    (R : RoundingModel) (K : ℝ) (hk : 0 ≤ K)
    (limit : ℝ → ℝ) (wide : ∀ b, b ≤ limit b)
    (test : B → ℝ → Option ℝ) (isect : α → Option ℝ)
    (order : List (CRef × ℝ) → List (CRef × ℝ)) (perm : ∀ l, (order l).Perm l)
    (C1 : ∀ p b t best, inside p b → isect p = some t → t < best → (test b best).isSome)
    (C2 : ∀ p b t best tn, test b best = some tn → inside p b → isect p = some t →
      t < best → tn ≤ max t (R.mul t K))
    (tmin tmax : ℝ) (lo : ∀ p ∈ F.denRef F.root, ∀ t, isect p = some t → tmin ≤ t) :
    F.runBWith cap (fun best tn => decide (max (limit best) (R.mul (limit best) K) < tn)) test isect order
      (F.visitsRef F.root + 1) [(F.root, tmin)] tmax =
      some ((F.denRef F.root).foldl (Flat.step isect) tmax) := by
  have fit := (F.checkShape_need _ _ _ _ shape).trans space
  rw [F.runBWith_eq hw.idx cap _ test isect order perm _ _ _
    (by intro e he; obtain rfl := List.mem_singleton.mp he; exact hw.1)
    (by simp only [List.map_cons, List.map_nil, Flat.Good, List.length_nil, zero_add]
        exact ⟨fit, trivial⟩)]
  have keep : ∀ t best tn : ℝ, t < best → tn ≤ max t (R.mul t K) →
      decide (max (limit best) (R.mul (limit best) K) < tn) = false := by
    intro t best tn lt h
    have le := lt.le.trans (wide best)
    exact decide_eq_false (not_lt_of_ge (h.trans
      (max_le_max le (R.mono (mul_le_mul_of_nonneg_right le hk)))))
  have result := F.runWith_spec hw mono test isect order perm (fun t => max t (R.mul t K))
    (fun best tn => decide (max (limit best) (R.mul (limit best) K) < tn)) keep C1 C2
    (F.visitsRef F.root + 1) [(F.root,tmin)] tmax (by
      intro e he
      obtain rfl := List.mem_singleton.mp he
      exact ⟨hw.1, fun p hp t ht _ => le_max_of_le_left (lo p hp t ht)⟩) (by simp)
  simpa using result

set_option maxHeartbeats 2000000 in
/-- Under gradual underflow the projected area is one subnormal unit,
    but the weighted depth rounds to zero. A 32u incumbent expansion
    loses this accepted hit both at the slab and on the stack. Even
    an original segment ending at best excludes the computed hit. -/
theorem guard_counterexample :
    let o : Fin 3 → Ref.F := fun _ => 0
    let d : Fin 3 → Ref.F := ![0, 0, 0x3f800000]
    let a : Fin 3 → Ref.F := ![0, 0, 0x3e800000]
    let b : Fin 3 → Ref.F := ![0, 0x1a800000, 0x3e800000]
    let c : Fin 3 → Ref.F := ![0x1a000000, 0, 0x3e800000]
    let lo : Fin 3 → Ref.F := ![0xbf800000, 0xbf800000, 0x3e800000]
    let hi : Fin 3 → Ref.F := ![0x3f800000, 0x3f800000, 0x3e800000]
    let best : Ref.F := 0x3e000000
    let guard := addBits best (mulBits best 0x36000000)
    let rc := Ref.raySetup o d 0
    Ref.woop o d a b c 0 best = some (0, 0, 0) ∧
    Ref.slabRobust rc lo hi 0x3f800000 = (true, 0x3e800000) ∧
    (Ref.slabRobust rc lo hi best).1 = false ∧
    (Ref.slabRobust rc lo hi guard).1 = false ∧
    skip 0x3e800000 guard = true := by
  decide +kernel

/-- Raw slab test with the original segment limit, independent of the
    incumbent. The two inputs are the reduced near and far slab values. -/
noncomputable def segmentTest (R : RoundingModel) (K tmax : ℝ) (near far : ℝ) : Option ℝ :=
  if near ≤ R.mul (min far tmax) K then some near else none

/-- A fixed-segment traversal needs no error bound relating the leaf
    distance to the entry. Only coverage by the original segment test
    is required. The leaf oracle already rejects out-of-segment hits. -/
theorem segment_root {B α : Type} {inside : α → B → Prop} {sub : B → B → Prop}
    (F : Flat B α) (hw : F.WF inside sub)
    (mono : ∀ p b b', inside p b' → sub b' b → inside p b)
    (width blocks depth cap : ℕ) (shape : F.checkShape width blocks depth F.root = true)
    (space : 1 + (width - 1) * depth ≤ cap)
    (R : RoundingModel) (K : ℝ) (hk : 0 ≤ K)
    (tmin tmax : ℝ) (seg : tmin ≤ tmax) (near far : B → ℝ)
    (isect : α → Option ℝ)
    (order : List (CRef × ℝ) → List (CRef × ℝ)) (perm : ∀ l, (order l).Perm l)
    (cover : ∀ p b t, inside p b → isect p = some t →
      near b ≤ R.mul (min (far b) tmax) K) :
    F.runBWith cap (fun _ tn => decide (max tmax (R.mul tmax K) < tn))
      (fun b _ => segmentTest R K tmax (near b) (far b)) isect order
      (F.visitsRef F.root + 1) [(F.root, tmin)] tmax =
      some ((F.denRef F.root).foldl (Flat.step isect) tmax) := by
  have fit := (F.checkShape_need _ _ _ _ shape).trans space
  rw [F.runBWith_eq hw.idx cap _ _ isect order perm _ _ _
    (by intro e he; obtain rfl := List.mem_singleton.mp he; exact hw.1)
    (by simp only [List.map_cons, List.map_nil, Flat.Good, List.length_nil, zero_add]
        exact ⟨fit, trivial⟩)]
  have result := F.runWith_spec hw mono
    (fun b _ => segmentTest R K tmax (near b) (far b)) isect order perm
    (fun _ => max tmax (R.mul tmax K))
    (fun _ tn => decide (max tmax (R.mul tmax K) < tn))
    (fun _ _ _ _ h => decide_eq_false (not_lt_of_ge h))
    (by intro p b t _ hp ht _; simp [segmentTest, cover p b t hp ht])
    (by
      intro p b t _ tn h hp ht _
      have pass := cover p b t hp ht
      simp [segmentTest, pass] at h
      subst tn
      exact le_of_not_gt (retained R K _ _ _ hk pass))
    (F.visitsRef F.root + 1) [(F.root,tmin)] tmax (by
      intro e he
      obtain rfl := List.mem_singleton.mp he
      exact ⟨hw.1, fun _ _ _ _ _ => le_max_of_le_left seg⟩) (by simp)
  simpa using result

/-- For fixed segment tests and pops there is a single candidate list
    independent of ALL leaf outcomes and initial incumbents. Even a fuel
    or stack failure (none) is independent of them. No geometric coverage,
    entry-to-hit bound, or tree well-formedness assumption is needed. -/
theorem fixed_candidates {B α T : Type} [LinearOrder T] (F : Flat B α) (cap : ℕ)
    (skipKey : T → Bool) (box : B → Option T)
    (order : List (CRef × T) → List (CRef × T)) (fuel : ℕ) (st : List (CRef × T)) :
    ∃ ps : Option (List α), ∀ (isect : α → Option T) (best : T),
      F.runBWith cap (fun _ => skipKey) (fun b _ => box b) isect order fuel st best =
        ps.map (fun xs => xs.foldl (Flat.step isect) best) := by
  induction fuel generalizing st with
  | zero => exact ⟨none, fun _ _ => rfl⟩
  | succ fuel ih =>
    match st with
    | [] => exact ⟨some [], fun _ _ => rfl⟩
    | (r, tn) :: st =>
      cases h : skipKey tn with
      | true =>
        obtain ⟨ps, hp⟩ := ih st
        exact ⟨ps, fun i b => by simpa only [Flat.runBWith, h, ↓reduceIte] using hp i b⟩
      | false =>
        cases r with
        | leaf blk n =>
          obtain ⟨ps, hp⟩ := ih st
          refine ⟨ps.map (F.leafPrims blk n ++ ·), ?_⟩
          intro i b
          simp [Flat.runBWith, h, hp, Option.map_map, Function.comp_def, List.foldl_append]
        | node j =>
          let ys := (F.children j).filterMap fun c => (box c.1).map (c.2, ·)
          by_cases full : cap < st.length + ys.length
          · unfold ys at full
            exact ⟨none, fun _ _ => by simp [Flat.runBWith, h, full]⟩
          · obtain ⟨ps, hp⟩ := ih (order ys ++ st)
            refine ⟨ps, fun i b => ?_⟩
            unfold ys at full hp
            simpa [Flat.runBWith, h, full] using hp i b

/-- Once a leaf reaches the inclusive lower endpoint, the full
    remaining candidate sequence cannot improve its distance. -/
theorem floor_stop {α T : Type} [LinearOrder T] (isect : α → Option T)
    (lo : T) (valid : ∀ p t, isect p = some t → lo ≤ t)
    (done rest : List α) (start : T)
    (atFloor : done.foldl (Flat.step isect) start = lo) :
    (done ++ rest).foldl (Flat.step isect) start = lo := by
  rw [List.foldl_append, atFloor]
  induction rest with
  | nil => rfl
  | cons p ps ih =>
    have h : Flat.step isect lo p = lo := by
      unfold Flat.step
      cases e : isect p with
      | none => rfl
      | some t => exact min_eq_left (valid p t e)
    rw [List.foldl_cons, h, ih]

end LightRT.BVH.EntryPrune
