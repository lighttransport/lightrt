import Std.Data.HashMap
/-
  Exact subdivision reference: refines whole meshes over the rationals and
  prints test vectors for LightUSD's tinysubdiv (tests/feat/subdiv/
  test-subdiv-lean-vectors.cc). Written from the published rules (Catmull-Clark
  and Loop masks, DeRose semi-sharp creases, OpenSubdiv's Chaikin, boundary and
  smooth-triangle options), not from tinysubdiv.

  Children are keyed by what they come from: vertex, edge or face of the parent.
  All arithmetic is exact, except the Loop weight at smooth vertices of valence 5
  (cos 72° to 30 digits); other valences are 3, 4 and 6, where it is rational.
-/
namespace Tsd

abbrev Q := Rat
abbrev Edge := Nat × Nat
def mkEdge (a b : Nat) : Edge := if a < b then (a, b) else (b, a)

inductive Scheme | catmark | loop | bilinear deriving BEq, Repr
inductive Boundary | edgeAndCorner | edgeOnly | none deriving BEq, Repr

structure Opts where
  scheme : Scheme := .catmark
  boundary : Boundary := .edgeAndCorner
  chaikin : Bool := false
  triSmooth : Bool := false
  /-- Linear data on the topology of `scheme`. -/
  linear : Bool := false

/-- Sharpness 10 and above never decays. -/
def inf : Q := 10

/-- `val`: tuples refined with the scheme (x, y, z); `lin`: varying scalar. -/
structure Mesh where
  val : Array (Array Q)
  lin : Array Q
  faces : Array (Array Nat)
  hole : Array Bool
  edges : Array Edge := #[]
  esharp : Std.HashMap Edge Q := {}
  vsharp : Array Q := #[]
  edgeFaces : Std.HashMap Edge (Array Nat) := {}
  edgeId : Std.HashMap Edge Nat := {}
  vertEdges : Array (Array Edge) := #[]
  vertFaces : Array (Array Nat) := #[]

def faceEdge (f : Array Nat) (k : Nat) : Edge := mkEdge f[k]! f[(k + 1) % f.size]!

def Mesh.build (m : Mesh) : Mesh := Id.run do
  let nv := m.val.size
  let mut edges := #[]
  let mut ef : Std.HashMap Edge (Array Nat) := {}
  let mut id : Std.HashMap Edge Nat := {}
  let mut ve := Array.replicate nv (#[] : Array Edge)
  let mut vf := Array.replicate nv (#[] : Array Nat)
  for i in [0:m.faces.size] do
    let f := m.faces[i]!
    for k in [0:f.size] do
      vf := vf.modify f[k]! (·.push i)
      let e := faceEdge f k
      match ef[e]? with
      | some fs => ef := ef.insert e (fs.push i)
      | none =>
        ef := ef.insert e #[i]
        id := id.insert e edges.size
        edges := edges.push e
        ve := (ve.modify e.1 (·.push e)).modify e.2 (·.push e)
  return { m with edges, edgeFaces := ef, edgeId := id, vertEdges := ve, vertFaces := vf }

def Mesh.sharp (m : Mesh) (e : Edge) : Q := m.esharp.getD e 0
def Mesh.isBoundary (m : Mesh) (e : Edge) : Bool := (m.edgeFaces.getD e #[]).size == 1

/-- Boundary rules, applied once to the authored mesh. -/
def Mesh.bake (m : Mesh) (o : Opts) : Mesh := Id.run do
  if o.scheme == .bilinear then return m
  let mut hole := m.hole
  if o.boundary == .none then
    for v in [0:m.val.size] do
      if m.vertEdges[v]!.any fun e => m.isBoundary e && m.sharp e < inf then
        for f in m.vertFaces[v]! do hole := hole.set! f true
  let mut es := m.esharp
  for e in m.edges do
    if m.isBoundary e then es := es.insert e inf
  let mut vs := m.vsharp
  if o.boundary == .edgeAndCorner then
    for v in [0:m.val.size] do
      if m.vertFaces[v]!.size == 1 then vs := vs.set! v inf
  return { m with hole, esharp := es, vsharp := vs }

def decay (s : Q) : Q := if s ≥ inf then inf else if s > 1 then s - 1 else 0

/-- Sharpness of the half of `s` next to a vertex with edge sharpnesses `around`. -/
def childSharp (o : Opts) (s : Q) (around : Array Q) : Q :=
  if !o.chaikin || around.size < 2 then decay s
  else if s ≤ 0 then 0
  else if s ≥ inf then inf
  else
    let semi := around.filter fun x => 0 < x ∧ x < inf
    let r := if semi.size > 1 then
        3 / 4 * s + 1 / 4 * ((semi.foldl (· + ·) 0 - s) / ((semi.size - 1 : Nat) : Q))
      else s
    max (r - 1) 0

abbrev V := Array Q
def add (a b : V) : V := a.zipWith (· + ·) b
def scale (k : Q) (a : V) : V := a.map (k * ·)
def lerp (k : Q) (a b : V) : V := add (scale (1 - k) a) (scale k b)
def sum (xs : Array V) : V := xs.foldl add (xs[0]!.map fun _ => 0)
def avg (xs : Array V) : V := scale (1 / ((xs.size : Nat) : Q)) (sum xs)

inductive Rule | smooth | crease | corner deriving BEq

def rule (vs : Q) (es : Array Q) : Rule :=
  let n := (es.filter (0 < ·)).size
  if vs > 0 ∨ n > 2 then .corner else if n == 2 then .crease else .smooth

def cos72 : Q :=
  let d : Nat := 10 ^ 30
  -- (sqrt 5 - 1) / 4, sqrt by Newton on naturals
  let r := Id.run do
    let mut x := 3 * d
    for _ in [0:120] do x := (x + 5 * d * d / x) / 2
    return x
  ((r : Q) / (d : Q) - 1) / 4

/-- Loop's edge weight at a smooth vertex of valence `n`. -/
def loopWeight (n : Nat) : Q :=
  let c : Q := match n with | 3 => -1/2 | 4 => 0 | 5 => cos72 | 6 => 1/2 | _ => 1000000
  let b := 3 / 8 + c / 4
  (5 / 8 - b * b) / (n : Q)

def other (e : Edge) (v : Nat) : Nat := if e.1 == v then e.2 else e.1

def edgeChild (m : Mesh) (o : Opts) (e : Edge) : V :=
  let p := fun (i : Nat) => m.val[i]!
  let mid := avg #[p e.1, p e.2]
  let fs := m.edgeFaces.getD e #[]
  if o.linear ∨ o.scheme == .bilinear ∨ fs.size == 1 then mid
  else
    let smooth := match o.scheme with
      | .loop =>
        let opp := fs.map fun f => p ((m.faces[f]!.find? fun x => x != e.1 && x != e.2).getD 0)
        add (scale (3 / 4) mid) (scale (1 / 8) (sum opp))
      | _ =>
        let w := fs.map fun f =>
          if o.triSmooth ∧ m.faces[f]!.size == 3 then (47 : Q) / 100 else 1 / 4
        let fw := (w[0]! + w[1]!) / 2
        add (scale (1 - 2 * fw) mid) (scale fw (sum (fs.map fun f => avg (m.faces[f]!.map p))))
    lerp (min (m.sharp e) 1) smooth mid

def vertChild (m : Mesh) (o : Opts) (v : Nat) : V :=
  let p := fun (i : Nat) => m.val[i]!
  let ed := m.vertEdges[v]!
  if o.linear ∨ o.scheme == .bilinear ∨ ed.isEmpty then p v
  else
    let es := ed.map m.sharp
    let ces := es.map fun s => childSharp o s es
    let vs := m.vsharp[v]!
    let cvs := decay vs
    let apply := fun (r : Rule) (es : Array Q) => match r with
      | .corner => p v
      | .crease =>
        let ends := (ed.zip es).filterMap fun (e, s) => if s > 0 then some (p (other e v)) else none
        add (scale (3 / 4) (p v)) (scale (1 / 8) (sum ends))
      | .smooth =>
        let n : Q := (ed.size : Nat)
        let nb := ed.map fun e => p (other e v)
        if o.scheme == .loop then
          let w := loopWeight ed.size
          add (scale (1 - n * w) (p v)) (scale w (sum nb))
        else
          let fc := m.vertFaces[v]!.map fun f => avg (m.faces[f]!.map p)
          add (scale ((n - 2) / n) (p v)) (scale (1 / (n * n)) (add (sum nb) (sum fc)))
    let r := rule vs es
    let cr := rule cvs ces
    if r == cr then apply r es
    else
      let fading := ((es.zip ces).push (vs, cvs)).filterMap fun (s, c) =>
        if 0 < s ∧ c ≤ 0 then some s else none
      let k := if fading.isEmpty then 0
        else min 1 (fading.foldl (· + ·) 0 / ((fading.size : Nat) : Q))
      lerp k (apply cr ces) (apply r es)

def refine (m : Mesh) (o : Opts) : Mesh := Id.run do
  let nv := m.val.size
  let ne := m.edges.size
  let eid := fun e => nv + m.edgeId.getD e 0
  let mut val := (Array.range nv).map (vertChild m o)
  let mut lin := m.lin
  for e in m.edges do
    val := val.push (edgeChild m o e)
    lin := lin.push ((m.lin[e.1]! + m.lin[e.2]!) / 2)
  let mut faces := #[]
  let mut hole := #[]
  for i in [0:m.faces.size] do
    let f := m.faces[i]!
    let n := f.size
    if o.scheme == .loop then
      let e := fun k => eid (faceEdge f k)
      faces := faces ++ #[#[f[0]!, e 0, e 2], #[f[1]!, e 1, e 0], #[f[2]!, e 2, e 1], #[e 0, e 1, e 2]]
      hole := hole ++ Array.replicate 4 m.hole[i]!
    else
      val := val.push (avg (f.map fun x => m.val[x]!))
      lin := lin.push ((f.map fun x => m.lin[x]!).foldl (· + ·) 0 / ((n : Nat) : Q))
      for k in [0:n] do
        faces := faces.push #[f[k]!, eid (faceEdge f k), nv + ne + i, eid (faceEdge f ((k + n - 1) % n))]
      hole := hole ++ Array.replicate n m.hole[i]!
  let mut es : Std.HashMap Edge Q := {}
  if o.scheme != .bilinear then
    for e in m.edges do
      if m.sharp e > 0 then
        for v in #[e.1, e.2] do
          es := es.insert (mkEdge v (eid e))
            (childSharp o (m.sharp e) (m.vertEdges[v]!.map m.sharp))
  let vs := m.vsharp.map decay ++ Array.replicate (val.size - nv) 0
  return Mesh.build { val, lin, faces, hole, esharp := es, vsharp := vs }

/-- Closed-form limit position. Needs all sharpness 0 or infinite, and quads
(Catmull-Clark) or triangles (Loop). -/
def limit (m : Mesh) (o : Opts) (v : Nat) : V :=
  let p := fun (i : Nat) => m.val[i]!
  let ed := m.vertEdges[v]!
  let es := ed.map m.sharp
  if o.scheme == .bilinear ∨ ed.isEmpty then p v
  else match rule m.vsharp[v]! es with
  | .corner => p v
  | .crease =>
    let ends := (ed.zip es).filterMap fun (e, s) => if s > 0 then some (p (other e v)) else none
    scale (1 / 6) (add (scale 4 (p v)) (sum ends))
  | .smooth =>
    let n : Q := (ed.size : Nat)
    let nb := sum (ed.map fun e => p (other e v))
    if o.scheme == .loop then
      let x := 1 / (3 / (8 * loopWeight ed.size) + n)
      add (scale (1 - n * x) (p v)) (scale x nb)
    else
      let diag := sum (m.vertFaces[v]!.map fun f =>
        let q := m.faces[f]!
        p q[((q.findIdx? (· == v)).getD 0 + 2) % 4]!)
      scale (1 / (n * (n + 5))) (add (scale (n * n) (p v)) (add (scale 4 nb) diag))

/-! ### Face-varying data

A channel is refined as a mesh of its own, with one vertex per span: a run of
faces around a vertex that agree on the value index across their shared edges.
Seams are then boundaries; the interpolation mode decides which spans are
corners. -/

inductive FMode | cornersPlus1 | none | cornersOnly | cornersPlus2 | boundaries | all
  deriving BEq, Repr, Inhabited

/-- `m` is baked; `idx` is parallel to `m.faces` and indexes `vals`. -/
def fvarMesh (m : Mesh) (o : Opts) (mode : FMode) (idx : Array (Array Nat))
    (vals : Array V) : Mesh := Id.run do
  let corner := fun (f v : Nat) => (m.faces[f]!.findIdx? (· == v)).getD 0
  let value := fun (f v : Nat) => idx[f]![corner f v]!
  let linear := mode == .all || o.scheme == .bilinear
  let mut val := #[]
  let mut faces := idx
  -- spans at each vertex, as arrays of new vertex numbers
  let mut spansAt : Array (Array Nat) := #[]
  let mut vid : Array Nat := #[]
  for v in [0:m.val.size] do
    let mut todo := m.vertFaces[v]!
    let mut here := #[]
    while !todo.isEmpty do
      let mut span := #[todo[0]!]
      let mut i := 0
      if !linear then
        while i < span.size do
          let f := span[i]!
          i := i + 1
          for e in m.vertEdges[v]! do
            let fs := m.edgeFaces.getD e #[]
            if fs.contains f then
              for g in fs do
                if !span.contains g && value f v == value g v then span := span.push g
      for f in span do faces := faces.modify f (·.set! (corner f v) val.size)
      here := here.push val.size
      vid := vid.push (value span[0]! v)
      val := val.push vals[value span[0]! v]!
      todo := todo.filter (!span.contains ·)
    spansAt := spansAt.push here
  let s := Mesh.build { val, lin := Array.replicate val.size 0, faces, hole := m.hole }
  let mut es : Std.HashMap Edge Q := {}
  for f in [0:faces.size] do
    for k in [0:faces[f]!.size] do
      let e := faceEdge faces[f]! k
      es := es.insert e (if s.isBoundary e then inf else m.sharp (faceEdge m.faces[f]! k))
  let mut vs := Array.replicate val.size (0 : Q)
  for v in [0:m.val.size] do
    let sp := spansAt[v]!
    let ids := sp.map (vid[·]!)
    let distinct := (ids.foldl (fun a x => if a.contains x then a else a.push x) #[]).size
    let geoBoundary := m.vertEdges[v]!.any m.isBoundary
    let interior := fun (x : Nat) => (s.vertEdges[x]!.filter fun e => !s.isBoundary e).map (es.getD · 0)
    let creased := fun (x : Nat) => (interior x).any (· ≥ inf)
    let semi := fun (x : Nat) => (interior x).foldl (fun a y => if y < inf then max a y else a) 0
    for x in sp do
      let seam := s.vertEdges[x]!.any s.isBoundary
      let single := fun (y : Nat) => s.vertFaces[y]!.size == 1
      let mut sharp := m.vsharp[v]!
      let mut corner := linear || creased x || distinct < sp.size || (single x && mode != .none)
      if mode == .boundaries && seam then corner := true
      -- a seam ending at (or passing once through) an interior vertex
      if (mode == .boundaries || mode == .cornersPlus2) && sp.size == 1 && seam && !geoBoundary then
        corner := true
      if mode == .cornersPlus1 || mode == .cornersPlus2 then
        if distinct > 2 then corner := true
        if sp.size == 2 && distinct == 2 then
          let y := if sp[0]! == x then sp[1]! else sp[0]!
          if creased y then corner := true
          if mode == .cornersPlus2 && (single x || single y) then corner := true
          if semi x == 0 then sharp := max sharp (semi y)
      vs := vs.set! x (if corner then inf else sharp)
  return { s with esharp := es, vsharp := vs }

/-! ### Case generation -/

abbrev Gen := StateM UInt64
def next (n : Nat) : Gen Nat := do
  let s := (← get) * 6364136223846793005 + 1442695040888963407
  set s
  return (s >>> 33).toNat % n

def base : Array (String × Nat × Array (Array Nat)) := #[
  ("quad", 4, #[#[0, 1, 2, 3]]),
  ("cube", 8, #[#[0, 1, 3, 2], #[2, 3, 5, 4], #[4, 5, 7, 6], #[6, 7, 1, 0], #[1, 7, 5, 3], #[6, 0, 2, 4]]),
  ("grid2", 9, #[#[0, 1, 4, 3], #[1, 2, 5, 4], #[3, 4, 7, 6], #[4, 5, 8, 7]]),
  ("grid3", 16, #[#[0, 1, 5, 4], #[1, 2, 6, 5], #[2, 3, 7, 6], #[4, 5, 9, 8], #[5, 6, 10, 9],
     #[6, 7, 11, 10], #[8, 9, 13, 12], #[9, 10, 14, 13], #[10, 11, 15, 14]]),
  ("lshape", 8, #[#[0, 1, 4, 3], #[1, 2, 5, 4], #[3, 4, 7, 6]]),
  ("prism5", 10, #[#[4, 3, 2, 1, 0], #[5, 6, 7, 8, 9], #[0, 1, 6, 5], #[1, 2, 7, 6], #[2, 3, 8, 7],
     #[3, 4, 9, 8], #[4, 0, 5, 9]]),
  ("pyramid", 5, #[#[3, 2, 1, 0], #[0, 1, 4], #[1, 2, 4], #[2, 3, 4], #[3, 0, 4]]),
  ("mixed", 7, #[#[0, 1, 3, 2], #[1, 4, 3], #[2, 3, 6, 5], #[3, 4, 6]]),
  ("tetra", 4, #[#[0, 2, 1], #[0, 1, 3], #[1, 2, 3], #[2, 0, 3]]),
  ("octa", 6, #[#[0, 1, 2], #[0, 2, 3], #[0, 3, 4], #[0, 4, 1], #[5, 2, 1], #[5, 3, 2], #[5, 4, 3], #[5, 1, 4]]),
  ("hexfan", 7, #[#[0, 1, 2], #[0, 2, 3], #[0, 3, 4], #[0, 4, 5], #[0, 5, 6], #[0, 6, 1]]),
  ("pentfan", 6, #[#[0, 1, 2], #[0, 2, 3], #[0, 3, 4], #[0, 4, 5], #[0, 5, 1]]),
  ("tristrip", 5, #[#[0, 1, 2], #[1, 3, 2], #[2, 3, 4]])]

def q (x : Q) : String := if x.den == 1 then s!"{x.num}" else s!"{x.num}/{x.den}"
/-- Results: in units of 1e-9, rounded down. -/
def r9 (x : Q) : String := toString (x * 1000000000).floor
def line {α} (tag : String) (xs : Array α) (f : α → String) : String :=
  xs.foldl (fun s x => s ++ " " ++ f x) (tag ++ s!" {xs.size}")

def sharps : Array Q := #[1/4, 1/2, 1, 3/2, 11/4, 10]

/-- One random case; `none` when the drawn options do not fit the mesh. -/
def genCase (i : Nat) : Gen (Option String) := do
  let (name, nv, faces) := base[i % base.size]!
  let tris := faces.all (·.size == 3)
  let scheme ← match (← next 8) with
    | 0 => pure Scheme.bilinear
    | 1 | 2 | 3 => pure (if tris then Scheme.loop else .catmark)
    | _ => pure Scheme.catmark
  let boundary ← match (← next 4) with
    | 0 => pure Boundary.edgeOnly | 1 => pure Boundary.none | _ => pure Boundary.edgeAndCorner
  let chaikin := (← next 3) == 0
  let triSmooth := (← next 2) == 0
  let o : Opts := { scheme, boundary, chaikin, triSmooth }
  let mut val := #[]
  let mut lin := #[]
  for _ in [0:nv] do
    let mut p := #[]
    for _ in [0:3] do p := p.push (((← next 129 : Nat) : Q) / 64 - 1)
    val := val.push p
    lin := lin.push (((← next 17 : Nat) : Q) / 16)
  let m0 := Mesh.build { val, lin, faces, hole := Array.replicate faces.size false,
                         vsharp := Array.replicate nv 0 }
  -- creases as two-point chains, one three-point chain with per-edge sharpness
  let mut es : Std.HashMap Edge Q := {}
  let mut ci : Array Nat := #[]
  let mut cl : Array Nat := #[]
  let mut cs : Array Q := #[]
  for _ in [0:(← next 6)] do
    let e := m0.edges[(← next m0.edges.size)]!
    if !es.contains e then
      let s := sharps[(← next 6)]!
      es := es.insert e s
      ci := ci ++ #[e.1, e.2]; cl := cl.push 2; cs := cs.push s
  let v ← next nv
  if m0.vertEdges[v]!.size ≥ 2 then
    let a := m0.vertEdges[v]![0]!
    let b := m0.vertEdges[v]![1]!
    if !es.contains a && !es.contains b then
      let s := sharps[(← next 6)]!
      let t := sharps[(← next 6)]!
      es := (es.insert a s).insert b t
      ci := ci ++ #[other a v, v, other b v]; cl := cl.push 3; cs := cs ++ #[s, t]
  let mut vs := Array.replicate nv (0 : Q)
  let mut co : Array Nat := #[]
  for _ in [0:(← next 3)] do
    let v ← next nv
    if vs[v]! == 0 then
      vs := vs.set! v sharps[(← next 6)]!
      co := co.push v
  let mut hole := m0.hole
  if faces.size > 2 && (← next 3) == 0 then hole := hole.set! (← next faces.size) true
  let l ← next 6
  let level := if l < 3 then 1 else if l < 5 ∨ faces.size > 5 then 2 else 3
  let mut m := Mesh.bake { m0 with esharp := es, vsharp := vs, hole } o
  -- face-varying channel: one to three values per point, dealt out per corner
  let modes := #[FMode.cornersPlus1, .none, .cornersOnly, .cornersPlus2, .boundaries, .all]
  let mode ← next 6
  let mut fvals := #[]
  for _ in [0:3 * nv] do
    fvals := fvals.push #[((← next 65 : Nat) : Q) / 64]
  let seams ← next 4
  let mut split := #[]
  for _ in [0:nv] do
    let k ← next 4
    let n ← next 3
    split := split.push (if k < seams then 1 + n else 1)
  let mut fidx := #[]
  for f in faces do
    let mut g := #[]
    for v in f do g := g.push (3 * v + (← next split[v]!))
    fidx := fidx.push g
  let mut fm := fvarMesh m o modes[mode]! fidx fvals
  for _ in [0:level] do
    m := refine m o
    fm := refine fm { o with linear := modes[mode]! == .all }
  if m.hole.all id then return none
  let semi := (m.edges.any fun e => 0 < m.sharp e ∧ m.sharp e < inf) ||
    m.vsharp.any fun s => 0 < s ∧ s < inf
  let sc := match scheme with | .catmark => 0 | .loop => 1 | .bilinear => 2
  let bo := match boundary with | .edgeAndCorner => 0 | .edgeOnly => 1 | .none => 2
  let b := fun (x : Bool) => if x then 1 else 0
  -- points used by visible faces, in order of first use
  let mut id : Std.HashMap Nat Nat := {}
  let mut used : Array Nat := #[]
  let mut corners : Array Nat := #[]
  for f in [0:m.faces.size] do
    if !m.hole[f]! then
      for x in m.faces[f]! do
        if !id.contains x then
          id := id.insert x used.size
          used := used.push x
        corners := corners.push (id.getD x 0)
  let mut fcorner := #[]
  for f in [0:fm.faces.size] do
    if !fm.hole[f]! then
      for x in fm.faces[f]! do fcorner := fcorner ++ fm.val[x]!
  let ls := #[
    s!"case {name} {sc} {bo} {b chaikin} {b triSmooth} {level}",
    line "counts" faces (toString ·.size), line "indices" (faces.foldl (· ++ ·) #[]) toString,
    line "points" (val.foldl (· ++ ·) #[]) q, line "varying" lin q,
    line "ci" ci toString, line "cl" cl toString, line "cs" cs q,
    line "co" co toString, line "cov" (co.map (vs[·]!)) q,
    line "holes" ((Array.range faces.size).filter (hole[·]!)) toString,
    line "corners" corners toString,
    line "refined" (used.foldl (fun a x => a ++ m.val[x]!) #[]) r9,
    line "refinedvarying" (used.map (m.lin[·]!)) r9,
    line "fvarmode" #[mode] toString, line "fvarvalues" (fvals.foldl (· ++ ·) #[]) q,
    line "fvarindices" (fidx.foldl (· ++ ·) #[]) toString, line "refinedfvar" fcorner r9,
    if semi then "limit 0" else line "limit" (used.foldl (fun a x => a ++ limit m o x) #[]) r9]
  return some (ls.foldl (fun s l => s ++ l ++ "\n") "")

end Tsd

def main (args : List String) : IO Unit := do
  let want := (args.head?.bind String.toNat?).getD 160
  let mut s : UInt64 := 20261223
  let mut done := 0
  let mut i := 0
  IO.println "# Generated by lightrt formal/TsdVec.lean (lake exe tsdvec). Inputs are num/den; the refined and limit lines are in units of 1e-9."
  while done < want do
    let (r, s') := (Tsd.genCase i).run s
    s := s'
    i := i + 1
    if let some t := r then
      IO.print t
      done := done + 1
