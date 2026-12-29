#!/usr/bin/env python3
"""Nested glass in spectral_pt, against results known without a second renderer.

Under a constant sky: nested clear spheres return the sky; a sphere inside glass
of its own index changes nothing; flat layers seen head on reflect the sum of
the reflection series; a camera inside a glass sphere sees n^2 times the sky;
clear ice in coloured water absorbs as that much less water; and water that
overlaps into glass of higher priority is not there. Under a lamp with caustics,
crossing meshes of one priority are reported and others are not; a hidden
surface changes nothing and a camera in a water tank sees what camera
paths alone see; a lamp inside glass lights the floor as camera paths say, a camera in tinted
glass sees through what it should, a sun outside lights a room in glass, and a lamp is
seen through one face at (1 - R) / n^2; and what a render leaves out it says.

usage: check_nested.py --bin build/spectral_pt --out DIR [--backend cpu]
"""
import argparse
import cmath
import math
import pathlib
import subprocess
import sys

from check_thin_film import quad, sphere
from spectral_exr import read


def ball(mtl, r):
    out = []
    for line in sphere(64, 128).split("\n"):
        if line.startswith("v "):
            line = "v " + " ".join(f"{r * float(x):.6f}" for x in line.split()[1:])
        if line.startswith("f "):  # relative to the end, so that meshes can be joined
            line = "f " + " ".join("%d//%d" % ((int(t.split("/")[0]) - 1 - 65 * 128,) * 2) for t in line.split()[1:])
        out.append(line.replace("usemtl m", f"usemtl {mtl}"))
    return "\n".join(out)


def raised(mesh, by):
    return "\n".join("v {} {:.6f} {}".format(t[1], float(t[2]) + by, t[3]) if t[:1] == ["v"] else " ".join(t)
                     for t in (line.split() for line in mesh.split("\n")))


def shifted(mesh, by):
    return "\n".join("v {:.6f} {} {}".format(float(t[1]) + by, t[2], t[3]) if t[:1] == ["v"] else " ".join(t)
                     for t in (line.split() for line in mesh.split("\n")))


def box(mtl, half, depth, z=0.0):
    """A closed box about (0, 0, z), normals out, faces toward +-z."""
    v = [(half * (1 if i & 1 else -1), half * (1 if i & 2 else -1), z + depth * (1 if i & 4 else -1)) for i in range(8)]
    f = [(1, 3, 4, 2), (5, 6, 8, 7), (1, 2, 6, 5), (3, 7, 8, 4), (1, 5, 7, 3), (2, 4, 8, 6)]
    return f"usemtl {mtl}\n" + "".join("v %g %g %g\n" % p for p in v) + "".join(
        "f %d %d %d\nf %d %d %d\n" % (a - 9, b - 9, c - 9, a - 9, c - 9, d - 9) for a, b, c, d in f)


def glass(name, ior, extra=""):
    return f"newmtl {name}\nlb_transmission 1\nlb_roughness 0\nlb_ior {ior}\n{extra}"


BLACK = "newmtl black\nKd 0 0 0\nlb_specular 0\n"


def render(a, name, mesh, mtl, fov=35, spp=64, eye="0 0 4", target="0 0 0"):
    d = a.out
    (d / f"{name}.mtl").write_text(mtl)
    (d / f"{name}.obj").write_text(f"mtllib {name}.mtl\n{mesh}\n")
    (d / f"{name}.cam").write_text(f"eye {eye}\ntarget {target}\nup 0 1 0\nfov {fov}\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")
    subprocess.run([str(a.bin), str(d / f"{name}.obj"), "--cam", str(d / f"{name}.cam"), "--env", str(d / "s.env"),
                    "--w", "64", "--h", "64", "--spp", str(spp), "--depth", "1024", "--backend", a.backend,
                    "--out", str(d / name)], check=True, capture_output=True)
    w, h, rows = read(d / f"{name}.exr")
    return sum(sum(sum(r[j]) for r in rows) for j in range(len(rows[0]))) / (w * h * len(rows[0]))


def lit(a, name, mesh, mtl, eye, target, caustics, spp, room=True, env=None):
    """A matte floor under a lamp (if room); the mean of the image."""
    d = a.out
    floor = "usemtl floor\nv -3 -1.05 -3\nv -3 -1.05 3\nv 3 -1.05 3\nv 3 -1.05 -3\nf -4 -3 -2\nf -4 -2 -1\n"
    lamp = "usemtl lamp\nv -0.7 3 -0.7\nv 0.7 3 -0.7\nv 0.7 3 0.7\nv -0.7 3 0.7\nf -4 -3 -2\nf -4 -2 -1\n"
    mtl += "newmtl floor\nKd 0.7 0.7 0.7\nlb_specular 0\nnewmtl lamp\nKd 0 0 0\nKe 6 6 6\n"
    (d / f"{name}.mtl").write_text(mtl)
    (d / f"{name}.obj").write_text(f"mtllib {name}.mtl\n{floor + lamp if room else ''}{mesh}\n")
    (d / f"{name}.cam").write_text(f"eye {eye}\ntarget {target}\nup 0 1 0\nfov 40\n")
    done = subprocess.run([str(a.bin), str(d / f"{name}.obj"), "--cam", str(d / f"{name}.cam"), "--w", "32", "--h", "24",
                    "--spp", str(spp), "--depth", "24", "--caustics", str(caustics), "--backend", a.backend,
                    "--out", str(d / name)] + (["--env", str(env)] if env else []), check=True, capture_output=True, text=True)
    a.log = done.stderr
    w, h, rows = read(d / f"{name}.exr")
    return sum(sum(sum(r[j]) for r in rows) for j in range(len(rows[0]))) / (w * h * len(rows[0]))


def graph_tint(a, name, mesh, varying, eye, target, caustics, spp, window=False):
    """lit() with materials from MaterialX: "g" is glass tinted by a constant, or by a graph that
    uses the texture coordinates and comes to the same colour; "h" is a paler one, likewise."""
    d = a.out
    floor = "o floor\nv -3 -1.05 -3\nv -3 -1.05 3\nv 3 -1.05 3\nv 3 -1.05 -3\nf -4 -3 -2\nf -4 -2 -1\n"
    colour = '<input name="transmission_color" type="color3" value="0.25, 0.5, 0.75"/>'
    nodes = ""
    if varying:
        nodes = ('<texcoord name="st" type="vector2"/>'
                 '<dotproduct name="none" type="float"><input name="in1" type="vector2" nodename="st"/>'
                 '<input name="in2" type="vector2" value="0, 0"/></dotproduct>'
                 '<add name="one" type="float"><input name="in1" type="float" nodename="none"/><input name="in2" type="float" value="1"/></add>'
                 '<multiply name="tint" type="color3"><input name="in1" type="color3" value="0.25, 0.5, 0.75"/>'
                 '<input name="in2" type="float" nodename="one"/></multiply>')
        colour = '<input name="transmission_color" type="color3" nodename="tint"/>'
    if window: # clear above y = 1.4 and near opaque below, or clear everywhere
        colour, nodes = '<input name="transmission_color" type="color3" value="1, 1, 1"/>', ""
        if varying:
            nodes = ('<position name="p" type="vector3"><input name="space" type="string" value="object"/></position>'
                     '<dotproduct name="y" type="float"><input name="in1" type="vector3" nodename="p"/>'
                     '<input name="in2" type="vector3" value="0, 1, 0"/></dotproduct>'
                     '<ifgreater name="tint" type="color3"><input name="value1" type="float" nodename="y"/>'
                     '<input name="value2" type="float" value="1.4"/><input name="in1" type="color3" value="1, 1, 1"/>'
                     '<input name="in2" type="color3" value="0.001, 0.001, 0.001"/></ifgreater>')
            colour = '<input name="transmission_color" type="color3" nodename="tint"/>'
    pale = '<input name="transmission_color" type="color3" value="0.8, 0.8, 0.8"/>'
    if varying and not window:
        nodes += ('<multiply name="paler" type="color3"><input name="in1" type="color3" value="0.8, 0.8, 0.8"/>'
                  '<input name="in2" type="float" nodename="one"/></multiply>')
        pale = '<input name="transmission_color" type="color3" nodename="paler"/>'
    def surface(m, inputs):
        return (f'<open_pbr_surface name="s_{m}" type="surfaceshader">{inputs}</open_pbr_surface>'
                f'<surfacematerial name="mat_{m}" type="material"><input name="surfaceshader" type="surfaceshader" nodename="s_{m}"/></surfacematerial>')
    f = lambda n, v: f'<input name="{n}" type="float" value="{v}"/>'
    c = lambda n, v: f'<input name="{n}" type="color3" value="{v}"/>'
    (d / f"{name}.mtlx").write_text('<?xml version="1.0"?>\n<materialx version="1.39">' + nodes
        + surface("g", f("transmission_weight", 1) + f("specular_roughness", 0) + f("transmission_depth", 0.01 if window else 1) + colour)
        + surface("h", f("transmission_weight", 1) + f("specular_roughness", 0) + f("transmission_depth", 1) + pale)
        + surface("floor", c("base_color", "0.7, 0.7, 0.7") + f("specular_weight", 0))
        + surface("lamp", c("base_color", "0, 0, 0") + f("specular_weight", 0) + f("emission_luminance", 6))
        + '<look name="l">' + "".join(f'<materialassign name="as_{m}" geom="{m}" material="mat_{m}"/>' for m in ("g", "h", "floor", "lamp"))
        + "</look></materialx>\n")
    (d / f"{name}.obj").write_text(floor + mesh.replace("usemtl ", "o ") + "\n")
    (d / f"{name}.cam").write_text(f"eye {eye}\ntarget {target}\nup 0 1 0\nfov 40\n")
    subprocess.run([str(a.bin), str(d / f"{name}.obj"), "--mtlx", str(d / f"{name}.mtlx"), "--cam", str(d / f"{name}.cam"),
                    "--w", "32", "--h", "24", "--spp", str(spp), "--depth", "24", "--caustics", str(caustics),
                    "--backend", a.backend, "--out", str(d / name)], check=True, capture_output=True)
    w, h, rows = read(d / f"{name}.exr")
    return sum(sum(sum(r[j]) for r in rows) for j in range(len(rows[0]))) / (w * h * len(rows[0]))


def stack(indices):
    """Reflectance head on of the interfaces between these media, incoherently added."""
    r = 0.0
    for a, b in reversed(list(zip(indices, indices[1:]))):
        top = ((a - b) / (a + b)) ** 2
        r = top + (1 - top) ** 2 * r / (1 - top * r)
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--quick", action="store_true", help="leave out the three long renders, for CI")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    good = True

    def check(name, got, want, limit):
        nonlocal good
        off = got / want - 1
        print(f"    {name:8} {got:.5f}, expected {want:.5f}: {100 * off:+.3f} % (limit {100 * limit:g} %)")
        good &= abs(off) < limit

    sky = render(a, "sky", quad("black", 10, 0.001), BLACK)
    mtl = glass("g", 1.5) + glass("w", 1.33) + glass("air", 1.0)
    check("furnace", render(a, "furnace", ball("g", 1) + "\n" + ball("w", 0.7) + "\n" + ball("air", 0.3), mtl), sky, 3e-3)
    alone = render(a, "alone", ball("g", 1), glass("g", 1.5))
    check("matched", render(a, "matched", ball("g", 1) + "\n" + ball("h", 0.6), glass("g", 1.5) + glass("h", 1.5)),
          alone, 2e-3)
    if not a.quick:
        mesh = box("g", 1, 0.3) + box("w", 0.9, 0.2) + quad("black", -0.5, 3)
        check("layers", render(a, "layers", mesh, mtl + BLACK, fov=3, spp=4096), sky * stack([1, 1.5, 1.33, 1.5, 1]), 1e-2)
    check("inside", render(a, "inside", ball("g", 1), glass("g", 1.5), eye="0 0 0", target="0 0 -1"), 2.25 * sky, 5e-3)

    if not a.quick:
        tint = "lb_transmission_color 0.3 0.8 0.5\nlb_transmission_depth 1\n"
        water = glass("w", 1.33, tint) + glass("ice", 1.33)
        thick = render(a, "ice", box("w", 1, 0.5) + box("ice", 0.9, 0.2), water, fov=3, spp=1024)
        thin = render(a, "less", box("w", 1, 0.3), water, fov=3, spp=1024)
        check("ice", thick, thin, 5e-3)
    if not a.quick:
        # water overlapping into glass: where both are, the glass of higher priority is
        over = box("g", 1, 0.2, 0.2) + box("w", 0.9, 0.25, -0.15) + quad("black", -0.6, 3)
        mtl = glass("g", 1.5, "lb_priority 1\n") + glass("w", 1.33) + BLACK
        check("overlap", render(a, "overlap", over, mtl, fov=3, spp=4096), sky * stack([1, 1.5, 1.33, 1]), 1e-2)
    # caustics: the particles keep the media too, and a hidden surface changes nothing for them
    rough = lambda name, ior: glass(name, ior).replace("lb_roughness 0\n", "lb_roughness 0.15\n")
    look = ("0 1.2 4.5", "0 -0.6 0")
    one = lit(a, "one", ball("g", 1), rough("g", 1.5), *look, 8, 128)
    check("through", lit(a, "through", ball("g", 1) + "\n" + ball("h", 0.7), rough("g", 1.5) + rough("h", 1.5),
                         *look, 8, 128), one, 4e-2)
    tank = (box("w", 2, 2), rough("w", 1.33), "0 0.5 1.6", "0 -1 -0.3")
    check("tank", lit(a, "tank_lt", *tank, 8, 128), lit(a, "tank_pt", *tank, 0, 1024), 4e-2)
    # a lamp inside glass, above the frame: the floor is lit through the glass alone, so by particles.
    # Camera paths are the reference.
    bulb = ("usemtl glow\nv -0.15 0.9 -0.15\nv 0.15 0.9 -0.15\nv 0.15 0.9 0.15\nv -0.15 0.9 0.15\n"
            "f -4 -3 -2\nf -4 -2 -1\n")
    housing = (bulb + raised(ball("g", 0.5), 1.0), rough("g", 1.5) + "newmtl glow\nKd 0 0 0\nKe 100 100 100\n",
               "0 0 3.5", "0 -1.05 0.8")
    check("bulb", lit(a, "bulb_lt", *housing, 16, 256), lit(a, "bulb_pt", *housing, 0, 4096), 4e-2)
    tinted = housing[1].replace("newmtl glow", "lb_transmission_color 0.3 0.8 0.5\nlb_transmission_depth 0.5\nnewmtl glow")
    check("tinted", lit(a, "tint_lt", housing[0], tinted, *housing[2:], 16, 256),
          lit(a, "tint_pt", housing[0], tinted, *housing[2:], 0, 4096), 4e-2)
    # a clear flat bead of the same index well under the lamp, inside the tinted glass: particles meet it before
    # any surface of the tinted one, and have to know its colour from the start
    dark = tinted.replace("lb_transmission_depth 0.5", "lb_transmission_depth 0.2")
    flat = "\n".join("v {} {:.6f} {}".format(t[1], 0.15 * float(t[2]) + 0.66, t[3]) if t[:1] == ["v"] else " ".join(t)
                     for t in (line.split() for line in ball("h", 0.34).split("\n")))
    bead = (flat + "\n" + housing[0], dark + rough("h", 1.5), *housing[2:])
    check("bead", lit(a, "bead_lt", *bead, 16, 256), lit(a, "bead_pt", *bead, 0, 4096), 4e-2)
    # the camera and a lamp in the same tinted glass: one unit of it halves the lamp at distance one
    near = ("usemtl glow\nv -0.5 -0.5 0\nv 0.5 -0.5 0\nv 0.5 0.5 0\nv -0.5 0.5 0\nf -4 -3 -2\nf -4 -2 -1\n"
            + box("g", 2, 2))
    ke1 = "newmtl glow\nKd 0 0 0\nKe 6 6 6\n"
    half = "lb_transmission_color 0.5 0.5 0.5\nlb_transmission_depth 1\n"
    through = lambda name, extra: render(a, name, near, glass("g", 1.5, extra) + ke1, fov=3, spp=256, eye="0 0 1")
    check("immersed", through("in_tint", half), 0.5 * through("in_clear", ""), 1e-2)
    # the sun is outside all glass: it enters a closed box with the camera and the floor in it
    (a.out / "sun.env").write_text("sun_constant 380 400 8 8\nsun_dir 0.3 1 0.2\nsun_half_angle 0.3\n")
    room = ("usemtl white\nv -1.5 -1 -1.5\nv -1.5 -1 1.5\nv 1.5 -1 1.5\nv 1.5 -1 -1.5\nf -4 -3 -2\nf -4 -2 -1\n"
            + box("g", 2, 2))
    sunny = (room, glass("g", 1.5, "lb_transmission_color 0.6 0.8 0.7\nlb_transmission_depth 2\n")
             + "newmtl white\nKd 0.7 0.7 0.7\nlb_specular 0\n", "0 0.5 1.6", "0 -1 -0.3")
    sun = dict(room=False, env=a.out / "sun.env")
    # (256 particles per pixel give a spread of about 0.5 % here)
    check("sunlit", lit(a, "sun_lt", *sunny, 256, 256, **sun), lit(a, "sun_pt", *sunny, 0, 4096, **sun), 4e-2)

    # a tint that varies over the glass, here to the same colour everywhere, absorbs as a plain one:
    # "within" from the estimate alone, "out" corrected to the exact colour at the surface
    lamp = "o lamp\nv -0.3 0.2 -0.3\nv -0.3 0.2 0.3\nv 0.3 0.2 0.3\nv 0.3 0.2 -0.3\nf -4 -1 -2\nf -4 -2 -3\n"
    lamp = lamp.replace("f -4 -1 -2\nf -4 -2 -3", "f -4 -3 -2\nf -4 -2 -1")
    above = "o lamp\nv -0.7 3 -0.7\nv 0.7 3 -0.7\nv 0.7 3 0.7\nv -0.7 3 0.7\nf -4 -3 -2\nf -4 -2 -1\n"
    for name, mesh, eye, target in (("within", box("g", 2, 2) + lamp, "0 0.5 1.6", "0 -0.5 0"),
                                    ("out", box("g", 1.5, 1.5) + above, "0 0 1.2", "0 2 0")):
        for caustics in (0, 16):
            got = [graph_tint(a, "tint", mesh, v, eye, target, caustics, 256) for v in (False, True)]
            check(f"{name} {caustics}", got[1], got[0], 5e-3)

    # out through a clear patch of glass that is near opaque elsewhere: the mean must not be applied
    got = [graph_tint(a, "window", box("g", 1.5, 1.5) + above, v, "0 -1 0.2", "0 3 0", 0, 64, window=True) for v in (False, True)]
    check("window", got[1], got[0], 5e-3)

    # inside two that overlap: leaving the one that is not on top absorbs no more than the top does
    two = shifted(box("g", 1, 1), -0.5) + "\n" + shifted(box("h", 1, 0.9), 0.5)
    side = "o lamp\nv -4 -1 -1\nv -4 1 -1\nv -4 1 1\nv -4 -1 1\nf -4 -3 -2\nf -4 -2 -1\n"
    for caustics in (0, 16):
        got = [graph_tint(a, "two", two + "\n" + side, v, "0 0 0", "-1 0 0", caustics, 512) for v in (False, True)]
        check(f"two {caustics}", got[1], got[0], 5e-3)

    # thick glass that is not closed with the normals out is reported; a hollow is not
    def reverse(mesh):
        return "\n".join(" ".join(["f"] + l.split()[:0:-1]) if l.startswith("f ") else l for l in mesh.split("\n"))
    box1 = box("g", 0.5, 0.5)
    for name, mesh, want in (("closed", box1, ""), ("ball", ball("g", 0.5), ""),
                             ("cavity", box1 + reverse(box("g", 0.2, 0.2)), ""),
                             ("pane", "usemtl g\nv -1 0 -1\nv -1 0 1\nv 1 0 1\nf -3 -2 -1\n", "not a closed"),
                             ("inverted", reverse(box1), "inside out"),
                             ("one of two", box1 + reverse(box("g", 0.2, 0.2, z=2.0)), "inside out")):
        lit(a, "mesh", mesh, glass("g", 1.5), "0 0.5 4", "0 0 0", 0, 1)
        said = [w for w in ("not a closed", "inside out") if w in a.log]
        ok = said == ([want] if want else [])
        good &= ok
        print(f"mesh {name:12} warns {said or 'nothing'}: {'ok' if ok else 'FAIL'}")
    # head on, a lamp under one face of glass is (1 - R) / n^2 of the bare lamp
    glow = "usemtl glow\nv -3 -3 0\nv 3 -3 0\nv 3 3 0\nv -3 3 0\nf -4 -3 -2\nf -4 -2 -1\n"  # fills the frame
    seen = ("0 0 4", "0 0 0", 0, 4096, False)
    ke = "newmtl glow\nKd 0 0 0\nKe 6 6 6\n"
    check("lamp", lit(a, "under", glow + box("g", 4, 0.5), glass("g", 1.5) + ke, *seen),
          lit(a, "bare", glow, ke, *seen) * 0.96 / 2.25, 5e-3)
    # what is left out is said
    deep = "\n".join(ball(f"m{k}", 1 - 0.15 * k) for k in range(5))
    lit(a, "deep", deep, "".join(rough(f"m{k}", 1.5 + 0.01 * k) for k in range(5)), *look, 0, 4)
    said = "more than" in a.log
    print(f"    deep     five nested media {'reported' if said else 'NOT reported'}")
    good &= said
    # Check a matched film and a glass-liquid film between two air boundaries.
    # The individual coatings are coherent, the thick slabs are incoherent.
    film = "lb_thin_film_thickness 65\nlb_thin_film_ior 2.2\n"
    slabs = box("g", 1, 0.5) + box("h", 0.9, 0.25) + quad("black", -0.6, 3)
    for name, inner in (("film_eq", 1.5), ("film_liq", 1.33)):
        layers = glass("g", 1.5) + glass("h", inner, film) + BLACK
        top = ((1 - 1.5) / (1 + 1.5))**2
        u, v = (1.5-2.2)/(1.5+2.2), (2.2-inner)/(2.2+inner)
        def reflected(nm):
            phase = cmath.exp(4j*math.pi*2.2*65/nm)
            r = abs((u+v*phase)/(1+u*v*phase))**2
            return 1 - 1/(1 + 2*top/(1-top) + 2*r/(1-r))
        want = sum(reflected(i+0.5) for i in range(380, 780))/400
        check(name, render(a, name, slabs, layers, fov=2, spp=256), sky*want, 0.025)
    coated = (ball("g", 1) + "\n" + ball("h", 0.5), rough("g", 1.5) + rough("h", 1.33) + film)
    check("film_lt", lit(a, "film_lt", *coated, *look, 8, 128),
          lit(a, "film_pt", *coated, *look, 0, 1024), 4e-2)

    # crossing meshes of one priority are reported; with priorities, or nested, nothing is
    both = shifted(ball("g", 0.6), -0.25) + "\n" + shifted(ball("h", 0.6), 0.25)
    for name, mesh, extra, want in (("crossing", both, "", True), ("ordered", both, "lb_priority 1\n", False),
                                    ("inside", ball("g", 0.8) + "\n" + ball("h", 0.4), "", False)):
        lit(a, name, mesh + "\n" + box("k", 0.2, 0.2, 2.0),
            glass("g", 1.5, extra) + glass("h", 1.33) + rough("k", 1.5), *look, 0, 4)
        said = "cross" in a.log
        print(f"    {name:8} crossing note {'printed' if said else 'not printed'}")
        good &= said == want and "thin film" not in a.log
    print("check_nested:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
