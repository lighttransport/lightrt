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

end LightRT.BVH.Flat
