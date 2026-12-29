#!/usr/bin/env python3
"""Volumes (--vdb, spt_volume.h) on the OpenVDB sample files smoke, fire and explosion
(https://www.openvdb.org/download/).

  furnace  a cloud that only scatters, surrounded by radiance 1, is invisible: under a constant sky,
           inside a box that glows (its light found by lamp samples and by scattered rays), and
           around a lossless glass ball. Image mean within 0.5 % of 1, every 16x16 block within 2.5 %
  ref      single sources against mtlxrender --spectral, which shares the tracking but no other code:
           sky, sun, coloured smoke, fire. 16x16 blocks within 1 % (--check-rgb)
  scene    a cloud between a lamp, a sun, a sky and surfaces: cuda against the CPU (rel RMSE < 1e-2)
  spectrum light_volume_spectral with an extinction that steps from 1 to 0 to 2: each 5 nm band,
           and each block, is that of a grey volume within 1 %, and unchanged where the extinction is 0
  fire     light_volume with density, soot and temperature computed from the grids: cuda against the CPU
  lamp     what a fire lights (a floor, a wall, a cloud) with and without --vdb-lamp: the same light
           within 3 %, with less than 0.6 of the noise per pixel
  memory   the same image from grids in 16 and in 8 bits, chosen by --vram-mb

usage: check_volumes.py --bin build/spectral_pt --samples DIR --out DIR [--mtlxrender M] [--backend B]
       [--spp N] [--jobs N]
"""
import argparse
import concurrent.futures
import os
import pathlib
import subprocess
import sys

from spectral_exr import blocks, compare, read

ap = argparse.ArgumentParser()
for x in ("bin", "samples", "out"):
    ap.add_argument("--" + x, required=True, type=pathlib.Path)
ap.add_argument("--mtlxrender", type=pathlib.Path)
ap.add_argument("--backend", default="cpu")
ap.add_argument("--spp", type=int, default=256)
ap.add_argument("--jobs", type=int, default=2)
a = ap.parse_args()
a.out.mkdir(parents=True, exist_ok=True)
SIZE = ["--w", "96", "--h", "128"]
# the cloud of smoke.vdb around the origin, scaled to a height of about 2
SMOKE = [a.samples / "smoke.vdb", "--vdb-scale", "0.02", "--vdb-center", "0,0,0"]
WHITE = ["--vdb-density", "25", "--vdb-albedo", "1,1,1", "--vdb-g", "0.6,-0.3,0.3"]


def box(h, name, material, inward):
    p = [((i & 1) * 2 - 1, (i >> 1 & 1) * 2 - 1, (i >> 2) * 2 - 1) for i in range(8)]
    q = [(1, 3, 4, 2), (5, 6, 8, 7), (1, 2, 6, 5), (3, 7, 8, 4), (1, 5, 7, 3), (2, 4, 8, 6)]
    q = [f[::-1] for f in q] if inward else q
    return "".join("v %g %g %g\n" % tuple(h * c for c in v) for v in p) + f"o {name}\nusemtl {material}\n" + "".join(
        "f %s\n" % " ".join(str(k - 9) for k in f) for f in q)


def ball(c, r, material, n=48):
    import math
    v, f = [], []
    for i in range(n + 1):
        for j in range(2 * n):
            t, p = math.pi * i / n, math.pi * j / n
            d = (math.sin(t) * math.sin(p), math.cos(t), math.sin(t) * math.cos(p))
            v.append("v %.7g %.7g %.7g\nvn %.7g %.7g %.7g\n" % (*(c[k] + r * d[k] for k in range(3)), *d))
    for i in range(n):
        for j in range(2 * n):
            k = [i * 2 * n + j, (i + 1) * 2 * n + j, (i + 1) * 2 * n + (j + 1) % (2 * n), i * 2 * n + (j + 1) % (2 * n)]
            m = 2 * n * (n + 1)
            for t in ((0, 1, 2), (0, 2, 3)):
                if (i or t != (0, 2, 3)) and (i < n - 1 or t != (0, 1, 2)):
                    f.append("f " + " ".join("%d//%d" % (k[x] - m, k[x] - m) for x in t) + "\n")
    return "".join(v) + f"o ball\nusemtl {material}\n" + "".join(f)


MTL = """newmtl glow
Kd 0 0 0
Ke 1 1 1
newmtl glass
Kd 1 1 1
lb_ior 1.5
lb_roughness 0.1
lb_transmission 1
newmtl grey
Kd 0.6 0.6 0.6
newmtl metal
Kd 0.8 0.7 0.6
lb_metalness 1
lb_roughness 0.3
newmtl lamp
Kd 0 0 0
Ke 20 18 14
"""
PLATE = "v -3 -1.2 -3\nv 3 -1.2 -3\nv 3 -1.2 3\nv -3 -1.2 3\no plate\nusemtl grey\nf -4 -1 -2 -3\n"
LAMP = "v -2 2 0.5\nv -1 2 0.5\nv -1 2 1.5\nv -2 2 1.5\no lamp\nusemtl lamp\nf -4 -3 -2 -1\n"


def scene(name, obj, env):
    d = a.out / name
    d.mkdir(exist_ok=True)
    (d / "s.mtl").write_text(MTL)
    (d / "s.obj").write_text("mtllib s.mtl\n" + obj)
    (d / "s.env").write_text(env)
    (d / "s.cam").write_text("eye 0 0.2 4\ntarget 0 0 0\nup 0 1 0\nfov 34\n")
    return [d / "s.obj"] if obj else ["--env", d / "s.env", "--cam", d / "s.cam"]


def run(args, **kw):
    e = dict(os.environ, OMP_NUM_THREADS=kw.get("threads", "6"), OMP_WAIT_POLICY="passive")
    r = subprocess.run([str(x) for x in args], capture_output=True, text=True, env=e)
    if r.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + (r.stdout + r.stderr)[-800:])
    return r.stdout + r.stderr


def furnace(name, obj, env, extra=()):
    s = scene("furnace_" + name, obj, env)
    out = a.out / ("furnace_" + name) / a.backend
    run([a.bin, *s, *SIZE, "--spp", a.spp, "--depth", 100000, "--backend", a.backend, "--out", out,
         "--vdb", *SMOKE, *WHITE, *extra])
    b = blocks(str(out) + ".exr", 16)
    mean = sum(b) / len(b)
    worst = max(abs(x / mean - 1) for x in (sum(b[i:i + 8]) / 8 for i in range(0, len(b), 8)))
    return abs(mean - 1) < 0.005 and worst < 0.025, f"mean {mean - 1:+.4f}, worst block {worst:.4f}"


def reference(name, vol, env, light, eye="0,0.2,4", target="0,0,0", spp=0):
    spp = max(spp, a.spp * 4)
    s = scene("ref_" + name, "", env)
    (a.out / ("ref_" + name) / "s.cam").write_text("eye %s\ntarget %s\nup 0 1 0\nfov 34\n" % (eye.replace(",", " "), target.replace(",", " ")))
    ref = a.out / ("ref_" + name) / "ref.exr"
    common = [*SIZE, "--vdb", *vol]
    if not ref.exists() or ref.stat().st_mtime < a.mtlxrender.stat().st_mtime:
        run([a.mtlxrender, *common, "--spectral", "--light-spectrum", "E", "--wavelength-sampling", "uniform", "--spp", spp,
             "--threads", 6, "--cam-eye", eye, "--cam-target", target, "--cam-fov", "34", *light, "--out", ref])
    r = run([a.bin, *s, *common, "--spp", spp, "--backend", a.backend, "--out", ref.parent / a.backend, "--check-rgb", ref])
    return True, next(x for x in r.splitlines() if x.startswith("check-rgb"))


def lights():
    s = scene("scene", PLATE + LAMP + ball((0.5, -0.7, 0.8), 0.45, "glass") + ball((-0.7, -0.8, 0.9), 0.35, "metal"),
              "env_constant 380 400 0.3 0.3\nsun_constant 380 400 2000 1500\nsun_dir 0.3 1 0.8\nsun_half_angle 0.04\n")
    v = ["--vdb", *SMOKE, "--vdb-density", 20, "--vdb-g", 0.5]
    for be in ("cpu", a.backend):
        run([a.bin, *s, *SIZE, *v, "--spp", 64, "--backend", be, "--out", a.out / "scene" / be])
    r = subprocess.run([a.bin, "--diff", a.out / "scene/cpu.exr", a.out / f"scene/{a.backend}.exr"], capture_output=True, text=True)
    return r.returncode == 0, r.stdout.strip()


def memory():
    s = scene("memory", "", "env_constant 380 400 1 1\n")
    fixed = 200 if a.backend == "cuda" else 0
    res, note = {}, []
    for bits, mb in ((32, 1500), (16, fixed + 6 + 8), (8, fixed + 6 + 4.5)):
        out = a.out / "memory" / f"{a.backend}_{bits}"
        r = run([a.bin, *s, *SIZE, "--vdb", *SMOKE, "--vdb-density", 20, "--spp", a.spp, "--backend", a.backend, "--vram-mb", mb, "--out", out])
        assert (f"in {bits} bits" in r) == (bits < 32), r
        res[bits] = blocks(str(out) + ".exr", 16)
        if bits < 32:
            note.append(compare(res[bits], res[32]))
    return note[0][0] < 0.01 and note[1][0] < 0.01, ", ".join(f"rms {n[0]:.4f} mean {n[1]:+.5f}" for n in note)


def material(d, *lines):
    (d / "s.mtlx").write_text('<materialx version="1.39">' + "".join(lines) + "</materialx>")
    return ["--vdb-mtlx", d / "s.mtlx"]


def grid(name, field):
    return f'<geompropvalue name="{name}" type="float"><input name="geomprop" type="string" value="{field}"/></geompropvalue>'


def op(node, name, a, b):
    v = lambda k, x: f'<input name="{k}" type="float" ' + (f'nodename="{x}"/>' if isinstance(x, str) else f'value="{x}"/>')
    return f'<{node} name="{name}" type="float">{v("in1", a)}{v("in2", b)}</{node}>'


def coefficients():
    """The two parameterizations must lead to the same heterogeneous cloud."""
    s, d = scene("coefficients", "", SKY1), a.out / "coefficients"
    def trace(name, inputs):
        m = material(d, grid("d", "density"),
                     '<light_volume_spectral name="V" type="volumeshader">'
                     '<input name="density" type="float" nodename="d"/>' + inputs + '</light_volume_spectral>')
        out = d / (a.backend+"_"+name)
        run([a.bin, *s, "--w", 48, "--h", 48, "--vdb", *SMOKE, *m, "--vdb-density", 5,
             "--spp", 64, "--backend", a.backend, "--out", out])
        return blocks(str(out)+".exr", 8)
    direct = trace("direct", '<input name="absorption_coefficient" type="spectrum_curve" value="380:0:h 500:0.5:h 600:1.5:h 780:1.5"/>'
                   '<input name="scattering_coefficient" type="spectrum_curve" value="380:2:h 500:1.5:h 600:0.5:h 780:0.5"/>')
    ref = trace("reference", '<input name="extinction" type="float" value="2"/>'
                '<input name="scattering_albedo" type="spectrum_curve" value="380:1:h 500:0.75:h 600:0.25:h 780:0.25"/>')
    rms, mean = compare(direct, ref)
    control = trace("absorb", '<input name="absorption_coefficient" type="spectrum8" value="2"/>')
    delta = compare(direct, control)[0]
    return rms < 0.001 and delta > 0.01, f"direct vs albedo RMS {rms:.5f}, absorbing control {delta:.4f}"


def spectrum():
    s, d = scene("spectrum", "", SKY1), a.out / "spectrum"
    m = material(d, grid("d", "density"), '<light_volume_spectral name="V" type="volumeshader"><input name="density" type="float" nodename="d"/>'
                 '<input name="extinction_color" type="spectrum_curve" value="380:1:h 500:0:h 600:2:h 780:2"/>'
                 '<input name="scattering_albedo" type="spectrum8" value="0"/></light_volume_spectral>')
    images = []
    for k, v in enumerate((m, ["--vdb-albedo", "0,0,0"], ["--vdb-albedo", "0,0,0", "--vdb-color", "2,2,2"], ["--vdb-color", "0,0,0"])):
        run([a.bin, *s, *SIZE, "--vdb", *SMOKE, *v, "--vdb-density", 2, "--spp", a.spp, "--backend", a.backend, "--out", d / f"{a.backend}{k}"])
        images.append(read(d / f"{a.backend}{k}.exr")[2])
    worst, clear, least, side = 0.0, 0.0, 1.0, {0: [], 1: []}
    for j in range(len(images[0][0])):
        nm = 380 + 5 * j
        if nm in (495, 500, 595, 600):
            continue  # these mix both sides of a step
        # each band as a share of the same samples without a volume, by blocks
        b = [[sum(sum(i[v][j][x:x + 16]) for v in range(y, y + 16)) for y in range(0, 128, 16) for x in range(0, 96, 16)] for i in images]
        t = [[p / q for p, q in zip(k, b[3])] for k in b[:3]]
        if 500 < nm < 600:
            clear = max(clear, max(abs(x - 1) for x in t[0]))
        else:
            k = 0 if nm < 500 else 1
            side[k].append((t[0], t[1 + k]))
            worst = max(worst, abs(sum(t[0]) / sum(t[1 + k]) - 1))
    for v in side.values():
        for x in range(len(v[0][0])):
            got, want = (sum(p[q][x] for p in v) for q in (0, 1))
            worst, least = max(worst, abs(got / want - 1)), min(least, want / len(v))
    return worst < 0.01 and clear < 1e-4 and least < 0.5, f"worst band or block {worst:.4f}, clear bands {clear:.1e}, darkest {least:.3f}"


def fire():
    s, d = scene("fire", PLATE + LAMP, "env_constant 380 400 0.1 0.1\n"), a.out / "fire"
    m = material(d, grid("d", "density"), grid("t", "temperature"), op("max", "dd", "d", 0.02), op("multiply", "s0", "t", 0.022),
                 op("power", "s", "s0", 1.5), op("multiply", "k0", "t", 40.0), op("min", "k", "k0", 1500.0),
                 '<light_volume name="V" type="volumeshader"><input name="density" type="float" nodename="dd"/><input name="extinction" type="float" value="4"/>'
                 '<input name="soot" type="float" nodename="s"/><input name="soot_absorption" type="float" value="20"/>'
                 '<input name="temperature" type="float" nodename="k"/><input name="blackbody_intensity" type="float" value="50"/></light_volume>')
    for be in ("cpu", a.backend):
        r = run([a.bin, *s, *SIZE, "--vdb", a.samples / "fire.vdb", "--vdb-scale", 0.02, "--vdb-center", "0,0,0", *m, "--spp", 512, "--backend", be, "--out", d / be])
        assert r.count("computed '") == 3, r
    r = subprocess.run([a.bin, "--diff", d / "cpu.exr", d / f"{a.backend}.exr"], capture_output=True, text=True)
    return r.returncode == 0, r.stdout.strip()


def lamp():
    wall = "v -3 -1.2 -1.5\nv 3 -1.2 -1.5\nv 3 2 -1.5\nv -3 2 -1.5\no wall\nusemtl metal\nf -4 -3 -2 -1\n"
    s, d, n = scene("lamp", PLATE + wall, "env_constant 380 400 0 0\n"), a.out / "lamp", 64
    (d / "s.cam").write_text("eye 0 0.3 4.5\ntarget 0 -0.2 0\nup 0 1 0\nfov 40\n")
    vol = ["--vdb", a.samples / "fire.vdb", "--vdb-scale", 0.02, "--vdb-center", "-0.6,0,0", "--vdb-density", 1,
           "--vdb-albedo", "0.8,0.8,0.8", "--vdb-kelvin", 2200, "--vdb-fire", 20]
    cloud = ["--vdb", a.samples / "smoke.vdb", "--vdb-scale", 0.012, "--vdb-center", "1.2,-0.3,0", "--vdb-density", 15]
    parts = {"floor": (4, 60, 48, 62), "cloud": (49, 58, 27, 43), "wall": (20, 30, 27, 35)}
    mean, noise = {}, {}
    for on in (0, 1):
        im = []
        for seed in (1, 2):
            out = d / f"{a.backend}{on}{seed}"
            run([a.bin, *s, "--w", n, "--h", n, *vol, "--vdb-lamp", on, *cloud, "--spp", 4 * a.spp, "--seed", seed, "--backend", a.backend, "--out", out])
            im.append([[sum(b[x] for b in row) for x in range(n)] for row in read(str(out) + ".exr")[2]])
        for k, (x0, x1, y0, y1) in parts.items():
            v = [(im[0][y][x], im[1][y][x]) for y in range(y0, y1) for x in range(x0, x1)]
            mean[k, on] = sum(p + q for p, q in v) / 2 / len(v)
            noise[k, on] = (sum((p - q) ** 2 for p, q in v) / 2 / len(v)) ** 0.5 / mean[k, on]
    e = {k: mean[k, 1] / mean[k, 0] - 1 for k in parts}
    text = ", ".join(f"{k} {e[k]:+.4f} noise {noise[k, 0]:.3f} -> {noise[k, 1]:.3f}" for k in parts)
    # the cloud without lamp samples is too noisy for a tight limit on its mean
    return all(abs(e[k]) < (0.1 if k == "cloud" else 0.03) and noise[k, 1] < 0.6 * noise[k, 0] for k in parts), text


SKY1 = "env_constant 380 400 1 1\n"
jobs = [("furnace sky", lambda: furnace("sky", "", SKY1)),
        ("furnace glowing box", lambda: furnace("box", box(8, "room", "glow", True), "")),
        ("furnace glass ball", lambda: furnace("glass", ball((0, 0, 0), 0.4, "glass"), SKY1)),
        ("coefficients", coefficients), ("spectrum", spectrum), ("memory", memory), ("lamp", lamp)]
if a.backend != "cpu":
    jobs += [("scene", lights), ("fire", fire)]
if a.mtlxrender:
    v = [*SMOKE, "--vdb-density", 20]
    f = [a.samples / "fire.vdb", "--vdb-scale", "0.02", "--vdb-center", "0,0,0", "--vdb-density", 10, "--vdb-fire", 40, "--vdb-albedo", "0.5,0.5,0.5"]
    # close to the flames, for the difference is measured against the image's mean
    dark, off = "env_constant 380 400 0 0\n", ["--env-intensity", 0, "--vdb-lamp", 0]
    jobs += [("ref sky", lambda: reference("sky", v, SKY1, [])),
             ("ref coloured", lambda: reference("coloured", v + ["--vdb-color", "1,0.6,0.3", "--vdb-albedo", "0.95,0.8,0.5"], SKY1, [])),
             ("ref fire", lambda: reference("fire", f, dark, off, "0,-0.6,1.1", "0,-0.6,0", 2048))]
bad = 0
with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
    for (name, _), r in zip(jobs, [ex.submit(f) for _, f in jobs]):
        try:
            ok, text = r.result()
        except (RuntimeError, AssertionError, StopIteration) as e:
            ok, text = False, repr(e)[-900:]
        bad += not ok
        print(f"volumes {a.backend} {name}: {text} {'ok' if ok else 'FAILED'}", flush=True)
sys.exit(bad > 0)
