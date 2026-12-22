(* Rocq core for lrt_subd (direct ray tracing of subdivision surfaces by
   Bezier clipping, lightrt_subd_kernel.h). Independent of the Lean model
   (formal/LightRT/Subd/Bezier.lean); proves over R:

   - crop_reparam    lrt_subd_crop_curve (blossom form, verbatim) is the
                     reparameterisation of the cubic to [s, t]
   - crop_reverse    reversal invariance (JCGT paper Fig. 6)
   - bez_hull_*      convex-hull property of the Bernstein form
   - patch_hull_*    the same for the tensor-product bicubic patch (BVH leaf
                     boxes and the clip loop's bound test are conservative)
   - clip_right_sound / patch_clip_right_sound
                     one Bezier-clip step never discards a root *)

From Stdlib Require Import Reals Lra Lia.
From Stdlib Require Import Psatz.
Open Scope R_scope.

Definition bez (y0 y1 y2 y3 x : R) : R :=
  (1 - x) ^ 3 * y0 + 3 * x * (1 - x) ^ 2 * y1 + 3 * x ^ 2 * (1 - x) * y2 + x ^ 3 * y3.

(* lrt_subd_crop_curve, one coordinate, in the kernel's expression order *)
Definition crop0 (p0 p1 p2 p3 s t : R) : R :=
  let T := 1 - s in
  (p0 * (T * T) * T + p3 * (s * s) * s) + (p1 * (s * T) * (3 * T) + p2 * (s * s) * (3 * T)).
Definition crop1 (p0 p1 p2 p3 s t : R) : R :=
  let T := 1 - s in let S := 1 - t in
  (p0 * (T * T) * S + p3 * (s * s) * t) +
  (p1 * T * (2 * (S * s) + T * t) + p2 * s * (2 * (t * T) + (s * S))).
Definition crop2 (p0 p1 p2 p3 s t : R) : R :=
  let T := 1 - s in let S := 1 - t in
  (p3 * (t * t) * s + p0 * (S * S) * T) +
  (p2 * t * (2 * (s * S) + t * T) + p1 * S * (2 * (T * t) + (S * s))).
Definition crop3 (p0 p1 p2 p3 s t : R) : R :=
  let S := 1 - t in
  (p3 * (t * t) * t + p0 * (S * S) * S) + (p2 * (S * t) * (3 * t) + p1 * (S * S) * (3 * t)).

Theorem crop_reparam : forall p0 p1 p2 p3 s t x,
  bez (crop0 p0 p1 p2 p3 s t) (crop1 p0 p1 p2 p3 s t) (crop2 p0 p1 p2 p3 s t)
      (crop3 p0 p1 p2 p3 s t) x
  = bez p0 p1 p2 p3 ((1 - x) * s + x * t).
Proof. intros. unfold bez, crop0, crop1, crop2, crop3. ring. Qed.

Theorem crop_reverse : forall p0 p1 p2 p3 s t,
  crop0 p3 p2 p1 p0 (1 - t) (1 - s) = crop3 p0 p1 p2 p3 s t /\
  crop1 p3 p2 p1 p0 (1 - t) (1 - s) = crop2 p0 p1 p2 p3 s t /\
  crop2 p3 p2 p1 p0 (1 - t) (1 - s) = crop1 p0 p1 p2 p3 s t /\
  crop3 p3 p2 p1 p0 (1 - t) (1 - s) = crop0 p0 p1 p2 p3 s t.
Proof. intros. unfold crop0, crop1, crop2, crop3. repeat split; ring. Qed.

Lemma bern_nonneg : forall x, 0 <= x <= 1 ->
  0 <= (1 - x) ^ 3 /\ 0 <= 3 * x * (1 - x) ^ 2 /\ 0 <= 3 * x ^ 2 * (1 - x) /\ 0 <= x ^ 3.
Proof.
  intros x [H0 H1].
  assert (Hs : 0 <= 1 - x) by lra.
  repeat split.
  - apply pow_le; exact Hs.
  - apply Rmult_le_pos; [lra | apply pow_le; exact Hs].
  - apply Rmult_le_pos; [apply Rmult_le_pos; [lra | apply pow_le; exact H0] | exact Hs].
  - apply pow_le; exact H0.
Qed.

Lemma bez_nonneg : forall y0 y1 y2 y3 x, 0 <= x <= 1 ->
  0 <= y0 -> 0 <= y1 -> 0 <= y2 -> 0 <= y3 -> 0 <= bez y0 y1 y2 y3 x.
Proof.
  intros y0 y1 y2 y3 x Hx H0 H1 H2 H3.
  destruct (bern_nonneg x Hx) as [B0 [B1 [B2 B3]]].
  unfold bez.
  assert (0 <= (1 - x) ^ 3 * y0) by (apply Rmult_le_pos; assumption).
  assert (0 <= 3 * x * (1 - x) ^ 2 * y1) by (apply Rmult_le_pos; assumption).
  assert (0 <= 3 * x ^ 2 * (1 - x) * y2) by (apply Rmult_le_pos; assumption).
  assert (0 <= x ^ 3 * y3) by (apply Rmult_le_pos; assumption).
  lra.
Qed.

Lemma bez_shift : forall y0 y1 y2 y3 c x,
  bez (y0 - c) (y1 - c) (y2 - c) (y3 - c) x = bez y0 y1 y2 y3 x - c.
Proof. intros. unfold bez. ring. Qed.

Theorem bez_hull_upper : forall y0 y1 y2 y3 M x, 0 <= x <= 1 ->
  y0 <= M -> y1 <= M -> y2 <= M -> y3 <= M -> bez y0 y1 y2 y3 x <= M.
Proof.
  intros y0 y1 y2 y3 M x Hx H0 H1 H2 H3.
  assert (N := bez_nonneg (M - y0) (M - y1) (M - y2) (M - y3) x Hx
    ltac:(lra) ltac:(lra) ltac:(lra) ltac:(lra)).
  assert (E : bez (M - y0) (M - y1) (M - y2) (M - y3) x = M - bez y0 y1 y2 y3 x)
    by (unfold bez; ring).
  lra.
Qed.

Theorem bez_hull_lower : forall y0 y1 y2 y3 m x, 0 <= x <= 1 ->
  m <= y0 -> m <= y1 -> m <= y2 -> m <= y3 -> m <= bez y0 y1 y2 y3 x.
Proof.
  intros y0 y1 y2 y3 m x Hx H0 H1 H2 H3.
  assert (N := bez_nonneg (y0 - m) (y1 - m) (y2 - m) (y3 - m) x Hx
    ltac:(lra) ltac:(lra) ltac:(lra) ltac:(lra)).
  rewrite bez_shift in N. lra.
Qed.

(* Tensor-product patch: curves along u (rows a = 0..3), combined in v. *)
Definition row (y : nat -> nat -> R) (a : nat) (u : R) : R :=
  bez (y a 0%nat) (y a 1%nat) (y a 2%nat) (y a 3%nat) u.
Definition patch (y : nat -> nat -> R) (u v : R) : R :=
  bez (row y 0 u) (row y 1 u) (row y 2 u) (row y 3 u) v.

Theorem patch_hull_upper : forall y M u v, 0 <= u <= 1 -> 0 <= v <= 1 ->
  (forall a i, (a < 4)%nat -> (i < 4)%nat -> y a i <= M) -> patch y u v <= M.
Proof.
  intros y M u v Hu Hv H.
  unfold patch.
  apply bez_hull_upper; [exact Hv | | | | ]; unfold row;
    apply bez_hull_upper; try exact Hu; apply H; lia.
Qed.

Theorem patch_hull_lower : forall y m u v, 0 <= u <= 1 -> 0 <= v <= 1 ->
  (forall a i, (a < 4)%nat -> (i < 4)%nat -> m <= y a i) -> m <= patch y u v.
Proof.
  intros y m u v Hu Hv H.
  unfold patch.
  apply bez_hull_lower; [exact Hv | | | | ]; unfold row;
    apply bez_hull_lower; try exact Hu; apply H; lia.
Qed.

(* Sub-patch boxes: the hull of a crop's control values bounds the curve on
   the crop's sub-interval. *)
Theorem crop_hull : forall p0 p1 p2 p3 s t x lo hi, 0 <= x <= 1 ->
  lo <= crop0 p0 p1 p2 p3 s t <= hi -> lo <= crop1 p0 p1 p2 p3 s t <= hi ->
  lo <= crop2 p0 p1 p2 p3 s t <= hi -> lo <= crop3 p0 p1 p2 p3 s t <= hi ->
  lo <= bez p0 p1 p2 p3 ((1 - x) * s + x * t) <= hi.
Proof.
  intros. rewrite <- crop_reparam. split.
  - apply bez_hull_lower; tauto.
  - apply bez_hull_upper; tauto.
Qed.

(* One clip step: control points (i/3, y_i) on or above the line through
   (a, 0) with slope m > 0 => no root right of a. *)
Theorem clip_right_sound : forall y0 y1 y2 y3 m a x,
  0 < m -> 0 <= x <= 1 -> a < x ->
  m * (0 - a) <= y0 -> m * (1 / 3 - a) <= y1 -> m * (2 / 3 - a) <= y2 ->
  m * (1 - a) <= y3 -> 0 < bez y0 y1 y2 y3 x.
Proof.
  intros y0 y1 y2 y3 m a x Hm Hx Ha H0 H1 H2 H3.
  assert (N := bez_nonneg (y0 - m * (0 - a)) (y1 - m * (1 / 3 - a))
    (y2 - m * (2 / 3 - a)) (y3 - m * (1 - a)) x Hx
    ltac:(lra) ltac:(lra) ltac:(lra) ltac:(lra)).
  assert (E : bez (y0 - m * (0 - a)) (y1 - m * (1 / 3 - a)) (y2 - m * (2 / 3 - a))
      (y3 - m * (1 - a)) x = bez y0 y1 y2 y3 x - m * (x - a))
    by (unfold bez; field).
  assert (P : 0 < m * (x - a)) by (apply Rmult_lt_0_compat; lra).
  lra.
Qed.

Lemma bez_pos : forall y0 y1 y2 y3 x, 0 <= x <= 1 ->
  0 < y0 -> 0 < y1 -> 0 < y2 -> 0 < y3 -> 0 < bez y0 y1 y2 y3 x.
Proof.
  intros y0 y1 y2 y3 x Hx H0 H1 H2 H3.
  set (m := Rmin (Rmin y0 y1) (Rmin y2 y3)).
  assert (Hm : 0 < m).
  { unfold m. apply Rmin_glb_lt; apply Rmin_glb_lt; assumption. }
  assert (L := bez_hull_lower y0 y1 y2 y3 m x Hx).
  assert (m <= y0) by (unfold m; eapply Rle_trans; [apply Rmin_l | apply Rmin_l]).
  assert (m <= y1) by (unfold m; eapply Rle_trans; [apply Rmin_l | apply Rmin_r]).
  assert (m <= y2) by (unfold m; eapply Rle_trans; [apply Rmin_r | apply Rmin_l]).
  assert (m <= y3) by (unfold m; eapply Rle_trans; [apply Rmin_r | apply Rmin_r]).
  specialize (L ltac:(assumption) ltac:(assumption) ltac:(assumption) ltac:(assumption)).
  lra.
Qed.

(* Patch: each curve along the clip direction cut on the right at r a =>
   no zero of the patch for u > max r. All rows on the same side only; the
   kernel's range is ClipRange.v. *)
Theorem patch_clip_right_sound : forall (y : nat -> nat -> R) (m r : nat -> R) u v,
  0 <= u <= 1 -> 0 <= v <= 1 ->
  (forall a, (a < 4)%nat ->
     0 < m a /\ r a < u /\
     m a * (0 - r a) <= y a 0%nat /\ m a * (1 / 3 - r a) <= y a 1%nat /\
     m a * (2 / 3 - r a) <= y a 2%nat /\ m a * (1 - r a) <= y a 3%nat) ->
  0 < patch y u v.
Proof.
  intros y m r u v Hu Hv H.
  assert (R : forall a, (a < 4)%nat -> 0 < row y a u).
  { intros a Ha. destruct (H a Ha) as [Hm [Hr [A [B [C D]]]]].
    unfold row. eapply clip_right_sound; eauto. }
  unfold patch. apply bez_pos; [exact Hv | apply R; lia | apply R; lia | apply R; lia
    | apply R; lia].
Qed.
