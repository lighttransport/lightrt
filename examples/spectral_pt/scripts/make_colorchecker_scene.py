#!/usr/bin/env python3
"""Write the ColorChecker spectral test scene: .obj + .mtl + spectral .exr only.

The scene uses the spectral MTL extension of tinyobjloader
(doc/spectral-mtl.md): each of the 24 patches references a 1x1 reflective
spectral EXR with `map_Kd_spectral`, and the area light carries an inline CIE
illuminant in `Ke_spectral`. Classic `Kd`/`Ke` RGB values are kept as the
fallback for readers that do not know the extension.

Inputs (not vendored here):
  --tinyexr    a tinyexr checkout (data/colorchecker_spectral/*.exr)
  --physlight  lightusd-assets/physlight (CIE illuminant CSV tables, CC BY-SA 4.0)

Example:
  python3 make_colorchecker_scene.py --tinyexr ~/work/tinyexr \
      --physlight ~/work/lightusd-assets/physlight --out build/colorchecker
"""
import argparse
import csv
import math
import pathlib
import shutil

PATCHES = [
    "1.DS", "2.LS", "3.BS", "4.FA", "5.BF", "6.BG",
    "7.OR", "8.PB", "9.MR", "10.PP", "11.YG", "12.OY",
    "13.BL", "14.GR", "15.RD", "16.YL", "17.MG", "18.CY",
    "19.WH", "20.N8", "21.N6", "22.N5", "23.N3", "24.BK",
]
# sRGB (D65) fallback values for classic readers, ColorChecker 2005 averages.
PATCH_RGB = [
    (0.400, 0.350, 0.336), (0.713, 0.586, 0.524), (0.248, 0.356, 0.450),
    (0.212, 0.300, 0.183), (0.345, 0.351, 0.543), (0.321, 0.630, 0.538),
    (0.778, 0.402, 0.164), (0.187, 0.245, 0.508), (0.683, 0.231, 0.267),
    (0.205, 0.106, 0.240), (0.545, 0.666, 0.228), (0.873, 0.552, 0.135),
    (0.068, 0.132, 0.396), (0.233, 0.499, 0.209), (0.584, 0.114, 0.133),
    (0.901, 0.761, 0.099), (0.711, 0.234, 0.447), (0.000, 0.385, 0.509),
    (0.951, 0.951, 0.939), (0.758, 0.765, 0.765), (0.565, 0.570, 0.573),
    (0.376, 0.378, 0.379), (0.207, 0.209, 0.212), (0.081, 0.081, 0.084),
]
LED_COLUMNS = ["LED-B1", "LED-B2", "LED-B3", "LED-B4", "LED-B5",
               "LED-BH1", "LED-RGB1", "LED-V1", "LED-V2"]


def cie_dir(physlight):
    return physlight / "src/docs/tex/figures_src/data/cie"


def read_table(path):
    rows = []
    with open(path, newline="") as f:
        for r in csv.reader(f):
            if r and r[0].strip():
                rows.append([float(x) if x.strip() else 0.0 for x in r])
    return rows


def illuminant(physlight, name):
    """Returns (start_nm, step_nm, values) for D65, FL1..FL12 or LED-*."""
    d = cie_dir(physlight)
    if name == "D65":
        comp = read_table(d / "CIE_illum_Dxx_comp.csv")
        x, y = 0.31271, 0.32902
        m = 0.0241 + 0.2562 * x - 0.7341 * y
        m1 = (-1.3515 - 1.7703 * x + 5.9114 * y) / m
        m2 = (0.0300 - 31.4424 * x + 30.0717 * y) / m
        rows = [(r[0], r[1] + m1 * r[2] + m2 * r[3]) for r in comp]
    elif name.startswith("FL"):
        col = int(name[2:])
        rows = [(r[0], r[col]) for r in read_table(d / "CIE_illum_FLs.csv")]
    elif name in LED_COLUMNS:
        col = LED_COLUMNS.index(name) + 1
        rows = [(r[0], r[col]) for r in read_table(d / "CIE_illum_LEDs.csv")]
    else:
        raise SystemExit(f"unknown illuminant {name}")
    rows = [(w, v) for w, v in rows if 380 <= w <= 780]
    step = rows[1][0] - rows[0][0]
    for (a, _), (b, _) in zip(rows, rows[1:]):
        if abs((b - a) - step) > 1e-9:
            raise SystemExit(f"{name}: non-uniform wavelength grid")
    peak = max(v for _, v in rows)
    return rows[0][0], step, [max(v, 0.0) / peak for _, v in rows]


def fmt(v):
    return f"{v:.6g}"


class Obj:
    def __init__(self):
        self.v, self.vt, self.lines = [], [], []

    def quad(self, mtl, p0, p1, p2, p3):
        """Counter-clockwise corners seen from the front (normal side)."""
        base = len(self.v) + 1
        tbase = len(self.vt) + 1
        self.v += [p0, p1, p2, p3]
        self.vt += [(0, 0), (1, 0), (1, 1), (0, 1)]
        self.lines.append(f"usemtl {mtl}")
        idx = " ".join(f"{base + i}/{tbase + i}" for i in range(4))
        self.lines.append(f"f {idx}")

    def write(self, path, mtllib, header):
        with open(path, "w") as f:
            f.write(header)
            f.write(f"mtllib {mtllib}\n")
            for p in self.v:
                f.write("v " + " ".join(fmt(c) for c in p) + "\n")
            for t in self.vt:
                f.write("vt " + " ".join(fmt(c) for c in t) + "\n")
            f.write("\n".join(self.lines) + "\n")


def flat_quad_z(obj, mtl, cx, cy, z, w, h):
    obj.quad(mtl, (cx - w / 2, cy - h / 2, z), (cx + w / 2, cy - h / 2, z),
             (cx + w / 2, cy + h / 2, z), (cx - w / 2, cy + h / 2, z))


def sub(a, b): return tuple(x - y for x, y in zip(a, b))
def add(a, b): return tuple(x + y for x, y in zip(a, b))
def mul(a, s): return tuple(x * s for x in a)
def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])
def norm(a):
    l = math.sqrt(sum(x * x for x in a))
    return tuple(x / l for x in a)


def add_mesh(obj, path, height, rot_y=0.0, beside=False):
    """Appends the triangles/polygons of an OBJ (positions only) with material
    'mesh', scaled to `height`, turned `rot_y` degrees about +Y and standing on
    the ground at the chart's lower edge: 1.2 m in front of the chart, or with
    `beside`, 0.5 m to the right of its frame, centred on the chart's plane."""
    verts, faces = [], []
    with open(path) as f:
        for line in f:
            if line.startswith("v "):
                verts.append(tuple(float(x) for x in line.split()[1:4]))
            elif line.startswith("f "):
                idx = []
                for tok in line.split()[1:]:
                    i = int(tok.split("/")[0])
                    idx.append(i - 1 if i > 0 else len(verts) + i)
                faces.append(idx)
    c, sn = math.cos(math.radians(rot_y)), math.sin(math.radians(rot_y))
    verts = [(x * c + z * sn, y, -x * sn + z * c) for x, y, z in verts]
    lo = [min(v[k] for v in verts) for k in range(3)]
    hi = [max(v[k] for v in verts) for k in range(3)]
    s = height / (hi[1] - lo[1])
    cx, cz = (lo[0] + hi[0]) / 2, (lo[2] + hi[2]) / 2
    ox, oz = 0.0, 1.2
    if beside:  # left edge 0.5 m right of the 6.4 m frame
        ox, oz = 3.2 + 0.5 + (hi[0] - lo[0]) * s / 2, 0.0
    base = len(obj.v) + 1
    for x, y, z in verts:
        obj.v.append(((x - cx) * s + ox, (y - lo[1]) * s - 2.4, (z - cz) * s + oz))
    obj.lines.append("usemtl mesh")
    for idx in faces:
        obj.lines.append("f " + " ".join(str(base + i) for i in idx))
    print(f"mesh {path.name}: {len(verts)} vertices, {len(faces)} faces")
    w, d = (hi[0] - lo[0]) * s, (hi[2] - lo[2]) * s
    return (ox - w / 2, -2.4, oz - d / 2), (ox + w / 2, -2.4 + height, oz + d / 2)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tinyexr", type=pathlib.Path, required=True)
    ap.add_argument("--physlight", type=pathlib.Path, required=True)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    ap.add_argument("--illuminant", default="D65",
                    help="D65, FL1..FL12 or LED-B1..LED-V2 (default D65)")
    ap.add_argument("--light-scale", type=float, default=10.0,
                    help="Ke_spectral_scale: peak spectral radiance (default 10)")
    ap.add_argument("--uniform-light", action="store_true",
                    help="replace the area light by an emissive dome (analytic check)")
    ap.add_argument("--mesh", type=pathlib.Path,
                    help="extra OBJ (e.g. a scanned model) placed in front of the chart")
    ap.add_argument("--mesh-height", type=float, default=2.0,
                    help="height of --mesh in metres (default 2.0)")
    ap.add_argument("--mesh-patch", default="7.OR",
                    help="ColorChecker patch whose reflectance the mesh uses (default 7.OR)")
    ap.add_argument("--mesh-rotate-y", type=float, default=0.0,
                    help="turn --mesh about +Y by this many degrees")
    ap.add_argument("--mesh-beside", action="store_true",
                    help="stand --mesh to the right of the chart instead of in front")
    ap.add_argument("--pitch", type=float, default=30.0,
                    help="with --sunsky: camera pitch below horizontal, degrees")
    ap.add_argument("--sunsky", action="store_true",
                    help="outdoor: no lamp or backdrop, a 400 m ground plane (albedo "
                         "--ground-albedo) and a camera pitched 30 deg down; light it "
                         "with sky/bake_sky --env-name colorchecker.env")
    ap.add_argument("--ground-albedo", type=float, default=0.2)
    ap.add_argument("--ground-only", action="store_true",
                    help="with --sunsky: only the ground, seen from straight above "
                         "(for spectral_pt --check-sunsky)")
    args = ap.parse_args()

    src = args.tinyexr / "data/colorchecker_spectral"
    out = args.out
    (out / "colorchecker").mkdir(parents=True, exist_ok=True)
    for p in PATCHES:
        shutil.copyfile(src / f"{p}.exr", out / "colorchecker" / f"{p}.exr")
    for name in ("README.md",):
        shutil.copyfile(src / name, out / "colorchecker" / name)

    start, step, values = illuminant(args.physlight, args.illuminant)

    obj = Obj()
    mtl = []
    # 6 x 4 patches, 0.9 m squares on a 1.0 m pitch, chart in z = 0 facing +z.
    for i, p in enumerate(PATCHES if not args.ground_only else []):
        row, col = divmod(i, 6)
        cx, cy = -2.5 + col, 1.5 - row
        name = "patch_" + p.replace(".", "_")
        flat_quad_z(obj, name, cx, cy, 0.0, 0.9, 0.9)
        r, g, b = PATCH_RGB[i]
        mtl += [f"newmtl {name}", f"Kd {fmt(r)} {fmt(g)} {fmt(b)}",
                f"map_Kd_spectral colorchecker/{p}.exr", ""]
    if not args.ground_only:
        flat_quad_z(obj, "frame", 0.0, 0.0, -0.01, 6.4, 4.4)
        mtl += ["newmtl frame", "Kd 0.03 0.03 0.03",
                "Kd_spectral 380 400 0.03 0.03", ""]
    if args.sunsky:
        g, y = 200.0, -2.4  # ground at the dragon's base, normal +Y
        obj.quad("ground", (-g, y, g), (g, y, g), (g, y, -g), (-g, y, -g))
        a = fmt(args.ground_albedo)
        mtl += ["newmtl ground", f"Kd {a} {a} {a}", f"Kd_spectral 380 400 {a} {a}", ""]
    else:
        flat_quad_z(obj, "backdrop", 0.0, 0.0, -0.5, 30.0, 30.0)
        mtl += ["newmtl backdrop", "Kd 0.5 0.5 0.5",
                "Kd_spectral 380 400 0.5 0.5", ""]

    mesh_box = None
    if args.mesh and not args.ground_only:
        mesh_box = add_mesh(obj, args.mesh, args.mesh_height, args.mesh_rotate_y,
                            args.mesh_beside)
        mtl += ["newmtl mesh", "Kd 0.7 0.35 0.1",
                f"map_Kd_spectral colorchecker/{args.mesh_patch}.exr", ""]

    ke = f"Ke_spectral {fmt(start)} {fmt(step)} " + " ".join(fmt(v) for v in values)
    if args.sunsky:
        pass  # lit by the sky and sun of the .env file
    elif args.uniform_light:
        # A large emissive plane facing the chart, filling the hemisphere seen
        # by the patches up to ~atan(100/0.01): irradiance ~= pi * L.
        flat = 1000.0
        obj.quad("lamp", (-flat, -flat, 4.0), (-flat, flat, 4.0),
                 (flat, flat, 4.0), (flat, -flat, 4.0))
    else:
        # 3 m x 3 m quad above the camera, aimed at the chart centre.
        c = (0.0, 4.0, 6.0)
        n = norm(sub((0.0, 0.0, 0.0), c))
        u = norm(cross((1.0, 0.0, 0.0), n))
        u = mul(u, -1.0) if u[1] < 0 else u
        r = norm(cross(n, u))
        h = 1.5
        corners = [add(c, add(mul(r, sx * h), mul(u, sy * h)))
                   for sx, sy in ((-1, -1), (1, -1), (1, 1), (-1, 1))]
        # counter-clockwise when seen from the side the normal n points to
        if sum(a * b for a, b in zip(cross(sub(corners[1], corners[0]),
                                           sub(corners[2], corners[0])), n)) < 0:
            corners.reverse()
        obj.quad("lamp", *corners)
    if not args.sunsky:
        mtl += ["newmtl lamp", "Kd 0 0 0", "Ke 1 1 1", ke,
                f"Ke_spectral_scale {fmt(args.light_scale)}", ""]

    header = ("# ColorChecker spectral scene (generated by make_colorchecker_scene.py)\n"
              + ("# lit by a Prague Sky Model sky + sun (.env)\n" if args.sunsky else
                 f"# illuminant: CIE {args.illuminant}, peak-normalized, CC BY-SA 4.0 (CIE)\n"))
    obj.write(out / "colorchecker.obj", "colorchecker.mtl", header)
    with open(out / "colorchecker.mtl", "w") as f:
        f.write(header.replace("(generated", "materials (generated"))
        f.write("\n".join(mtl))
    with open(out / "colorchecker.cam", "w") as f:
        # the uniform emitter sits at z = 4, so its camera goes below it
        target, up = "0 0 0", "0 1 0"
        if args.ground_only:
            eye, target, up, fov = "0 10 0", "0 -2.4 0", "0 0 -1", 40
        elif args.sunsky:
            # 30 deg pitch: eye 12 m from the target, 30 deg above it; the top
            # of a 60 deg field of view then sits on the horizon
            # frame the chart (6.4 x 4.4 m frame, standing on y = -2.4) and the
            # mesh from `--pitch` degrees above, 16:9, 40 deg vertical fov;
            # the default 30 deg keeps the original 12 m / 60 deg view
            p = math.radians(args.pitch)
            if mesh_box is None or not args.mesh_beside:
                d, ty, tx, fov = 12.0, -0.6, 0.0, 60
            else:
                x0, x1 = -3.2, max(3.2, mesh_box[1][0])
                y0, y1 = -2.4, max(2.2, mesh_box[1][1])
                tx, ty, fov = (x0 + x1) / 2, (y0 + y1) / 2, 40
                tv = math.tan(math.radians(fov) / 2)
                d = 1.15 * max((x1 - x0) / 2 / (tv * 16 / 9), (y1 - y0) / 2 / tv) + 2.0
            target = f"{fmt(tx)} {fmt(ty)} 0"
            eye = f"{fmt(tx)} {fmt(ty + d * math.sin(p))} {fmt(d * math.cos(p))}"
        elif args.uniform_light:
            eye, fov = "0 0 3.5", 76
        else:
            eye, fov = "0 0 9", 32
        f.write("# eye, target, up, vertical fov (degrees)\n"
                f"eye {eye}\ntarget {target}\nup {up}\nfov {fov}\n")
    print(f"wrote {out}/colorchecker.{{obj,mtl,cam}} with {len(PATCHES)} patch EXRs "
          f"(illuminant {args.illuminant})")


if __name__ == "__main__":
    main()
