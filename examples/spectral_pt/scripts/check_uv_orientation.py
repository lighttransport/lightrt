#!/usr/bin/env python3
"""UV orientation of the head-scan import (make_skin_scene.py --head).

The scan's texcoords follow the OBJ convention (v = 0 at the bottom row of
the colour map), not glTF's, so the import must not flip them; flipping put
the brows on the neck. This check needs no scan: it writes a .glb of a flat
50 cm square facing +Z with texcoords in that convention (v = 1 at the top
edge) and renders it through make_skin_scene.py --head --albedo-map twice:
map A has its dark half at the top of the image, map B is A flipped
vertically. The room, light and camera are the same in both renders, so in
the upper half of the frame A must be darker than B, and in the lower half
B darker than A (each by at least 20 %).

usage: check_uv_orientation.py --bin build/spectral_pt --skin-mtl build/skin_mtl
       --skin-maps build/skin_maps --out DIR [--backend cpu]
"""
import argparse
import json
import pathlib
import struct
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
DARK, LIGHT = (95, 60, 45), (205, 150, 130)
N = 32


def write_glb(path):
    h = 0.25
    pos = [(-h, -h, 0.0), (h, -h, 0.0), (h, h, 0.0), (-h, h, 0.0)]
    uv = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]  # v = 1 at the top edge
    idx = [0, 1, 2, 0, 2, 3]  # counter-clockwise seen from +Z
    bp = b"".join(struct.pack("<3f", *p) for p in pos)
    bu = b"".join(struct.pack("<2f", *t) for t in uv)
    bi = struct.pack("<6H", *idx) + b"\0\0"
    binary = bp + bu + bi
    j = {
        "asset": {"version": "2.0"},
        "buffers": [{"byteLength": len(binary)}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(bp)},
            {"buffer": 0, "byteOffset": len(bp), "byteLength": len(bu)},
            {"buffer": 0, "byteOffset": len(bp) + len(bu), "byteLength": 12},
        ],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
             "min": [-h, -h, 0.0], "max": [h, h, 0.0]},
            {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC2"},
            {"bufferView": 2, "componentType": 5123, "count": 6, "type": "SCALAR"},
        ],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1},
                                    "indices": 2}]}],
        "nodes": [{"mesh": 0}],
        "scenes": [{"nodes": [0]}],
        "scene": 0,
    }
    js = json.dumps(j).encode()
    js += b" " * (-len(js) % 4)
    body = (struct.pack("<II", len(js), 0x4E4F534A) + js +
            struct.pack("<II", len(binary), 0x004E4942) + binary)
    path.write_bytes(b"glTF" + struct.pack("<II", 2, 12 + len(body)) + body)


def write_map(path, dark_top):
    pix = bytearray()
    for y in range(N):  # row 0 is the top of the image
        top = y < N // 2
        pix += bytes(DARK if top == dark_top else LIGHT) * N
    path.write_bytes(b"P6\n%d %d\n255\n" % (N, N) + bytes(pix))


def read_ppm(path):
    b = path.read_bytes()
    parts, pos = [], 0
    while len(parts) < 4:
        while b[pos:pos + 1].isspace():
            pos += 1
        end = pos
        while not b[end:end + 1].isspace():
            end += 1
        parts.append(b[pos:end])
        pos = end
    w, h = int(parts[1]), int(parts[2])
    return w, h, b[pos + 1:]


def half_means(img):
    w, h, px = img
    lin = lambda v: (v / 255.0) ** 2.2
    acc = [0.0, 0.0]
    for y in range(h):
        for x in range(w):
            acc[0 if y < h // 2 else 1] += sum(lin(px[(y * w + x) * 3 + c]) for c in range(3))
    n = w * (h // 2)
    return acc[0] / n, acc[1] / n


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", type=pathlib.Path, required=True)
    ap.add_argument("--skin-mtl", type=pathlib.Path, required=True)
    ap.add_argument("--skin-maps", type=pathlib.Path, required=True)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    ap.add_argument("--backend", default="cpu")
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    glb = args.out / "square.glb"
    write_glb(glb)
    halves = {}
    for name, dark_top in (("A", True), ("B", False)):
        d = args.out / name
        d.mkdir(exist_ok=True)
        write_map(d / "map.ppm", dark_top)
        subprocess.run([sys.executable, str(HERE / "make_skin_scene.py"), "--out", str(d),
                        "--head", str(glb), "--albedo-map", str(d / "map.ppm"),
                        "--skin-mtl", str(args.skin_mtl), "--skin-maps", str(args.skin_maps),
                        "--no-detail", "--roughness", "0", "--ambient", "0.05",
                        "--torch-power", "0", "--front-camera", "--subdivide", "0"],
                       check=True, capture_output=True)
        subprocess.run([str(args.bin), str(d / "skin.obj"), "--w", "96", "--h", "96",
                        "--spp", "32", "--depth", "256", "--backend", args.backend,
                        "--exposure", "0.02", "--out", str(d / "r")],
                       check=True, capture_output=True)
        halves[name] = half_means(read_ppm(d / "r.ppm"))
    (at, ab), (bt, bb) = halves["A"], halves["B"]
    top, bottom = at / bt, bb / ab
    ok = top < 0.8 and bottom < 0.8
    print(f"check-uv ({args.backend}): upper half A/B {top:.3f}, lower half B/A {bottom:.3f} "
          f"(dark half where the map puts it: both < 0.8) " + ("passed" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
