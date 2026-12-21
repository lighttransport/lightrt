#!/usr/bin/env python3
"""Writes a spectral skin scene for spectral_pt: OBJ + MTL + .cam + .env.

The skin is a subsurface medium (tinyobjloader doc/spectral-mtl.md,
"Subsurface medium"): `build/skin_mtl` turns the biophysical skin parameters
(melanin, blood, oxygenation, epidermis; ../mtlxrender/skin.h) into the
dermis's absorption and reduced scattering spectra, the epidermis
transmittance and the closed-form albedo as the `Kd_spectral` fallback.

Scenes:
  default   the "Infinite" head scan by Lee Perry-Smith (CC BY 3.0, fetched by
            skin/fetch_head.sh), lit by one small torch (CIE illuminant A, an
            incandescent bulb) held in front of the face and to its right, in a
            dark room; --backlit puts the torch behind the ear instead
  --check   a thick 40 cm skin slab under a constant sky, seen straight down,
            for spectral_pt --check-sss (the slab returns F(0) + albedo)
  --check-exact  the same slab of an index-matched isotropic medium whose
            single-scattering albedo runs from 0.5 (380 nm) to 0.995 (780 nm):
            exact reference 1 - H(1) sqrt(1 - a)
  --check-map  four slabs sampling an 8x8 boundary map plus a diffuse quad with
            interpolated UVs over the whole texture, each against an inline
            per-texel material scene; images must match
  --check-map-const  one slab whose UVs span a constant 8x8 boundary map,
            against the same slab with the colour's boundary layer inline;
            images must match (filtering across texel edges keeps a constant)
  --check-furnace PR  a 2 cm cube of a non-absorbing medium (Ni 1.4, Pr = PR)
            under a constant sky: a closed lossless object returns the sky
            exactly (spectral_pt --check-sss)
  --check-rough PR  the slab of a purely absorbing medium (Ni 1.4) whose outer
            reflection has GGX roughness Pr = PR: returns the GGX directional
            albedo at normal incidence (spectral_pt --check-sss)

usage: make_skin_scene.py --out DIR [--check] [--check-map] [--check-map-const]
       [--skin-mtl build/skin_mtl] [--skin-maps build/skin_maps]
       [--head skin/deps/LeePerrySmith.glb] [--head-height 0.24]
       [--melanin 0.05] [--blood 0.02] [--oxygen 0.75] [--epidermis 60]
       [--torch-power 1] [--ambient 0] [--roughness 0.55] [--check-rough PR]
"""
import argparse
import json
import math
import pathlib
import shutil
import struct
import subprocess
import tempfile

HERE = pathlib.Path(__file__).resolve().parent.parent

# --check-map: an 8x8 boundary map.  Four slabs sample four distinct texels
# (mapped/ vs inline/), and a diffuse quad maps the whole texture across
# interpolated UVs (uv_mapped/ vs uv_inline/, a grid of per-texel materials).
# The palette pattern breaks under UV flips or transposes.
CHECK_MAP_PALETTE = (
    (180, 140, 120),
    (220, 175, 150),
    (120, 85, 70),
    (160, 110, 100),
    (200, 150, 130),
    (100, 70, 60),
    (145, 100, 85),
    (240, 200, 180),
)
# (texel x, texel y, slab centre x, slab centre z)
CHECK_MAP_REGIONS = (
    (1, 1, -0.017, -0.017),
    (6, 1, 0.017, -0.017),
    (1, 6, -0.017, 0.017),
    (6, 6, 0.017, 0.017),
)
CHECK_MAP_BLOOD_REF = 0.02
CHECK_MAP_HALF = 0.032  # uv slab half-width; fov-8 view half-width is 0.03496


def fmt(v):
    return f"{v:.6g}"


def read_glb(path):
    """Positions, texcoords and triangle indices of a .glb's first mesh, with
    the node transforms ignored (the head's node has unit scale)."""
    b = path.read_bytes()
    if b[:4] != b"glTF":
        raise SystemExit(f"{path}: not a .glb")
    n = struct.unpack_from("<I", b, 12)[0]
    j = json.loads(b[20:20 + n])
    bin0 = 20 + n + 8

    def acc(i):
        a = j["accessors"][i]
        bv = j["bufferViews"][a["bufferView"]]
        off = bin0 + bv.get("byteOffset", 0) + a.get("byteOffset", 0)
        f = {5121: "B", 5123: "H", 5125: "I", 5126: "f"}[a["componentType"]]
        k = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}[a["type"]]
        if bv.get("byteStride") not in (None, struct.calcsize(f) * k):
            raise SystemExit(f"{path}: interleaved accessors are not supported")
        flat = struct.unpack_from("<" + f * (a["count"] * k), b, off)
        return [flat[q:q + k] for q in range(0, len(flat), k)] if k > 1 else list(flat)

    p = j["meshes"][0]["primitives"][0]
    if p.get("mode", 4) != 4:
        raise SystemExit(f"{path}: not a triangle list")
    pos = acc(p["attributes"]["POSITION"])
    uv = acc(p["attributes"]["TEXCOORD_0"]) if "TEXCOORD_0" in p["attributes"] else None
    idx = acc(p["indices"])
    return pos, uv, idx


def texel_mm(head, head_height, size):
    """Mean edge of one texel of a size x size map on the scaled scan, in mm:
    sqrt(surface area / (UV area * size^2))."""
    pos, uv, idx = read_glb(head)
    h = max(p[1] for p in pos) - min(p[1] for p in pos)
    s = head_height / h
    area = uv_area = 0.0
    for q in range(0, len(idx), 3):
        a, b, c = (pos[i] for i in idx[q:q + 3])
        e1 = [b[k] - a[k] for k in range(3)]
        e2 = [c[k] - a[k] for k in range(3)]
        cr = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
              e1[0] * e2[1] - e1[1] * e2[0])
        area += 0.5 * math.sqrt(sum(x * x for x in cr)) * s * s
        ua, ub, uc = (uv[i] for i in idx[q:q + 3])
        uv_area += 0.5 * abs((ub[0] - ua[0]) * (uc[1] - ua[1]) - (uc[0] - ua[0]) * (ub[1] - ua[1]))
    return 1000.0 * math.sqrt(area / (uv_area * size * size))


def weld(verts, tris):
    """Merges vertices at the same position (the scan splits them at UV seams)."""
    key, out, remap = {}, [], []
    for v in verts:
        k = tuple(round(c, 7) for c in v)
        if k not in key:
            key[k] = len(out)
            out.append(v)
        remap.append(key[k])
    return out, [(remap[a], remap[b], remap[c]) for a, b, c in tris]


def subdivide_corner_uvs(cuv):
    """Per-corner UVs of the four children loop_subdivide makes of each
    triangle, in its order: linear in the parent (UVs are not smoothed)."""
    mid = lambda p, q: ((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)
    out = []
    for a, b, c in cuv:
        ab, bc, ca = mid(a, b), mid(b, c), mid(c, a)
        out += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
    return out


def loop_subdivide(verts, tris):
    """One step of Loop subdivision of a closed triangle mesh (Loop 1987,
    Warren's weights for the even vertices)."""
    edges, nbr = {}, [set() for _ in verts]
    for t in tris:
        for a, b, c in ((t[0], t[1], t[2]), (t[1], t[2], t[0]), (t[2], t[0], t[1])):
            edges.setdefault((min(a, b), max(a, b)), []).append(c)
            nbr[a].add(b)
            nbr[b].add(a)
    new = []
    for i, v in enumerate(verts):
        n = len(nbr[i])
        beta = 3.0 / 16.0 if n == 3 else 3.0 / (8.0 * n)
        acc = [sum(verts[j][k] for j in nbr[i]) for k in range(3)]
        new.append(tuple((1 - n * beta) * v[k] + beta * acc[k] for k in range(3)))
    mid = {}
    for (a, b), opp in edges.items():
        if len(opp) == 2:
            p = tuple(0.375 * (verts[a][k] + verts[b][k]) +
                      0.125 * (verts[opp[0]][k] + verts[opp[1]][k]) for k in range(3))
        else:  # boundary edge (not in a closed mesh): midpoint
            p = tuple(0.5 * (verts[a][k] + verts[b][k]) for k in range(3))
        mid[(a, b)] = len(new)
        new.append(p)
    m = lambda a, b: mid[(min(a, b), max(a, b))]
    out = []
    for a, b, c in tris:
        ab, bc, ca = m(a, b), m(b, c), m(c, a)
        out += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
    return new, out


def planck(nm, t):
    l = nm * 1e-9
    return 1.0 / (l ** 5 * (math.exp(1.4388e-2 / (l * t)) - 1.0))


def illuminant_a():
    """CIE illuminant A (Planck, 2856 K, c2 = 1.4388e-2 m K), 380..780 nm in
    5 nm steps, normalised to 1 at 560 nm."""
    ref = planck(560.0, 2856.0)
    return [planck(380.0 + 5.0 * k, 2856.0) / ref for k in range(81)]


def vertex_normals(verts, tris):
    """Area-weighted vertex normals (the sum of the unnormalised face normals)."""
    acc = [[0.0, 0.0, 0.0] for _ in verts]
    for a, b, c in tris:
        p, q, r = verts[a], verts[b], verts[c]
        e1 = [q[k] - p[k] for k in range(3)]
        e2 = [r[k] - p[k] for k in range(3)]
        n = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
             e1[0] * e2[1] - e1[1] * e2[0])
        for i in (a, b, c):
            for k in range(3):
                acc[i][k] += n[k]
    out = []
    for n in acc:
        l = math.sqrt(sum(x * x for x in n)) or 1.0
        out.append(tuple(x / l for x in n))
    return out


class Obj:
    def __init__(self):
        self.v, self.vt, self.vn, self.lines = [], [], [], []

    def tri_mesh(self, mtl, verts, uvs, tris, normals=None, corner_uvs=None):
        """uvs: one per vertex; corner_uvs instead: three per triangle (a mesh
        whose UVs are split at seams)."""
        base, tb, nb = len(self.v) + 1, len(self.vt) + 1, len(self.vn) + 1
        self.v += verts
        if normals:
            self.vn += normals
        self.lines.append(f"usemtl {mtl}")
        if corner_uvs:
            index = {}
            def vt(uv):
                k = (round(uv[0], 6), round(uv[1], 6))
                if k not in index:
                    index[k] = len(self.vt) + 1
                    self.vt.append(k)
                return index[k]
            for (a, b, c), cu in zip(tris, corner_uvs):
                t = [vt(u) for u in cu]
                n = (f"/{nb + a}", f"/{nb + b}", f"/{nb + c}") if normals else ("", "", "")
                self.lines.append(f"f {base + a}/{t[0]}{n[0]} {base + b}/{t[1]}{n[1]} "
                                  f"{base + c}/{t[2]}{n[2]}")
            return
        self.vt += uvs if uvs else [(0.0, 0.0)] * len(verts)
        for a, b, c in tris:
            if normals:
                self.lines.append(f"f {base + a}/{tb + a}/{nb + a} {base + b}/{tb + b}/{nb + b} "
                                  f"{base + c}/{tb + c}/{nb + c}")
            else:
                self.lines.append(f"f {base + a}/{tb + a} {base + b}/{tb + b} {base + c}/{tb + c}")

    def quad(self, mtl, p0, p1, p2, p3, uvs=None):
        """Counter-clockwise corners seen from the front (normal side)."""
        self.tri_mesh(mtl, [p0, p1, p2, p3],
                      uvs or [(0, 0), (1, 0), (1, 1), (0, 1)],
                      [(0, 1, 2), (0, 2, 3)])

    def box(self, mtl, lo, hi, uv=None):
        x0, y0, z0 = lo
        x1, y1, z1 = hi
        v = [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
             (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)]
        f = [(4, 5, 6), (4, 6, 7), (1, 0, 3), (1, 3, 2), (0, 4, 7), (0, 7, 3),
             (5, 1, 2), (5, 2, 6), (3, 7, 6), (3, 6, 2), (0, 1, 5), (0, 5, 4)]
        if callable(uv):
            uvs = [uv(p) for p in v]
        else:
            uvs = [uv] * len(v) if uv else None
        self.tri_mesh(mtl, v, uvs, f)

    def write(self, path, mtllib, header):
        with open(path, "w") as f:
            f.write(header + f"mtllib {mtllib}\n")
            for p in self.v:
                f.write("v " + " ".join(fmt(c) for c in p) + "\n")
            for t in self.vt:
                f.write("vt " + " ".join(fmt(c) for c in t) + "\n")
            for n in self.vn:
                f.write("vn " + " ".join(fmt(c) for c in n) + "\n")
            f.write("\n".join(self.lines) + "\n")


def spectrum(vals):
    return "380 5 " + " ".join(fmt(v) for v in vals)


def write_scene(out, obj, mtl, cam, env, header, note=""):
    obj.write(out / "skin.obj", "skin.mtl", header)
    (out / "skin.mtl").write_text(header + "\n".join(mtl) + "\n")
    (out / "skin.cam").write_text("# eye, target, up, vertical fov (degrees)\n" + cam)
    if env:
        (out / "skin.env").write_text(env)
    elif (out / "skin.env").exists():
        (out / "skin.env").unlink()
    print(f"wrote {out}/skin.{{obj,mtl,cam}}" + (" and skin.env" if env else "") + note)


def run_skin_maps(args, ppm, out_dir, inline=False):
    cmd = [str(args.skin_maps), str(ppm), str(out_dir)] + [
        a for k in ("eumelanin", "epidermis", "oxygen")
        for a in (f"--{k}", str(getattr(args, k)))
    ] + ["--scale", str(args.map_scale), "--blood-ref", str(CHECK_MAP_BLOOD_REF)]
    if inline:
        cmd.append("--inline")
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def check_map_index(x, y):
    return (x + 3 * y) % len(CHECK_MAP_PALETTE)


def check_map_ppm():
    """8x8 map of the palette in an asymmetric pattern, so a wrong texel
    lookup or a flipped/swapped UV axis changes the rendered boundary."""
    pix = bytearray()
    for y in range(8):
        for x in range(8):
            pix += bytes(CHECK_MAP_PALETTE[check_map_index(x, y)])
    return b"P6\n8 8\n255\n" + bytes(pix)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--check-exact", action="store_true")
    ap.add_argument("--check-map", action="store_true")
    ap.add_argument("--check-map-const", action="store_true")
    ap.add_argument("--check-rough", type=float, default=None, metavar="PR",
                    help="slab of a purely absorbing medium (Ni 1.4) with skin roughness "
                         "Pr = PR under a constant sky: returns the GGX albedo")
    ap.add_argument("--check-furnace", type=float, default=None, metavar="PR",
                    help="a 2 cm cube of a non-absorbing medium (Ni 1.4, Pr = PR) "
                         "under a constant sky: must return the sky exactly")
    ap.add_argument("--roughness", type=float, default=0.55,
                    help="head scene: Pr of the skin's outer reflection, GGX alpha = Pr^2 "
                         "(default 0.55; 0 = smooth)")
    ap.add_argument("--skin-mtl", type=pathlib.Path, default=HERE / "build/skin_mtl")
    ap.add_argument("--head", type=pathlib.Path, default=HERE / "skin/deps/LeePerrySmith.glb")
    ap.add_argument("--head-height", type=float, default=0.5,
                    help="height of the scan (a head-and-shoulders bust) in metres "
                         "(default 0.5)")
    for k, d in (("melanin", 0.05), ("eumelanin", 0.9), ("epidermis", 60.0),
                 ("blood", 0.02), ("oxygen", 0.75)):
        ap.add_argument(f"--{k}", type=float, default=d)
    ap.add_argument("--subdivide", type=int, default=2,
                    help="Loop subdivision steps for the head (default 2: 16x the "
                         "triangles, for a smooth silhouette)")
    ap.add_argument("--albedo-map", type=pathlib.Path, default=None,
                    help="colour map of the head (the scan's Map-COL.jpg): the skin's "
                         "boundary layer then varies with it, via build/skin_maps")
    ap.add_argument("--skin-maps", type=pathlib.Path, default=HERE / "build/skin_maps")
    ap.add_argument("--map-size", type=int, default=512,
                    help="resample the colour map to this square size (0: keep)")
    ap.add_argument("--blood-pct", type=float, default=1.0,
                    help="colour map: the medium's blood is this percentile of the "
                         "texels' fitted blood (skin_maps --blood-pct)")
    ap.add_argument("--no-detail", action="store_true",
                    help="colour map: the square-root split at every texel, without "
                         "skin_maps --texel-mm (fine detail then loses contrast)")
    ap.add_argument("--map-scale", type=float, default=1.0,
                    help="multiply the map's linear colour (a photo's exposure)")
    ap.add_argument("--flat", action="store_true",
                    help="write no vertex normals (vn): shade with face normals")
    ap.add_argument("--backlit", action="store_true",
                    help="put the torch behind the right ear, on the line from the "
                         "camera through it, instead of in front of the face")
    ap.add_argument("--front-camera", action="store_true",
                    help="camera straight in front of the bust (on +Z, 1.2 m), "
                         "framing all of it")
    ap.add_argument("--torch-power", type=float, default=1.0,
                    help="multiplies the torch radiance (default 1)")
    ap.add_argument("--ambient", type=float, default=0.0,
                    help="constant sky radiance relative to the torch at 560 nm "
                         "(default 0: the torch only)")
    args = ap.parse_args()
    if (args.check_map or args.check_map_const) and (
            args.check or args.check_exact or args.albedo_map):
        ap.error("--check-map/--check-map-const cannot be combined with --check, "
                 "--check-exact or --albedo-map")
    if args.check_map and args.check_map_const:
        ap.error("--check-map and --check-map-const are separate scenes")
    out = args.out
    out.mkdir(parents=True, exist_ok=True)
    header = "# spectral skin scene (generated by make_skin_scene.py)\n"

    if args.check_map_const:
        # one slab whose top face spans the whole constant map, so lookups
        # cross every texel edge; the inline slab carries the colour's layer
        mapped_dir, inline_dir = out / "const_mapped", out / "const_inline"
        for d in (mapped_dir, inline_dir):
            d.mkdir(parents=True, exist_ok=True)
        inline_keys = ("sss_boundary_transmittance_spectral ",
                       "sss_boundary_reflectance_spectral ")
        rgb = CHECK_MAP_PALETTE[0]
        with tempfile.TemporaryDirectory() as td:
            td = pathlib.Path(td)
            ppm = td / "map.ppm"
            ppm.write_bytes(b"P6\n8 8\n255\n" + bytes(rgb) * 64)
            lines = run_skin_maps(args, ppm, mapped_dir).strip().splitlines()
            cppm = td / "one.ppm"
            cppm.write_bytes(b"P6\n1 1\n255\n" + bytes(rgb))
            cout = td / "one"
            cout.mkdir()
            clines = run_skin_maps(args, cppm, cout, inline=True).strip().splitlines()
        map_keys = ("map_sss_boundary_transmittance_spectral ",
                    "map_sss_boundary_reflectance_spectral ")
        shared = [l for l in lines if not l.startswith(map_keys) and
                  not l.startswith(inline_keys) and not l.startswith("# ")]
        mtl_mapped = ["newmtl skin"] + [
            l for l in lines if not l.startswith(inline_keys) and not l.startswith("# ")] + [""]
        mtl_inline = ["newmtl skin"] + shared + [
            l for l in clines if l.startswith(inline_keys)] + [""]
        cam = "eye 0 0.5 0\ntarget 0 0 0\nup 0 0 -1\nfov 8\n"
        env = "env_constant 380 400 1 1\n"
        h = CHECK_MAP_HALF
        lo, hi = (-h, -0.4, -h), (h, 0.0, h)
        span = lambda p: ((p[0] + h) / (2 * h), 1.0 - (p[2] + h) / (2 * h))
        obj_mapped, obj_inline = Obj(), Obj()
        obj_mapped.box("skin", lo, hi, uv=span)
        obj_inline.box("skin", lo, hi, uv=span)
        write_scene(mapped_dir, obj_mapped, mtl_mapped, cam, env, header,
                    " (constant map check, mapped)")
        write_scene(inline_dir, obj_inline, mtl_inline, cam, env, header,
                    " (constant map check, inline)")
        return

    if args.check_map:
        mapped_dir, inline_dir = out / "mapped", out / "inline"
        uv_mapped_dir, uv_inline_dir = out / "uv_mapped", out / "uv_inline"
        for d in (mapped_dir, inline_dir, uv_mapped_dir, uv_inline_dir):
            d.mkdir(parents=True, exist_ok=True)
        map_keys = ("map_sss_boundary_transmittance_spectral ",
                    "map_sss_boundary_reflectance_spectral ")
        inline_keys = ("sss_boundary_transmittance_spectral ",
                       "sss_boundary_reflectance_spectral ")
        with tempfile.TemporaryDirectory() as td:
            td = pathlib.Path(td)
            ppm = td / "map.ppm"
            ppm.write_bytes(check_map_ppm())
            lines = run_skin_maps(args, ppm, mapped_dir).strip().splitlines()
            print("\n".join(l[2:] for l in lines if l.startswith("# ")))
            shared = [l for l in lines if not l.startswith(map_keys) and
                      not l.startswith(inline_keys) and not l.startswith("# ")]
            mtl_mapped = ["newmtl skin"] + [
                l for l in lines if not l.startswith(inline_keys)] + [""]
            boundary = {}
            for i, rgb in enumerate(CHECK_MAP_PALETTE):
                cppm = td / f"palette_{i}.ppm"
                cppm.write_bytes(b"P6\n1 1\n255\n" + bytes(rgb))
                cout = td / f"out_{i}"
                cout.mkdir()
                clines = run_skin_maps(args, cppm, cout, inline=True).splitlines()
                boundary[i] = [l for l in clines if l.startswith(inline_keys)]
        cam = "eye 0 0.5 0\ntarget 0 0 0\nup 0 0 -1\nfov 8\n"
        env = "env_constant 380 400 1 1\n"
        # four slabs with constant UVs sampling four distinct map texels
        mtl_inline = []
        for i in sorted({check_map_index(tx, ty) for tx, ty, _, _ in CHECK_MAP_REGIONS}):
            mtl_inline += [f"newmtl skin_{i}"] + shared + boundary[i] + [""]
        obj_mapped, obj_inline = Obj(), Obj()
        for tx, ty, cx, cz in CHECK_MAP_REGIONS:
            lo = (cx - 0.015, -0.4, cz - 0.015)
            hi = (cx + 0.015, 0.0, cz + 0.015)
            uv = ((tx + 0.5) / 8.0, 1.0 - (ty + 0.5) / 8.0)
            obj_mapped.box("skin", lo, hi, uv=uv)
            obj_inline.box(f"skin_{check_map_index(tx, ty)}", lo, hi, uv=uv)
        write_scene(mapped_dir, obj_mapped, mtl_mapped, cam, env, header,
                    " (mapped boundary check, mapped)")
        write_scene(inline_dir, obj_inline, mtl_inline, cam, env, header,
                    " (mapped boundary check, inline)")
        # diffuse quad: one face spans all 8x8 texels through interpolated UVs
        mtl_uv_inline = []
        for i in range(len(CHECK_MAP_PALETTE)):
            bt = next(l for l in boundary[i]
                      if l.startswith("sss_boundary_transmittance_spectral "))
            mtl_uv_inline += ["newmtl skin_%d" % i, "Kd 0.5 0.5 0.5",
                              "Kd_spectral " + bt[len("sss_boundary_transmittance_spectral "):],
                              ""]
        h = CHECK_MAP_HALF
        obj_uv_mapped, obj_uv_inline = Obj(), Obj()
        obj_uv_mapped.quad("skin", (-h, 0, -h), (-h, 0, h), (h, 0, h), (h, 0, -h),
                           uvs=[(0, 1), (0, 0), (1, 0), (1, 1)])
        step = 2.0 * h / 8.0
        for y in range(8):
            z0, z1 = -h + y * step, -h + (y + 1) * step
            for x in range(8):
                x0, x1 = -h + x * step, -h + (x + 1) * step
                obj_uv_inline.quad(f"skin_{check_map_index(x, y)}",
                                   (x0, 0, z0), (x0, 0, z1), (x1, 0, z1), (x1, 0, z0))
        mtl_uv_mapped = ["newmtl skin", "Kd 0.5 0.5 0.5",
                         "map_Kd_spectral skin_bt.exr", ""]
        shutil.copy2(mapped_dir / "skin_bt.exr", uv_mapped_dir / "skin_bt.exr")
        write_scene(uv_mapped_dir, obj_uv_mapped, mtl_uv_mapped, cam, env, header,
                    " (mapped boundary check, uv mapped)")
        write_scene(uv_inline_dir, obj_uv_inline, mtl_uv_inline, cam, env, header,
                    " (mapped boundary check, uv inline)")
        return

    skin = subprocess.run(
        [str(args.skin_mtl)] + [a for k in ("melanin", "eumelanin", "epidermis", "blood",
                                            "oxygen")
                                for a in (f"--{k}", str(getattr(args, k)))],
        check=True, capture_output=True, text=True).stdout
    mtl = ["newmtl skin"] + skin.strip().splitlines() + [""]
    if args.albedo_map and not args.check and not args.check_exact:
        # per-texel boundary layer from the scan's colour map (skin_maps.c);
        # the medium is skin_maps's homogeneous dermis
        from PIL import Image  # only needed for the map
        im = Image.open(args.albedo_map).convert("RGB")
        if args.map_size:
            im = im.resize((args.map_size, args.map_size), Image.LANCZOS)
        im.save(out / "skin_albedo.ppm")
        px = im.tobytes()
        r, g, b = (sum(px[c::3]) / (255.0 * (len(px) // 3)) for c in range(3))
        maps = subprocess.run(
            [str(args.skin_maps), str(out / "skin_albedo.ppm"), str(out)] +
            [a for k in ("eumelanin", "epidermis", "oxygen")
             for a in (f"--{k}", str(getattr(args, k)))] +
            ["--scale", str(args.map_scale), "--blood-pct", str(args.blood_pct)] +
            ([] if args.no_detail else
             ["--texel-mm", str(texel_mm(args.head, args.head_height, im.size[0]))]),
            check=True, capture_output=True, text=True).stdout
        (out / "skin_albedo.ppm").unlink()
        lines = maps.strip().splitlines()
        print("\n".join(l[2:] for l in lines if l.startswith("# ")))
        mtl = (["newmtl skin", f"Kd {fmt(r)} {fmt(g)} {fmt(b)}"] + lines + [""])
    if args.check_furnace is not None:
        mtl = ["newmtl skin", "Kd_spectral 380 400 1 1", "Ni 1.4",
               f"Pr {fmt(args.check_furnace)}",
               "sss_sigma_a_spectral 380 400 0 0",
               "sss_sigma_s_spectral 380 400 500 500", ""]
        obj = Obj()
        obj.box("skin", (-0.01, -0.02, -0.01), (0.01, 0.0, 0.01))
        write_scene(out, obj, mtl, "eye 0 0.5 0\ntarget 0 0 0\nup 0 0 -1\nfov 1.6\n",
                    "env_constant 380 400 1 1\n", header, " (furnace)")
        return
    if args.check_rough is not None:
        mtl = ["newmtl skin", "Kd_spectral 380 400 0 0", "Ni 1.4",
               f"Pr {fmt(args.check_rough)}",
               "sss_sigma_a_spectral 380 400 2000 2000",
               "sss_sigma_s_spectral 380 400 0 0", ""]
        args.check = True
    if args.check_exact:
        st = 2000.0  # m^-1
        al = [0.5 + 0.495 * k / 80.0 for k in range(81)]
        mtl = ["newmtl skin", "Kd 0.5 0.5 0.5", "Ni 1",
               "sss_sigma_a_spectral " + spectrum([st * (1 - a) for a in al]),
               "sss_sigma_s_spectral " + spectrum([st * a for a in al]), ""]
        args.check = True
    obj = Obj()

    if args.check:
        obj.box("skin", (-0.2, -0.4, -0.2), (0.2, 0.0, 0.2))
        cam = "eye 0 0.5 0\ntarget 0 0 0\nup 0 0 -1\nfov 8\n"
        env = "env_constant 380 400 1 1\n"
    else:
        pos, uv, idx = read_glb(args.head)
        lo = [min(p[k] for p in pos) for k in range(3)]
        hi = [max(p[k] for p in pos) for k in range(3)]
        s = args.head_height / (hi[1] - lo[1])
        c = [(lo[k] + hi[k]) / 2 for k in range(3)]
        verts = [((p[0] - c[0]) * s, (p[1] - c[1]) * s, (p[2] - c[2]) * s) for p in pos]
        tris = [tuple(idx[q:q + 3]) for q in range(0, len(idx), 3)]
        # glTF puts v = 0 at the top of the image, but this scan's texcoords
        # already follow the OBJ convention (v = 0 at the bottom row of
        # Map-COL.jpg): flipping them put the brows on the neck and the lips
        # on the chin
        cuv = [tuple((uv[i][0], uv[i][1]) for i in t) for t in tris] if uv else None
        verts, tris = weld(verts, tris)  # UVs stay per corner (cuv)
        for _ in range(args.subdivide):
            verts, tris = loop_subdivide(verts, tris)
            if cuv:
                cuv = subdivide_corner_uvs(cuv)
        obj.tri_mesh("skin", verts, None, tris,
                     None if args.flat else vertex_normals(verts, tris), corner_uvs=cuv)
        header += ("# head: \"Infinite\" 3D head scan by Lee Perry-Smith, CC BY 3.0,\n"
                   "# based on a work at www.triplegangers.com (via three.js)\n")
        h2 = args.head_height / 2
        # the right ear: the vertex of largest x in the upper half (the head;
        # the scan faces +Z, its right ear is at +X)
        ear = max((v for v in verts if v[1] > 0.0), key=lambda v: v[0])
        # dark room: the bust stands on the floor, a wall behind it
        g = 3.0
        obj.quad("room", (-g, -h2, g), (g, -h2, g), (g, -h2, -g), (-g, -h2, -g))
        obj.quad("room", (-g, -h2, -0.6), (g, -h2, -0.6), (g, g, -0.6), (-g, g, -0.6))
        mtl += ["newmtl room", "Kd 0.05 0.05 0.05", "Kd_spectral 380 400 0.05 0.05", ""]
        r = 0.015  # torch: a 3 cm square emitter
        unit = lambda a: [x / math.sqrt(sum(y * y for y in a)) for x in a]
        if args.backlit:
            # camera in front of the head and to its right, at ear height; the
            # torch 12 cm behind the ear on the line from the camera through
            # it, aimed back along that line: the camera sees the light that
            # crosses the ear
            eye = (ear[0] + 0.30, ear[1] + 0.03, ear[2] + 0.42)
            target = (ear[0] - 0.08, ear[1] - 0.02, ear[2] + 0.02)
            look = unit([ear[k] - eye[k] for k in range(3)])
            tx, ty, tz = (ear[k] + 0.12 * look[k] for k in range(3))
            d = [-x for x in look]
        else:
            # a torch held 35 cm from the face, to its right and a little
            # above, aimed at the cheek; the camera in front and to the left
            nose = max(verts, key=lambda v: v[2])
            aim = (nose[0] + 0.03, nose[1] + 0.01, nose[2] - 0.06)
            tx, ty, tz = aim[0] + 0.27, aim[1] + 0.10, aim[2] + 0.20
            d = unit([aim[0] - tx, aim[1] - ty, aim[2] - tz])
            eye = (nose[0] - 0.24, nose[1] + 0.03, nose[2] + 0.46)
            target = (nose[0] + 0.01, nose[1] - 0.01, nose[2] - 0.10)
        dl = math.sqrt(sum(x * x for x in d))
        d = [x / dl for x in d]
        a = [0.0, 1.0, 0.0]
        u = [d[1] * a[2] - d[2] * a[1], d[2] * a[0] - d[0] * a[2], d[0] * a[1] - d[1] * a[0]]
        ul = math.sqrt(sum(x * x for x in u))
        u = [x / ul for x in u]
        v = [d[1] * u[2] - d[2] * u[1], d[2] * u[0] - d[0] * u[2], d[0] * u[1] - d[1] * u[0]]
        P = lambda su, sv: tuple(p + r * (su * uu + sv * vv) for p, uu, vv in
                                 zip((tx, ty, tz), u, v))
        # corners counter-clockwise seen from the head: the normal (the
        # emitting side) points along d, at the head
        obj.quad("torch", P(-1, -1), P(1, -1), P(1, 1), P(-1, 1))
        if args.roughness > 0:
            # rough outer reflection (GGX alpha = Pr^2): light-sampled, so a
            # small torch seen in the skin's sheen after a diffuse bounce is
            # no longer a firefly
            mtl.insert(mtl.index("newmtl skin") + 1, f"Pr {fmt(args.roughness)}")
        ke = illuminant_a()
        mtl += ["newmtl torch", "Kd 0 0 0", "Ke 1 0.75 0.45", "Ke_spectral " + spectrum(ke),
                f"Ke_spectral_scale {fmt(2000.0 * args.torch_power)}", ""]
        cam = (f"eye {' '.join(fmt(x) for x in eye)}\n"
               f"target {' '.join(fmt(x) for x in target)}\n"
               "up 0 1 0\nfov 34\n")
        if args.front_camera:
            fov = 2.0 * math.degrees(math.atan(0.6 * args.head_height / 1.2))
            cam = f"eye 0 0 1.2\ntarget 0 0 0\nup 0 1 0\nfov {fmt(fov)}\n"
        env = (f"env_constant 380 400 {fmt(2000.0 * args.ambient)} "
               f"{fmt(2000.0 * args.ambient)}\n") if args.ambient > 0 else ""

    write_scene(out, obj, mtl, cam, env, header,
                " (check slab)" if args.check else "")


if __name__ == "__main__":
    main()
