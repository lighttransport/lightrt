#!/usr/bin/env python3
"""A lamp with a checkered emission graph against the same lamp built from plain tiles.

The tiles are separate quads of constant emission, sampled as ordinary lights, so the two
images share neither the choice of light nor the evaluation of its emission. Two sizes of
lamp with the same power light a floor and a wall. The images may differ by what two
images of the tiles with different random numbers do.

usage: check_emission.py --bin build/spectral_pt --out DIR [--backend cpu] [--spp 1024]
"""
import argparse
import pathlib
import subprocess
import sys

from spectral_exr import blocks, compare

N = 3
C3 = lambda n, v: f'<input name="{n}" type="color3" value="{v[0]:.7g}, {v[1]:.7g}, {v[2]:.7g}"/>'


def write(d, size, tiles):
    d.mkdir(parents=True, exist_ok=True)
    s, e = size/2, 1.6/size**2
    colours = [(e, .3*e, .05*e), (0, .1*e, .6*e)]
    quads = [("floor", "fm", (-1, 1), (1, -1), None), ("wall", "fm", None, None, None)]
    lamp = lambda i, j, k: (-s+size*i/k, -s+size*j/k)
    k = N if tiles else 1
    quads += [(f"lamp{i}{j}", f"t{(i+j) % 2}" if tiles else "lm", lamp(i, j, k), lamp(i+1, j+1, k), .8)
              for i in range(k) for j in range(k)]
    o, looks, n = [], "", 0
    for name, mat, a, b, y in quads:
        if name == "wall":
            v = [(-1, 0, -1), (1, 0, -1), (1, 1.2, -1), (-1, 1.2, -1)]
        else:
            h = y or 0
            v = [(a[0], h, a[1]), (b[0], h, a[1]), (b[0], h, b[1]), (a[0], h, b[1])]
        o += ["v %.7g %.7g %.7g" % p for p in v] + ["vt 0 0", "vt 1 0", "vt 1 1", "vt 0 1", f"o {name}",
             f"f {n+1}/{n+1} {n+2}/{n+2} {n+3}/{n+3}", f"f {n+1}/{n+1} {n+3}/{n+3} {n+4}/{n+4}"]
        looks += f'<materialassign name="a{name}" geom="{name}" material="{mat}"/>'
        n += 4
    (d/"s.obj").write_text("\n".join(o)+"\n")
    (d/"s.cam").write_text("eye 0 0.7 2.6\ntarget 0 0.35 0\nup 0 1 0\nfov 45\n")
    (d/"s.env").write_text("env_constant 380 400 0.02 0.02\n")
    glow = lambda name, colour: (f'<open_pbr_surface name="{name}s" type="surfaceshader">' + C3("base_color", (0, 0, 0)) +
                                 f'<input name="emission_luminance" type="float" value="1"/>{colour}</open_pbr_surface>')
    mats = glow("lm", '<input name="emission_color" type="color3" nodename="c"/>')
    mats += "".join(glow(f"t{i}", C3("emission_color", c)) for i, c in enumerate(colours))
    mats += ('<open_pbr_surface name="fms" type="surfaceshader">' + C3("base_color", (.7, .7, .7)) +
             '<input name="specular_roughness" type="float" value="0.25"/></open_pbr_surface>')
    mats += "".join(f'<surfacematerial name="{m}" type="material"><input name="surfaceshader" type="surfaceshader" '
                    f'nodename="{m}s"/></surfacematerial>' for m in ("lm", "t0", "t1", "fm"))
    (d/"s.mtlx").write_text('<?xml version="1.0"?>\n<materialx version="1.39">'
                            '<checkerboard name="c" type="color3">' + C3("color1", colours[1]) + C3("color2", colours[0]) +
                            f'<input name="uvtiling" type="vector2" value="{N}, {N}"/></checkerboard>'
                            f'{mats}<look name="l">{looks}</look></materialx>\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=1024)
    a = ap.parse_args()
    ok = True
    for size in (.2, .9):
        img = []
        for seed, tiles in ((1, False), (2, True), (3, True)):
            d = a.out/f"{size}_{'tiles' if tiles else 'graph'}"
            write(d, size, tiles)
            r = subprocess.run([str(a.bin), str(d/"s.obj"), "--mtlx", str(d/"s.mtlx"), "--cam", str(d/"s.cam"), "--env",
                                str(d/"s.env"), "--backend", a.backend, "--w", "128", "--h", "96", "--depth", "6", "--spp",
                                str(a.spp), "--seed", str(seed), "--out", str(d/a.backend)], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            img.append(blocks(d/f"{a.backend}.exr", 16))
        (e, m), (noise, _) = compare(img[0], img[1]), compare(img[2], img[1])
        ok &= e < 1.3*noise and abs(m) < .005
        print(f"    lamp {size}: textured against tiles: block RMS {e:.2%} (noise {noise:.2%}), mean {m:+.3%}")
    print("check_emission:", "passed" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
