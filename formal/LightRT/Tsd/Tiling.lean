/-
  LightUSD tinysubdiv (tsd-patch.cc): patch parameters. Child quad `k` sits at
  corner `k` of its parent and carries the affine map from its own (s, t) to the
  parent's. The leaves of the refinement tree (emitted patches and end caps)
  cover the base face, and no two of them overlap.
-/
import Mathlib.Data.Fin.VecNotation
import Mathlib.Tactic

namespace LightRT.Tsd

variable {K : Type*} [Field K] [LinearOrder K] [IsStrictOrderedRing K]

/-- Corner `k`, its successor and predecessor (`kC` in RefineOnce). -/
def corner (k : Fin 4) : K × K := (![(0, 0), (1, 0), (1, 1), (0, 1)] : Fin 4 → K × K) k

/-- `lo + s la + t lb` of RefineOnce. -/
def quad (k : Fin 4) (p : K × K) : K × K :=
  let c := corner (K := K) k
  let n := corner (K := K) (k + 1)
  let q := corner (K := K) (k + 3)
  (c.1 + p.1 * ((n.1 - c.1) / 2) + p.2 * ((q.1 - c.1) / 2),
   c.2 + p.1 * ((n.2 - c.2) / 2) + p.2 * ((q.2 - c.2) / 2))

inductive Tree | leaf | node (c : Fin 4 → Tree)

/-- Path from the base face to a leaf. -/
def IsLeaf : Tree → List (Fin 4) → Prop
  | .leaf, [] => True
  | .node c, k :: ks => IsLeaf (c k) ks
  | _, _ => False

/-- The map from the leaf's parameters to the base face's. -/
def param : List (Fin 4) → K × K → K × K
  | [], p => p
  | k :: ks, p => quad k (param ks p)

def Closed (p : K × K) : Prop := (0 ≤ p.1 ∧ p.1 ≤ 1) ∧ 0 ≤ p.2 ∧ p.2 ≤ 1
def Open (p : K × K) : Prop := (0 < p.1 ∧ p.1 < 1) ∧ 0 < p.2 ∧ p.2 < 1

theorem quad_open {k : Fin 4} {p : K × K} (h : Open p) : Open (quad k p) := by
  obtain ⟨⟨_, _⟩, _, _⟩ := h
  fin_cases k <;> simp [quad, corner, Open] <;> refine ⟨⟨?_, ?_⟩, ?_, ?_⟩ <;> linarith

theorem param_open (l : List (Fin 4)) {p : K × K} (h : Open p) : Open (param l p) := by
  induction l with
  | nil => exact h
  | cons k ks ih => exact quad_open ih

theorem quad_cover {p : K × K} (h : Closed p) : ∃ k q, Closed q ∧ quad k q = p := by
  obtain ⟨⟨_, _⟩, _, _⟩ := h
  rcases le_total p.1 (1 / 2) with h1 | h1 <;> rcases le_total p.2 (1 / 2) with h2 | h2
  · refine ⟨0, (2 * p.1, 2 * p.2), ⟨⟨?_, ?_⟩, ?_, ?_⟩, ?_⟩
    all_goals first | (simp only []; linarith) | (ext <;> simp [quad, corner] <;> ring)
  · refine ⟨3, (2 * (1 - p.2), 2 * p.1), ⟨⟨?_, ?_⟩, ?_, ?_⟩, ?_⟩
    all_goals first | (simp only []; linarith) | (ext <;> simp [quad, corner] <;> ring)
  · refine ⟨1, (2 * p.2, 2 * (1 - p.1)), ⟨⟨?_, ?_⟩, ?_, ?_⟩, ?_⟩
    all_goals first | (simp only []; linarith) | (ext <;> simp [quad, corner] <;> ring)
  · refine ⟨2, (2 * (1 - p.1), 2 * (1 - p.2)), ⟨⟨?_, ?_⟩, ?_, ?_⟩, ?_⟩
    all_goals first | (simp only []; linarith) | (ext <;> simp [quad, corner] <;> ring)

theorem quad_disjoint {j k : Fin 4} {p q : K × K} (hp : Open p) (hq : Open q)
    (h : quad j p = quad k q) : j = k ∧ p = q := by
  obtain ⟨⟨_, _⟩, _, _⟩ := hp
  obtain ⟨⟨_, _⟩, _, _⟩ := hq
  have h1 := congrArg Prod.fst h
  have h2 := congrArg Prod.snd h
  fin_cases j <;> fin_cases k <;> simp [quad, corner] at h1 h2 <;>
    first
      | (exfalso; linarith)
      | exact ⟨rfl, Prod.ext (by linarith) (by linarith)⟩

/-- Every parameter of the base face belongs to a leaf ... -/
theorem leaves_cover (t : Tree) {p : K × K} (h : Closed p) :
    ∃ l q, IsLeaf t l ∧ Closed q ∧ param l q = p := by
  induction t generalizing p with
  | leaf => exact ⟨[], p, trivial, h, rfl⟩
  | node c ih =>
    obtain ⟨k, q, hq, rfl⟩ := quad_cover h
    obtain ⟨l, r, hl, hr, rfl⟩ := ih k hq
    exact ⟨k :: l, r, hl, hr, rfl⟩

/-- ... and, off the seams, to exactly one, at one parameter. -/
theorem leaves_disjoint (t : Tree) {l m : List (Fin 4)} (hl : IsLeaf t l) (hm : IsLeaf t m)
    {p q : K × K} (hp : Open p) (hq : Open q) (h : param l p = param m q) : l = m ∧ p = q := by
  induction t generalizing l m with
  | leaf =>
    cases l <;> cases m <;> simp_all [IsLeaf, param]
  | node c ih =>
    cases l with
    | nil => simp [IsLeaf] at hl
    | cons j l =>
      cases m with
      | nil => simp [IsLeaf] at hm
      | cons k m =>
        obtain ⟨rfl, h'⟩ := quad_disjoint (param_open l hp) (param_open m hq) h
        obtain ⟨rfl, rfl⟩ := ih j hl hm h'
        exact ⟨rfl, rfl⟩

end LightRT.Tsd
