#!/usr/bin/env python3
"""LightBSDF surfaces against mtlxrender --spectral, an independent renderer.

A plate of the tested material lies in a corner of a bright and a dark wall
under a constant sky of radiance 1, so its reflections have strong contrast.
The same OBJ goes to spectral_pt (.mtl, lb_* keys) and to mtlxrender (.mtlx,
lightbsdf_wave_surface). The images (linear sRGB) are compared on 16x16-pixel
blocks. Both use the lightbsdf*.h BSDF code; path tracing, wavelength
sampling, material input and output differ.

With --lights the scene instead has an area light and a sun placed at a mirror
direction of the plate (and --sky's map), to compare --backend with the CPU of
the same binary on light sampling, MIS and the sun seen in a mirror.

usage: check_lb_mtlx.py --bin build/spectral_pt --mtlxrender ../mtlxrender/build/mtlxrender
       --out DIR [--backend cpu] [--spp 256] [--case NAME]
       check_lb_mtlx.py --bin build/spectral_pt --lights --backend vk --out DIR [--sky sky.exr]
"""
import argparse
import pathlib
import subprocess
import sys

COLOR = [(380, 0.25), (780, 0.95)]  # linear in wavelength
CROWN = ([1.03961212, 0.231792344, 1.01046945], [0.00600069867, 0.0200179144, 103.560653])
# key: (mtl key, mtlx input)
KEYS = {"metal": ("lb_metalness", "base_metalness"), "rough": ("lb_roughness", "specular_roughness"),
        "ior": ("lb_ior", "specular_ior"), "coat": ("lb_coat", "coat_weight"),
        "coat_rough": ("lb_coat_roughness", "coat_roughness"), "coat_ior": ("lb_coat_ior", "coat_ior"),
        "wave": ("lb_wave", "wave_weight"), "height": ("lb_wave_height", "height_rms_nm"),
        "length": ("lb_wave_length", "correlation_length_nm"), "coat_wave": ("lb_coat_wave", "coat_wave_weight"),
        "coat_height": ("lb_coat_wave_height", "coat_height_rms_nm"),
        "coat_length": ("lb_coat_wave_length", "coat_correlation_length_nm"),
        "orders": ("lb_wave_all_orders", "wave_all_orders"),
        "length_v": ("lb_wave_length_v", "correlation_length_v_nm"), "turn": ("lb_wave_rotation", "wave_rotation"),
        "fine_height": ("lb_wave_fine_height", "fine_height_rms_nm"),
        "fine_length": ("lb_wave_fine_length", "fine_correlation_length_nm"),
        "coat_length_v": ("lb_coat_wave_length_v", "coat_correlation_length_v_nm")}
CASES = {
    "metal": dict(metal=1, rough=0.3),
    "plastic": dict(rough=0.25),
    "coat": dict(rough=0.6, coat=1, coat_rough=0.2),
    "dispersive": dict(rough=0.6, coat=1, coat_rough=0.2, crown=1),
    "wave_first": dict(metal=1, wave=1, height=40, length=3000),
    "wave_all": dict(metal=1, wave=1, height=120, length=3000, orders=1),
    "coat_wave_first": dict(rough=0.6, coat=1, coat_rough=0.2, coat_wave=1, coat_height=40, coat_length=3000),
    "coat_wave_all": dict(rough=0.6, coat=1, coat_rough=0.2, coat_wave=1, coat_height=120, coat_length=3000,
                          orders=1),
    "brushed": dict(metal=1, wave=1, height=120, length=8000, length_v=600, turn=0.1, orders=1),
    "two_scales": dict(metal=1, wave=1, height=300, length=30000, orders=1, fine_height=44, fine_length=1400),
    "brushed_coat": dict(rough=0.6, coat=1, coat_rough=0.2, coat_wave=1, coat_height=40, coat_length=600,
                         coat_length_v=8000, turn=-0.05)}
WALLS = {"bright": (dict(rough=0.5), [(380, 0.8), (780, 0.8)]), "dark": (dict(rough=0.5), [(380, 0.03), (780, 0.03)])}
QUADS = {"plate": [(-1, 0, 1), (1, 0, 1), (1, 0, -1), (-1, 0, -1)],
         "bright": [(-1, 0, -1), (0, 0, -1), (0, 1, -1), (-1, 1, -1)],
         "dark": [(0, 0, -1), (1, 0, -1), (1, 1, -1), (0, 1, -1)]}


def write(out, params, lights=False, sky=None):
    mats = {"plate": (params, COLOR), **WALLS}
    obj, mtl = ["mtllib s.mtl"], []
    mtlx = ['<?xml version="1.0"?>', '<materialx version="1.39">']
    look = []
    for i, (name, quad) in enumerate(QUADS.items()):
        obj += ["v %g %g %g" % p for p in quad]
        b = 4 * i + 1
        f = "%d/%d" if name == "plate" and "turn" in params else "%d"  # a skewed map, for the brush direction
        f = [f % ((v, v) if "/" in f else v) for v in range(b, b + 4)]
        obj += ["vt 0 0", "vt 2 0.5", "vt 1.7 1.5", "vt -0.3 1"] if "/" in f[0] else []
        obj += [f"o {name}", f"usemtl {name}", "f %s %s %s" % (f[0], f[1], f[2]), "f %s %s %s" % (f[0], f[2], f[3])]
        p, spectrum = mats[name]
        lo, hi = spectrum[0][1], spectrum[-1][1]
        mtl += [f"newmtl {name}", "Kd_spectral 380 400 %g %g" % (lo, hi)]
        mtlx += [f'  <lightbsdf_wave_surface name="{name}_s" type="surfaceshader">',
                 '    <input name="base_color" type="spectrum_curve" value="%s"/>'
                 % " ".join("%g:%g" % s for s in spectrum)]
        for k, v in p.items():
            if k == "crown":
                mtl.append("lb_coat_ior_sellmeier " + " ".join("%.9g" % x for x in CROWN[0] + CROWN[1]))
                for s, c in zip("bc", CROWN):
                    mtlx.append('    <input name="coat_ior_sellmeier_%s" type="vector3" value="%s"/>'
                                % (s, ", ".join("%.9g" % x for x in c)))
            else:
                mtl.append("%s %g" % (KEYS[k][0], v))
                mtlx.append('    <input name="%s" type="float" value="%g"/>' % (KEYS[k][1], v))
        mtlx += ["  </lightbsdf_wave_surface>", f'  <surfacematerial name="{name}_m" type="material">',
                 f'    <input name="surfaceshader" type="surfaceshader" nodename="{name}_s"/>',
                 "  </surfacematerial>"]
        look.append(f'    <materialassign name="{name}_a" geom="{name}" material="{name}_m"/>')
    if lights:
        obj += ["v -0.4 1.6 0.2", "v 0 1.6 0.2", "v 0 1.6 0.6", "v -0.4 1.6 0.6", "o lamp", "usemtl lamp",
                "f 13 14 15", "f 13 15 16"]
        mtl += ["newmtl lamp", "Kd 0 0 0", "Ke_spectral 380 400 20 8"]
    mtlx += ['  <look name="l">'] + look + ["  </look>", "</materialx>"]
    out.mkdir(parents=True, exist_ok=True)
    (out / "s.obj").write_text("\n".join(obj) + "\n")
    (out / "s.mtl").write_text("\n".join(mtl) + "\n")
    (out / "s.mtlx").write_text("\n".join(mtlx) + "\n")
    (out / "s.cam").write_text("eye 0.5 0.9 2.4\ntarget 0 0.15 0\nup 0 1 0\nfov 38\n")
    # the sun is where the view ray to the plate's point (0.1, 0, 0.35) reflects
    e, p = (0.5, 0.9, 2.4), (0.1, 0, 0.35)
    sun = "sun_constant 380 400 2000 1500\nsun_dir %g %g %g\nsun_half_angle 0.02\n" % (
        p[0] - e[0], e[1] - p[1], p[2] - e[2])
    env = f"envmap {sky.resolve()}\n" if sky else "env_constant 380 400 1 1\n"
    (out / "s.env").write_text(env + sun if lights else env)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--mtlxrender", type=pathlib.Path)
    ap.add_argument("--lights", action="store_true")
    ap.add_argument("--sky", type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=256)
    ap.add_argument("--case", action="append", choices=list(CASES))
    a = ap.parse_args()
    if not a.lights and not a.mtlxrender:
        ap.error("--mtlxrender or --lights is required")
    ok = True
    size = ["--w", "160", "--h", "128", "--spp", str(a.spp)]
    for name in a.case or CASES:
        d = a.out / name
        write(d, CASES[name], a.lights, a.sky)
        if a.lights:
            for be in ("cpu", a.backend):
                if be != "cpu" or not (d / "cpu.exr").exists():
                    subprocess.run([str(a.bin), str(d / "s.obj"), "--backend", be, "--depth", "16", "--out",
                                    str(d / be)] + size, check=True, capture_output=True)
            r = subprocess.run([str(a.bin), "--diff", str(d / "cpu.exr"), str(d / f"{a.backend}.exr")],
                               capture_output=True, text=True)
            print(f"    {name:16} {r.stdout.strip()}")
            ok &= r.returncode == 0
            continue
        ref = d / f"ref_{a.spp}.exr"
        if not ref.exists() or ref.stat().st_mtime < a.mtlxrender.stat().st_mtime:
            subprocess.run([str(a.mtlxrender), "--obj", str(d / "s.obj"), "--mtlx", str(d / "s.mtlx"), "--out", str(ref),
                            "--spectral", "--light-spectrum", "E", "--wavelength-sampling", "uniform",
                            "--bounces", "16", "--cam-eye", "0.5,0.9,2.4", "--cam-target", "0,0.15,0",
                            "--cam-fov", "38"] + size, check=True, capture_output=True)
        r = subprocess.run([str(a.bin), str(d / "s.obj"), "--backend", a.backend, "--depth", "16",
                            "--out", str(d / a.backend), "--check-rgb", str(ref)] + size, capture_output=True, text=True)
        line = [l for l in r.stdout.splitlines() if l.startswith("check-rgb")]
        print(f"    {name:16} {line[0] if line else r.stdout + r.stderr}")
        ok &= r.returncode == 0
    print("check_lb_mtlx:", "passed" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
