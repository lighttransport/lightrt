#!/usr/bin/env python3
"""Thin films on glass in spectral_pt.

A lossless film only divides the light. A soap bubble under a constant sky must
keep the sky's mean; a sphere of thick glass must have the same mean with a film
as without one (that glass alone already falls 0.5 % short of the sky). A flat film in front of a black plate, seen head on, shows its
reflectance, which is compared per 50 nm with a computation from complex
amplitudes.

usage: check_thin_film.py --bin build/spectral_pt --out DIR [--backend cpu]
"""
import argparse
import cmath
import math
import pathlib
import subprocess
import sys

from spectral_exr import read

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


def render(a, name, mesh, mtl, fov, spp):
    d = a.out
    (d / f"{name}.mtl").write_text(mtl)
    (d / f"{name}.obj").write_text(f"mtllib {name}.mtl\n" + mesh)
    (d / "s.cam").write_text(f"eye 0 0 4\ntarget 0 0 0\nup 0 1 0\nfov {fov}\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")
    subprocess.run([str(a.bin), str(d / f"{name}.obj"), "--cam", str(d / "s.cam"), "--env", str(d / "s.env"),
                    "--w", "64", "--h", "64", "--spp", str(spp), "--depth", "32", "--backend", a.backend,
                    "--out", str(d / name)], check=True, capture_output=True)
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    good = True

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
    print("check_thin_film:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
