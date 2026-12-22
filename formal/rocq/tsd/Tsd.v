(* LightUSD tinysubdiv, proved independently of formal/LightRT/Tsd:
   (a) refined points stay within any bounds of the parent points, so the
       weights are non-negative and sum to 1 (coordinates, hence any linear
       functional, hence the convex hull);
   (b) crease sharpness reaches 0, Chaikin's stays below the uniform rule applied
       to the sharpest edge, blend weights lie in [0, 1];
   (e) the closed-form limit positions are unchanged by a refinement step.

   Here the ring is indexed by 0 .. m with explicit wrap-around, not by Z/n. *)
From Stdlib Require Import Reals Lra Psatz Lia Arith.
Open Scope R_scope.

Fixpoint sum (n : nat) (f : nat -> R) : R :=
  match n with O => 0 | S m => sum m f + f m end.

Definition within (lo hi x : R) := lo <= x <= hi.

Lemma sum_ext : forall n f g, (forall i, (i < n)%nat -> f i = g i) -> sum n f = sum n g.
Proof. induction n; simpl; intros; auto. rewrite (IHn f g), H by auto; auto. Qed.

Lemma sum_within : forall n f lo hi, (forall i, (i < n)%nat -> within lo hi (f i)) ->
  INR n * lo <= sum n f <= INR n * hi.
Proof.
  induction n; intros f lo hi H; [ simpl; lra | ].
  rewrite S_INR; simpl sum.
  assert (H1 := IHn f lo hi (fun i h => H i (Nat.lt_lt_succ_r _ _ h))).
  assert (H2 := H n (Nat.lt_succ_diag_r n)). unfold within in *. lra.
Qed.

(* Mean of n values. *)
Lemma mean_within : forall n f lo hi, (0 < n)%nat ->
  (forall i, (i < n)%nat -> within lo hi (f i)) -> within lo hi (sum n f / INR n).
Proof.
  intros n f lo hi Hn H. assert (N : 0 < INR n) by (apply lt_0_INR; auto).
  destruct (sum_within n f lo hi H). split.
  - apply Rmult_le_reg_r with (INR n); auto. unfold Rdiv. rewrite Rmult_assoc, Rinv_l; lra.
  - apply Rmult_le_reg_r with (INR n); auto. unfold Rdiv. rewrite Rmult_assoc, Rinv_l; lra.
Qed.

Lemma blend_within : forall lo hi k a b, 0 <= k <= 1 ->
  within lo hi a -> within lo hi b -> within lo hi ((1 - k) * a + k * b).
Proof. unfold within; intros; split; nra. Qed.

(* ---- (a) masks ---------------------------------------------------------- *)

Definition face_weight (t0 t1 : bool) : R :=
  ((if t0 then 47/100 else 1/4) + (if t1 then 47/100 else 1/4)) / 2.

Definition edge_child (s : R) (t0 t1 : bool) (p0 p1 f0 f1 : R) : R :=
  let w := face_weight t0 t1 in
  let k := Rmin s 1 in
  (1 - k) * ((1 - 2 * w) / 2 * (p0 + p1) + w * (f0 + f1)) + k * ((p0 + p1) / 2).

Theorem edge_child_within : forall lo hi s t0 t1 p0 p1 f0 f1, 0 <= s ->
  within lo hi p0 -> within lo hi p1 -> within lo hi f0 -> within lo hi f1 ->
  within lo hi (edge_child s t0 t1 p0 p1 f0 f1).
Proof.
  intros lo hi s t0 t1 p0 p1 f0 f1 Hs H0 H1 G0 G1. unfold edge_child.
  apply blend_within.
  - unfold Rmin; destruct (Rle_dec s 1); lra.
  - unfold within, face_weight in *; destruct t0, t1; lra.
  - unfold within in *; lra.
Qed.

Definition vert_smooth (n : nat) (v : R) (e f : nat -> R) : R :=
  let N := INR n in (N - 2) / N * v + sum n e / (N * N) + sum n f / (N * N).

Theorem vert_smooth_within : forall lo hi n v e f, (2 <= n)%nat ->
  within lo hi v -> (forall i, (i < n)%nat -> within lo hi (e i)) ->
  (forall i, (i < n)%nat -> within lo hi (f i)) -> within lo hi (vert_smooth n v e f).
Proof.
  intros lo hi n v e f Hn Hv He Hf.
  assert (N : 2 <= INR n) by (apply (le_INR 2); auto).
  assert (A := mean_within n e lo hi ltac:(lia) He).
  assert (B := mean_within n f lo hi ltac:(lia) Hf).
  replace (vert_smooth n v e f) with
    ((1 - 2 / INR n) * v + 2 / INR n * ((sum n e / INR n + sum n f / INR n) / 2))
    by (unfold vert_smooth; field; lra).
  apply blend_within; auto.
  - split.
    + apply Rmult_le_pos; [ lra | left; apply Rinv_0_lt_compat; lra ].
    + apply Rmult_le_reg_r with (INR n); [ lra | ].
      unfold Rdiv; rewrite Rmult_assoc, Rinv_l; lra.
  - unfold within in *; lra.
Qed.

Definition vert_crease (v a b : R) : R := 3/4 * v + 1/8 * a + 1/8 * b.
Theorem vert_crease_within : forall lo hi v a b,
  within lo hi v -> within lo hi a -> within lo hi b -> within lo hi (vert_crease v a b).
Proof. unfold within, vert_crease; intros; lra. Qed.

Definition loop_beta (n : nat) : R := 1/4 * cos (2 * PI / INR n) + 3/8.
Definition loop_weight (n : nat) : R := (5/8 - loop_beta n * loop_beta n) / INR n.
Definition loop_vert (n : nat) (v : R) (e : nat -> R) : R :=
  (1 - INR n * loop_weight n) * v + loop_weight n * sum n e.

Lemma loop_beta_bounds : forall n, 1/8 <= loop_beta n <= 5/8.
Proof. intro n; unfold loop_beta; destruct (COS_bound (2 * PI / INR n)); lra. Qed.

Theorem loop_vert_within : forall lo hi n v e, (0 < n)%nat ->
  within lo hi v -> (forall i, (i < n)%nat -> within lo hi (e i)) ->
  within lo hi (loop_vert n v e).
Proof.
  intros lo hi n v e Hn Hv He. assert (N : 0 < INR n) by (apply lt_0_INR; auto).
  assert (M := mean_within n e lo hi Hn He). assert (B := loop_beta_bounds n).
  replace (loop_vert n v e) with
    ((1 - (5/8 - loop_beta n * loop_beta n)) * v
     + (5/8 - loop_beta n * loop_beta n) * (sum n e / INR n))
    by (unfold loop_vert, loop_weight; field; lra).
  apply blend_within; auto. split; nra.
Qed.

(* ---- (b) sharpness ------------------------------------------------------- *)

Definition decay (s : R) : R :=
  if Rle_dec 10 s then 10 else if Rlt_dec 1 s then s - 1 else 0.

Fixpoint decay_n (k : nat) (s : R) : R :=
  match k with O => s | S j => decay (decay_n j s) end.

Lemma decay_n_bound : forall k s, 0 <= s < 10 ->
  0 <= decay_n k s < 10 /\ decay_n k s <= Rmax (s - INR k) 0.
Proof.
  induction k; intros s Hs.
  - simpl. split; [ lra | ]. apply Rle_trans with (s - 0); [ lra | apply Rmax_l ].
  - destruct (IHk s Hs) as [H1 H2]. rewrite S_INR. simpl. unfold decay.
    destruct (Rle_dec 10 (decay_n k s)); [ lra | ].
    unfold Rmax in *.
    destruct (Rlt_dec 1 (decay_n k s)), (Rle_dec (s - INR k) 0), (Rle_dec (s - (INR k + 1)) 0); lra.
Qed.

Theorem decay_vanishes : forall k s, 0 <= s < 10 -> s <= INR k -> decay_n k s = 0.
Proof.
  intros k s Hs Hk. destruct (decay_n_bound k s Hs) as [H1 H2].
  rewrite Rmax_right in H2; lra.
Qed.

Theorem decay_infinite : forall k, decay_n k 10 = 10.
Proof. induction k; simpl; auto. rewrite IHk. unfold decay. destruct (Rle_dec 10 10); lra. Qed.

(* Chaikin among m + 2 semi-sharp edges 0 .. m + 1, for edge i. *)
Definition chaikin (m : nat) (s : nat -> R) (i : nat) : R :=
  Rmax (3/4 * s i + 1/4 * ((sum (S (S m)) s - s i) / INR (S m)) - 1) 0.

Lemma sum_minus_le : forall n s i hi, (i < n)%nat ->
  (forall j, (j < n)%nat -> s j <= hi) -> sum n s - s i <= (INR n - 1) * hi.
Proof.
  induction n; intros s i hi Hi H; [ lia | ]. rewrite S_INR; simpl.
  destruct (Nat.eq_dec i n) as [->|Hne].
  - clear IHn Hi. assert (sum n s <= INR n * hi); [ | lra ].
    assert (forall j, (j < n)%nat -> s j <= hi) by (intros; apply H; lia). clear H.
    induction n; [ simpl; lra | ]. rewrite S_INR; simpl.
    assert (sum n s <= INR n * hi) by (apply IHn; intros; apply H0; lia).
    assert (s n <= hi) by (apply H0; lia). lra.
  - assert (H1 := IHn s i hi ltac:(lia) (fun j h => H j (Nat.lt_lt_succ_r _ _ h))).
    assert (H2 := H n (Nat.lt_succ_diag_r n)). lra.
Qed.

Theorem chaikin_bounds : forall m s i hi, (i < S (S m))%nat ->
  (forall j, (j < S (S m))%nat -> s j <= hi) -> 0 <= chaikin m s i <= Rmax (hi - 1) 0.
Proof.
  intros m s i hi Hi H. unfold chaikin. split; [ apply Rmax_r | ].
  assert (N : 0 < INR (S m)) by (apply lt_0_INR; lia).
  assert (A := sum_minus_le _ s i hi Hi H). rewrite (S_INR (S m)) in A.
  assert (B : (sum (S (S m)) s - s i) / INR (S m) <= hi).
  { apply Rmult_le_reg_r with (INR (S m)); auto.
    unfold Rdiv; rewrite Rmult_assoc, Rinv_l; lra. }
  assert (C := H i Hi).
  apply Rmax_lub; [ | apply Rmax_r ].
  apply Rle_trans with (hi - 1); [ lra | apply Rmax_l ].
Qed.

Theorem blend_weight : forall n s, (0 < n)%nat -> (forall i, (i < n)%nat -> 0 <= s i) ->
  0 <= Rmin (sum n s / INR n) 1 <= 1.
Proof.
  intros n s Hn H. assert (N : 0 < INR n) by (apply lt_0_INR; auto).
  assert (0 <= sum n s).
  { clear Hn N. induction n; simpl; [ lra | ].
    assert (0 <= sum n s) by (apply IHn; intros; apply H; lia).
    assert (0 <= s n) by (apply H; lia). lra. }
  assert (0 <= sum n s / INR n)
    by (apply Rmult_le_pos; [ auto | left; apply Rinv_0_lt_compat; auto ]).
  unfold Rmin; destruct (Rle_dec _ 1); lra.
Qed.

(* ---- (e) limit positions -------------------------------------------------- *)

(* Successor and predecessor on 0 .. m. *)
Definition next (m k : nat) : nat := if Nat.eqb k m then O else S k.
Definition prev (m k : nat) : nat := match k with O => m | S j => j end.

Lemma sum_front : forall m f, sum (S m) f = f O + sum m (fun k => f (S k)).
Proof. induction m; intro f; [ simpl; lra | ]. simpl in *. rewrite IHm. lra. Qed.

Lemma sum_next : forall m f, sum (S m) (fun k => f (next m k)) = sum (S m) f.
Proof.
  intros m f. rewrite (sum_front m f). simpl.
  replace (next m m) with O by (unfold next; rewrite Nat.eqb_refl; auto).
  rewrite (sum_ext m (fun k => f (next m k)) (fun k => f (S k))); [ lra | ].
  intros i Hi. unfold next. destruct (Nat.eqb_spec i m); [ lia | auto ].
Qed.

Lemma sum_prev : forall m f, sum (S m) (fun k => f (prev m k)) = sum (S m) f.
Proof.
  intros m f. rewrite sum_front. change (f m + sum m f = sum m f + f m). lra.
Qed.

Lemma sum_lin : forall n a b c f g h, sum n (fun k => a * f k + b * g k + c * h k)
  = a * sum n f + b * sum n g + c * sum n h.
Proof. induction n; intros; simpl; [ lra | rewrite IHn; lra ]. Qed.

Lemma sum_const : forall n c, sum n (fun _ => c) = INR n * c.
Proof. induction n; intro c; [ simpl; lra | ]. rewrite S_INR; simpl; rewrite IHn; lra. Qed.

Section Limit.
Variable m : nat.
Let n := S m.
Let N := INR n.
Variables (v : R) (e f : nat -> R).

Definition c' (k : nat) : R := (v + e k + f k + e (next m k)) / 4.
Definition e' (k : nat) : R := (v + e k) / 4 + (c' k + c' (prev m k)) / 4.
Definition v' : R := vert_smooth n v e c'.
Definition lim (v : R) (e f : nat -> R) : R :=
  (N * N * v + 4 * sum n e + sum n f) / (N * (N + 5)).

Lemma N_pos : 0 < N. Proof. apply lt_0_INR; unfold n; lia. Qed.

Lemma sum_c' : sum n c' = (N * v + 2 * sum n e + sum n f) / 4.
Proof.
  unfold n, c'.
  rewrite (sum_ext _ _ (fun k => /4 * v + /4 * (e k + f k) + /4 * e (next m k)))
    by (intros; field).
  rewrite (sum_lin (S m) (/4) (/4) (/4) (fun _ => v) (fun k => e k + f k) (fun k => e (next m k))).
  rewrite sum_next, sum_const.
  replace (sum (S m) (fun k => e k + f k)) with (sum (S m) e + sum (S m) f).
  - unfold N, n. field.
  - rewrite (sum_ext _ (fun k => e k + f k) (fun k => 1 * e k + 1 * f k + 0 * f k)) by (intros; ring).
    rewrite sum_lin. ring.
Qed.

Lemma sum_e' : sum n e' = (N * v + sum n e + 2 * sum n c') / 4.
Proof.
  unfold n, e'.
  rewrite (sum_ext _ _ (fun k => /4 * (v + e k) + /4 * c' k + /4 * c' (prev m k)))
    by (intros; field).
  rewrite (sum_lin (S m) (/4) (/4) (/4) (fun k => v + e k) c' (fun k => c' (prev m k))).
  rewrite sum_prev.
  replace (sum (S m) (fun k => v + e k)) with (INR (S m) * v + sum (S m) e).
  - unfold N, n. field.
  - rewrite (sum_ext _ (fun k => v + e k) (fun k => 1 * v + 1 * e k + 0 * e k)) by (intros; ring).
    rewrite (sum_lin (S m) 1 1 0 (fun _ => v) e e), sum_const. ring.
Qed.

Theorem limit_invariant : lim v' e' c' = lim v e f.
Proof.
  assert (H := N_pos). unfold lim, v', vert_smooth. fold N.
  rewrite sum_e', sum_c'. field. lra.
Qed.
End Limit.

Theorem crease_limit_invariant : forall v a b,
  (4 * vert_crease v a b + (v + a) / 2 + (v + b) / 2) / 6 = (4 * v + a + b) / 6.
Proof. intros; unfold vert_crease; field. Qed.

Section Loop.
Variable m : nat.
Let n := S m.
Let N := INR n.
Variables (v : R) (e : nat -> R).

Definition le' (k : nat) : R := 3/8 * (v + e k) + 1/8 * (e (prev m k) + e (next m k)).
Definition lx : R := / (3 / (8 * loop_weight n) + N).
Definition loop_lim (v : R) (e : nat -> R) : R := (1 - N * lx) * v + lx * sum n e.

Theorem loop_limit_invariant : loop_lim (loop_vert n v e) le' = loop_lim v e.
Proof.
  assert (H : 0 < N) by (apply lt_0_INR; unfold n; lia).
  assert (B := loop_beta_bounds n).
  assert (W : 0 < loop_weight n).
  { unfold loop_weight. apply Rmult_lt_0_compat; [ nra | apply Rinv_0_lt_compat; auto ]. }
  assert (S1 : sum n le' = 3/8 * N * v + 5/8 * sum n e).
  { unfold n, le'.
    rewrite (sum_ext _ _ (fun k => 3/8 * (v + e k) + 1/8 * e (prev m k) + 1/8 * e (next m k)))
      by (intros; field).
    rewrite (sum_lin (S m) (3/8) (1/8) (1/8) (fun k => v + e k) (fun k => e (prev m k)) (fun k => e (next m k))).
    rewrite sum_prev, sum_next.
    rewrite (sum_ext _ (fun k => v + e k) (fun k => 1 * v + 1 * e k + 0 * e k)) by (intros; ring).
    rewrite (sum_lin (S m) 1 1 0 (fun _ => v) e e), sum_const. unfold N, n. field. }
  unfold loop_lim. rewrite S1. unfold loop_vert, lx. fold N.
  field. split; [ lra | nra ].
Qed.
End Loop.

Print Assumptions limit_invariant.
