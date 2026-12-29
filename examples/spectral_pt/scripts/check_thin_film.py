#!/usr/bin/env python3
"""Thin films on glass and opaque surfaces in spectral_pt.

A lossless film only divides the light. A soap bubble under a constant sky must
keep the sky's mean; a sphere of thick glass must have the same mean with a film
as without one (that glass alone already falls 0.5 % short of the sky). A flat film in front of a black plate, seen head on, shows its
reflectance, which is compared per 50 nm with a computation from complex
amplitudes. A flat metal and a flat black plastic under a film show theirs the
same way, the metal with the index the renderer makes from its colour. White
metal and plastic spheres with a film must not add light. See check_caustics.py for spectral glass caustics.

usage: check_thin_film.py --bin build/spectral_pt --out DIR [--backend cpu]
"""
import argparse
import cmath
import math
import pathlib
import subprocess
import sys

from spectral_exr import blocks, compare, read

WALL, FILM, NM = 1.5, 1.4, 450.0


def sphere(n=32, m=64):
    out = ["usemtl m"]
    for i in range(n + 1):
        t = math.pi * i / n
        for j in range(m):
            p = 2 * math.pi * j / m
            v = (math.sin(t) * math.cos(p), math.cos(t), -math.sin(t) * math.sin(p))
            out += ["v %.6f %.6f %.6f" % v, "vn %.6f %.6f %.6f" % v]
    for i in range(n):
        for j in range(m):
            a, b = i * m + j + 1, (i + 1) * m + j + 1
            c, d = (i + 1) * m + (j + 1) % m + 1, i * m + (j + 1) % m + 1
            out += ["f %d//%d %d//%d %d//%d" % (x, x, y, y, z, z) for x, y, z in ((a, b, c), (a, c, d))]
    return "\n".join(out) + "\n"


def quad(mtl, z, s):
    return (f"usemtl {mtl}\nv {-s} {-s} {z}\nv {s} {-s} {z}\nv {s} {s} {z}\nv {-s} {s} {z}\n"
            "f -4 -3 -2\nf -4 -2 -1\n")


def render(a, name, mesh, mtl, fov, spp, extra=()):
    d = a.out
    (d / f"{name}.mtl").write_text(mtl)
    (d / f"{name}.obj").write_text(f"mtllib {name}.mtl\n" + mesh)
    (d / "s.cam").write_text(f"eye 0 0 4\ntarget 0 0 0\nup 0 1 0\nfov {fov}\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")
    subprocess.run([str(a.bin), str(d / f"{name}.obj"), "--cam", str(d / "s.cam"), "--env", str(d / "s.env"),
                    "--w", "64", "--h", "64", "--spp", str(spp), "--depth", "32", "--backend", a.backend,
                    "--out", str(d / name), *extra], check=True, capture_output=True)
    w, h, rows = read(d / f"{name}.exr")
    return [sum(sum(r[j]) for r in rows) / (w * h) for j in range(len(rows[0]))]


def film_mtl(ior, film=NM, extra=""):
    return (f"newmtl m\nlb_transmission 1\nlb_roughness 0\nlb_ior {ior}\n"
            f"lb_thin_film_ior {FILM}\nlb_thin_film_thickness {film}\n{extra}")


def reflectance(nm):
    """Normal incidence from air through the film onto the wall's index."""
    r12, r23 = (1 - FILM) / (1 + FILM), (FILM - WALL) / (FILM + WALL)
    e = cmath.exp(4j * math.pi * FILM * NM / nm)
    return abs((r12 + r23 * e) / (1 + r12 * r23 * e)) ** 2


EDGE = 0.65  # LB_FILM_EDGE in lightbsdf.h


def metal_index(r):
    n = EDGE * (1 - r) / (1 + r) + (1 - EDGE) * (1 + math.sqrt(r)) / (1 - math.sqrt(r))
    return complex(n, math.sqrt((r * (n + 1) ** 2 - (n - 1) ** 2) / (1 - r)))


def stack(base, nf, d, nm):
    """Normal incidence from air through a film of index nf onto an index that may be complex."""
    a, b = (1 - nf) / (1 + nf), (nf - base) / (nf + base)
    e = cmath.exp(4j * math.pi * nf * d / nm)
    return abs((a + b * e) / (1 + a * b * e)) ** 2


def check_maps(a):
    """Plate halves sample the interiors of black and white map regions."""
    from check_surface_nodes import png
    mesh = quad("m", 0, 1).split("f -4")[0] + (
        "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nf 1/1 2/2 3/3\nf 1/1 3/3 4/4\n")
    png(a.out / "step.png", 16, 8, lambda x, y: (255 if x >= 8 else 0,) * 3)
    params = "newmtl m\nKd 0.55 0.55 0.55\nlb_metalness 1\nlb_roughness 0.1\n"
    film = "lb_thin_film_weight 1\nlb_thin_film_thickness 250\nlb_thin_film_ior 2.3\n"

    def image(name, extra):
        render(a, name, mesh, params + extra, 22, 16)
        return read(a.out / (name + ".exr"))[2]

    bare = image("map_bare", "")
    full = image("map_full", film)
    unit_ior = image("map_unit", film.replace("ior 2.3", "ior 1"))
    good = True
    for key in ("weight", "thickness", "ior"):
        got = image("map_" + key, film + f"map_lb_thin_film_{key} step.png\n")
        left = unit_ior if key == "ior" else bare
        for lo, hi, ref in ((8, 24, left), (40, 56, full)):
            error = max(abs(u-v) for y in range(8, 56) for j in range(80)
                        for u, v in zip(got[y][j][lo:hi], ref[y][j][lo:hi]))
            print(f"    mapped {key}, columns {lo}-{hi-1}: max absolute error {error:.3g}")
            good &= error < 1e-4
    return good


def check_disabled(a):
    """Compare every decoded float, including the sign of zero."""
    current = a.bin
    mesh = sphere()
    good = True
    for name, params in (("metal", "lb_metalness 1\n"), ("paint", "lb_ior 1.5\n"),
                         ("mixed", "lb_metalness 0.4\nlb_transmission 0.5\n"),
                         ("glass", "lb_transmission 1\n"), ("coat", "lb_coat 0.8\n"),
                         ("wave", "lb_metalness 1\nlb_wave 1\n")):
        mtl = "newmtl m\nKd 0.7 0.5 0.3\nlb_roughness 0.25\n" + params

        def pixels(tag, extra):
            render(a, tag, mesh, mtl + extra, 35, 16)
            return b"".join(b.tobytes() for row in read(a.out / (tag + ".exr"))[2] for b in row)

        a.bin = a.baseline
        reference = pixels(name + "_reference", "")
        a.bin = current
        for label, extra in (("absent", ""), ("zero", "lb_thin_film_thickness 0\n"),
                             ("off", "lb_thin_film_weight 0\nlb_thin_film_thickness 250\n")):
            same = pixels(name + "_" + label, extra) == reference
            print(name, label, "identical" if same else "FAILED")
            good &= same
    return good


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--baseline", type=pathlib.Path, help="only check disabled films against this binary")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    good = True

    if a.baseline:
        return 0 if check_disabled(a) else 1

    sky = render(a, "sky", quad("m", 10, 0.001), "newmtl m\nKd 0 0 0\n", 35, 256)
    bubble = render(a, "bubble", sphere(), film_mtl(1.0, extra="lb_thin_walled 1\n"), 35, 256)
    ratio = sum(bubble) / sum(sky) - 1
    print(f"    bubble   furnace: mean {100 * ratio:+.3f} % of the sky (limit 0.5 %)")
    good &= abs(ratio) < 5e-3
    film = render(a, "thick", sphere(), film_mtl(WALL), 35, 256)
    bare = render(a, "bare", sphere(), film_mtl(WALL, 0), 35, 256)
    ratio = sum(film) / sum(bare) - 1
    print(f"    thick    furnace: mean {100 * ratio:+.3f} % of the glass without a film (limit 0.1 %)")
    good &= abs(ratio) < 1e-3

    mesh = quad("m", 0, 1) + quad("black", -0.2, 3)
    mtl = film_mtl(WALL, extra="lb_thin_walled 1\n") + "newmtl black\nKd 0 0 0\nlb_specular 0\n"
    got = render(a, "flat", mesh, mtl, 5, 16384)
    worst = 0.0
    for g in range(0, 80, 10):
        want = sum(reflectance(380 + 5 * j + k + 0.5) for j in range(g, g + 10) for k in range(5)) / 50
        worst = max(worst, abs(sum(got[g:g + 10]) / sum(sky[g:g + 10]) / want - 1))
    print(f"    flat     reflectance: worst of 8 bands {100 * worst:.3f} % (limit 1 %)")
    good &= worst < 0.01
    # opaque: the material's film against the exact stack, and no light gained
    plate = quad("m", 0, 1)
    for name, base, nf, d, mtl in (
            ("metal", metal_index(0.55), 2.4, 180.0, "Kd 0.55 0.55 0.55\nlb_metalness 1\n"),
            ("plastic", 1.5, 1.8, 300.0, "Kd 0 0 0\nlb_ior 1.5\n")):
        got = render(a, name, plate, f"newmtl m\n{mtl}lb_roughness 0.02\nlb_thin_film_ior {nf}\n"
                     f"lb_thin_film_thickness {d}\n", 5, 16384)
        worst = 0.0
        for g in range(0, 80, 10):
            want = sum(stack(base, nf, d, 380 + 5 * j + k + 0.5) for j in range(g, g + 10) for k in range(5)) / 50
            worst = max(worst, abs(sum(got[g:g + 10]) / sum(sky[g:g + 10]) - want))
        print(f"    {name:8s} reflectance: worst of 8 bands off by {worst:.4f} (limit 0.01)")
        good &= worst < 0.01
    for name, mtl in (("whitemetal", "lb_metalness 1\n"), ("whiteplastic", "lb_ior 1.5\n")):
        got = render(a, name, sphere(), f"newmtl m\nKd 1 1 1\n{mtl}lb_roughness 0.3\nlb_thin_film_ior 2.2\n"
                     "lb_thin_film_thickness 250\n", 35, 256)
        ratio = sum(got) / sum(sky)
        print(f"    {name:12s} furnace: {100 * ratio:.2f} % of the sky (limit 100.1 %)")
        good &= 0.5 < ratio < 1.001

    good &= check_maps(a)

    # A single image exercises oblique incidence, the partial dielectric
    # budget, the tinted metal and the coat. Compare individual spectral pixels.
    if a.backend != "cpu":
        mtl = ("newmtl m\nKd 0.7 0.3 0.1\nlb_roughness 0.35\nlb_metalness 0.45\n"
               "lb_coat 0.3\nlb_thin_film_weight 0.6\nlb_thin_film_ior 2.3\nlb_thin_film_thickness 530\n")
        backend = a.backend
        for a.backend in ("cpu", backend):
            render(a, "mixed_" + a.backend, sphere(), mtl, 35, 64)
        error, mean = compare(blocks(a.out / f"mixed_{backend}.exr", 1), blocks(a.out / "mixed_cpu.exr", 1))
        print(f"    mixed {backend} versus cpu: relative RMS {error:.3%}, mean {mean:+.3%}")
        good &= error < .01 and abs(mean) < .001

    print("check_thin_film:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
