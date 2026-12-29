#!/usr/bin/env python3
"""Glass in spectral_pt against mtlxrender --spectral --energy-mode conservative.

A glass sphere and block stand on a grey plate in a corner of a bright and a
dark wall, under a constant sky of radiance 1. Both renderers read the same
OBJ and .mtlx and share the BSDF code; the interior medium, light sampling
through glass, dispersion, path tracing and wavelength sampling differ. The
glTF cases must also give the image of the same glass in open_pbr_surface. The
images are compared on 16x16-pixel blocks. The random walk in thick glass is
what --energy-mode conservative turns on in mtlxrender.

With --resources the case chess renders MaterialX's unmodified chess set: 15
textured materials, two of them glass.

With --lights the scene has an area light and a sun instead, and --backend is
compared with the CPU of the same binary.

usage: check_glass_mtlx.py --bin build/spectral_pt --mtlxrender ../mtlxrender/build/mtlxrender --out DIR
       check_glass_mtlx.py --bin build/spectral_pt --lights --backend vk --out DIR
       [--resources MATERIALX/resources] [--backend cpu] [--spp 256] [--case NAME] [--jobs N]
"""
import argparse
import concurrent.futures
import os
import pathlib
import subprocess
import sys

import check_mtlx_graph as base

STD, PBR, GLTF = "standard_surface", "open_pbr_surface", "gltf_pbr"
CASES = {
    "clear": (STD, dict(transmission=1, specular_roughness=0, specular_IOR=1.52)),
    "tinted": (STD, dict(transmission=1, specular_roughness=0.1, transmission_color="0.2, 0.1, 1")),
    "depth": (STD, dict(transmission=1, specular_roughness=0.1, transmission_color="0.3, 0.8, 0.5",
                        transmission_depth=0.5)),
    "rough": (STD, dict(transmission=1, specular_roughness=0.5)),
    "half": (STD, dict(transmission=0.5, specular_roughness=0.3, base_color="0.8, 0.3, 0.2", coat=1)),
    "thin": (PBR, dict(transmission_weight=1, specular_roughness=0.3, transmission_color="0.9, 0.7, 0.4",
                       geometry_thin_walled=True)),
    "dispersive": (PBR, dict(transmission_weight=1, specular_roughness=0, transmission_dispersion_scale=1,
                             transmission_dispersion_abbe_number=20)),
    "film": (STD, dict(transmission=1, specular_roughness=0.1, thin_film_thickness=450, thin_film_IOR=1.4)),
    "bubble": (PBR, dict(transmission_weight=1, specular_roughness=0, specular_ior=1.0, thin_film_weight=1,
                         thin_film_thickness=0.5, thin_film_ior=1.4, geometry_thin_walled=True)),
    "gltf": (GLTF, dict(metallic=0, transmission=1, roughness=0.1, ior=1.5, dispersion=0.5,
                        attenuation_distance=0.5, attenuation_color="0.3, 0.8, 0.5")),
    "gltfclear": (GLTF, dict(metallic=0, transmission=1, roughness=0.1, ior=1.5, attenuation_color="0.3, 0.8, 0.5"))}
# what the glTF glass is in OpenPBR: the same image
TWIN = {"gltf": (PBR, dict(transmission_weight=1, specular_roughness=0.1, specular_ior=1.5, transmission_depth=0.5,
                           transmission_color="0.3, 0.8, 0.5", transmission_dispersion_scale=1,
                           transmission_dispersion_abbe_number=40)),
        "gltfclear": (PBR, dict(transmission_weight=1, specular_roughness=0.1, specular_ior=1.5))}


def surface(name, node, inputs):
    out = [f'  <{node} name="{name}_s" type="surfaceshader">']
    for k, v in inputs.items():
        kind = "boolean" if v is True else "color3" if isinstance(v, str) else "float"
        out.append(f'    <input name="{k}" type="{kind}" value="{"true" if v is True else v}"/>')
    return "\n".join(out + [f"  </{node}>", f'  <surfacematerial name="{name}_m" type="material">',
                            f'    <input name="surfaceshader" type="surfaceshader" nodename="{name}_s"/>',
                            "  </surfacematerial>"])


def block():
    """a closed box beside the ball, turned about y"""
    c, s, (hx, hy, hz), (x, y, z) = 0.88, 0.475, (0.16, 0.2, 0.16), (0.62, 0.22, 0.45)
    p = [((-1) ** (i + 1), (-1) ** (i // 2 + 1), (-1) ** (i // 4 + 1)) for i in range(8)]
    v = ["v %.6g %.6g %.6g" % (x + c * a * hx + s * d * hz, y + b * hy, z - s * a * hx + c * d * hz) for a, b, d in p]
    faces = [(1, 3, 4, 2), (5, 6, 8, 7), (1, 2, 6, 5), (3, 7, 8, 4), (1, 5, 7, 3), (2, 4, 8, 6)]
    n = [i - 9 for i in range(9)]
    return "\n".join(v + ["o block"] + ["f %d %d %d\nf %d %d %d" % (n[a], n[b], n[d], n[a], n[d], n[e])
                                        for a, b, d, e in faces]) + "\n"


def write(d, case, lights, twin=False):
    d.mkdir(parents=True, exist_ok=True)
    grey = {n: (STD, dict(base=1, base_color=f"{v}, {v}, {v}", specular_roughness=0.5))
            for n, v in (("plate", 0.4), ("bright", 0.8), ("dark", 0.03))}
    mats = {"glass": (TWIN if twin else CASES)[case], **grey}
    geoms = {"ball": "glass", "block": "glass", "plate": "plate", "bright": "bright", "dark": "dark"}
    text, env = base.obj() + block(), "env_constant 380 400 1 1\n"
    if lights:
        mats["lamp"] = ("lightbsdf_surface", dict(base_weight=0, emission_luminance=12, emission_color="1, 0.9, 0.7"))
        geoms["lamp"] = "lamp"
        text += ("v -0.4 1.5 0.2\nv 0 1.5 0.2\nv 0 1.5 0.6\nv -0.4 1.5 0.6\no lamp\nf -4 -3 -2\nf -4 -2 -1\n")
        env = "env_constant 380 400 0.2 0.2\nsun_constant 380 400 2000 1500\nsun_dir 0.3 1 0.8\nsun_half_angle 0.04\n"
    look = [f'    <materialassign name="{g}_a" geom="{g}" material="{m}_m"/>' for g, m in geoms.items()]
    (d / "s.mtlx").write_text("\n".join(
        ['<?xml version="1.0"?>', '<materialx version="1.39">'] + [surface(n, *m) for n, m in mats.items()]
        + ['  <look name="check">'] + look + ["  </look>", "</materialx>"]) + "\n")
    (d / "s.obj").write_text(text)
    (d / "s.cam").write_text("eye 0.5 0.9 2.4\ntarget 0 0.35 0\nup 0 1 0\nfov 38\n")
    (d / "s.env").write_text(env)


def write_chess(d):
    d.mkdir(parents=True, exist_ok=True)
    (d / "s.cam").write_text("eye 0.28 0.32 0.62\ntarget 0 0.03 0\nup 0 1 0\nfov 35\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")


def run(a, case, threads):
    d = a.out / case
    mesh, mtlx, load, view = d / "s.obj", d / "s.mtlx", "--obj", ("0.5,0.9,2.4", "0,0.35,0", "38")
    if case == "chess":
        mesh, load = a.resources.resolve() / "Geometry/chess_set.glb", "--gltf"
        mtlx = a.resources.resolve() / "Materials/Examples/StandardSurface/standard_surface_chess_set.mtlx"
        view = ("0.28,0.32,0.62", "0,0.03,0", "35")
        write_chess(d)
    else:
        write(d, case, a.lights)
    env = dict(os.environ, OMP_NUM_THREADS=str(threads), OMP_WAIT_POLICY="passive")
    size = ["--w", "160", "--h", "128", "--spp", str(a.spp)]
    scene = [str(a.bin), str(mesh), "--mtlx", str(mtlx), "--cam", str(d / "s.cam"),
             "--env", str(d / "s.env"), "--depth", "32"] + size
    if case in TWIN:
        write(d / "twin", case, a.lights, True)
        out = []
        for e in (d, d / "twin"):
            subprocess.run([str(a.bin), str(e / "s.obj"), "--mtlx", str(e / "s.mtlx"), "--cam", str(e / "s.cam"),
                            "--env", str(e / "s.env"), "--depth", "32", "--backend", a.backend, "--out", str(e / "same")]
                           + size, check=True, capture_output=True, env=env)
            out.append((e / "same.ppm").read_bytes())
        if out[0] != out[1]:
            return False, "not the image of the same glass in open_pbr_surface"
    if a.lights:
        for be in ("cpu", a.backend):
            if be != "cpu" or not (d / "cpu.exr").exists():
                subprocess.run(scene + ["--backend", be, "--out", str(d / be)], check=True, capture_output=True, env=env)
        r = subprocess.run([str(a.bin), "--diff", str(d / "cpu.exr"), str(d / f"{a.backend}.exr")],
                           capture_output=True, text=True)
        return r.returncode == 0, r.stdout.strip()
    ref = d / f"ref_{a.spp}.exr"
    if not ref.exists() or ref.stat().st_mtime < a.mtlxrender.stat().st_mtime:
        r = subprocess.run([str(a.mtlxrender), load, str(mesh), "--mtlx", str(mtlx), "--out",
                            str(ref), "--spectral", "--energy-mode", "conservative", "--light-spectrum", "E",
                            "--wavelength-sampling", "uniform", "--threads", str(threads), "--bounces", "32",
                            "--cam-eye", view[0], "--cam-target", view[1], "--cam-fov", view[2]] + size,
                           capture_output=True, text=True, env=env)
        if r.returncode or "failed to load" in r.stderr:
            ref.unlink(missing_ok=True)  # do not reuse it in the next run
            return False, "mtlxrender: " + r.stderr[-400:]
    r = subprocess.run(scene + ["--backend", a.backend, "--out", str(d / a.backend), "--check-rgb", str(ref)],
                       capture_output=True, text=True, env=env)
    line = [x for x in r.stdout.splitlines() if x.startswith("check-rgb")]
    return bool(line) and r.returncode == 0, line[0] if line else (r.stdout + r.stderr)[-400:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--mtlxrender", type=pathlib.Path)
    ap.add_argument("--resources", type=pathlib.Path)
    ap.add_argument("--lights", action="store_true")
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=256)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--case", action="append", choices=list(CASES) + ["chess"])
    a = ap.parse_args()
    if not a.lights and not a.mtlxrender:
        ap.error("--mtlxrender or --lights is required")
    cases = a.case or list(CASES) + (["chess"] if a.resources and not a.lights else [])
    if "chess" in cases and (a.lights or not a.resources):
        ap.error("the case chess needs --resources and --mtlxrender")
    threads = max(1, (os.cpu_count() or 1) // 2 // a.jobs)
    good = True
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for case, (ok, msg) in zip(cases, pool.map(lambda c: run(a, c, threads), cases)):
            print(f"    {case:10} {msg}", flush=True)
            good &= ok
    print("check_glass_mtlx:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
