#!/usr/bin/env python3
"""Detail contrast of mapped skin boundary layers (skin_maps --texel-mm).

A flat skin slab under a constant sky, seen straight down, carries a 64x64
colour map at 1 mm per texel: dark stripes (1 or 3 texels wide, every 16
texels) on bright skin. Light leaving under a stripe entered partly through
the bright skin around it, so a stripe can look lighter than its colour. The
reference is the dark/bright ratio of two uniform slabs, one of each colour
(no spreading between colours). The check passes when the stripes keep that
contrast:
  red  (2 mm diffusion, the one the split corrects): 1- and 3-texel stripes
       within 6 % of the reference;
  green, blue (under a texel): 3-texel stripes within 3 %.
(1-texel green/blue stripes are lighter through bilinear texture filtering
alone, which no boundary layer can undo; they are reported, not checked.)

usage: check_map_detail.py --bin build/spectral_pt --skin-maps build/skin_maps
       --out DIR [--backend cpu] [--sqrt]   (--sqrt: the old square-root maps)
"""
import argparse
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from make_skin_scene import Obj, write_scene  # noqa: E402

N, H = 64, 0.032  # 64 texels over 64 mm
PERIOD = 16
BRIGHT, DARK = (205, 150, 130), (95, 60, 45)
FOV_HALF = 0.5 * 0.05240778  # half-width seen at 0.5 m with fov 6 deg


def scene(args, out, pattern, width):
    out.mkdir(parents=True, exist_ok=True)
    pix = bytearray()
    for y in range(N):
        for x in range(N):
            dark = pattern == "dark" or (pattern == "stripe" and x % PERIOD < width)
            pix += bytes(DARK if dark else BRIGHT)
    (out / "map.ppm").write_bytes(b"P6\n%d %d\n255\n" % (N, N) + bytes(pix))
    cmd = [str(args.skin_maps), str(out / "map.ppm"), str(out), "--blood-ref", "0.02"]
    if not args.sqrt:
        cmd += ["--texel-mm", "1"]
    lines = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout
    mtl = ["newmtl skin"] + [l for l in lines.splitlines() if not l.startswith("# ")] + [""]
    obj = Obj()
    span = lambda p: ((p[0] + H) / (2 * H), 1.0 - (p[2] + H) / (2 * H))
    obj.box("skin", (-H, -0.4, -H), (H, 0.0, H), uv=span)
    write_scene(out, obj, mtl, "eye 0 0.5 0\ntarget 0 0 0\nup 0 0 -1\nfov 6\n",
                "env_constant 380 400 1 1\n", "# check_map_detail.py\n")
    subprocess.run([str(args.bin), str(out / "skin.obj"), "--w", "192", "--h", "192",
                    "--spp", str(args.spp), "--depth", "4096", "--backend", args.backend,
                    "--exposure", "1", "--out", str(out / "r")],
                   check=True, capture_output=True)
    return read_ppm(out / "r.ppm")


def read_ppm(path):
    b = path.read_bytes()
    parts, pos = [], 0
    while len(parts) < 4:  # P6 w h maxval
        while b[pos:pos + 1].isspace():
            pos += 1
        end = pos
        while not b[end:end + 1].isspace():
            end += 1
        parts.append(b[pos:end])
        pos = end
    w, h = int(parts[1]), int(parts[2])
    return w, h, b[pos + 1:]


def lin(v):  # inverse sRGB OETF
    c = v / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def band_mean(img, ch, lo, hi):
    """Mean linear value of channel ch over columns whose texel coordinate
    (mod PERIOD) lies in [lo, hi), central half of the rows."""
    w, h, px = img
    acc, cnt = 0.0, 0
    for x in range(w):
        t = ((-FOV_HALF + (x + 0.5) / w * 2 * FOV_HALF) + H) / 0.001
        if not (lo <= t % PERIOD < hi):
            continue
        for y in range(h // 4, 3 * h // 4):
            acc += lin(px[(y * w + x) * 3 + ch])
            cnt += 1
    return acc / cnt


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", type=pathlib.Path, required=True)
    ap.add_argument("--skin-maps", type=pathlib.Path, required=True)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=256)
    ap.add_argument("--sqrt", action="store_true")
    args = ap.parse_args()
    ud = scene(args, args.out / "dark", "dark", 0)
    ub = scene(args, args.out / "bright", "bright", 0)
    target = [band_mean(ud, c, 0, PERIOD) / band_mean(ub, c, 0, PERIOD) for c in range(3)]
    ok = True
    for width in (1, 3):
        img = scene(args, args.out / f"stripe{width}", "stripe", width)
        c0 = width / 2.0
        c1 = (width + PERIOD) / 2.0
        for c, name in enumerate("RGB"):
            got = band_mean(img, c, c0 - 0.25, c0 + 0.25) / band_mean(img, c, c1 - 0.5, c1 + 0.5)
            err = got / target[c] - 1.0
            tol = 0.06 if c == 0 else (0.03 if width == 3 else None)
            bad = tol is not None and abs(err) > tol
            ok = ok and not bad
            print(f"  {width}-texel stripe {name}: dark/bright {got:.3f}, uniform maps "
                  f"{target[c]:.3f} ({100 * err:+.1f} %)" +
                  ("" if tol is None else f"  tolerance {100 * tol:.0f} %") +
                  ("  FAIL" if bad else ""))
    print(f"check-map-detail ({'sqrt' if args.sqrt else 'texel-mm'}, {args.backend}): "
          + ("passed" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
