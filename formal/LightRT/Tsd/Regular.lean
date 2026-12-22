/-
  LightUSD tinysubdiv (tsd-patch.cc): a regular face is emitted as one bicubic
  B-spline patch on its 4x4 control grid, with grid points beyond a boundary
  mirrored (`2 a - b`). That patch is reproduced exactly by a Catmull-Clark step:
  the four child faces, refined with the actual masks and gathered the same way,
  give the same surface. Hence by induction it is the surface at every level.
-/
import Mathlib.Algebra.Field.Basic
import Mathlib.Algebra.CharZero.Defs
import Mathlib.Tactic

namespace LightRT.Tsd

variable {K E : Type*} [Field K] [CharZero K] [AddCommGroup E] [Module K E]

/-- Uniform cubic B-spline segment. -/
def curve (p : ℤ → E) (u : K) : E :=
  ((1 - u) ^ 3 / 6) • p 0 + ((3 * u ^ 3 - 6 * u ^ 2 + 4) / 6) • p 1
    + ((-3 * u ^ 3 + 3 * u ^ 2 + 3 * u + 1) / 6) • p 2 + (u ^ 3 / 6) • p 3

/-- The face with corners (1,1) .. (2,2) of the lattice `P i j`. -/
def patch (P : ℤ → ℤ → E) (u v : K) : E := curve (fun j => curve (fun i => P i j) u) v

variable (K) in
/-- Catmull-Clark on a quad lattice, all vertices smooth of valence 4. Even
indices are vertex children, odd ones edge or face children. -/
def fc (P : ℤ → ℤ → E) (i j : ℤ) : E :=
  (1 / 4 : K) • (P i j + P (i + 1) j + P (i + 1) (j + 1) + P i (j + 1))
variable (K) in
def vc (P : ℤ → ℤ → E) (i j : ℤ) : E :=
  ((4 - 2) / 4 : K) • P i j
    + (1 / (4 * 4) : K) • (P (i + 1) j + P i (j + 1) + P (i - 1) j + P i (j - 1))
    + (1 / (4 * 4) : K) • (fc K P i j + fc K P (i - 1) j + fc K P (i - 1) (j - 1) + fc K P i (j - 1))
variable (K) in
/-- Child of the edge from (i, j) to (i+1, j). -/
def ec (P : ℤ → ℤ → E) (i j : ℤ) : E :=
  (1 / 4 : K) • (P i j + P (i + 1) j) + (1 / 4 : K) • (fc K P i j + fc K P i (j - 1))
variable (K) in
/-- Child of the edge from (i, j) to (i, j+1). -/
def ec' (P : ℤ → ℤ → E) (i j : ℤ) : E :=
  (1 / 4 : K) • (P i j + P i (j + 1)) + (1 / 4 : K) • (fc K P i j + fc K P (i - 1) j)

variable (K) in
/-- The refined lattice; (2i, 2j) is the child of vertex (i, j). -/
def cc (P : ℤ → ℤ → E) (a b : ℤ) : E :=
  if a % 2 = 0 then (if b % 2 = 0 then vc K P (a / 2) (b / 2) else ec' K P (a / 2) (b / 2))
  else (if b % 2 = 0 then ec K P (a / 2) (b / 2) else fc K P (a / 2) (b / 2))

/-- Child face at quadrant (a, b): its grid starts at (1 + a, 1 + b). -/
theorem patch_refine (P : ℤ → ℤ → E) (u v : K) (a b : Fin 2) :
    patch P (((a : ℕ) + u) / 2) (((b : ℕ) + v) / 2)
      = patch (fun i j => cc K P (1 + a + i) (1 + b + j)) u v := by
  fin_cases a <;> fin_cases b <;>
    (simp [patch, curve, cc, vc, ec, ec', fc]; module)

/-! ### Boundaries

The boundary runs along i = 1, so column 0 is mirrored. The refined boundary is
line 2. On it the masks are tinysubdiv's crease rules, everything inside uses
only real points, and the refined phantom column is again the mirror image. -/

def Mirrored (P : ℤ → ℤ → E) : Prop := ∀ j, P 0 j = (2 : K) • P 1 j - P 2 j

theorem boundary_vertex {P : ℤ → ℤ → E} (h : Mirrored (K := K) P) (j : ℤ) :
    cc K P 2 (2 * j) = (3 / 4 : K) • P 1 j + (1 / 8 : K) • P 1 (j - 1) + (1 / 8 : K) • P 1 (j + 1) := by
  have h1 := h j; have h2 := h (j - 1); have h3 := h (j + 1)
  simp only [cc, vc, fc]
  norm_num
  rw [h1, h2, h3]; module

theorem boundary_edge {P : ℤ → ℤ → E} (h : Mirrored (K := K) P) (j : ℤ) :
    cc K P 2 (2 * j + 1) = (1 / 2 : K) • (P 1 j + P 1 (j + 1)) := by
  have h1 := h j; have h3 := h (j + 1)
  have e1 : (2 * j + 1) % 2 = 1 := by omega
  have e2 : (2 * j + 1) / 2 = j := by omega
  simp only [cc, ec', fc, e1, e2]
  norm_num
  rw [h1, h3]; module

theorem boundary_mirrored {P : ℤ → ℤ → E} (h : Mirrored (K := K) P) (b : ℤ) :
    cc K P 1 b = (2 : K) • cc K P 2 b - cc K P 3 b := by
  rcases Int.even_or_odd' b with ⟨j, rfl | rfl⟩
  · have h1 := h j; have h2 := h (j - 1); have h3 := h (j + 1)
    simp only [cc, vc, ec, fc]
    norm_num
    rw [h1, h2, h3]; module
  · have h1 := h j; have h3 := h (j + 1)
    have e1 : (2 * j + 1) % 2 = 1 := by omega
    have e2 : (2 * j + 1) / 2 = j := by omega
    simp only [cc, ec', fc, e1, e2]
    norm_num
    rw [h1, h3]; module

/-- At a corner (row 0 mirrored as well) the vertex does not move. -/
theorem corner_fixed {P : ℤ → ℤ → E} (h : Mirrored (K := K) P)
    (h' : ∀ i, P i 0 = (2 : K) • P i 1 - P i 2) : cc K P 2 2 = P 1 1 := by
  have := boundary_vertex h 1
  norm_num at this
  rw [this, h' 1]; module

/-- The patch meets the boundary in the B-spline curve of the boundary points. -/
theorem patch_boundary {P : ℤ → ℤ → E} (h : Mirrored (K := K) P) (v : K) :
    patch P 0 v = curve (fun j => P 1 j) v := by
  have h0 := h 0; have h1 := h 1; have h2 := h 2; have h3 := h 3
  simp only [patch, curve]
  rw [h0, h1, h2, h3]; module

end LightRT.Tsd
