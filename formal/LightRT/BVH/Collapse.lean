import LightRT.BVH.Tree

/-! The frontier of tri_collapse before recursion into tri_fill_slot. -/
namespace LightRT.BVH.Tree
open LightRT.Geom
variable {α : Type}

def height : Tree α → ℕ
  | .leaf _ _ => 0
  | .node _ l r => max l.height r.height + 1

theorem build_height (bound : α → Box) (split : List α → List α × List α)
    (leafSize fuel : ℕ) (ps : List α) :
    (build bound split leafSize fuel ps).height ≤ fuel := by
  induction fuel generalizing ps with
  | zero => simp [build, mkLeaf, height]
  | succ n ih =>
    rw [build]
    split
    · simp [mkLeaf, height]
    · exact Nat.succ_le_succ (max_le (ih _) (ih _))

/-- The C loop replaces the chosen internal entry by its left child and
    appends its right child. Allow any choice, including surface-area ties. -/
inductive Frontier (width : ℕ) (l r : Tree α) : List (Tree α) → Prop where
  | start (wide : 2 ≤ width) : Frontier width l r [l,r]
  | expand {pre post : List (Tree α)} {b : Box} {a c : Tree α}
      (prev : Frontier width l r (pre ++ node b a c :: post))
      (room : pre.length + 1 + post.length < width) :
      Frontier width l r (pre ++ a :: post ++ [c])

theorem frontier_prims {width : ℕ} {l r : Tree α} {xs : List (Tree α)}
    (h : Frontier width l r xs) :
    xs.length ≤ width ∧ (xs.flatMap prims).Perm (l.prims ++ r.prims) := by
  induction h with
  | start wide => simp [wide]
  | @expand pre post b a c prev room ih =>
    constructor
    · simp only [List.length_append, List.length_cons, List.length_nil]
      omega
    · apply List.Perm.trans _ ih.2
      simp only [List.flatMap_append, List.flatMap_cons, List.flatMap_nil,
        List.append_nil, prims, List.append_assoc]
      exact ((List.perm_append_comm).append_left _).append_left _

/-- Every emitted slot inherits containment, and recursion into any slot
    strictly decreases binary height, regardless of the choice of expansion. -/
theorem frontier_children {width : ℕ} {l r : Tree α} {xs : List (Tree α)}
    (h : Frontier width l r xs) (bound : α → Box) (root : Box)
    (ok : Contains bound (node root l r)) :
    ∀ t ∈ xs, Contains bound t ∧ t.box.Subset root ∧ t.height < (node root l r).height := by
  induction h with
  | start =>
    intro t ht
    simp only [List.mem_cons, List.not_mem_nil, or_false] at ht
    rcases ht with rfl | rfl
    · exact ⟨ok.2.2.1, ok.1, Nat.lt_succ_of_le (le_max_left _ _)⟩
    · exact ⟨ok.2.2.2, ok.2.1, Nat.lt_succ_of_le (le_max_right _ _)⟩
  | @expand pre post b a c prev room ih =>
    have ⟨hc,sub,lt⟩ := ih (node b a c) (by simp)
    simp only [height] at lt
    intro t ht
    simp only [List.mem_append, List.mem_cons, List.not_mem_nil, or_false] at ht
    rcases ht with ((hp | rfl | hp) | rfl)
    · exact ih t (List.mem_append_left _ hp)
    · exact ⟨hc.2.2.1, Box.Subset.trans hc.1 sub, by simp only [height]; omega⟩
    · exact ih t (List.mem_append_right _ (List.mem_cons_of_mem _ hp))
    · exact ⟨hc.2.2.2, Box.Subset.trans hc.2.1 sub, by simp only [height]; omega⟩

end LightRT.BVH.Tree
