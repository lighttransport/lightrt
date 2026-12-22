#!/usr/bin/env python3
"""MaterialX graphs in spectral_pt against mtlxrender --spectral.

A sphere of the tested material stands on a plate of the same material in a
corner of a bright and a dark wall, under a constant sky of radiance 1. Both
renderers read the same OBJ and .mtlx. They share the BSDF code and the file
loaders; graph evaluation (compiled here, interpreted there), texture
filtering, path tracing and wavelength sampling differ. The images (linear
sRGB) are compared on 16x16-pixel blocks.

usage: check_mtlx_graph.py --bin build/spectral_pt --mtlxrender ../mtlxrender/build/mtlxrender
       --resources <MaterialX>/resources --out DIR [--backend cpu] [--spp 256] [--case NAME] [--jobs N]
"""
import argparse
import concurrent.futures
import math
import os
import pathlib
import subprocess
import sys

EXAMPLES = "Materials/Examples/StandardSurface/standard_surface_%s.mtlx"
CASES = {"brass": "brass_tiled", "wood": "wood_tiled", "brick": "brick_procedural", "marble": "marble_solid",
         "onyx": "onyx_hextiled", "wave": None, "glow": None}
# Limit on the block RMS in percent. A normal map can reflect light below the
# surface: mtlxrender follows that ray into the object, spectral_pt drops it.
# With such rays followed, brick agrees like the others (0.9 %, mean -0.05 %).
LIMIT = {"brick": 2.0}
# metal whose roughness height, correlation length and colour vary over the surface, diffracting in all orders
WAVE = """<?xml version="1.0"?>
<materialx version="1.39">
  <nodegraph name="g">
    <tiledimage name="color" type="color3">
      <input name="file" type="filename" value="brass_color.jpg" colorspace="srgb_texture"/>
      <input name="uvtiling" type="vector2" value="2, 2"/>
    </tiledimage>
    <tiledimage name="grey" type="float">
      <input name="file" type="filename" value="brass_roughness.jpg"/>
      <input name="uvtiling" type="vector2" value="2, 2"/>
    </tiledimage>
    <remap name="height" type="float">
      <input name="in" type="float" nodename="grey"/>
      <input name="outlow" type="float" value="20"/>
      <input name="outhigh" type="float" value="160"/>
    </remap>
    <noise3d name="noise" type="float">
      <input name="position" type="vector3" nodename="scaled"/>
    </noise3d>
    <position name="p" type="vector3"/>
    <multiply name="scaled" type="vector3">
      <input name="in1" type="vector3" nodename="p"/>
      <input name="in2" type="float" value="4"/>
    </multiply>
    <range name="length" type="float">
      <input name="in" type="float" nodename="noise"/>
      <input name="inlow" type="float" value="-0.5"/>
      <input name="inhigh" type="float" value="0.5"/>
      <input name="outlow" type="float" value="1500"/>
      <input name="outhigh" type="float" value="4000"/>
      <input name="doclamp" type="boolean" value="true"/>
    </range>
    <output name="color_out" type="color3" nodename="color"/>
    <output name="height_out" type="float" nodename="height"/>
    <output name="length_out" type="float" nodename="length"/>
  </nodegraph>
  <spectrum8_from_color3 name="lifted" type="spectrum8">
    <input name="in" type="color3" nodegraph="g" output="color_out"/>
  </spectrum8_from_color3>
  <lightbsdf_wave_surface name="wave_s" type="surfaceshader">
    <input name="base_color" type="spectrum8" nodename="lifted"/>
    <input name="base_metalness" type="float" value="1"/>
    <input name="wave_weight" type="float" value="1"/>
    <input name="wave_all_orders" type="float" value="1"/>
    <input name="height_rms_nm" type="float" nodegraph="g" output="height_out"/>
    <input name="correlation_length_nm" type="float" nodegraph="g" output="length_out"/>
  </lightbsdf_wave_surface>
  <surfacematerial name="wave_m" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="wave_s"/>
  </surfacematerial>
</materialx>
"""
# emission whose colour and strength vary: a texture seen through a pattern of discs
GLOW = """<?xml version="1.0"?>
<materialx version="1.39">
  <nodegraph name="g">
    <tiledimage name="color" type="color3">
      <input name="file" type="filename" value="brass_color.jpg" colorspace="srgb_texture"/>
      <input name="uvtiling" type="vector2" value="2, 2"/>
    </tiledimage>
    <tiledcircles name="discs" type="color3">
      <input name="uvtiling" type="vector2" value="6, 6"/>
      <input name="size" type="float" value="0.6"/>
      <input name="staggered" type="boolean" value="true"/>
    </tiledcircles>
    <extract name="mask" type="float">
      <input name="in" type="color3" nodename="discs"/>
      <input name="index" type="integer" value="0"/>
    </extract>
    <output name="color_out" type="color3" nodename="color"/>
    <output name="mask_out" type="float" nodename="mask"/>
  </nodegraph>
  <standard_surface name="glow_s" type="surfaceshader">
    <input name="base_color" type="color3" value="0.3, 0.3, 0.3"/>
    <input name="specular_roughness" type="float" value="0.5"/>
    <input name="emission" type="float" nodegraph="g" output="mask_out"/>
    <input name="emission_color" type="color3" nodegraph="g" output="color_out"/>
  </standard_surface>
  <surfacematerial name="glow_m" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="glow_s"/>
  </surfacematerial>
</materialx>
"""
QUADS = {"plate": [(-1, 0, 1), (1, 0, 1), (1, 0, -1), (-1, 0, -1)],
         "bright": [(-1, 0, -1), (0, 0, -1), (0, 1, -1), (-1, 1, -1)],
         "dark": [(0, 0, -1), (1, 0, -1), (1, 1, -1), (0, 1, -1)]}


def obj():
    out, nv = [], 0
    for name, quad in QUADS.items():
        out += ["v %g %g %g" % p for p in quad] + ["vt 0 0", "vt 1 0", "vt 1 1", "vt 0 1"]
        n = (0, 1, 0) if name == "plate" else (0, 0, 1)
        out += ["vn %g %g %g" % n] * 4 + [f"o {name}"]
        a = nv + 1
        out += ["f " + " ".join(f"{a+k}/{a+k}/{a+k}" for k in t) for t in ((0, 1, 2), (0, 2, 3))]
        nv += 4
    nu, nw, r, c = 64, 32, 0.45, (-0.1, 0.46, 0.1)
    for j in range(nw + 1):
        for i in range(nu + 1):
            t, p = math.pi * j / nw, 2 * math.pi * i / nu
            d = (math.sin(t) * math.cos(p), -math.cos(t), -math.sin(t) * math.sin(p))
            out += ["v %.9g %.9g %.9g" % tuple(c[k] + r * d[k] for k in range(3)),
                    "vt %.9g %.9g" % (2 * i / nu, j / nw), "vn %.9g %.9g %.9g" % d]
    out.append("o ball")
    for j in range(nw):
        for i in range(nu):
            a = nv + 1 + j * (nu + 1) + i
            q = (a, a + 1, a + nu + 2, a + nu + 1)
            for t in ((q[0], q[1], q[2]), (q[0], q[2], q[3])):
                if not (j == 0 and t == (q[0], q[1], q[2])) and not (j == nw - 1 and t == (q[0], q[2], q[3])):
                    out.append("f " + " ".join(f"{k}/{k}/{k}" for k in t))
    return "\n".join(out) + "\n"


def write(d, res, case):
    d.mkdir(parents=True, exist_ok=True)
    text = (res / (EXAMPLES % CASES[case])).read_text() if CASES[case] else WAVE if case == "wave" else GLOW
    text = text.replace("../../../Images/", "")  # found in d/Images
    material = text.split("<surfacematerial")[-1].split('name="')[1].split('"')[0]
    extra = ""
    for name, v in (("bright", 0.8), ("dark", 0.03)):
        extra += f"""  <standard_surface name="{name}_s" type="surfaceshader">
    <input name="base" type="float" value="1"/>
    <input name="base_color" type="color3" value="{v}, {v}, {v}"/>
    <input name="specular_roughness" type="float" value="0.5"/>
  </standard_surface>
  <surfacematerial name="{name}_m" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="{name}_s"/>
  </surfacematerial>
"""
    extra += '  <look name="check">\n'
    for geom, m in (("plate", material), ("ball", material), ("bright", "bright_m"), ("dark", "dark_m")):
        extra += f'    <materialassign name="{geom}_a" geom="{geom}" material="{m}"/>\n'
    (d / "s.mtlx").write_text(text.replace("</materialx>", extra + "  </look>\n</materialx>"))
    images = d / "Images"
    if not images.exists():
        images.symlink_to((res / "Images").resolve())
    (d / "s.obj").write_text(obj())
    (d / "s.cam").write_text("eye 0.5 0.9 2.4\ntarget 0 0.35 0\nup 0 1 0\nfov 38\n")
    (d / "s.env").write_text("env_constant 380 400 1 1\n")


def run(a, case, threads):
    d = a.out / case
    write(d, a.resources, case)
    env = dict(os.environ, OMP_NUM_THREADS=str(threads))
    size = ["--w", "160", "--h", "128", "--spp", str(a.spp)]
    ref = d / f"ref_{a.spp}.exr"
    if not ref.exists() or ref.stat().st_mtime < a.mtlxrender.stat().st_mtime:
        r = subprocess.run([str(a.mtlxrender), "--obj", str(d / "s.obj"), "--mtlx", str(d / "s.mtlx"), "--out",
                            str(ref), "--spectral", "--light-spectrum", "E", "--wavelength-sampling", "uniform",
                            "--threads", str(threads), "--bounces", "16", "--cam-eye", "0.5,0.9,2.4", "--cam-target", "0,0.35,0", "--cam-fov",
                            "38"] + size, capture_output=True, text=True, env=env)
        if r.returncode or "failed to load" in r.stderr:
            ref.unlink(missing_ok=True)  # do not reuse it in the next run
            return False, "mtlxrender: " + r.stderr[-400:]
    r = subprocess.run([str(a.bin), str(d / "s.obj"), "--mtlx", str(d / "s.mtlx"), "--backend", a.backend, "--depth",
                        "16", "--out", str(d / a.backend), "--check-rgb", str(ref)] + size, capture_output=True,
                       text=True, env=env)
    line = [x for x in r.stdout.splitlines() if x.startswith("check-rgb")]
    ok = bool(line) and "failed to load" not in r.stderr and float(line[0].split()[3]) < LIMIT.get(case, 1.0)
    return ok, line[0] if line else (r.stdout + r.stderr)[-400:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--mtlxrender", required=True, type=pathlib.Path)
    ap.add_argument("--resources", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=256)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--case", action="append", choices=list(CASES))
    a = ap.parse_args()
    cases = a.case or list(CASES)
    threads = max(1, (os.cpu_count() or 1) // 2 // a.jobs)
    good = True
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for case, (ok, msg) in zip(cases, pool.map(lambda c: run(a, c, threads), cases)):
            print(f"    {case:8} {msg}", flush=True)
            good &= ok
    print("check_mtlx_graph:", "passed" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
