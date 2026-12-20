/-
  Direct ray tracing of subdivision surfaces (lightrt_subd_kernel.h, JCGT 4(1)
  2015 Bezier clipping): exact model of the kernel's scalar Bezier operations.

  * `crop` is `lrt_subd_crop_curve` (reversal-invariant blossom form) verbatim;
    `crop_reparam`: the cropped cubic is the original on the sub-interval
    (so every patch crop of the clip loop / BVH pre-split represents exactly
    its sub-domain).
  * `bsplineToBezier` is tsd's uniform cubic B-spline -> Bezier conversion;
    `bspline_to_bezier`: same polynomial.
  * Convex-hull bounds of the Bernstein form (box of a (sub-)patch contains the
    surface: sound BVH leaf bounds and bound tests).
  * Bezier-clip soundness ("no missed hit" for one clip step): if every
    control point lies strictly above a line through `(a, 0)` with positive
    slope, the curve has no root right of `a` (`clip_right_sound`) -- the
    right end of the hull crossing range -- and symmetrically on the left. The
    patch version (`patch_clip_right_sound`) is the kernel's union over the
    four curves along the clip direction (`lrt_subd_clip_range`: t1 = max of
    the per-curve right ends).

  All definitions are generic over a field so the vector generator
  (`SubdVec.lean`) evaluates them exactly over ℚ.
-/
import Mathlib

namespace LightRT.Subd

/-- Cubic Bernstein evaluation of the control values `y0..y3` at `x`. -/
def bez {α : Type*} [CommRing α] (y0 y1 y2 y3 x : α) : α :=
  (1 - x) ^ 3 * y0 + 3 * x * (1 - x) ^ 2 * y1 + 3 * x ^ 2 * (1 - x) * y2 + x ^ 3 * y3

/-- `lrt_subd_crop_curve` for one coordinate: the blossoms (s,s,s), (s,s,t),
(s,t,t), (t,t,t), in the kernel's exact expression order. -/
def crop {α : Type*} [CommRing α] (p0 p1 p2 p3 s t : α) : α × α × α × α :=
  let T := 1 - s
  let S := 1 - t
  ((p0 * (T * T) * T + p3 * (s * s) * s) + (p1 * (s * T) * (3 * T) + p2 * (s * s) * (3 * T)),
   (p0 * (T * T) * S + p3 * (s * s) * t) +
     (p1 * T * (2 * (S * s) + T * t) + p2 * s * (2 * (t * T) + (s * S))),
   (p3 * (t * t) * s + p0 * (S * S) * T) +
     (p2 * t * (2 * (s * S) + t * T) + p1 * S * (2 * (T * t) + (S * s))),
   (p3 * (t * t) * t + p0 * (S * S) * S) + (p2 * (S * t) * (3 * t) + p1 * (S * S) * (3 * t)))

/-- Cropping is reparameterisation: the cropped cubic at `x` is the original
at `(1 - x) s + x t`. -/
theorem crop_reparam {α : Type*} [CommRing α] (p0 p1 p2 p3 s t x : α) :
    bez (crop p0 p1 p2 p3 s t).1 (crop p0 p1 p2 p3 s t).2.1 (crop p0 p1 p2 p3 s t).2.2.1
        (crop p0 p1 p2 p3 s t).2.2.2 x =
      bez p0 p1 p2 p3 ((1 - x) * s + x * t) := by
  simp only [crop, bez]
  ring

/-- Crop end points are the curve values at `s` and `t` (adjacent crops of a
curve share their end points exactly in exact arithmetic). -/
theorem crop_ends {α : Type*} [CommRing α] (p0 p1 p2 p3 s t : α) :
    (crop p0 p1 p2 p3 s t).1 = bez p0 p1 p2 p3 s ∧
      (crop p0 p1 p2 p3 s t).2.2.2 = bez p0 p1 p2 p3 t := by
  constructor <;> simp only [crop, bez] <;> ring

/-- Reversal invariance (paper Fig. 6): cropping the reversed curve to the
mirrored interval gives the reversed crop. -/
theorem crop_reverse {α : Type*} [CommRing α] (p0 p1 p2 p3 s t : α) :
    crop p3 p2 p1 p0 (1 - t) (1 - s) =
      ((crop p0 p1 p2 p3 s t).2.2.2, (crop p0 p1 p2 p3 s t).2.2.1,
        (crop p0 p1 p2 p3 s t).2.1, (crop p0 p1 p2 p3 s t).1) := by
  simp only [crop, Prod.mk.injEq]
  refine ⟨?_, ?_, ?_, ?_⟩ <;> ring

/-- Uniform cubic B-spline segment (basis / 6). -/
def bspline {α : Type*} [Field α] (b0 b1 b2 b3 x : α) : α :=
  ((1 - x) ^ 3 * b0 + (3 * x ^ 3 - 6 * x ^ 2 + 4) * b1 +
      (-3 * x ^ 3 + 3 * x ^ 2 + 3 * x + 1) * b2 + x ^ 3 * b3) / 6

/-- tsd::BsplineToBezier, one curve. -/
def bsplineToBezier {α : Type*} [Field α] (b0 b1 b2 b3 : α) : α × α × α × α :=
  ((b0 + 4 * b1 + b2) / 6, (2 * b1 + b2) / 3, (b1 + 2 * b2) / 3, (b1 + 4 * b2 + b3) / 6)

theorem bspline_to_bezier (b0 b1 b2 b3 x : ℝ) :
    bez (bsplineToBezier b0 b1 b2 b3).1 (bsplineToBezier b0 b1 b2 b3).2.1
        (bsplineToBezier b0 b1 b2 b3).2.2.1 (bsplineToBezier b0 b1 b2 b3).2.2.2 x =
      bspline b0 b1 b2 b3 x := by
  simp only [bsplineToBezier, bspline, bez]
  ring

/-! ### Bernstein facts -/

theorem bez_partition {α : Type*} [CommRing α] (x : α) : bez 1 1 1 1 x = 1 := by
  simp only [bez]; ring

/-- Linear precision: control values on a line give that line. -/
theorem bez_linear (c m x : ℝ) :
    bez (c + m * 0) (c + m * (1 / 3)) (c + m * (2 / 3)) (c + m * 1) x = c + m * x := by
  simp only [bez]; ring

theorem bez_sub (y0 y1 y2 y3 z0 z1 z2 z3 x : ℝ) :
    bez (y0 - z0) (y1 - z1) (y2 - z2) (y3 - z3) x = bez y0 y1 y2 y3 x - bez z0 z1 z2 z3 x := by
  simp only [bez]; ring

theorem bez_nonneg {y0 y1 y2 y3 x : ℝ} (h0 : 0 ≤ y0) (h1 : 0 ≤ y1) (h2 : 0 ≤ y2)
    (h3 : 0 ≤ y3) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) : 0 ≤ bez y0 y1 y2 y3 x := by
  have hs : 0 ≤ 1 - x := by linarith
  simp only [bez]
  have a := mul_nonneg (pow_nonneg hs 3) h0
  have b := mul_nonneg (mul_nonneg (mul_nonneg (by norm_num : (0:ℝ) ≤ 3) hx0) (pow_nonneg hs 2)) h1
  have c := mul_nonneg (mul_nonneg (mul_nonneg (by norm_num : (0:ℝ) ≤ 3) (pow_nonneg hx0 2)) hs) h2
  have d := mul_nonneg (pow_nonneg hx0 3) h3
  linarith

/-- Convex hull (upper): the curve is below its largest control value. -/
theorem bez_le_of_le {y0 y1 y2 y3 M x : ℝ} (h0 : y0 ≤ M) (h1 : y1 ≤ M) (h2 : y2 ≤ M)
    (h3 : y3 ≤ M) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) : bez y0 y1 y2 y3 x ≤ M := by
  have h := bez_nonneg (sub_nonneg.2 h0) (sub_nonneg.2 h1) (sub_nonneg.2 h2)
    (sub_nonneg.2 h3) hx0 hx1
  have hp : bez M M M M x = M := by simp only [bez]; ring
  have := bez_sub M M M M y0 y1 y2 y3 x
  linarith

/-- Convex hull (lower). -/
theorem le_bez_of_le {y0 y1 y2 y3 m x : ℝ} (h0 : m ≤ y0) (h1 : m ≤ y1) (h2 : m ≤ y2)
    (h3 : m ≤ y3) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) : m ≤ bez y0 y1 y2 y3 x := by
  have h := bez_nonneg (sub_nonneg.2 h0) (sub_nonneg.2 h1) (sub_nonneg.2 h2)
    (sub_nonneg.2 h3) hx0 hx1
  have hp : bez m m m m x = m := by simp only [bez]; ring
  have := bez_sub y0 y1 y2 y3 m m m m x
  linarith

/-- Strict positivity of a cubic with positive control values on [0,1]. -/
theorem bez_pos {y0 y1 y2 y3 x : ℝ} (h0 : 0 < y0) (h1 : 0 < y1) (h2 : 0 < y2) (h3 : 0 < y3)
    (hx0 : 0 ≤ x) (hx1 : x ≤ 1) : 0 < bez y0 y1 y2 y3 x := by
  have hm : 0 < min (min y0 y1) (min y2 y3) := lt_min (lt_min h0 h1) (lt_min h2 h3)
  set m := min (min y0 y1) (min y2 y3) with hmdef
  have e0 : m ≤ y0 := le_trans (min_le_left _ _) (min_le_left _ _)
  have e1 : m ≤ y1 := le_trans (min_le_left _ _) (min_le_right _ _)
  have e2 : m ≤ y2 := le_trans (min_le_right _ _) (min_le_left _ _)
  have e3 : m ≤ y3 := le_trans (min_le_right _ _) (min_le_right _ _)
  have := le_bez_of_le e0 e1 e2 e3 hx0 hx1
  linarith

/-! ### Bezier clipping soundness -/

/-- One clip step, right end: every control point `(i/3, y_i)` lies on or above
the line through `(a, 0)` with slope `m > 0`, so for `x > a` the curve is
positive -- a root can only lie in `[0, a]`. -/
theorem clip_right_sound {y0 y1 y2 y3 m a x : ℝ} (hm : 0 < m)
    (h0 : m * (0 - a) ≤ y0) (h1 : m * (1 / 3 - a) ≤ y1) (h2 : m * (2 / 3 - a) ≤ y2)
    (h3 : m * (1 - a) ≤ y3) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) (hax : a < x) :
    0 < bez y0 y1 y2 y3 x := by
  have hn := bez_nonneg (sub_nonneg.2 h0) (sub_nonneg.2 h1) (sub_nonneg.2 h2)
    (sub_nonneg.2 h3) hx0 hx1
  have hl : bez (m * (0 - a)) (m * (1 / 3 - a)) (m * (2 / 3 - a)) (m * (1 - a)) x =
      m * (x - a) := by
    simp only [bez]; ring
  have hs := bez_sub y0 y1 y2 y3 (m * (0 - a)) (m * (1 / 3 - a)) (m * (2 / 3 - a))
    (m * (1 - a)) x
  have : 0 < m * (x - a) := mul_pos hm (by linarith)
  linarith

/-- One clip step, left end (mirror): control points above the line through
`(a, 0)` with slope `-m < 0` -- no root left of `a`. -/
theorem clip_left_sound {y0 y1 y2 y3 m a x : ℝ} (hm : 0 < m)
    (h0 : m * (a - 0) ≤ y0) (h1 : m * (a - 1 / 3) ≤ y1) (h2 : m * (a - 2 / 3) ≤ y2)
    (h3 : m * (a - 1) ≤ y3) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) (hax : x < a) :
    0 < bez y0 y1 y2 y3 x := by
  have hn := bez_nonneg (sub_nonneg.2 h0) (sub_nonneg.2 h1) (sub_nonneg.2 h2)
    (sub_nonneg.2 h3) hx0 hx1
  have hl : bez (m * (a - 0)) (m * (a - 1 / 3)) (m * (a - 2 / 3)) (m * (a - 1)) x =
      m * (a - x) := by
    simp only [bez]; ring
  have hs := bez_sub y0 y1 y2 y3 (m * (a - 0)) (m * (a - 1 / 3)) (m * (a - 2 / 3))
    (m * (a - 1)) x
  have : 0 < m * (a - x) := mul_pos hm (by linarith)
  linarith

/-- The same with all control values below the line (sign-symmetric case). -/
theorem clip_right_sound_neg {y0 y1 y2 y3 m a x : ℝ} (hm : 0 < m)
    (h0 : y0 ≤ -(m * (0 - a))) (h1 : y1 ≤ -(m * (1 / 3 - a))) (h2 : y2 ≤ -(m * (2 / 3 - a)))
    (h3 : y3 ≤ -(m * (1 - a))) (hx0 : 0 ≤ x) (hx1 : x ≤ 1) (hax : a < x) :
    bez y0 y1 y2 y3 x < 0 := by
  have := clip_right_sound (y0 := -y0) (y1 := -y1) (y2 := -y2) (y3 := -y3) hm
    (by linarith) (by linarith) (by linarith) (by linarith) hx0 hx1 hax
  have e : bez (-y0) (-y1) (-y2) (-y3) x = -bez y0 y1 y2 y3 x := by simp only [bez]; ring
  linarith

/-! ### Tensor-product patch -/

/-- Bicubic patch value from its 4 curves along the clip direction: curve `a`
has control values `y a 0..3` (in the clip parameter `u`), combined with the
Bernstein weights of the other parameter `v`. -/
def patch (y : Fin 4 → Fin 4 → ℝ) (u v : ℝ) : ℝ :=
  bez (bez (y 0 0) (y 0 1) (y 0 2) (y 0 3) u) (bez (y 1 0) (y 1 1) (y 1 2) (y 1 3) u)
    (bez (y 2 0) (y 2 1) (y 2 2) (y 2 3) u) (bez (y 3 0) (y 3 1) (y 3 2) (y 3 3) u) v

/-- Patch clip soundness (`lrt_subd_clip_range`, union over the curves): when
each curve `a` is cut on the right at `r a` (all its control points above a
line through `(r a, 0)` with positive slope), the patch has no zero for
`u > max_a r a`, at any `v` in [0,1]. With the analogous statements on the left
and for the negative side, a ray hit (both projected coordinates zero) always
stays inside the clipped range: one clip step never discards a root. -/
theorem patch_clip_right_sound (y : Fin 4 → Fin 4 → ℝ) (m r : Fin 4 → ℝ)
    (hm : ∀ a, 0 < m a)
    (hc : ∀ a, m a * (0 - r a) ≤ y a 0 ∧ m a * (1 / 3 - r a) ≤ y a 1 ∧
      m a * (2 / 3 - r a) ≤ y a 2 ∧ m a * (1 - r a) ≤ y a 3)
    {u v : ℝ} (hu0 : 0 ≤ u) (hu1 : u ≤ 1) (hv0 : 0 ≤ v) (hv1 : v ≤ 1)
    (hr : ∀ a, r a < u) : 0 < patch y u v := by
  have hpos : ∀ a, 0 < bez (y a 0) (y a 1) (y a 2) (y a 3) u := fun a =>
    clip_right_sound (hm a) (hc a).1 (hc a).2.1 (hc a).2.2.1 (hc a).2.2.2 hu0 hu1 (hr a)
  exact bez_pos (hpos 0) (hpos 1) (hpos 2) (hpos 3) hv0 hv1

/-- Sub-patch bounds: any point of the curve on a crop's sub-interval lies in
the hull (min/max) of the crop's control values -- the BVH pre-split leaf boxes
and the clip loop's bound test are conservative. -/
theorem crop_bounds (p0 p1 p2 p3 s t x lo hi : ℝ) (hx0 : 0 ≤ x) (hx1 : x ≤ 1)
    (hlo : lo ≤ (crop p0 p1 p2 p3 s t).1 ∧ lo ≤ (crop p0 p1 p2 p3 s t).2.1 ∧
      lo ≤ (crop p0 p1 p2 p3 s t).2.2.1 ∧ lo ≤ (crop p0 p1 p2 p3 s t).2.2.2)
    (hhi : (crop p0 p1 p2 p3 s t).1 ≤ hi ∧ (crop p0 p1 p2 p3 s t).2.1 ≤ hi ∧
      (crop p0 p1 p2 p3 s t).2.2.1 ≤ hi ∧ (crop p0 p1 p2 p3 s t).2.2.2 ≤ hi) :
    lo ≤ bez p0 p1 p2 p3 ((1 - x) * s + x * t) ∧ bez p0 p1 p2 p3 ((1 - x) * s + x * t) ≤ hi := by
  rw [← crop_reparam]
  exact ⟨le_bez_of_le hlo.1 hlo.2.1 hlo.2.2.1 hlo.2.2.2 hx0 hx1,
    bez_le_of_le hhi.1 hhi.2.1 hhi.2.2.1 hhi.2.2.2 hx0 hx1⟩

end LightRT.Subd
