#!/usr/bin/env python3
"""spectral_pt --mipmaps on a floor of small tiles that runs to the horizon.

The reference is the plain image at many samples. With mip levels a few-sample
image must be closer to it than without, and at the reference's own sample count
the two must agree, because the footprint of a path shrinks with the samples.
A glossy ball shows the floor at second hand. With --backend other than cpu the
images are also compared with the CPU's.

usage: check_mipmaps.py --bin build/spectral_pt --resources <MaterialX>/resources --out DIR
       [--backend cpu] [--ref-spp 4096]
"""
import argparse
import os
import pathlib
import re
import subprocess
import sys

import check_mtlx_graph as base

MTLX = """<?xml version="1.0"?>
<materialx version="1.39">
  <tiledimage name="color" type="color3">
    <input name="file" type="filename" value="grid.png" colorspace="srgb_texture"/>
    <input name="uvtiling" type="vector2" value="60, 60"/>
  </tiledimage>
  <standard_surface name="floor_s" type="surfaceshader">
    <input name="base" type="float" value="1"/>
    <input name="base_color" type="color3" nodename="color"/>
    <input name="specular" type="float" value="0"/>
  </standard_surface>
  <surfacematerial name="floor_m" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="floor_s"/>
  </surfacematerial>
  <standard_surface name="ball_s" type="surfaceshader">
    <input name="metalness" type="float" value="1"/>
    <input name="base_color" type="color3" value="0.9, 0.9, 0.9"/>
    <input name="specular_roughness" type="float" value="0.15"/>
  </standard_surface>
  <surfacematerial name="ball_m" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="ball_s"/>
  </surfacematerial>
  <look name="check">
    <materialassign name="floor_a" geom="floor" material="floor_m"/>
    <materialassign name="ball_a" geom="ball" material="ball_m"/>
  </look>
</materialx>
"""


def write(d, res):
    d.mkdir(parents=True, exist_ok=True)
    (d / "s.mtlx").write_text(MTLX)
    if not (d / "Images").exists():
        (d / "Images").symlink_to((res / "Images").resolve())
    ball = base.obj().split("o dark\n")[1].split("\n", 2)[2]  # vertices and faces after the quads
    quad = "v -12 0 2\nv 12 0 2\nv 12 0 -22\nv -12 0 -22\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n" + "vn 0 1 0\n" * 4
    pad = "v 0 0 0\nvt 0 0\nvn 0 1 0\n" * 8  # keeps the ball's indices
    (d / "s.obj").write_text(quad + pad + ball + "o floor\nf 1/1/1 2/2/2 3/3/3\nf 1/1/1 3/3/3 4/4/4\n")
    (d / "s.cam").write_text("eye 0.3 0.9 2.4\ntarget 0 0.45 0\nup 0 1 0\nfov 38\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--resources", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--ref-spp", type=int, default=4096)
    a = ap.parse_args()
    write(a.out, a.resources)
    env = dict(os.environ, OMP_WAIT_POLICY="passive")

    def render(name, spp, mips, backend=a.backend, seed=1):
        cmd = [str(a.bin.resolve()), "s.obj", "--mtlx", "s.mtlx", "--cam", "s.cam", "--env", "s.env", "--w", "160", "--h", "128",
               "--depth", "4", "--spp", str(spp), "--seed", str(seed), "--backend", backend, "--out", name]
        r = subprocess.run(cmd + (["--mipmaps"] if mips else []), cwd=a.out, capture_output=True, text=True, env=env)
        if r.returncode or "failed to load" in r.stderr:
            sys.exit("check_mipmaps: " + r.stderr[-400:])
        return a.out / f"{name}.exr"

    def luminance(exr):
        w, h, _, px = exr.with_suffix(".ppm").read_bytes().split(b"\n", 1)[1].replace(b"\n", b" ", 2).split(b" ", 3)
        n = int(w) * int(h) * 3
        v = [(x / 255 / 12.92 if x <= 10 else ((x / 255 + 0.055) / 1.055) ** 2.4) for x in px[-n:]]
        return [0.2126 * v[i] + 0.7152 * v[i + 1] + 0.0722 * v[i + 2] for i in range(0, n, 3)]

    def error(x, y):  # of the luminance: the bands of a few-sample image are mostly wavelength noise
        x, y = luminance(x), luminance(y)
        mean = sum(y) / len(y)
        return (sum((p - q) ** 2 for p, q in zip(x, y)) / len(y)) ** 0.5 / mean, sum(x) / len(x) / mean

    def diff(x, y):
        r = subprocess.run([str(a.bin), "--diff", str(x), str(y)], capture_output=True, text=True).stdout
        return float(re.search(r"rel RMSE (\S+),", r)[1]), float(re.search(r"mean ratio (\S+)", r)[1])

    be, good = a.backend, True
    ref = render(f"ref_{be}", a.ref_spp, False, seed=2)
    for spp in (1, 4, 16):
        (e0, _), (e1, m1) = (error(render(f"{be}_{spp}_{k}", spp, k), ref) for k in (0, 1))
        ok = e1 < e0
        good &= ok
        print(f"    {spp:4} samples: luminance RMSE {e0:.4f} without, {e1:.4f} with mip levels, mean ratio {m1:.5f}{'' if ok else '  FAIL'}")
    e0, _ = error(render(f"{be}_many_0", a.ref_spp, False), ref)
    e1, m1 = error(render(f"{be}_many_1", a.ref_spp, True), ref)
    ok = e1 < 1.2 * e0 and abs(m1 - 1) < 1e-3
    good &= ok
    print(f"    {a.ref_spp:4} samples: luminance RMSE {e0:.4f} without, {e1:.4f} with mip levels, mean ratio {m1:.5f}{'' if ok else '  FAIL'}")
    if be != "cpu":
        e, m = diff(render("cpu_4", 4, True, "cpu"), a.out / f"{be}_4_1.exr")
        good &= e < 1e-2
        print(f"    {be} against cpu: rel RMSE {e:.1e}")
    print("check_mipmaps:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
