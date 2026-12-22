(* The strip intersector and the segment boxes of lightrt_ribbon_kernel.h,
   independent of formal/LightRT/Ribbon/*.lean. *)
From Stdlib Require Import Reals Lra Psatz.
Open Scope R_scope.

(* Ray and strip line at one u, with Co = C(u) - O: t d = Co + v w. The three
   equations are solved with n = d x w. *)
Section Strip.
Variables cx cy cz dx dy dz wx wy wz : R.
Let nx := dy * wz - dz * wy.
Let ny := dz * wx - dx * wz.
Let nz := dx * wy - dy * wx.
Let nn := nx * nx + ny * ny + nz * nz.
(* (Co x d) . w *)
Definition det : R :=
  (cy * dz - cz * dy) * wx + (cz * dx - cx * dz) * wy + (cx * dy - cy * dx) * wz.
(* (Co x w) . n and (Co x d) . n *)
Definition tnum : R :=
  (cy * wz - cz * wy) * nx + (cz * wx - cx * wz) * ny + (cx * wy - cy * wx) * nz.
Definition vnum : R :=
  (cy * dz - cz * dy) * nx + (cz * dx - cx * dz) * ny + (cx * dy - cy * dx) * nz.

Theorem strip_sound : nn <> 0 -> det = 0 ->
  let t := tnum / nn in let v := vnum / nn in
  t * dx = cx + v * wx /\ t * dy = cy + v * wy /\ t * dz = cz + v * wz.
Proof.
  intros Hn Hd t v.
  assert (E : forall c d w n, tnum * d - vnum * w = nn * c - det * n ->
    t * d = c + v * w).
  { intros c d w n H. rewrite Hd in H. unfold t, v.
    apply (Rmult_eq_reg_l nn); [ | exact Hn ]. field_simplify; try exact Hn.
    lra. }
  repeat split; [ apply (E cx dx wx nx) | apply (E cy dy wy ny) | apply (E cz dz wz nz) ];
    unfold tnum, vnum, det, nn, nx, ny, nz; ring.
Qed.

Theorem strip_complete : forall t v, nn <> 0 ->
  t * dx = cx + v * wx -> t * dy = cy + v * wy -> t * dz = cz + v * wz ->
  det = 0 /\ t = tnum / nn /\ v = vnum / nn.
Proof.
  intros t v Hn Hx Hy Hz.
  assert (Ex : cx = t * dx - v * wx) by lra.
  assert (Ey : cy = t * dy - v * wy) by lra.
  assert (Ez : cz = t * dz - v * wz) by lra.
  repeat split.
  - unfold det. rewrite Ex, Ey, Ez. ring.
  - apply (Rmult_eq_reg_r nn); [ | exact Hn ]. unfold Rdiv.
    rewrite Rmult_assoc, Rinv_l, Rmult_1_r by exact Hn.
    unfold tnum. rewrite Ex, Ey, Ez. unfold nn, nx, ny, nz. ring.
  - apply (Rmult_eq_reg_r nn); [ | exact Hn ]. unfold Rdiv.
    rewrite Rmult_assoc, Rinv_l, Rmult_1_r by exact Hn.
    unfold vnum. rewrite Ex, Ey, Ez. unfold nn, nx, ny, nz. ring.
Qed.
End Strip.

(* Coordinates of the quadratic axis stay between those of its controls. *)
Lemma axis_ge : forall a b c lo u, 0 <= u <= 1 -> lo <= a -> lo <= b -> lo <= c ->
  lo <= (1 - u) * (1 - u) * a + 2 * u * (1 - u) * b + u * u * c.
Proof.
  intros a b c lo u Hu Ha Hb Hc.
  assert (0 <= (1 - u) * (1 - u) * (a - lo))
    by (repeat apply Rmult_le_pos; lra).
  assert (0 <= 2 * u * (1 - u) * (b - lo)) by (repeat apply Rmult_le_pos; lra).
  assert (0 <= u * u * (c - lo)) by (repeat apply Rmult_le_pos; lra).
  lra.
Qed.

Lemma axis_le : forall a b c hi u, 0 <= u <= 1 -> a <= hi -> b <= hi -> c <= hi ->
  (1 - u) * (1 - u) * a + 2 * u * (1 - u) * b + u * u * c <= hi.
Proof.
  intros a b c hi u Hu Ha Hb Hc.
  pose proof (axis_ge (- a) (- b) (- c) (- hi) u Hu ltac:(lra) ltac:(lra) ltac:(lra)). lra.
Qed.

(* Any point within r of the axis, and in particular every point of the tube
   (r = max r0 r1) and of the strip (r >= |v w(u)|), is in the padded box. *)
Theorem segment_box : forall a b c lo hi r u x, 0 <= u <= 1 ->
  lo <= a <= hi -> lo <= b <= hi -> lo <= c <= hi ->
  Rabs (x - ((1 - u) * (1 - u) * a + 2 * u * (1 - u) * b + u * u * c)) <= r ->
  lo - r <= x <= hi + r.
Proof.
  intros a b c lo hi r u x Hu Ha Hb Hc Hx.
  pose proof (axis_ge a b c lo u Hu ltac:(lra) ltac:(lra) ltac:(lra)).
  pose proof (axis_le a b c hi u Hu ltac:(lra) ltac:(lra) ltac:(lra)).
  unfold Rabs in Hx. destruct (Rcase_abs _) in Hx; lra.
Qed.

Theorem lerp_le_max : forall r0 r1 r u, 0 <= u <= 1 -> r0 <= r -> r1 <= r ->
  r0 + u * (r1 - r0) <= r.
Proof.
  intros r0 r1 r u Hu H0 H1.
  assert (0 <= (1 - u) * (r - r0)) by (apply Rmult_le_pos; lra).
  assert (0 <= u * (r - r1)) by (apply Rmult_le_pos; lra). lra.
Qed.
