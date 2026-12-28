#!/usr/bin/env python3
"""Checks scattering inside glass (transmission_scatter; spt_scatter.h).

furnace   glass that scatters but absorbs nothing disappears under a uniform sky: smooth, rough,
          with little refraction, with anisotropy, nested, about a mirror ball, and seen from inside,
          where the radiance is the square of the index
exact     a deep slab under a uniform sky, seen head on, returns what Chandrasekhar's H function
          gives, for a grey medium and in every band of a coloured one
medium    a ball of it equals one of the subsurface random walk with the same coefficients
caustics  the image under a lamp is the same with and without the particles
glow      of a small lamp's light inside the glass the image is the same with view points there and
          without (--caustic-blur 0), and at most a third as noisy with them
"""
import argparse
import math
import pathlib
import subprocess
import sys

from check_nested import ball, box
from spectral_exr import read

GROUPS = 3  # of bands, blue to red: one band has few samples


def nodes(a, b, n=32):
    """Gauss-Legendre points and weights on [a, b]."""
    out = []
    for i in range(n):
        x = math.cos(math.pi * (i + 0.75) / (n + 0.5))
        for _ in range(50):
            p0, p1 = 1.0, x
            for k in range(2, n + 1):
                p0, p1 = p1, ((2 * k - 1) * x * p1 - (k - 1) * p0) / k
            d = n * (x * p1 - p0) / (x * x - 1)
            x -= p1 / d
        out.append((a + (b - a) * (x + 1) / 2, (b - a) / ((1 - x * x) * d * d)))
    return out


def fresnel(c, n):
    """Reflectance inside a medium of index n at cosine c."""
    s2 = n * n * (1 - c * c)
    if s2 >= 1:
        return 1.0
    t = math.sqrt(1 - s2)
    return 0.5 * (((n * c - t) / (n * c + t)) ** 2 + ((c - n * t) / (c + n * t)) ** 2)


def half_space(a, n):
    """What a half space of albedo a (isotropic, grey) and a smooth surface of index n returns head on
    of a uniform sky of radiance 1. Below the surface its reflection is Chandrasekhar's
    a / 4 H(x) H(y) / (x + y); the surface sends back part of what comes up."""
    edge = math.sqrt(1 - 1 / (n * n))  # total reflection starts here
    q = (nodes(0, edge) if n > 1 else []) + nodes(edge, 1)
    s, h = math.sqrt(1 - a), [1.0] * len(q)
    for _ in range(5000):
        new = [1 / (s + a / 2 * sum(w * y * g / (x + y) for (y, w), g in zip(q, h))) for x, _ in q]
        done = max(abs(u - v) for u, v in zip(new, h)) < 1e-9
        h = new
        if done:
            break
    h1 = 1 / (s + a / 2 * sum(w * y * g / (1 + y) for (y, w), g in zip(q, h)))
    back = [fresnel(x, n) for x, _ in q]
    up = [0.0] * len(q)
    returned = lambda x, hx, down: a / 2 * hx * sum(w * y * g / (x + y) * v for (y, w), g, v in zip(q, h, down))
    for _ in range(5000):
        down = [(1 - b) * n * n + b * u for b, u in zip(back, up)]
        new = [returned(x, hx, down) for (x, _), hx in zip(q, h)]
        done = max(abs(u - v) for u, v in zip(new, up)) < 1e-9
        up = new
        if done:
            break
    r = fresnel(1, n)
    return r + (1 - r) / (n * n) * returned(1, h1, down)


def mtlx(materials):
    out = ['<?xml version="1.0"?>\n<materialx version="1.39">']
    for m, inputs in materials.items():
        if "emission" in inputs:  # the same in every direction, unlike the lamps of OpenPBR
            out.append(f'<surface_unlit name="s_{m}" type="surfaceshader"><input name="emission" type="float" value="{inputs["emission"]}"/>'
                       f'<input name="emission_color" type="color3" value="1, 1, 1"/></surface_unlit><surfacematerial name="mat_{m}" type="material">'
                       f'<input name="surfaceshader" type="surfaceshader" nodename="s_{m}"/></surfacematerial>')
            continue
        out.append(f'<open_pbr_surface name="s_{m}" type="surfaceshader">')
        for k, v in inputs.items():
            t = "color3" if isinstance(v, tuple) else "float"
            out.append(f'<input name="{k}" type="{t}" value="{", ".join(map(repr, v)) if t == "color3" else v}"/>')
        out.append(f'</open_pbr_surface><surfacematerial name="mat_{m}" type="material">'
                   f'<input name="surfaceshader" type="surfaceshader" nodename="s_{m}"/></surfacematerial>')
    out.append('<look name="l">' + "".join(f'<materialassign name="as_{m}" geom="{m}" material="mat_{m}"/>' for m in materials))
    return "".join(out) + "</look></materialx>\n"


def cloudy(ior=1.5, rough=0.0, colour=1.0, scatter=0.8, depth=0.5, g=0.0):
    rgb = lambda v: v if isinstance(v, tuple) else (v, v, v)
    return dict(transmission_weight=1, specular_ior=ior, specular_roughness=rough, transmission_color=rgb(colour),
                transmission_scatter=rgb(scatter), transmission_depth=depth, transmission_scatter_anisotropy=g)


def matte(v, **more):
    return dict(base_color=(v, v, v), base_weight=1, specular_weight=0, **more)


class Runner:
    def __init__(self, a):
        self.bin, self.out, self.backend, self.good, self.key = a.bin, a.out, a.backend, True, None

    def render(self, name, mesh, materials, eye, target, size=16, spp=256, depth=2048, sky=True, caustics=0, blur=None, fov=30, seed=1):
        """materials: MaterialX inputs, or the text of an .mtl; returns the mean of each band."""
        d = self.out
        (d / f"{name}.cam").write_text(f"eye {eye}\ntarget {target}\nup 0 1 0\nfov {fov}\n")
        cmd = [str(self.bin), str(d / f"{name}.obj"), "--cam", str(d / f"{name}.cam"), "--w", str(size), "--h", str(size),
               "--spp", str(spp), "--depth", str(depth), "--backend", self.backend, "--caustics", str(caustics),
               "--seed", str(seed), "--out", str(d / name)]
        if isinstance(materials, str):
            (d / f"{name}.mtl").write_text(materials)
            (d / f"{name}.obj").write_text(f"mtllib {name}.mtl\n{mesh}\n")
        else:
            (d / f"{name}.mtlx").write_text(mtlx(materials))
            (d / f"{name}.obj").write_text(mesh.replace("usemtl ", "o ") + "\n")
            cmd += ["--mtlx", str(d / f"{name}.mtlx")]
        if blur is not None:
            cmd += ["--caustic-blur", str(blur)]
        if sky:
            (d / f"{name}.env").write_text("env_constant 380 400 1 1\n")
            cmd += ["--env", str(d / f"{name}.env")]
        done = subprocess.run(cmd, capture_output=True, text=True)
        if done.returncode:
            sys.exit(f"{name}: {done.stderr}")
        self.log = done.stderr
        w, h, rows = read(d / f"{name}.exr")
        self.pixels = [sum(b[x] for b in r) / len(r) for r in rows for x in range(w)]
        if sky and name != "empty" and self.key != (size, spp, seed):
            self.key = (size, spp, seed)
            self.empty = self.render("empty", "usemtl g\nv 0 0 90\nv 1 0 90\nv 0 1 90\nf -3 -2 -1\n", "newmtl g\nKd 0 0 0\n",
                                     "0 0 4", "0 0 0", size, spp, 2, True, 0, fov, seed)
        return [sum(sum(r[b]) for r in rows) / (w * h) for b in range(len(rows[0]))]

    def divided(self, got):
        """Over the image of the bare sky with the same random numbers, for how often each band was drawn."""
        return [g / e for g, e in zip(got, self.empty)]

    def check(self, name, got, want, tol, sigma=0.0, sky=True):
        if sky:
            got = self.divided(got)
            want = want if len(set(want)) == 1 or name.startswith("exact") else self.divided(want)
        cut = [len(got) * k // GROUPS for k in range(GROUPS + 1)]
        got, want = ([sum(v[i:j]) / (j - i) for i, j in zip(cut, cut[1:])] for v in (got, want))
        off = [g - w for g, w in zip(got, want)]
        rms = math.sqrt(sum(o * o for o in off) / len(off)) / (sum(want) / len(want))
        mean = sum(off) / sum(want)
        tol = max(tol, 4 * sigma)
        ok = abs(mean) <= tol and rms <= 2 * tol
        self.good &= ok
        print(f"{name:28} {sum(got) / len(got):.5f} want {sum(want) / len(want):.5f}  mean {mean:+.2%} bands {rms:.2%} "
              f"(limit {tol:.2%}): {'ok' if ok else 'FAIL'}", flush=True)


def furnace(r):
    look = ("0 0 4", "0 0 0")
    b = ball("g", 1)
    for name, mesh, mats, at in (
            ("ior 1.05", b, dict(g=cloudy(ior=1.05)), look),
            ("smooth", b, dict(g=cloudy()), look),
            ("rough", b, dict(g=cloudy(rough=0.5)), look),
            ("forward", b, dict(g=cloudy(g=0.8)), look),
            ("backward", b, dict(g=cloudy(g=-0.5)), look),
            ("nested", b + "\n" + ball("h", 0.6), dict(g=cloudy(), h=cloudy(ior=1.2, scatter=0.3)), look),
            ("clear inside", b + "\n" + ball("h", 0.6), dict(g=cloudy(), h=cloudy(ior=1.3, scatter=0.0)), look),
            ("mirror ball inside", b + "\n" + ball("core", 0.5),
             dict(g=cloudy(), core=dict(base_metalness=1, base_color=(1.0, 1.0, 1.0), specular_color=(1.0, 1.0, 1.0),
                                        specular_roughness=0)), look),
            ("camera inside", b, dict(g=cloudy()), ("0 0 0.5", "0 0 -1"))):
        got = r.render("furnace", mesh, mats, *at, fov=25)
        r.check("furnace " + name, got, [1.5 ** 2 if name == "camera inside" else 1.0] * len(got), 3e-3)


    # light sampling through it: a rough ball in a lamp that surrounds it, all inside the glass, vanishes
    room = "\n".join(" ".join(["f"] + l.split()[:0:-1]) if l.startswith("f ") else l for l in box("lamp", 1.5, 1.5).split("\n"))
    mesh = box("g", 3, 3) + "\n" + room + "\n" + ball("h", 0.8)
    glow = dict(lamp=dict(emission=6))
    got = r.render("room", mesh, dict(glow, g=cloudy(ior=1.4, depth=1.0), h=cloudy(ior=1.6, rough=0.5, scatter=0.0)),
                   "0 0 1.4", "0 0 0", sky=False, fov=60, spp=1024)
    r.check("furnace lamp around", got, r.render("room", room, glow, "0 0 1.4", "0 0 0", sky=False, fov=60, spp=1024), 3e-3, sky=False)


def exact(r):
    slab = box("g", 5, 2.5)
    at = dict(eye="0 0 6", target="0 0 0", fov=8, spp=1024)
    for a, n in ((0.3, 1.05), (0.9, 1.05), (0.9, 1.5)):
        got = r.render("exact", slab, dict(g=cloudy(ior=n, colour=math.exp(-1), scatter=a, depth=0.05)), **at)
        r.check(f"exact albedo {a} ior {n}", got, [half_space(a, n)] * len(got), 5e-3)
    # the band values of the colour are those of a mirror of that colour
    c = (0.9, 0.5, 0.2)
    mirror = r.divided(r.render("mirror", slab, dict(g=dict(base_metalness=1, base_color=c, specular_roughness=0)), **at))
    got = r.render("exact", slab, dict(g=cloudy(ior=1.05, colour=math.exp(-1), scatter=c, depth=0.05)), **at)
    r.check("exact coloured", got, [half_space(min(a, 1), 1.05) for a in mirror], 7e-3)


def medium(r):
    st, a, d = 3.0, 0.8, 0.4
    for ior in (1.05, 1.4):
        for g in (0.0, 0.7):
            skin = (f"newmtl g\nKd 0.5 0.5 0.5\nNi {ior}\nsss_g {g}\nsss_sigma_a_spectral 380 400 {st * (1 - a)} {st * (1 - a)}\n"
                    f"sss_sigma_s_spectral 380 400 {st * a} {st * a}\n")
            at = dict(eye="0 0 4", target="0 0 0", fov=25)
            want = r.render("skin", ball("g", 1), skin, **at, spp=1024)
            got = r.render("medium", ball("g", 1), dict(g=cloudy(ior=ior, colour=math.exp(-st * d), scatter=st * a * d, depth=d, g=g)),
                           **at, spp=1024)
            r.check(f"medium ior {ior} g {g}", got, want, 5e-3)


def caustics(r):
    floor = "usemtl floor\nv -3 -1.05 -3\nv -3 -1.05 3\nv 3 -1.05 3\nv 3 -1.05 -3\nf -4 -3 -2\nf -4 -2 -1\n"
    lamp = "usemtl lamp\nv -0.7 3 -0.7\nv 0.7 3 -0.7\nv 0.7 3 0.7\nv -0.7 3 0.7\nf -4 -3 -2\nf -4 -2 -1\n"
    base = dict(floor=matte(0.7), lamp=dict(matte(0.0), emission_luminance=6))
    inner = dict(base, core=dict(matte(0.0), emission_luminance=6))
    b, tint = ball("g", 1), dict(colour=(0.5, 0.7, 0.9), depth=1.0)
    within = dict(base, g=cloudy(scatter=0.8, depth=0.5), core=matte(0.8))  # the camera and a matte ball
    for name, mesh, mats in (("smooth", b + "\n" + lamp, dict(base, g=cloudy(scatter=0.4, **tint))),
                             ("rough", b + "\n" + lamp, dict(base, g=cloudy(rough=0.4, scatter=0.4, **tint))),
                             ("lamp inside", b + "\n" + ball("core", 0.3), dict((k, v) for k, v in dict(inner, g=cloudy(scatter=0.4, **tint)).items() if k != "lamp")),
                             ("inside", b + "\n" + ball("core", 0.4) + "\n" + lamp, within)):
        runs = {}
        for c in (0, 16):
            runs[c] = [r.render("caustics", floor + mesh, mats, "0 1.5 5", "0 -0.6 0", size=24, spp=1024, depth=16, sky=False,
                                caustics=c, fov=45, seed=s) if name != "inside" else
                       r.render("caustics", floor + mesh, mats, "0 0.5 0.75", "0 0.1 0", size=24, spp=1024, depth=64, sky=False,
                                caustics=c, fov=60, seed=s) for s in range(1, 5)]
        mean = {c: [sum(b) / len(b) for b in zip(*v)] for c, v in runs.items()}
        var = 0.0
        for v in runs.values():
            m = [sum(x) / len(x) for x in v]
            mid = sum(m) / len(m)
            var += sum((x - mid) ** 2 for x in m) / (len(m) - 1) / len(m) / mid ** 2
        r.check("caustics " + name, mean[16], mean[0], 3e-2 if name == "inside" else 1.5e-2, min(math.sqrt(var), 3e-3), sky=False)


def glow(r):
    lamp = "usemtl lamp\nv -0.1 3 -0.1\nv 0.1 3 -0.1\nv 0.1 3 0.1\nv -0.1 3 0.1\nf -4 -3 -2\nf -4 -2 -1\n"
    mats = dict(g=cloudy(), lamp=dict(matte(0.0), emission_luminance=294))
    mean, noise, error = {}, {}, {}
    for blur, spp in ((2, 64), (0, 256)):
        v = []
        for s in range(1, 17):
            r.render("glow", ball("g", 1) + "\n" + lamp, mats, "0 0.6 4", "0 0 0", size=32, spp=spp, depth=64, sky=False,
                     caustics=16 * spp // 64, blur=blur, fov=32, seed=s)
            v.append(r.pixels)
        m = [sum(p) / len(p) for p in v]
        mean[blur] = sum(m) / len(m)
        error[blur] = math.sqrt(sum((x - mean[blur]) ** 2 for x in m) / (len(m) - 1) / len(m)) / mean[blur]
        var = sum(sum((x - sum(q) / len(q)) ** 2 for x in q) / (len(q) - 1) for q in zip(*v)) / len(v[0])
        noise[blur] = math.sqrt(var * spp / 64) / mean[blur]
    limit = 0.015 + 3 * math.hypot(*error.values())
    ok = abs(mean[2] / mean[0] - 1) < min(limit, 0.2) and noise[2] < noise[0] / 3
    r.good &= ok
    print(f"glow of a small lamp: mean {mean[2] / mean[0] - 1:+.2%} (limit {limit:.2%}), noise {noise[0]:.2f} -> {noise[2]:.2f}: "
          f"{'ok' if ok else 'FAIL'}", flush=True)


def main():
    parts = dict(furnace=furnace, exact=exact, medium=medium, caustics=caustics, glow=glow)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bin", type=pathlib.Path, required=True)
    p.add_argument("--out", type=pathlib.Path, required=True)
    p.add_argument("--backend", default="cpu")
    p.add_argument("--only", choices=parts, action="append")
    a = p.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    r = Runner(a)
    for name in a.only or parts:
        parts[name](r)
    print("check_scatter:", "passed" if r.good else "FAILED")
    return 0 if r.good else 1


if __name__ == "__main__":
    sys.exit(main())
