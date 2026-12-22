(* Soundness of the subd kernel's clip range (lrt_subd_clip_range), proved
   independently of formal/LightRT/Subd/ClipRange.lean and by another route:
   a separating line instead of the double sum over crossings.

   lo b / hi b bound the four rows' values in column b (minus / plus the
   band). If every crossing of the lower polygon with the axis is left of t
   and its right end is above the axis, a line through (t, 0) with positive
   slope separates the polygon from the axis beyond t, so the patch cannot be
   within the band there. Likewise for the upper polygon and the left end.

   row_union_unsound: the union of the rows' own ranges is not enough. *)
From Stdlib Require Import Reals Lra Psatz Lia.
From LightRT.Subd Require Import Bezier.
Open Scope R_scope.

(* The crossing of (xi, yi), yi <= 0, with (xj, yj), yj > 0, is left of t,
   stated without division. For yi = 0 it says xi < t. *)
Definition left_of (t xi yi xj yj : R) : Prop :=
  yi <= 0 -> 0 < yj -> 0 < yj * (t - xi) + yi * (xj - t).

(* The kernel's crossing formula: left_of is "crossing < t". *)
Lemma crossing_left : forall t xi yi xj yj, yi < 0 -> 0 < yj ->
  xi + (xj - xi) * (yi / (yi - yj)) < t -> left_of t xi yi xj yj.
Proof.
  intros t xi yi xj yj Hi Hj H _ _.
  assert (E : xi + (xj - xi) * (yi / (yi - yj)) = (xi * yj - xj * yi) / (yj - yi))
    by (field; lra).
  rewrite E in H.
  apply (Rmult_lt_compat_r (yj - yi)) in H; [ | lra ].
  unfold Rdiv in H. rewrite Rmult_assoc, Rinv_l, Rmult_1_r in H by lra.
  nra.
Qed.

(* Separating slope for two points: m (x - t) <= y at both. *)
Definition above (m t x y : R) : Prop := m * (x - t) <= y.

(* All pairs (i, j) of the polygon cross left of t. *)
Definition all_left (t y0 y1 y2 y3 : R) : Prop :=
  left_of t 0 y0 (1/3) y1 /\ left_of t 0 y0 (2/3) y2 /\ left_of t 0 y0 1 y3 /\
  left_of t (1/3) y1 0 y0 /\ left_of t (1/3) y1 (2/3) y2 /\ left_of t (1/3) y1 1 y3 /\
  left_of t (2/3) y2 0 y0 /\ left_of t (2/3) y2 (1/3) y1 /\ left_of t (2/3) y2 1 y3.

Lemma pos_above : forall m t x y, 0 < m -> 0 < y -> x <= t -> m * (x - t) <= y.
Proof. intros. assert (0 <= m * (t - x)) by (apply Rmult_le_pos; lra). lra. Qed.

Lemma div_lt_div : forall a b c d, 0 < b -> 0 < d -> a * d < c * b -> a / b < c / d.
Proof.
  intros a b c d Hb Hd H. apply (Rmult_lt_reg_r (b * d)).
  - apply Rmult_lt_0_compat; assumption.
  - replace (a / b * (b * d)) with (a * d) by (field; lra).
    replace (c / d * (b * d)) with (c * b) by (field; lra). exact H.
Qed.

(* Slope bound of a point: a point left of t bounds m from below, one right of
   t bounds it from above. *)
Lemma slope_exists : forall t y0 y1 y2 y3, 0 < y3 -> 0 <= t < 1 ->
  (y0 <= 0 -> 0 < t) -> (y1 <= 0 -> 1/3 < t) -> (y2 <= 0 -> 2/3 < t) ->
  all_left t y0 y1 y2 y3 ->
  exists m, 0 < m /\ above m t 0 y0 /\ above m t (1/3) y1 /\ above m t (2/3) y2 /\
            above m t 1 y3.
Proof.
  intros t y0 y1 y2 y3 H3 Ht N0 N1 N2 (A01 & A02 & A03 & A10 & A12 & A13 & A20 & A21 & A23).
  unfold left_of, above in *.
  (* the steepest lower bound among nonpositive points *)
  set (l0 := if Rle_dec y0 0 then - y0 / t else 0).
  set (l1 := if Rle_dec y1 0 then - y1 / (t - 1/3) else 0).
  set (l2 := if Rle_dec y2 0 then - y2 / (t - 2/3) else 0).
  (* the flattest upper bound among positive points right of t *)
  set (u1 := if Rlt_dec t (1/3) then y1 / (1/3 - t) else y3 / (1 - t)).
  set (u2 := if Rlt_dec t (2/3) then y2 / (2/3 - t) else y3 / (1 - t)).
  set (u3 := y3 / (1 - t)).
  pose proof div_lt_div as Q.
  assert (P : forall a b, 0 < a -> 0 < b -> 0 < a / b)
    by (intros; apply Rdiv_lt_0_compat; assumption).
  assert (U3 : 0 < u3) by (apply P; lra).
  assert (U1 : 0 < u1).
  { unfold u1. destruct (Rlt_dec t (1/3)); [ | exact U3 ].
    apply P; [ | lra ]. destruct (Rle_dec y1 0); [ specialize (N1 r0); lra | lra ]. }
  assert (U2 : 0 < u2).
  { unfold u2. destruct (Rlt_dec t (2/3)); [ | exact U3 ].
    apply P; [ | lra ]. destruct (Rle_dec y2 0); [ specialize (N2 r0); lra | lra ]. }
  assert (B0 : l0 < u1 /\ l0 < u2 /\ l0 < u3).
  { unfold l0. destruct (Rle_dec y0 0) as [h|h]; [ | repeat split; assumption ].
    specialize (N0 h).
    assert (Z : - y0 / t < u3) by (apply Q; [ lra | lra | specialize (A03 h H3); lra ]).
    split; [ | split; [ | exact Z ] ].
    - unfold u1. destruct (Rlt_dec t (1/3)); [ | exact Z ].
      destruct (Rle_dec y1 0) as [k|k]; [ specialize (N1 k); lra | ].
      assert (k' : 0 < y1) by lra. specialize (A01 h k'). apply Q; [ lra | lra | lra ].
    - unfold u2. destruct (Rlt_dec t (2/3)); [ | exact Z ].
      destruct (Rle_dec y2 0) as [k|k]; [ specialize (N2 k); lra | ].
      assert (k' : 0 < y2) by lra. specialize (A02 h k'). apply Q; [ lra | lra | lra ]. }
  assert (B1 : l1 < u1 /\ l1 < u2 /\ l1 < u3).
  { unfold l1. destruct (Rle_dec y1 0) as [h|h]; [ | repeat split; assumption ].
    specialize (N1 h).
    assert (Z : - y1 / (t - 1/3) < u3)
      by (apply Q; [ lra | lra | specialize (A13 h H3); lra ]).
    split; [ | split; [ | exact Z ] ].
    - unfold u1. destruct (Rlt_dec t (1/3)); [ lra | exact Z ].
    - unfold u2. destruct (Rlt_dec t (2/3)); [ | exact Z ].
      destruct (Rle_dec y2 0) as [k|k]; [ specialize (N2 k); lra | ].
      assert (k' : 0 < y2) by lra. specialize (A12 h k'). apply Q; [ lra | lra | lra ]. }
  assert (B2 : l2 < u1 /\ l2 < u2 /\ l2 < u3).
  { unfold l2. destruct (Rle_dec y2 0) as [h|h]; [ | repeat split; assumption ].
    specialize (N2 h).
    assert (Z : - y2 / (t - 2/3) < u3)
      by (apply Q; [ lra | lra | specialize (A23 h H3); lra ]).
    split; [ | split; [ | exact Z ] ].
    - unfold u1. destruct (Rlt_dec t (1/3)); [ lra | exact Z ].
    - unfold u2. destruct (Rlt_dec t (2/3)); [ lra | exact Z ]. }
  assert (B : forall l, l = l0 \/ l = l1 \/ l = l2 -> l < u1 /\ l < u2 /\ l < u3)
    by (intros l [-> | [-> | ->]]; assumption).
  set (l := Rmax l0 (Rmax l1 l2)).
  set (h := Rmin u1 (Rmin u2 u3)).
  assert (LH : l < h).
  { assert (C : l = l0 \/ l = l1 \/ l = l2).
    { unfold l, Rmax. destruct (Rle_dec l1 l2); destruct (Rle_dec l0 _); auto. }
    destruct (B l C) as (? & ? & ?). unfold h. repeat apply Rmin_glb_lt; assumption. }
  assert (H0 : 0 < h) by (unfold h; repeat apply Rmin_glb_lt; assumption).
  assert (L0 : l0 <= l) by apply Rmax_l.
  assert (L1 : l1 <= l) by (eapply Rle_trans; [ apply Rmax_l | apply Rmax_r ]).
  assert (L2 : l2 <= l) by (eapply Rle_trans; [ apply Rmax_r | apply Rmax_r ]).
  assert (V1 : h <= u1) by apply Rmin_l.
  assert (V2 : h <= u2) by (eapply Rle_trans; [ apply Rmin_r | apply Rmin_l ]).
  assert (V3 : h <= u3) by (eapply Rle_trans; [ apply Rmin_r | apply Rmin_r ]).
  assert (S : exists m, 0 < m /\ l <= m <= h).
  { exists h. lra. }
  destruct S as (m & Hm & Hl & Hh).
  assert (LB : forall y d, 0 < d -> - y / d <= m -> m * - d <= y).
  { intros y d Hd H. apply (Rmult_le_compat_r d) in H; [ | lra ].
    replace (- y / d * d) with (- y) in H by (field; lra). lra. }
  assert (UB : forall y d, 0 < d -> m <= y / d -> m * d <= y).
  { intros y d Hd H. apply (Rmult_le_compat_r d) in H; [ | lra ].
    replace (y / d * d) with y in H by (field; lra). exact H. }
  exists m. repeat split.
  - exact Hm.
  - unfold l0 in L0. destruct (Rle_dec y0 0) as [k|k]; [ | apply pos_above; lra ].
    specialize (N0 k). pose proof (LB y0 t ltac:(lra) ltac:(lra)). lra.
  - unfold l1 in L1. unfold u1 in V1. destruct (Rle_dec y1 0) as [k|k].
    + specialize (N1 k). pose proof (LB y1 (t - 1/3) ltac:(lra) ltac:(lra)). lra.
    + destruct (Rlt_dec t (1/3)); [ | apply pos_above; lra ].
      pose proof (UB y1 (1/3 - t) ltac:(lra) ltac:(lra)). lra.
  - unfold l2 in L2. unfold u2 in V2. destruct (Rle_dec y2 0) as [k|k].
    + specialize (N2 k). pose proof (LB y2 (t - 2/3) ltac:(lra) ltac:(lra)). lra.
    + destruct (Rlt_dec t (2/3)); [ | apply pos_above; lra ].
      pose proof (UB y2 (2/3 - t) ltac:(lra) ltac:(lra)). lra.
  - pose proof (UB y3 (1 - t) ltac:(lra) ltac:(unfold u3 in V3; lra)). lra.
Qed.

(* Patch value through its columns: columns bounded below by lo give a lower
   bound by the polygon lo. *)
Lemma patch_ge_lo : forall (y : nat -> nat -> R) (lo : nat -> R) u v,
  0 <= u <= 1 -> 0 <= v <= 1 ->
  (forall a b, (a < 4)%nat -> (b < 4)%nat -> lo b <= y a b) ->
  bez (lo 0%nat) (lo 1%nat) (lo 2%nat) (lo 3%nat) u <= patch y u v.
Proof.
  intros y lo u v Hu Hv H.
  assert (R : forall a, (a < 4)%nat ->
    bez (lo 0%nat) (lo 1%nat) (lo 2%nat) (lo 3%nat) u <= row y a u).
  { intros a Ha. unfold row.
    pose proof (bez_nonneg (y a 0%nat - lo 0%nat) (y a 1%nat - lo 1%nat)
      (y a 2%nat - lo 2%nat) (y a 3%nat - lo 3%nat) u Hu) as K.
    assert (0 <= y a 0%nat - lo 0%nat) by (specialize (H a 0%nat Ha ltac:(lia)); lra).
    assert (0 <= y a 1%nat - lo 1%nat) by (specialize (H a 1%nat Ha ltac:(lia)); lra).
    assert (0 <= y a 2%nat - lo 2%nat) by (specialize (H a 2%nat Ha ltac:(lia)); lra).
    assert (0 <= y a 3%nat - lo 3%nat) by (specialize (H a 3%nat Ha ltac:(lia)); lra).
    specialize (K ltac:(assumption) ltac:(assumption) ltac:(assumption) ltac:(assumption)).
    unfold bez in *. lra. }
  unfold patch. apply bez_hull_lower; try exact Hv; apply R; lia.
Qed.

(* Right end of the range, lower polygon: beyond t the patch exceeds the band. *)
Theorem clip_range_right_sound : forall (y : nat -> nat -> R) (lo : nat -> R) tol t u v,
  0 <= u <= 1 -> 0 <= v <= 1 -> 0 <= t < 1 -> t < u ->
  (forall a b, (a < 4)%nat -> (b < 4)%nat -> lo b <= y a b - tol) ->
  0 < lo 3%nat ->
  (lo 0%nat <= 0 -> 0 < t) -> (lo 1%nat <= 0 -> 1/3 < t) -> (lo 2%nat <= 0 -> 2/3 < t) ->
  all_left t (lo 0%nat) (lo 1%nat) (lo 2%nat) (lo 3%nat) ->
  tol < patch y u v.
Proof.
  intros y lo tol t u v Hu Hv Ht Htu Hlo H3 N0 N1 N2 HA.
  destruct (slope_exists t _ _ _ _ H3 Ht N0 N1 N2 HA) as (m & Hm & E0 & E1 & E2 & E3).
  unfold above in *.
  assert (P : 0 < bez (lo 0%nat) (lo 1%nat) (lo 2%nat) (lo 3%nat) u).
  { apply (clip_right_sound _ _ _ _ m t u); auto; lra. }
  pose proof (patch_ge_lo y (fun b => lo b + tol) u v Hu Hv) as K.
  assert (K' : forall a b, (a < 4)%nat -> (b < 4)%nat -> lo b + tol <= y a b)
    by (intros a b Ha Hb; specialize (Hlo a b Ha Hb); lra).
  specialize (K K'). cbv beta in K.
  replace (bez (lo 0%nat + tol) (lo 1%nat + tol) (lo 2%nat + tol) (lo 3%nat + tol) u)
    with (bez (lo 0%nat) (lo 1%nat) (lo 2%nat) (lo 3%nat) u + tol) in K
    by (unfold bez; ring).
  lra.
Qed.

(* The other three cases (upper polygon, left end) follow for -y and for the
   reversed clip parameter. *)
Lemma patch_neg : forall (y : nat -> nat -> R) u v,
  patch (fun a b => - y a b) u v = - patch y u v.
Proof. intros. unfold patch, row, bez. ring. Qed.

Lemma patch_rev : forall (y : nat -> nat -> R) u v,
  patch (fun a b => y a (3 - b)%nat) (1 - u) v = patch y u v.
Proof. intros. unfold patch, row, bez. simpl. ring. Qed.

(* Right end, upper polygon. *)
Corollary clip_range_right_sound_hi : forall (y : nat -> nat -> R) (hi : nat -> R) tol t u v,
  0 <= u <= 1 -> 0 <= v <= 1 -> 0 <= t < 1 -> t < u ->
  (forall a b, (a < 4)%nat -> (b < 4)%nat -> y a b + tol <= hi b) ->
  hi 3%nat < 0 ->
  (0 <= hi 0%nat -> 0 < t) -> (0 <= hi 1%nat -> 1/3 < t) -> (0 <= hi 2%nat -> 2/3 < t) ->
  all_left t (- hi 0%nat) (- hi 1%nat) (- hi 2%nat) (- hi 3%nat) ->
  patch y u v < - tol.
Proof.
  intros y hi tol t u v Hu Hv Ht Htu Hh H3 N0 N1 N2 HA.
  assert (K : tol < patch (fun a b => - y a b) u v).
  { apply (clip_range_right_sound _ (fun b => - hi b) tol t); try assumption; try lra.
    all: try (intros a b Ha Hb; specialize (Hh a b Ha Hb); lra).
    all: intro h; first [ apply N0; lra | apply N1; lra | apply N2; lra ]. }
  rewrite patch_neg in K. lra.
Qed.

(* Left end, lower polygon: the reversed parameter. *)
Corollary clip_range_left_sound : forall (y : nat -> nat -> R) (lo : nat -> R) tol t u v,
  0 <= u <= 1 -> 0 <= v <= 1 -> 0 < t <= 1 -> u < t ->
  (forall a b, (a < 4)%nat -> (b < 4)%nat -> lo b <= y a b - tol) ->
  0 < lo 0%nat ->
  (lo 3%nat <= 0 -> t < 1) -> (lo 2%nat <= 0 -> t < 2/3) -> (lo 1%nat <= 0 -> t < 1/3) ->
  all_left (1 - t) (lo 3%nat) (lo 2%nat) (lo 1%nat) (lo 0%nat) ->
  tol < patch y u v.
Proof.
  intros y lo tol t u v Hu Hv Ht Htu Hlo H0 N3 N2 N1 HA.
  rewrite <- patch_rev.
  apply (clip_range_right_sound _ (fun b => lo (3 - b)%nat) tol (1 - t)); try lra.
  - intros a b Ha Hb. apply Hlo; lia.
  - exact H0.
  - intro h. change (lo 3%nat <= 0) in h. specialize (N3 h). lra.
  - intro h. change (lo 2%nat <= 0) in h. specialize (N2 h). lra.
  - intro h. change (lo 1%nat <= 0) in h. specialize (N1 h). lra.
  - exact HA.
Qed.

(* Left end, upper polygon. *)
Corollary clip_range_left_sound_hi : forall (y : nat -> nat -> R) (hi : nat -> R) tol t u v,
  0 <= u <= 1 -> 0 <= v <= 1 -> 0 < t <= 1 -> u < t ->
  (forall a b, (a < 4)%nat -> (b < 4)%nat -> y a b + tol <= hi b) ->
  hi 0%nat < 0 ->
  (0 <= hi 3%nat -> t < 1) -> (0 <= hi 2%nat -> t < 2/3) -> (0 <= hi 1%nat -> t < 1/3) ->
  all_left (1 - t) (- hi 3%nat) (- hi 2%nat) (- hi 1%nat) (- hi 0%nat) ->
  patch y u v < - tol.
Proof.
  intros y hi tol t u v Hu Hv Ht Htu Hh H0 N3 N2 N1 HA.
  assert (K : tol < patch (fun a b => - y a b) u v).
  { apply (clip_range_left_sound _ (fun b => - hi b) tol t); try assumption; try lra.
    all: try (intros a b Ha Hb; specialize (Hh a b Ha Hb); lra).
    all: intro h; first [ apply N3; lra | apply N1; lra | apply N2; lra ]. }
  rewrite patch_neg in K. lra.
Qed.

(* Two rows rising, two falling through u = 1/2: each row's only crossing is
   at 1/2, yet the patch vanishes at u = 0. *)
Definition saddle (a b : nat) : R :=
  let s := if (a <? 2)%nat then 1 else -1 in s * (2 * INR b - 3).

Theorem row_union_unsound :
  (forall a u, (a < 4)%nat -> row saddle a u = 0 -> u = 1/2) /\ patch saddle 0 (1/2) = 0.
Proof.
  split.
  - intros a u Ha. destruct a as [|[|[|[|a]]]]; try lia;
      unfold row, saddle, bez; simpl; intro H; lra.
  - unfold patch, row, saddle, bez; simpl; field.
Qed.
