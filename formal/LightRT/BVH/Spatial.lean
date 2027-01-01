import LightRT.BVH.Builder
import LightRT.Geom.Basic

/-! All-point coverage of a C-built tree, including plane-clipped SBVH copies. -/
namespace LightRT.BVH.Spatial
open LightRT.Geom

abbrev Axis := Fin 3
abbrev Coord := Axis → ℚ

structure Cell where
  lo : Coord
  hi : Coord

def Cell.mem (b : Cell) (x : Vec3) : Prop :=
  ∀ i, (b.lo i : ℝ) ≤ x i ∧ x i ≤ (b.hi i : ℝ)

def Cell.sub (a b : Cell) : Bool :=
  decide (∀ i, b.lo i ≤ a.lo i ∧ a.hi i ≤ b.hi i)

def Cell.planes (a : Cell) : List (Axis × ℚ) :=
  (List.finRange 3).flatMap fun i => [(i,a.lo i),(i,a.hi i)]

def cut (b : Cell) (i : Axis) (s : ℚ) : Cell × Cell :=
  (⟨b.lo, Function.update b.hi i s⟩, ⟨Function.update b.lo i s, b.hi⟩)

theorem cut_mem (b : Cell) (i : Axis) (s : ℚ) (x : Vec3) (h : b.mem x) :
    (cut b i s).1.mem x ∨ (cut b i s).2.mem x := by
  rcases le_total (x i) (s:ℝ) with l|r
  · left
    intro j
    by_cases e : j = i
    · subst j; simpa [cut] using And.intro (h i).1 l
    · simpa [cut, e] using h j
  · right
    intro j
    by_cases e : j = i
    · subst j; simpa [cut] using And.intro r (h i).2
    · simpa [cut, e] using h j

abbrev Path := ℕ × List Cell

/-- Stop as soon as one complete path encloses the current cell.
    Each split uses a remaining face and keeps both sides closed. -/
def cover (ps : List Path) : List (Axis × ℚ) → Cell → Bool
  | [], b => ps.any fun p => p.2.all b.sub
  | (i,s)::rest, b =>
    if ps.any fun p => p.2.all b.sub then true
    else if b.lo i < s ∧ s < b.hi i then
      cover ps rest (cut b i s).1 && cover ps rest (cut b i s).2
    else cover ps rest b

theorem cover_sound (ps : List Path) (planes : List (Axis × ℚ)) (b : Cell)
    (ok : cover ps planes b = true) (x : Vec3) (hx : b.mem x) :
    ∃ p ∈ ps, ∀ c ∈ p.2, c.mem x := by
  induction planes generalizing b with
  | nil =>
    obtain ⟨p,hp,hs⟩ := List.any_eq_true.mp ok
    refine ⟨p,hp,fun c hc i => ?_⟩
    have sub : ∀ j, c.lo j ≤ b.lo j ∧ b.hi j ≤ c.hi j :=
      of_decide_eq_true (List.all_eq_true.mp hs c hc)
    exact ⟨le_trans (by exact_mod_cast (sub i).1) (hx i).1,
      le_trans (hx i).2 (by exact_mod_cast (sub i).2)⟩
  | cons v rest ih =>
    rcases v with ⟨i,s⟩
    rw [cover] at ok
    split at ok
    next h =>
      apply ih b _ hx
      cases rest with
      | nil => exact h
      | cons v vs => cases v; rw [cover, ite_eq_left h]
    split at ok
    · rw [Bool.and_eq_true] at ok
      obtain ⟨hl,hr⟩ := ok
      rcases cut_mem b i s x hx with l|r
      · exact ih _ hl l
      · exact ih _ hr r
    · exact ih _ ok hx

def paths (F : Flat Cell ℕ) : ℕ → CRef → List Path
  | 0, _ => []
  | _+1, .leaf b n => (F.leafPrims b n).map (·, [])
  | f+1, .node i => (F.children i).flatMap fun c =>
    (paths F f c.2).map fun p => (p.1, c.1 :: p.2)

theorem paths_good (F : Flat Cell ℕ) (hw : F.WFidx) (f : ℕ) (r : CRef)
    (valid : ∀ j, r = .node j → j < F.nodes.length) (p : Path)
    (hp : p ∈ paths F f r) (pred : Cell → Prop) (h : ∀ c ∈ p.2, pred c) :
    p.1 ∈ F.denRef r ∧ F.goodRef (fun _ => pred) p.1 r := by
  induction f generalizing r p with
  | zero => simp [paths] at hp
  | succ f ih =>
    cases r with
    | leaf b n =>
      obtain ⟨s,hs,rfl⟩ := List.mem_map.mp hp
      exact ⟨hs,hs⟩
    | node i =>
      have hi := valid i rfl
      rw [paths, List.mem_flatMap] at hp
      obtain ⟨c,hc,hm⟩ := hp
      obtain ⟨w,hw',rfl⟩ := List.mem_map.mp hm
      obtain ⟨mem,good⟩ := ih c.2 (fun j hj => (hw.2 i hi c hc j hj).2) w hw'
        (fun b hb => h b (by simp [hb]))
      refine ⟨?_, (Flat.goodN_iff hw _ _ hi).mpr ⟨c,hc,h _ (by simp),good⟩⟩
      rw [Flat.denRef, Flat.den_wfi hw hi]
      exact List.mem_flatMap.mpr ⟨c,hc,mem⟩

structure Tri where
  a : Coord
  b : Coord
  c : Coord

def Tri.bounds (t : Tri) : Cell :=
  ⟨fun i => min (t.a i) (min (t.b i) (t.c i)),
   fun i => max (t.a i) (max (t.b i) (t.c i))⟩

def check (ps : List Path) (id : ℕ → ℕ) (i : ℕ) (t : Tri) : Bool :=
  let copies := ps.filter fun p => id p.1 == i
  cover copies (copies.flatMap fun p => p.2.flatMap Cell.planes) t.bounds

noncomputable def vec (v : Coord) : Vec3 := fun i => v i

theorem triangle_mem (t : Tri) (x : Vec3)
    (h : InTriangle (vec t.a) (vec t.b) (vec t.c) x) : t.bounds.mem x := by
  obtain ⟨u,v,hu,hv,hs,rfl⟩ := h
  intro i
  simp only [Pi.add_apply, Pi.smul_apply, smul_eq_mul, Pi.sub_apply, vec]
  have aux (a b c d : ℝ) (ha : d ≤ a) (hb : d ≤ b) (hc : d ≤ c) :
      d ≤ a + u*(b-a) + v*(c-a) := by
    linarith [mul_le_mul_of_nonneg_left ha (show 0 ≤ 1-u-v by linarith),
      mul_le_mul_of_nonneg_left hb hu, mul_le_mul_of_nonneg_left hc hv]
  simp only [Tri.bounds, Rat.cast_min, Rat.cast_max]
  constructor
  · apply aux <;> simp [min_le_iff]
  · have := aux (-(t.a i:ℝ)) (-(t.b i:ℝ)) (-(t.c i:ℝ))
      (-max (t.a i:ℝ) (max (t.b i:ℝ) (t.c i:ℝ)))
      (by simp [le_max_iff]) (by simp [le_max_iff]) (by simp [le_max_iff])
    linarith

/-- A single certificate covers all exact rays, even parallel rays,
    degenerate triangles and points on a shared clipping plane. -/
theorem all_rays (F : Flat Cell ℕ) (hw : F.WFidx) (id : ℕ → ℕ)
    (fuel i : ℕ) (t : Tri) (ok : check (paths F fuel F.root) id i t = true)
    (r : Ray) (s : ℝ)
    (hit : HitsTriangleAt r.o r.d (vec t.a) (vec t.b) (vec t.c) r.tmin r.tmax s) :
    ∃ p, id p = i ∧ p ∈ F.denRef F.root ∧ F.goodRef (fun _ c => ∃ u, r.tmin ≤ u ∧ u < r.tmax ∧ c.mem (r.at u)) p F.root := by
  unfold check at ok
  dsimp only at ok
  obtain ⟨p,hp,hm⟩ := cover_sound _ _ _ ok (r.at s) (triangle_mem t _ hit.2.2)
  obtain ⟨hp,he⟩ := List.mem_filter.mp hp
  exact ⟨p.1, beq_iff_eq.mp he, paths_good F hw fuel F.root hw.1 p hp _
    (fun b hb => ⟨s,hit.1,hit.2.1,hm b hb⟩)⟩


/-- General postcondition for a decoded builder output. The proof needs
    neither a per-ray table nor containment of every spatial copy. -/
theorem builder_sound {V : Type} [DecidableEq V] (F : Flat Cell ℕ)
    (width blocks depth : ℕ) (id : ℕ → ℕ) (src : Array V) (stored : ℕ → V)
    (decode : V → Tri) (spatial : Bool)
    (idx : F.checkWF (fun _ _ => true) (fun _ _ => true) = true)
    (shape : F.checkShape width blocks depth F.root = true)
    (ids : F.checkIDs id src.size spatial = true)
    (copies : F.checkCopies id stored src = true)
    (geom : ∀ i (hi : i < src.size),
      check (paths F (depth+1) F.root) id i (decode src[i]) = true) :
    F.needRef F.root ≤ 1 + (width-1)*depth ∧
    (∀ p ∈ F.denRef F.root, id p < src.size) ∧
    ∀ i (hi : i < src.size) (r : Ray) (s : ℝ),
      let t := decode src[i]
      HitsTriangleAt r.o r.d (vec t.a) (vec t.b) (vec t.c) r.tmin r.tmax s →
      ∃ p, id p = i ∧ stored p = src[i] ∧
        F.goodRef (fun _ c => ∃ u, r.tmin ≤ u ∧ u < r.tmax ∧ c.mem (r.at u)) p F.root := by
  refine ⟨F.checkShape_need _ _ _ _ shape, fun p hp =>
    (F.checkIDs_mem id _ _ ids _).mp (List.mem_map.mpr ⟨p,hp,rfl⟩), ?_⟩
  intro i hi r s t hit
  obtain ⟨p,e,hp,hg⟩ := all_rays F (F.checkWF_sound _ _ idx).idx id _ i t (geom i hi) r s hit
  have h := List.all_eq_true.mp copies p hp
  exact ⟨p,e,by simpa [e,hi,eq_comm] using h,hg⟩

end LightRT.BVH.Spatial
