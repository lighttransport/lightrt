#!/usr/bin/env python3
"""Caustics (--caustics, spt_light.h) against plain path tracing.

Both draw the same paths, some of them from the other end, so the images must agree within
their noise. The same seed gives both the same camera paths, and what is left of the
difference is the paths that changed ends. In the scenes "lens", "wedge", "side" and "graph" a glass
slab lies between a large lamp and everything else, so every path to the lamp changes ends
and path tracing converges as well. In "side" the light grazes a coated slab and leaves it
steeply, so that what the coat passes does not cancel between the two faces. "seen" shows
the same light in a mirror and through a glass pane only, partly on a diffracting metal, and all its
glass is dispersive; it uses --caustic-blur 1, for two pixels of this small image are wide. In "cast" the lamp shines
up at a mirror, which alone lights the rest; in "polish" at plastic and lacquer, in "texture" at
metal and plastic with a varying roughness, which also cover part of the floor. "plain" has more kinds of surfaces and a sun, but is
noisy. For each scene:

  bias    per 8x8-pixel block over several seeds: mean squared t value below 2.5, with 0.5 % of
          the block added to its standard error (where path tracing finds a caustic in none of
          the seeds, the seeds agree and say nothing about the error), and the whole image
          within four standard errors + 0.1 %
  noise   (scene "small": a small lamp) the brightest block, under the glass, at least 4 times less
          noisy; 1.5 times below 512 spp, where what is seen in the glass itself dominates
  film    receiver under a ball with a 250 or 430 nm film, compared per 50 nm band
          to the same scene with a forced hero wavelength (four paired standard
          errors plus 0.01 % of that band's mean)
  gpu     cuda and vk against the CPU, same seed: mean within 1e-4, and at most 0.5 % of the
          pixels off by more than 1e-3 (a path may turn at an edge)

usage: check_caustics.py --bin build/spectral_pt --out DIR [--backend B] [--spp N] [--only SCENE]
"""
import argparse
import concurrent.futures
import math
import pathlib
import subprocess
import sys

from spectral_exr import blocks

W, H, SEEDS = 64, 48, 8
SUN = "sun_constant 380 400 8 8\nsun_dir 0.3 1 0.2\nsun_half_angle 0.2\n"
GLASS = "Kd 1 1 1\nlb_ior 1.5\nlb_transmission 1\n"
BK7 = "lb_ior_sellmeier 1.03961212 0.231792344 1.01046945 0.00600069867 0.0200179144 103.560653\n"
MTL = {
    "matte": "Kd 0.7 0.7 0.7\n",
    "metal": "Kd 0.8 0.7 0.6\nlb_metalness 1\nlb_roughness 0.5\nlb_coat 1\nlb_coat_roughness 0.4\n",
    "sheet": GLASS + "lb_roughness 0.6\nlb_thin_walled 1\n",
    "skin": "sss_sigma_a_spectral 380 200 2 1.5 1\nsss_sigma_s_spectral 380 200 30 25 20\nNi 1.4\n",
    "ball": GLASS + "lb_roughness 0.15\n",
    "block": GLASS + "lb_roughness 0.3\nlb_transmission_color 0.4 0.8 0.6\nlb_transmission_depth 0.4\nlb_coat 1\nlb_coat_roughness 0.3\n",
    "prism": GLASS + "lb_roughness 0.1\n" + BK7,
    "lens": GLASS + "lb_roughness 0.3\n",
    "wedge": GLASS + "lb_roughness 0.2\nlb_ior 1.7\nlb_transmission_color 0.4 0.8 0.6\nlb_transmission_depth 1\nlb_coat 1\nlb_coat_roughness 0.5\nlb_coat_ior 2\n",
    "side": GLASS + "lb_roughness 0.7\nlb_coat 1\nlb_coat_roughness 0.5\nlb_coat_ior 2.4\n",
    "mirror": "Kd 0.9 0.8 0.7\nlb_metalness 1\nlb_roughness 0.05\n",
    "gloss": "Kd 0.9 0.8 0.7\nlb_metalness 1\nlb_roughness 0.14\n",
    "plastic": "Kd 0.6 0.3 0.2\nlb_roughness 0.1\nlb_ior 1.8\n",
    "lacquer": "Kd 0.8 0.7 0.6\nlb_metalness 1\nlb_roughness 0.28\nlb_coat 1\nlb_coat_roughness 0.1\nlb_coat_ior 1.8\n",
    "pane": GLASS + "lb_roughness 0.1\nlb_transmission_color 0.8 0.6 0.5\nlb_transmission_depth 0.3\n" + BK7,
    "clear": GLASS + "lb_roughness 0.1\n",
    "seen": GLASS + "lb_roughness 0.3\n" + BK7,
    "etched": "Kd 0.8 0.7 0.6\nlb_metalness 1\nlb_roughness 0.3\nlb_wave 1\nlb_wave_height 60\nlb_wave_length 1500\n",
    "lamp": "Kd 0 0 0\nKe 6 6 6\n",
    "small": "Kd 0 0 0\nKe 1500 1500 1500\n",
}


def opbr(name, **inputs):
    t = {"emission_color": "color3", "transmission_color": "color3", "base_color": "color3", "geometry_normal": "vector3"}
    return f'<open_pbr_surface name="{name}" type="surfaceshader">' + "".join(
        f'<input name="{k}" type="{t.get(k, "float")}" ' + (f'nodename="{v[1:]}"/>' if str(v)[0] == "@" else f'value="{v}"/>')
        for k, v in inputs.items()) + "</open_pbr_surface>"


BLACK = {"base_color": "0,0,0", "specular_weight": 0}
GRAPH = (
    '<chiang_hair_bsdf name="fur" type="BSDF"><input name="tint_R" type="color3" value="0.8,0.8,0.8"/>'
    '<input name="tint_TT" type="color3" value="0.9,0.7,0.5"/><input name="tint_TRT" type="color3" value="0.9,0.7,0.5"/>'
    '</chiang_hair_bsdf><surface name="s_fur" type="surfaceshader"><input name="bsdf" type="BSDF" nodename="fur"/></surface>'
    '<conductor_bsdf name="steel" type="BSDF"><input name="roughness" type="vector2" value="0.5, 0.15"/></conductor_bsdf>'
    '<surface name="s_steel" type="surfaceshader"><input name="bsdf" type="BSDF" nodename="steel"/></surface>'
    + opbr("m1", base_color="0.7,0.3,0.2", specular_roughness=0.4)
    + opbr("m2", transmission_weight=1, specular_roughness=0.3)
    + '<mix name="s_mixed" type="surfaceshader"><input name="bg" type="surfaceshader" nodename="m1"/>'
      '<input name="fg" type="surfaceshader" nodename="m2"/><input name="mix" type="float" value="0.5"/></mix>'
      '<constant name="tilt" type="vector3"><input name="value" type="vector3" value="0.62, 0.45, 0.95"/></constant>'
      '<normalmap name="bump" type="vector3"><input name="in" type="vector3" nodename="tilt"/></normalmap>'
    + opbr("s_bumped", transmission_weight=1, specular_roughness=0.3, geometry_normal="@bump")
    + opbr("s_ball", transmission_weight=1, specular_roughness=0.2)
    + opbr("s_lamp", **BLACK, emission_luminance=6)
    + '<texcoord name="st" type="vector2"/><dotproduct name="ramp" type="float"><input name="in1" type="vector2" nodename="st"/>'
      '<input name="in2" type="vector2" value="6, 6"/></dotproduct>'
    + opbr("s_glow", **BLACK, emission_luminance="@ramp")
    + '<dotproduct name="rough" type="float"><input name="in1" type="vector2" nodename="st"/>'
      '<input name="in2" type="vector2" value="0.3, 0.3"/></dotproduct>'
    + opbr("s_worn", base_metalness=1, base_color="0.9,0.8,0.7", specular_roughness="@rough")
    + opbr("s_tile", base_color="0.6,0.3,0.2", specular_ior=1.8, specular_roughness="@rough")
    + opbr("s_wall", base_color="0.7,0.7,0.7", specular_weight=0))


class Scene:
    def __init__(self):
        self.v, self.n, self.t, self.parts = [], [], [], []

    def quad(self, mat, p):
        k = len(self.v)
        self.v += p
        self.parts.append((mat, [[k, k + 1, k + 2], [k, k + 2, k + 3]], None))

    def box(self, mat, a, b):
        k = len(self.v)
        self.v += [(x, y, z) for z in (a[2], b[2]) for y in (a[1], b[1]) for x in (a[0], b[0])]
        self.parts.append((mat, [[k + q[i] for i in t] for q in ([4, 5, 7, 6], [1, 0, 2, 3], [0, 4, 6, 2], [5, 1, 3, 7], [2, 6, 7, 3], [0, 1, 5, 4])
                                 for t in ((0, 1, 2), (0, 2, 3))], None))

    def sphere(self, mat, c, r, n=24):
        k, kn, f = len(self.v), len(self.n), []
        for i in range(n + 1):
            for j in range(2 * n):
                t, p = math.pi * i / n, math.pi * j / n
                d = (math.sin(t) * math.cos(p), math.cos(t), math.sin(t) * math.sin(p))
                self.n.append(d)
                self.v.append(tuple(c[a] + r * d[a] for a in range(3)))
        for i in range(n):
            for j in range(2 * n):
                a, b = k + i * 2 * n + j, k + i * 2 * n + (j + 1) % (2 * n)
                f += ([[a, b, b + 2 * n]] if i else []) + ([[a, b + 2 * n, a + 2 * n]] if i < n - 1 else [])
        self.parts.append((mat, f, kn - k))

    def slab(self, mat, top, bend, n=8):
        """A slab over [-3, 3]^2 from y = 1.15 up to top(x); bend tilts its shading normals, as those of a lens."""
        k, kn, f = len(self.v), len(self.n), []
        for up in (0, 1):
            for i in range(n + 1):
                for j in range(n + 1):
                    x, z = -3 + 6 * i / n, -3 + 6 * j / n
                    self.v.append((x, top(x) if up else 1.15, z))
                    d = (bend * x * (1 if up else -1), 1 if up else -1, bend * z * (1 if up else -1))
                    e = math.sqrt(sum(a * a for a in d))
                    self.n.append(tuple(a / e for a in d))
        q = lambda up, i, j: k + ((n + 1) * up + i) * (n + 1) + j
        for i in range(n):
            for j in range(n):
                a, b, c, e = (i, j), (i, j + 1), (i + 1, j + 1), (i + 1, j)
                f += [[q(1, *a), q(1, *b), q(1, *c)], [q(1, *a), q(1, *c), q(1, *e)], [q(0, *a), q(0, *c), q(0, *b)], [q(0, *a), q(0, *e), q(0, *c)]]
        self.parts.append((mat, f, kn - k if bend else None))
        f = []
        for i in range(n):
            for a, b in (((0, i), (0, i + 1)), ((n, i + 1), (n, i)), ((i + 1, 0), (i, 0)), ((i, n), (i + 1, n))):
                f += [[q(0, *a), q(0, *b), q(1, *b)], [q(0, *a), q(1, *b), q(1, *a)]]
        self.parts.append((mat, f, None))

    def write(self, d, env, graph, eye=(0, 1.6, 2.9)):
        d.mkdir(parents=True, exist_ok=True)
        with open(d / "s.obj", "w") as w:
            w.write("" if graph else "mtllib s.mtl\n")
            w.write("".join("v %.7f %.7f %.7f\n" % p for p in self.v) + "".join("vn %.7f %.7f %.7f\n" % p for p in self.n)
                    + "vt 0 0\nvt 1 0\nvt 1 1\n")
            for i, (mat, tris, kn) in enumerate(self.parts):
                w.write(f"o {mat}\n" if graph else f"usemtl {mat}\n")
                for t in tris:
                    w.write("f " + " ".join(f"{q + 1}/{c + 1}" + ("" if kn is None else f"/{q + kn + 1}") for c, q in enumerate(t)) + "\n")
        (d / "s.cam").write_text("eye %g %g %g\ntarget 0 0.1 0\nup 0 1 0\nfov 45\n" % eye)
        (d / "s.env").write_text(env)
        mats = sorted({p[0] for p in self.parts})
        if graph:
            (d / "s.mtlx").write_text('<?xml version="1.0"?>\n<materialx version="1.39">' + GRAPH + "".join(
                f'<surfacematerial name="mat_{m}" type="material"><input name="surfaceshader" type="surfaceshader" nodename="s_{m}"/></surfacematerial>'
                for m in mats) + '<look name="l">' + "".join(f'<materialassign name="as_{m}" geom="{m}" material="mat_{m}"/>' for m in mats)
                + "</look></materialx>\n")
        else:
            (d / "s.mtl").write_text("".join(f"newmtl {m}\n{MTL[m]}" for m in mats))


def floor(s, mats):
    for m, x, z in zip(mats, (-2, 0, -2, 0), (0, 0, -2, -2)):
        s.quad(m, [(x, 0, z + 2), (x + 2, 0, z + 2), (x + 2, 0, z), (x, 0, z)])


def lamp(s, mat, x, h):
    s.quad(mat, [(x - h, 2, -h), (x + h, 2, -h), (x + h, 2, h), (x - h, 2, h)])


def build(name, d, *, forced=False):
    s, graph = Scene(), name in ("graph", "texture")
    if name.startswith("film"):
        floor(s, ["matte"] * 4)
        lamp(s, "lamp", 0, .45)
        s.sphere("ball", (0, .54, 0), .42)
        s.write(d, "env_constant 380 400 0 0\n", False)
        path = d / "s.mtl"
        film = f"lb_thin_film_ior 2.2\nlb_thin_film_thickness {name[4:]}\n"
        if name == "film430" and not forced:
            # The light path must sample the thickness map. The forced reference
            # uses the equivalent constant 430 nm, with no texture lookup.
            from check_surface_nodes import png
            png(d / "film.png", 4, 4, lambda x, y: (128, 128, 128))
            film = ("lb_thin_film_ior 2.2\nlb_thin_film_thickness 856.640625\n"
                    "map_lb_thin_film_thickness film.png\n")
        path.write_text(path.read_text().replace("newmtl ball\n", "newmtl ball\n" + film))
    elif name == "small":
        floor(s, ["matte"] * 4)
        lamp(s, "small", -.5, .03)
        s.sphere("ball", (0, .5, 0), .4)
        s.write(d, "env_constant 380 400 0.01 0.01\n", False)
    elif name in ("polish", "texture"):
        a, b, c = ("plastic", "lacquer", "matte") if name == "polish" else ("tile", "worn", "wall")
        floor(s, [a, b, c, c])
        s.quad("lamp", [(1.5, 1.2, 1.5), (3, 1.2, 1.5), (3, 1.2, -1.5), (1.5, 1.2, -1.5)])
        s.quad(a, [(-3, 4.2, -3), (3, 1.8, -3), (3, 1.8, 0), (-3, 4.2, 0)])
        s.quad(b, [(-3, 4.2, 0), (3, 1.8, 0), (3, 1.8, 3), (-3, 4.2, 3)])
        if name == "polish":
            s.quad("mirror", [(-2, 0, -1), (0, 0, -1), (0, 1.1, -1), (-2, 1.1, -1)])
            s.box("clear", (-0.3, 0.02, 1.6), (1.9, 1.1, 1.8))
        s.write(d, "env_constant 380 400 0 0\n", graph, (0, 1.05, 2.4))
    elif name != "plain":
        floor(s, ["fur", "steel", "mixed", "bumped"] if graph else ["matte", "etched" if name == "seen" else "metal", "sheet", "matte"])
        if graph:
            lamp(s, "lamp", -1.2, 1.2)
            lamp(s, "glow", 1.2, 1.2)
            s.slab("bumped", lambda x: 1.5, 0)
        else:
            if name == "cast":
                s.quad("lamp", [(1.5, 1.2, 1.5), (3, 1.2, 1.5), (3, 1.2, -1.5), (1.5, 1.2, -1.5)])
                s.quad("gloss", [(-3, 4.2, -3), (3, 1.8, -3), (3, 1.8, 3), (-3, 4.2, 3)])
            elif name == "side":
                s.quad("lamp", [(-2.9, 1.6, 2.9), (-2.9, 1.6, -2.9), (-2.9, 2.8, -2.9), (-2.9, 2.8, 2.9)])
            else:
                lamp(s, "lamp", 0, 2.5)
            if name == "seen":
                s.quad("mirror", [(-2, 0, -1), (0, 0, -1), (0, 1.1, -1), (-2, 1.1, -1)])
                s.box("pane", (0.02, 0.02, 1.0), (1.5, 1.1, 1.2))
            if name != "cast": s.slab(name, (lambda x: 1.5) if name != "wedge" else (lambda x: 1.55 + 0.12 * x), 0.2 if name in ("lens", "seen") else 0)
        s.write(d, "env_constant 380 400 0 0\n", graph, (0, 1.05, 2.4))
    else:
        floor(s, ["matte", "metal", "sheet", "matte"])
        lamp(s, "lamp", -.5, .6)
        s.box("skin", (.4, .02, .3), (1.2, .3, .9))
        s.sphere("ball", (-.6, .5, .1), .35)
        s.box("block", (.1, .4, -.2), (.7, .7, .4))
        s.box("prism", (-.3, .3, -.9), (.4, .6, -.5))
        s.write(d, SUN, False)


def var(x):
    m = sum(x) / len(x)
    return sum((a - m) ** 2 for a in x) / (len(x) - 1)


def receiver_bands(path):
    """Mean of the central eight 8x8 blocks under the glass, per 50 nm."""
    q = blocks(path, 8)
    return [sum(q[8 * (y * (W // 8) + x) + b] for y in (3, 4) for x in (2, 3, 4, 5)) / 8
            for b in range(8)]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=64)
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--only")
    a = ap.parse_args()

    def render(d, backend, k, seed, spp, tag):
        r = subprocess.run([str(a.bin), str(d / "s.obj"), *(["--mtlx", str(d / "s.mtlx")] if (d / "s.mtlx").exists() else []),
                            "--backend", backend, "--w", str(W), "--h", str(H), "--spp", str(spp), "--depth", "10", "--caustics", str(k),
                            *(["--caustic-blur", "1"] if d.name in ("seen", "polish", "texture") else []),
                            "--seed", str(seed), "--out", str(d / tag)], capture_output=True, text=True)
        if r.returncode or "nothing to do" in r.stdout:
            sys.exit(f"{d.name} {backend}: {r.stdout}{r.stderr}")
        q = blocks(d / f"{tag}.exr", 8)
        return [sum(q[i:i + 8]) / 8 for i in range(0, len(q), 8)]

    bad = 0
    for name in ("film250", "film430", "lens", "wedge", "side", "cast", "polish", "texture", "graph", "plain", "small"):
        if a.only not in (None, name):
            continue
        d = a.out / name
        build(name, d)
        # with fewer samples path tracing these scenes is too skewed for t values: rare bright paths
        spp = max(a.spp, {"polish": 1024, "plain": 256}.get(name, 0))
        k = max(16, spp // 32) if name in ("plain", "small") else 2 * spp
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            r = list(pool.map(lambda j: render(d, a.backend, k * (j % 2), j // 2 + 1, spp, f"{a.backend}_{j}"), range(2 * SEEDS)))
        pt, lt = r[::2], r[1::2]
        m = [sum(x) / SEEDS for x in zip(*pt)]
        diff = [[q - p for p, q in zip(x, y)] for x, y in zip(zip(*pt), zip(*lt))]
        se = [math.sqrt(var(x) / SEEDS) for x in diff]
        z = [(sum(x) / SEEDS) ** 2 / (e * e + (0.005 * v) ** 2) for x, e, v in zip(diff, se, m) if v > 1e-3 * max(m)]
        g = [sum(q) - sum(p) for p, q in zip(pt, lt)]
        total, gse, chi = sum(g) / SEEDS / sum(m), math.sqrt(var(g) / SEEDS) / sum(m), sum(z) / len(z)
        line, ok = f"{name}: total {total:+.3%} +- {gse:.3%}, blocks {chi:.2f}", abs(total) < 4 * gse + 1e-3
        if name == "small": # too noisy without light tracing for t values: what counts is the noise
            i = max(range(len(m)), key=lambda i: sum(x[i] for x in lt))
            noise = [math.sqrt(var([x[i] for x in r])) / (sum(x[i] for x in lt) / SEEDS) for r in (pt, lt)]
            line, ok = line + f", noise of the brightest block {noise[0]:.1%} -> {noise[1]:.1%}", ok and noise[0] > (4 if a.spp >= 512 else 1.5) * noise[1]
        else:
            ok = ok and chi < 2.5
        if name.startswith("film"):
            # An unused coat with Sellmeier B != 0 forces the independent
            # dispersion path to choose one wavelength without changing the BSDF.
            ref = d / "forced"
            build(name, ref, forced=True)
            path = ref / "s.mtl"
            marker = "newmtl ball\n"
            assert marker in path.read_text()
            path.write_text(path.read_text().replace(marker, marker + "lb_coat_ior_sellmeier 1.25 0 0 0 0 0\n"))
            for j in range(SEEDS):
                render(ref, a.backend, k, j + 1, spp, f"{a.backend}_{j}")
            target = [receiver_bands(ref / f"{a.backend}_{j}.exr") for j in range(SEEDS)]
            actual = [receiver_bands(d / f"{a.backend}_{2*j+1}.exr") for j in range(SEEDS)]
            peak = 0
            for x, y in zip(zip(*actual), zip(*target)):
                delta = [u - v for u, v in zip(x, y)]
                err = abs(sum(delta) / SEEDS)
                mean = sum(y) / SEEDS
                limit = 4 * math.sqrt(var(delta) / SEEDS) + 1e-4 * mean
                ok = ok and mean > 0 and err <= limit
                peak = max(peak, err / max(1e-15, mean))
            line += f"; forced hero worst band {peak:.3%}"
        if a.backend != "cpu":
            for be in ("cpu", a.backend):
                render(d, be, 8, 1, 8, f"{be}_same")
            r = subprocess.run([str(a.bin), "--diff", str(d / f"{a.backend}_same.exr"), str(d / "cpu_same.exr")], capture_output=True, text=True).stdout
            off, ratio = float(r.split("(")[2].split("%")[0]), float(r.split("mean ratio")[1].split()[0])
            line, ok = line + f"; against cpu: {off:.2f} % of the pixels off, mean {ratio - 1:+.1e}", ok and off < 0.5 and abs(ratio - 1) < 1e-4
        print(f"caustics {a.backend} {line} {'ok' if ok else 'FAILED'}", flush=True)
        bad += not ok
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
