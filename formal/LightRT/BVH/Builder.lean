import LightRT.BVH.AnyHit

/-! Checks for wide trees produced by tri_collapse, independent of box arithmetic. -/
namespace LightRT.BVH.Flat
variable {B α : Type}

/-- tri_bounded_split with d levels left below each child. The C code
    avoids shifting by 32 or more because every input fits in uint32_t. -/
def boundedSplit (num mid d : ℕ) : ℕ :=
  if mid = 0 ∨ mid = num ∨ (d < 32 ∧ (mid > 2^d ∨ num - mid > 2^d))
  then num / 2 else mid

/-- A non-leaf range that fits the parent budget splits into two nonempty
    ranges within the next budget. This covers an empty centroid partition
    and a nonempty but arbitrarily skewed partition. -/
theorem boundedSplit_children (num mid d : ℕ) (inner : 2 ≤ num) (word : num < 2^32)
    (part : mid ≤ num) (budget : num ≤ 2^(d+1)) :
    let m := boundedSplit num mid d
    0 < m ∧ m < num ∧ m ≤ 2^d ∧ num - m ≤ 2^d := by
  rw [pow_succ] at budget
  have large : 32 ≤ d → 2^32 ≤ (2:ℕ)^d :=
    fun hd => Nat.pow_le_pow_right (by decide) hd
  unfold boundedSplit
  split
  · omega
  · by_cases h : 32 ≤ d
    · have := large h
      omega
    · omega

/-- Check the builder's depth and fanout limits and packed block spans before
    the validator reads any leaf. Leaves at exactly the depth limit are legal. -/
def checkShape (F : Flat B α) (width blocks : ℕ) : ℕ → CRef → Bool
  | _, .leaf b n => decide (0 < n ∧ n ≤ 15 ∧ b + n ≤ blocks)
  | 0, .node _ => false
  | d+1, .node i =>
    decide (i < F.nodes.length ∧ 2 ≤ (F.children i).length ∧ (F.children i).length ≤ width) &&
      (F.children i).all fun c => F.checkShape width blocks d c.2

private theorem max_bound {xs : List ℕ} {k : ℕ} (h : ∀ x ∈ xs, x ≤ k) :
    xs.foldr max 0 ≤ k := by
  induction xs with
  | nil => exact Nat.zero_le _
  | cons x xs ih =>
    exact max_le (h x (by simp)) (ih fun y hy => h y (by simp [hy]))

/-- The checked builder shape discharges the capacity hypothesis of both
    bounded traversal theorems, for any child order. -/
theorem checkShape_need (F : Flat B α) (width blocks d : ℕ) (r : CRef)
    (h : F.checkShape width blocks d r = true) :
    F.needRef r ≤ 1 + (width - 1) * d := by
  induction d generalizing r with
  | zero => cases r <;> simp_all [checkShape, needRef]
  | succ d ih =>
    cases r with
    | leaf => simp [needRef]
    | node i =>
      simp only [checkShape, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at h
      rw [needRef, need_eq, Nat.mul_succ, ← Nat.add_assoc, Nat.add_comm (1 + _)]
      apply Nat.add_le_add (Nat.sub_le_sub_right h.1.2.2 1)
      refine max_le (by omega) (max_bound ?_)
      intro x hx
      obtain ⟨⟨b,r⟩,hc,rfl⟩ := List.mem_map.mp hx
      have hr := ih r (h.2 (b,r) hc)
      cases r with
      | leaf => exact hr
      | node j =>
        simp only [needRef] at hr
        dsimp
        split <;> omega

/-- Compare reachable slot IDs with the original input domain. Spatial
    splits may duplicate IDs. Ordinary partitioning must preserve multiplicity. -/
def checkIDs (F : Flat B α) (id : α → ℕ) (count : ℕ) (spatial : Bool) : Bool :=
  let xs := (F.denRef F.root).map id
  decide ((if spatial then xs.eraseDups else xs).mergeSort = List.range count)

theorem checkIDs_mem (F : Flat B α) (id : α → ℕ) (count : ℕ) (spatial : Bool)
    (h : F.checkIDs id count spatial = true) (i : ℕ) :
    i ∈ (F.denRef F.root).map id ↔ i < count := by
  simp only [checkIDs, decide_eq_true_eq] at h
  rw [← List.mem_range, ← h, List.mem_mergeSort]
  cases spatial <;> simp

theorem checkIDs_partition (F : Flat B α) (id : α → ℕ) (count : ℕ)
    (h : F.checkIDs id count false = true) :
    ((F.denRef F.root).map id).Perm (List.range count) := by
  simp only [checkIDs, decide_eq_true_eq, Bool.false_eq_true, ↓reduceIte] at h
  rw [← h]
  exact (List.mergeSort_perm _ _).symm

/-- Any-hit against the original input IDs. The geometric hypotheses are
    those of runAnyB_root. A slot's hit decision must agree with its input ID. -/
theorem runAnyB_inputs {inside : α → B → Prop} {sub : B → B → Prop} (F : Flat B α)
    (hw : F.WF inside sub) (mono : ∀ p b b', inside p b' → sub b' b → inside p b)
    (width blocks depth cap : ℕ) (shape : F.checkShape width blocks depth F.root = true)
    (room : 1 + (width - 1) * depth ≤ cap)
    (id : α → ℕ) (count : ℕ) (spatial : Bool) (ids : F.checkIDs id count spatial = true)
    (test : B → Bool) (hit : ℕ → Bool)
    (order : List CRef → List CRef) (perm : ∀ l, (order l).Perm l)
    (safe : ∀ p b, inside p b → hit (id p) = true → test b = true) :
    F.runAnyB cap test (hit ∘ id) order (F.visitsRef F.root + 1) [F.root] =
      some ((List.range count).any hit) := by
  rw [F.runAnyB_root hw mono cap ((F.checkShape_need _ _ _ _ shape).trans room)
    test (hit ∘ id) order perm safe, ← List.any_map]
  congr 1
  apply Bool.eq_iff_iff.mpr
  simp only [List.any_eq_true, F.checkIDs_mem id count spatial ids, List.mem_range]

/-- Slots with an entirely passing box path. Fuel exhaustion never adds a
    witness. Clipped copies of one triangle can follow different paths. -/
def passing (F : Flat B α) (test : B → Bool) : ℕ → CRef → List α
  | 0, _ => []
  | _+1, .leaf b n => F.leafPrims b n
  | f+1, .node i => (F.children i).flatMap fun c =>
    if test c.1 then F.passing test f c.2 else []

theorem passing_good (F : Flat B α) (hw : F.WFidx) (test : B → Bool)
    (fuel : ℕ) (r : CRef) (valid : ∀ j, r = .node j → j < F.nodes.length)
    (p : α) (hp : p ∈ F.passing test fuel r) :
    F.goodRef (fun _ b => test b = true) p r := by
  induction fuel generalizing r with
  | zero => simp [passing] at hp
  | succ f ih =>
    cases r with
    | leaf b n => exact hp
    | node i =>
      have hi := valid i rfl
      rw [passing, List.mem_flatMap] at hp
      obtain ⟨c, hc, hp⟩ := hp
      split at hp
      · exact (goodN_iff hw _ _ hi).mpr
          ⟨c, hc, by assumption, ih c.2 (fun j h => (hw.2 i hi c hc j h).2) hp⟩
      · simp at hp

/-- Check every live copy against the original input geometry. -/
def checkCopies {V : Type} [DecidableEq V] (F : Flat B α) (id : α → ℕ)
    (stored : α → V) (src : Array V) : Bool :=
  (F.denRef F.root).all fun p => decide (src[id p]? = some (stored p))

theorem input_copy {V : Type} [DecidableEq V] (F : Flat B α) (id : α → ℕ)
    (stored : α → V) (src : Array V) (spatial : Bool)
    (ids : F.checkIDs id src.size spatial = true)
    (copies : F.checkCopies id stored src = true) (i : ℕ) (hi : i < src.size) :
    ∃ p ∈ F.denRef F.root, id p = i ∧ stored p = src[i] := by
  obtain ⟨p,hp,rfl⟩ := List.mem_map.mp ((F.checkIDs_mem id _ _ ids i).mpr hi)
  have h := List.all_eq_true.mp copies p hp
  exact ⟨p,hp,rfl,by simpa [hi, eq_comm] using h⟩

/-- A passing copy must have the same ID and computed distance. -/
def checkCoverage {T : Type} [DecidableEq T] (F : Flat B α) (id : α → ℕ)
    (hit : α → Option T) (test : B → Bool) (fuel : ℕ) : Bool :=
  let live := F.passing test fuel F.root
  (F.denRef F.root).all fun p => match hit p with
    | none => true
    | some t => live.any fun q => decide (id q = id p ∧ hit q = some t)

theorem coverage_good {T : Type} [DecidableEq T] (F : Flat B α) (hw : F.WFidx)
    (id : α → ℕ) (hit : α → Option T) (test : B → Bool) (fuel : ℕ)
    (ok : F.checkCoverage id hit test fuel = true)
    (p : α) (hp : p ∈ F.denRef F.root) (t : T) (ht : hit p = some t) :
    ∃ q, id q = id p ∧ hit q = some t ∧ F.goodRef (fun _ b => test b = true) q F.root := by
  have h := List.all_eq_true.mp ok p hp
  simp only [ht, List.any_eq_true, decide_eq_true_eq] at h
  obtain ⟨q,hq,he,hv⟩ := h
  exact ⟨q,he,hv,F.passing_good hw test fuel _ hw.1 q hq⟩

/-- Combine input fidelity with the per-ray certificate. A clipped
    reference need not pass if a copy gives the same input hit. -/
theorem input_coverage {V T : Type} [DecidableEq V] [DecidableEq T]
    (F : Flat B α) (hw : F.WFidx) (id : α → ℕ) (stored : α → V)
    (src : Array V) (spatial : Bool) (ids : F.checkIDs id src.size spatial = true)
    (copies : F.checkCopies id stored src = true) (leaf : V → Option T)
    (test : B → Bool) (fuel : ℕ)
    (ok : F.checkCoverage id (leaf ∘ stored) test fuel = true)
    (i : ℕ) (hi : i < src.size) (t : T) (hit : leaf src[i] = some t) :
    ∃ q, id q = i ∧ leaf (stored q) = some t ∧
      F.goodRef (fun _ b => test b = true) q F.root := by
  obtain ⟨p,hp,hid,geom⟩ := F.input_copy id stored src spatial ids copies i hi
  obtain ⟨q,hq,ht,path⟩ := F.coverage_good hw id _ test fuel ok p hp t
    (by simp only [Function.comp_apply, geom, hit])
  exact ⟨q,hq.trans hid,ht,path⟩

/-- UInt32 evaluation of tri_bounded_split with TRI_MAX_DEPTH = 96. -/
def split32 (n m depth : UInt32) : UInt32 :=
  if m = 0 ∨ m = n then n / 2
  else if 64 ≤ depth ∧ depth < 96 then
    let limit : UInt32 := 1 <<< (96 - depth - 1)
    if m > limit ∨ n - m > limit then n / 2 else m
  else m

theorem split32_refines (n m depth : UInt32) (part : m ≤ n) (hd : depth < 96) :
    (split32 n m depth).toNat = boundedSplit n.toNat m.toNat (95-depth.toNat) := by
  have sub := UInt32.toNat_sub_of_le n m part
  have ex : (96 - depth - 1 : UInt32).toNat = 95-depth.toNat := by
    have hn : depth.toNat < 96 := hd
    have d := UInt32.toNat_sub_of_le 96 depth (show depth.toNat ≤ 96 from Nat.le_of_lt hn)
    have pos : (1:UInt32) ≤ 96-depth := by
      change 1 ≤ (96-depth).toNat
      rw [d]; change 1 ≤ 96-depth.toNat; omega
    rw [UInt32.toNat_sub_of_le _ _ pos, d]
    change 96-depth.toNat-1 = 95-depth.toNat
    omega
  by_cases small : 64 ≤ depth
  · have sm : 95-depth.toNat < 32 := by change 64 ≤ depth.toNat at small; omega
    have lim : ((1 : UInt32) <<< (96-depth-1)).toNat = 2^(95-depth.toNat) := by
      rw [UInt32.toNat_shiftLeft, ex]
      simp [Nat.shiftLeft_eq, Nat.mod_eq_of_lt sm]
      exact Nat.pow_lt_pow_right (by decide : 1 < (2:ℕ)) sm
    have cmp : (m > (1 : UInt32) <<< (96-depth-1) ∨ n-m > (1 : UInt32) <<< (96-depth-1)) ↔
        (m.toNat > 2^(95-depth.toNat) ∨ n.toNat-m.toNat > 2^(95-depth.toNat)) := by
      simp only [gt_iff_lt, UInt32.lt_iff_toNat_lt, lim, sub]
    simp only [split32, small, hd, and_self, ↓reduceIte, cmp, boundedSplit, sm,
      true_and, ← UInt32.toNat_inj, UInt32.toNat_zero]
    split_ifs <;> simp_all
    all_goals omega
  · have big : ¬95-depth.toNat < 32 := by change ¬64 ≤ depth.toNat at small; omega
    simp [split32, small, boundedSplit, big, ← UInt32.toNat_inj, apply_ite UInt32.toNat]

theorem split32_children (n m depth : UInt32) (part : m ≤ n) (hd : depth < 96)
    (inner : 2 ≤ n.toNat) (budget : n.toNat ≤ 2^(95-depth.toNat+1)) :
    let k := (split32 n m depth).toNat
    0 < k ∧ k < n.toNat ∧ k ≤ 2^(95-depth.toNat) ∧ n.toNat-k ≤ 2^(95-depth.toNat) := by
  rw [split32_refines n m depth part hd]
  exact boundedSplit_children _ _ _ inner n.toNat_lt_size part budget

end LightRT.BVH.Flat
