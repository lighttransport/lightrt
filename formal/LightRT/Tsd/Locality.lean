/-
  LightUSD tinysubdiv (tsd-patch.cc): BuildPatchTable refines a submesh that
  holds the still-irregular ("active") faces and their 2-ring instead of the
  whole mesh. This file proves that nothing is lost: whatever local refinement
  rules are used, the submesh has the same positions and sharpnesses as the
  whole refined mesh on the 2-ring of every active face, at every level.

  Meshes are incidence structures. A rule is local when the child of a vertex,
  edge or face reads only the faces around it; the Catmull-Clark, crease and
  Chaikin rules are of that kind (they read the data named in `AgreeAt`).
-/
import Mathlib.Data.Set.Card
import Mathlib.Tactic

namespace LightRT.Tsd.Locality

/-- Vertices, edges, faces and their incidences. -/
structure Inc where
  V : Type
  E : Type
  F : Type
  ve : V → E → Prop
  ef : E → F → Prop
  vf : V → F → Prop
  trans : ∀ {v e f}, ve v e → ef e f → vf v f

/-- Child vertices: of a vertex, an edge or a face. -/
inductive Elem (M : Inc) | v (x : M.V) | e (x : M.E) | f (x : M.F)

variable {M : Inc}

/-- The element lies in face `g`. -/
def Elem.on : Elem M → M.F → Prop
  | .v x, g => M.vf x g
  | .e x, g => M.ef x g
  | .f x, g => x = g

/-- Child quad of face `f` at its vertex `v`; edges are the halves of parent
edges and the segments from edge points to face points. -/
def child (M : Inc) : Inc where
  V := Elem M
  E := {p : M.V × M.E // M.ve p.1 p.2} ⊕ {p : M.E × M.F // M.ef p.1 p.2}
  F := {p : M.V × M.F // M.vf p.1 p.2}
  ve x h := match h with
    | .inl p => x = .v p.1.1 ∨ x = .e p.1.2
    | .inr p => x = .e p.1.1 ∨ x = .f p.1.2
  ef h g := match h with
    | .inl p => p.1.1 = g.1.1 ∧ M.ef p.1.2 g.1.2
    | .inr p => p.1.2 = g.1.2 ∧ M.ve g.1.1 p.1.1
  vf x g := match x with
    | .v w => w = g.1.1
    | .e w => M.ve g.1.1 w ∧ M.ef w g.1.2
    | .f w => w = g.1.2
  trans := by
    rintro x (⟨⟨a, b⟩, h⟩ | ⟨⟨a, b⟩, h⟩) ⟨⟨w, g⟩, hg⟩ hx he
    · obtain ⟨rfl, he⟩ := he
      rcases hx with rfl | rfl
      · rfl
      · exact ⟨h, he⟩
    · obtain ⟨rfl, he⟩ := he
      rcases hx with rfl | rfl
      · exact ⟨he, h⟩
      · rfl

/-- Faces sharing a vertex. -/
def Touch (f g : M.F) : Prop := ∃ v, M.vf v f ∧ M.vf v g
def Ring2 (f g : M.F) : Prop := ∃ h, Touch f h ∧ Touch h g

/-- A child vertex on a child of `f` lies in `f`. -/
theorem on_of_child {x : (child M).V} {q : (child M).F} (h : (child M).vf x q) :
    Elem.on x q.1.2 := by
  obtain ⟨⟨w, g⟩, hg⟩ := q
  cases x with
  | v x => obtain rfl : x = w := h; exact hg
  | e x => exact h.2
  | f x => exact h

/-- Faces around the same element touch (an edge has a vertex). -/
theorem touch_of_on (hM : ∀ e : M.E, ∃ v, M.ve v e) (hF : ∀ f : M.F, ∃ v, M.vf v f) {x : Elem M} {f g : M.F} (hf : x.on f) (hg : x.on g) : Touch f g := by
  cases x with
  | v x => exact ⟨x, hf, hg⟩
  | e x => obtain ⟨v, hv⟩ := hM x; exact ⟨v, M.trans hv hf, M.trans hv hg⟩
  | f x =>
    obtain rfl : x = f := hf
    obtain rfl : x = g := hg
    obtain ⟨v, hv⟩ := hF x; exact ⟨v, hv, hv⟩

/-- Every edge has a vertex, every face an edge at each of its vertices. -/
structure Solid (M : Inc) : Prop where
  edge : ∀ e : M.E, ∃ v, M.ve v e
  face : ∀ f : M.F, ∃ v, M.vf v f

theorem solid_child (_ : Solid M) : Solid (child M) where
  edge e := by
    rcases e with ⟨p, hp⟩ | ⟨p, hp⟩
    · exact ⟨.v p.1, Or.inl rfl⟩
    · exact ⟨.e p.1, Or.inl rfl⟩
  face f := ⟨.v f.1.1, rfl⟩

/-- The 2-ring of a child quad lies in the children of its parent's 1-ring. -/
theorem ring2_child (hM : Solid M) {q r : (child M).F} (h : Ring2 q r) : Touch q.1.2 r.1.2 := by
  obtain ⟨s, ⟨x, hx1, hx2⟩, ⟨y, hy1, hy2⟩⟩ := h
  obtain ⟨⟨a, f⟩, hf⟩ := q
  obtain ⟨⟨b, g⟩, hg⟩ := s
  obtain ⟨⟨c, k⟩, hk⟩ := r
  -- b is a vertex of f unless x is the centre of f = g
  cases y with
  | v y =>
    obtain rfl : y = b := hy1
    obtain rfl : y = c := hy2
    cases x with
    | v x =>
      obtain rfl : x = a := hx1
      obtain rfl : x = y := hx2
      exact ⟨x, hf, hk⟩
    | e x => exact ⟨y, M.trans hx2.1 hx1.2, hk⟩
    | f x =>
      obtain rfl : x = f := hx1
      obtain rfl : x = g := hx2
      exact ⟨y, hg, hk⟩
  | e y =>
    -- y is an edge at b, in g and k
    have hbk : M.vf b k := M.trans hy1.1 hy2.2
    cases x with
    | v x =>
      obtain rfl : x = a := hx1
      obtain rfl : x = b := hx2
      exact ⟨x, hf, hbk⟩
    | e x => exact ⟨b, M.trans hx2.1 hx1.2, hbk⟩
    | f x =>
      obtain rfl : x = f := hx1
      obtain rfl : x = g := hx2
      exact ⟨b, hg, hbk⟩
  | f y =>
    obtain rfl : y = g := hy1
    obtain rfl : y = k := hy2
    exact touch_of_on hM.edge hM.face (on_of_child (M := M) (q := ⟨(a, f), hf⟩) hx1)
      (on_of_child (M := M) (q := ⟨(b, y), hg⟩) hx2)

/-! ### Mesh data -/

variable {P S : Type}

/-- Kept faces, positions, edge and vertex sharpness. -/
structure Data (M : Inc) (P S : Type) where
  kept : Set M.F
  pos : M.V → P
  es : M.E → S
  vs : M.V → S

/-- The edge is part of the star of the element. -/
def Elem.near : Elem M → M.E → Prop
  | .v x, y => M.ve x y
  | .e x, y => x = y
  | .f _, _ => False

/-- Two meshes agree on everything around an element: which faces are there,
the positions of those faces' vertices, and the sharpness of its edges and of
itself. -/
structure AgreeAt (D D' : Data M P S) (x : Elem M) : Prop where
  kept : ∀ g, x.on g → (g ∈ D.kept ↔ g ∈ D'.kept)
  pos : ∀ g ∈ D.kept, x.on g → ∀ w, M.vf w g → D.pos w = D'.pos w
  es : ∀ e, x.near e → D.es e = D'.es e
  vs : ∀ w, x = .v w → D.vs w = D'.vs w

/-- Refinement rules: a position for each child vertex and sharpnesses for the
child vertices and half edges, each reading only its surroundings. -/
structure Rules (M : Inc) (P S : Type) where
  pos : Data M P S → Elem M → P
  vs : Data M P S → Elem M → S
  es : Data M P S → (child M).E → S
  pos_local : ∀ D D' x, AgreeAt D D' x → pos D x = pos D' x
  vs_local : ∀ D D' x, AgreeAt D D' x → vs D x = vs D' x
  /-- A half edge follows its parent edge and, for Chaikin, the edges at `v`. -/
  half_local : ∀ D D' p, AgreeAt D D' (.v p.1.1) → es D (.inl p) = es D' (.inl p)
  /-- Edges inside a parent face are smooth. -/
  smooth : S
  inner : ∀ D p, es D (.inr p) = smooth

def refine (R : Rules M P S) (D : Data M P S) : Data (child M) P S where
  kept := {q | q.1.2 ∈ D.kept}
  pos := R.pos D
  es := R.es D
  vs := R.vs D

open Classical in
/-- `Extract`: keep some faces; an edge left with a face missing becomes sharp. -/
noncomputable def extract (D : Data M P S) (keep : Set M.F) (sharp : S) : Data M P S where
  kept := D.kept ∩ keep
  pos := D.pos
  es e := if ∀ g, M.ef e g → g ∈ D.kept → g ∈ keep then D.es e else sharp
  vs := D.vs

/-- `T` is as good as the whole mesh `D` for the active faces `A`: it has their
2-rings, with the right positions, and the right sharpness at every vertex of
their 1-rings. -/
structure Exact (D T : Data M P S) (A : Set M.F) : Prop where
  all : ∀ g, g ∈ D.kept
  kept : ∀ f ∈ A, ∀ g, Ring2 f g → g ∈ T.kept
  pos : ∀ f ∈ A, ∀ g, Ring2 f g → ∀ w, M.vf w g → D.pos w = T.pos w
  vs : ∀ f ∈ A, ∀ g, Ring2 f g → ∀ w, M.vf w g → D.vs w = T.vs w
  es : ∀ f ∈ A, ∀ g, Touch f g → ∀ w, M.vf w g → ∀ e, M.ve w e → D.es e = T.es e

theorem Exact.refl {D : Data M P S} (h : ∀ g, g ∈ D.kept) (A : Set M.F) : Exact D D A :=
  ⟨h, fun _ _ g _ => h g, fun _ _ _ _ _ _ => rfl, fun _ _ _ _ _ _ => rfl,
    fun _ _ _ _ _ _ _ _ => rfl⟩

/-- Everything a child of the 1-ring reads is right. -/
theorem Exact.agree (hM : Solid M) {D T : Data M P S} {A : Set M.F} (h : Exact D T A)
    {f g : M.F} (hf : f ∈ A) (hg : Touch f g) {x : Elem M} (hx : x.on g) : AgreeAt D T x where
  kept k hk := ⟨fun _ => h.kept f hf k ⟨g, hg, touch_of_on hM.edge hM.face hx hk⟩, fun _ => h.all k⟩
  pos k _ hk w hw := h.pos f hf k ⟨g, hg, touch_of_on hM.edge hM.face hx hk⟩ w hw
  es e he := by
    cases x with
    | v x => exact h.es f hf g hg x hx e he
    | e x =>
      have he : x = e := he
      subst he
      obtain ⟨v, hv⟩ := hM.edge x
      exact h.es f hf g hg v (M.trans hv hx) x hv
    | f x => exact he.elim
  vs w hw := by
    subst hw
    have hr : Ring2 f g := ⟨g, hg, by obtain ⟨v, hv⟩ := hM.face g; exact ⟨v, hv, hv⟩⟩
    exact h.vs f hf g hr w hx

theorem touch_self (hM : Solid M) (f : M.F) : Touch f f := by
  obtain ⟨v, hv⟩ := hM.face f; exact ⟨v, hv, hv⟩

/-- One level of refinement keeps the submesh exact for the active faces'
children (and so for any of them that stay active). -/
theorem exact_refine (hM : Solid M) (R : Rules M P S) {D T : Data M P S} {A : Set M.F}
    (h : Exact D T A) {A' : Set (child M).F} (hA : ∀ q ∈ A', q.1.2 ∈ A) :
    Exact (refine R D) (refine R T) A' where
  all q := h.all q.1.2
  kept q hq r hr := h.kept _ (hA q hq) _ ⟨_, ring2_child hM hr, touch_self hM _⟩
  pos q hq r hr w hw :=
    R.pos_local _ _ _ (h.agree hM (hA q hq) (ring2_child hM hr) (on_of_child hw))
  vs q hq r hr w hw :=
    R.vs_local _ _ _ (h.agree hM (hA q hq) (ring2_child hM hr) (on_of_child hw))
  es q hq r hr w hw e he := by
    have ht : Touch q.1.2 r.1.2 :=
      ring2_child hM ⟨r, hr, touch_self (solid_child hM) r⟩
    -- e contains w, which lies in r's parent
    have hwr := on_of_child hw
    rcases e with ⟨⟨a, b⟩, hab⟩ | ⟨⟨a, b⟩, hab⟩
    · refine R.half_local _ _ _ (h.agree hM (hA q hq) ht (x := .v a) ?_)
      rcases he with rfl | rfl
      · exact hwr
      · exact M.trans hab hwr
    · exact (R.inner D _).trans (R.inner T _).symm

/-- Cutting the submesh down to the 2-ring of the active faces changes nothing
that they need. -/
theorem exact_extract {D T : Data M P S} {A : Set M.F} (h : Exact D T A)
    {keep : Set M.F} (hk : ∀ f ∈ A, ∀ g, Ring2 f g → g ∈ keep) (sharp : S) :
    Exact D (extract T keep sharp) A where
  all := h.all
  kept f hf g hg := ⟨h.kept f hf g hg, hk f hf g hg⟩
  pos := h.pos
  vs := h.vs
  es f hf g hg w hw e he := by
    have : ∀ k, M.ef e k → k ∈ T.kept → k ∈ keep := fun k hek _ =>
      hk f hf k ⟨g, hg, w, hw, M.trans he hek⟩
    simp only [extract, ite_eq_left this]
    exact h.es f hf g hg w hw e he

/-! ### All levels -/

/-- The mesh after `n` levels. -/
def level (M : Inc) : ℕ → Inc
  | 0 => M
  | n + 1 => child (level M n)

theorem solid_level (hM : Solid M) : ∀ n, Solid (level M n)
  | 0 => hM
  | n + 1 => solid_child (solid_level hM n)

/-- Refining the whole mesh. -/
def whole (R : ∀ n, Rules (level M n) P S) (D : Data M P S) : ∀ n, Data (level M n) P S
  | 0 => D
  | n + 1 => refine (R n) (whole R D n)

/-- What BuildPatchTable does: cut to `keep n`, then refine. -/
noncomputable def sub (R : ∀ n, Rules (level M n) P S) (D : Data M P S) (sharp : S)
    (keep : ∀ n, Set (level M n).F) : ∀ n, Data (level M n) P S
  | 0 => extract D (keep 0) sharp
  | n + 1 => extract (refine (R n) (sub R D sharp keep n)) (keep (n + 1)) sharp

/-- At every level the submesh agrees with the whole refined mesh on the 2-ring
of the active faces, provided the active faces are children of active faces and
their 2-rings are kept. -/
theorem sub_exact (hM : Solid M) (R : ∀ n, Rules (level M n) P S) {D : Data M P S}
    (hD : ∀ g, g ∈ D.kept) (sharp : S) (keep A : ∀ n, Set (level M n).F)
    (hA : ∀ n, ∀ q ∈ A (n + 1), q.1.2 ∈ A n)
    (hk : ∀ n, ∀ f ∈ A n, ∀ g, Ring2 f g → g ∈ keep n) (n : ℕ) :
    Exact (whole R D n) (sub R D sharp keep n) (A n) := by
  induction n with
  | zero => exact exact_extract (Exact.refl hD _) (hk 0) sharp
  | succ n ih =>
    exact exact_extract
      (exact_refine (solid_level hM n) (R n) ih (hA n)) (hk (n + 1)) sharp

end LightRT.Tsd.Locality
