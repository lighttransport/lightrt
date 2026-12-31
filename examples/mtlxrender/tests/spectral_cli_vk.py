#!/usr/bin/env python3
"""CLI end-to-end check: mtlxrender --spectral --backend vk against --backend cpu.

The Vulkan spectral path tracer (spectral_vk.c -> LightRT trace_materialx_path.comp,
spectral=1) is exercised through the real mtlxrender command line on a unit sphere under a
constant white dome, with the same scene and material rendered by the CPU spectral tracer.
Random streams differ (PCG32 vs the shader hash RNG), so the comparison is the mean over a
central disc of the sphere, in the plain linear->sRGB PNG the CLI writes. Skips (exit 0)
when the binary has no Vulkan ray-query device or was built without Vulkan.
"""
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

SPHERE_OBJ = None


def sphere_obj():
    nu, nv = 48, 24
    lines = ["o ball", "usemtl m"]
    for j in range(nv + 1):
        th = math.pi * j / nv
        for i in range(nu + 1):
            ph = 2.0 * math.pi * i / nu
            x = math.sin(th) * math.cos(ph)
            y = math.cos(th)
            z = math.sin(th) * math.sin(ph)
            lines.append(f"v {x:.9g} {y:.9g} {z:.9g}")
            lines.append(f"vn {x:.9g} {y:.9g} {z:.9g}")
            lines.append(f"vt {i / nu:.9g} {j / nv:.9g}")
    for j in range(nv):
        for i in range(nu):
            a = j * (nu + 1) + i + 1
            b, c, d = a + 1, a + nu + 1, a + nu + 2
            lines.append(f"f {a}/{a}/{a} {c}/{c}/{c} {b}/{b}/{b}")
            lines.append(f"f {b}/{b}/{b} {c}/{c}/{c} {d}/{d}/{d}")
    return "\n".join(lines) + "\n"


def lightbsdf(base, spec_weight=0.0, rough=1.0, ior=1.5, metal=0.0, trans=0.0, thin=0.0):
    return f'''<?xml version="1.0"?><materialx version="1.39">
<lightbsdf_surface name="s" type="surfaceshader">
<input name="base_weight" type="float" value="1"/>
<input name="base_color" type="color3" value="{base[0]}, {base[1]}, {base[2]}"/>
<input name="base_metalness" type="float" value="{metal}"/>
<input name="specular_weight" type="float" value="{spec_weight}"/>
<input name="specular_roughness" type="float" value="{rough}"/>
<input name="specular_ior" type="float" value="{ior}"/>
<input name="transmission_weight" type="float" value="{trans}"/>
<input name="geometry_thin_walled" type="float" value="{thin}"/>
</lightbsdf_surface>
<surfacematerial name="m" type="material"><input name="surfaceshader" type="surfaceshader" nodename="s"/></surfacematerial>
</materialx>'''


OPENPBR_ORANGE = '''<?xml version="1.0"?><materialx version="1.39">
<open_pbr_surface name="s" type="surfaceshader">
<input name="base_weight" type="float" value="1"/>
<input name="base_color" type="color3" value="0.8, 0.3, 0.1"/>
<input name="base_metalness" type="float" value="0"/>
<input name="specular_weight" type="float" value="0"/>
<input name="specular_roughness" type="float" value="1"/>
</open_pbr_surface>
<surfacematerial name="m" type="material"><input name="surfaceshader" type="surfaceshader" nodename="s"/></surfacematerial>
</materialx>'''


def spectral_surface(base_s8, fluor=None):
    inputs = f'''
<input name="base_weight" type="float" value="1"/>
<input name="base_color" type="spectrum8" value="{base_s8}"/>
<input name="specular_weight" type="float" value="0"/>
<input name="specular_roughness" type="float" value="1"/>
<input name="specular_ior" type="float" value="1.5"/>'''
    if fluor:
        yield_, ex, em = fluor
        inputs += f'''
<input name="fluorescence_yield" type="float" value="{yield_}"/>
<input name="fluorescence_excitation" type="spectrum8" value="{ex}"/>
<input name="fluorescence_emission" type="spectrum8" value="{em}"/>'''
    return f'''<?xml version="1.0"?><materialx version="1.39">
<lightbsdf_spectral_surface name="s" type="surfaceshader">{inputs}
</lightbsdf_spectral_surface>
<surfacematerial name="m" type="material"><input name="surfaceshader" type="surfaceshader" nodename="s"/></surfacematerial>
</materialx>'''


CASES = [
    ("grey-d65", lightbsdf((0.5, 0.5, 0.5)), [], 0.03),
    ("orange-openpbr", OPENPBR_ORANGE, [], 0.03),
    ("metal-d65", lightbsdf((0.9, 0.7, 0.3), spec_weight=1.0, rough=0.3, metal=1.0), [], 0.04),
    ("thin-glass", lightbsdf((0.5, 0.5, 0.5), spec_weight=1.0, rough=0.2, trans=1.0, thin=1.0), [], 0.04),
    ("grey-A", lightbsdf((0.5, 0.5, 0.5)), ["--light-spectrum", "A"], 0.03),
    ("grey-uniform-wl", lightbsdf((0.5, 0.5, 0.5)), ["--wavelength-sampling", "uniform"], 0.03),
    ("grey-sun", lightbsdf((0.5, 0.5, 0.5)),
     ["--sun", "--sun-az", "45", "--sun-el", "30", "--sun-intensity", "1"], 0.04),
    ("spectral-base", spectral_surface("0.3 0.2 0 0 0 0 0 0"), [], 0.03),
    ("spectral-fluor", spectral_surface("0.5 0 0 0 0 0 0 0",
                                        (1.0, "0.5 0 0 0 0 0 0 0", "1 -0.9 0 0 0 0 0 0")), [], 0.04),
]


def load_png(path):
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("invalid PNG")
    pos, packed, w, h = 8, bytearray(), 0, 0
    while pos < len(data):
        size = struct.unpack_from(">I", data, pos)[0]
        tag, chunk = data[pos + 4:pos + 8], data[pos + 8:pos + 8 + size]
        pos += size + 12
        if tag == b"IHDR":
            w, h, bits, color, comp, filt, interlace = struct.unpack(">IIBBBBB", chunk)
            if (bits, color, comp, filt, interlace) != (8, 2, 0, 0, 0):
                raise ValueError("unexpected PNG format")
        elif tag == b"IDAT":
            packed.extend(chunk)
        elif tag == b"IEND":
            break
    raw = zlib.decompress(packed)
    stride, prev, rows = w * 3, bytearray(w * 3), []
    for r in range(h):
        off = r * (stride + 1)
        mode, row = raw[off], bytearray(raw[off + 1:off + 1 + stride])
        for i in range(stride):
            left = row[i - 3] if i >= 3 else 0
            up = prev[i]
            ul = prev[i - 3] if i >= 3 else 0
            if mode == 0:
                p = 0
            elif mode == 1:
                p = left
            elif mode == 2:
                p = up
            elif mode == 3:
                p = (left + up) // 2
            elif mode == 4:
                q = left + up - ul
                ds = (abs(q - left), abs(q - up), abs(q - ul))
                p = (left, up, ul)[ds.index(min(ds))]
            else:
                raise ValueError("invalid PNG filter")
            row[i] = (row[i] + p) & 255
        rows.append(row)
        prev = row
    return w, h, rows


def disc_mean(rows, w, h, tan_half_fov, radius):
    s = [0.0, 0.0, 0.0]
    n = 0
    for y in range(h):
        for x in range(w):
            u = (2.0 * (x + 0.5) / w - 1.0) * tan_half_fov
            v = (2.0 * (y + 0.5) / h - 1.0) * tan_half_fov
            if math.hypot(u, v) > radius:
                continue
            for c in range(3):
                s[c] += rows[y][3 * x + c]
            n += 1
    return [v / n for v in s]


def rel_err(a, b):
    num = sum((x - y) ** 2 for x, y in zip(a, b))
    den = sum(y * y for y in b)
    return math.sqrt(num / den) if den > 0 else 1.0


def main():
    binary = Path(os.environ.get("MTLXRENDER_BINARY",
                                 Path(__file__).resolve().parent.parent / "mtlxrender"))
    if not binary.exists():
        raise SystemExit(f"mtlxrender binary not found: {binary}")
    with tempfile.TemporaryDirectory(prefix="mtlx-spectral-cli-") as tmp:
        root = Path(tmp)
        (root / "sphere.obj").write_text(sphere_obj())
        for name, mtlx, extra, tol in CASES:
            (root / f"{name}.mtlx").write_text(mtlx)
            means = {}
            for backend in ("cpu", "vk"):
                out = root / f"{name}-{backend}.exr"
                png = root / f"{name}-{backend}.png"
                cmd = [str(binary), "--obj", str(root / "sphere.obj"),
                       "--mtlx", str(root / f"{name}.mtlx"),
                       "--spectral", "--backend", backend,
                       "--w", "48", "--h", "48", "--spp", "64", "--bounces", "4",
                       "--cam-eye", "0,0,4", "--cam-target", "0,0,0", "--cam-fov", "30",
                       "--out", str(out), "--srgb", str(png)] + extra
                p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   text=True)
                if p.returncode != 0:
                    raise AssertionError(f"{name}/{backend} exited {p.returncode}:\n{p.stderr}")
                if backend == "vk" and ("falling back to the CPU" in p.stderr or
                                        "built without Vulkan" in p.stderr or
                                        "no Vulkan" in p.stderr):
                    print(f"skipped: no Vulkan ray-query device ({p.stderr.strip().splitlines()[-1]})")
                    return 0
                if backend == "vk" and "backend vk (spectral): GPU =" not in p.stderr:
                    raise AssertionError(f"{name}: --backend vk did not use the Vulkan spectral tracer:\n{p.stderr}")
                w, h, rows = load_png(png)
                means[backend] = disc_mean(rows, w, h, math.tan(math.radians(15.0)), 0.2)
            e = rel_err(means["vk"], means["cpu"])
            print(f"{name:18s} CPU {means['cpu'][0]:7.2f} {means['cpu'][1]:7.2f} "
                  f"{means['cpu'][2]:7.2f}   VK {means['vk'][0]:7.2f} {means['vk'][1]:7.2f} "
                  f"{means['vk'][2]:7.2f}   rel {e:.4f}")
            if e >= tol:
                raise AssertionError(f"{name}: Vulkan vs CPU disc mean differs by {e:.4f} (tol {tol})")
    print("spectral_cli_vk: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
