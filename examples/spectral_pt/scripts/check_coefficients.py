#!/usr/bin/env python3
"""Direct spectral coefficients on thick boundaries, in inverse scene units."""
import argparse
import math
import subprocess
from pathlib import Path

from check_nested import ball, box, glass, quad, render
from check_thin_film import render as plate_render
from spectral_exr import read


def bands(a, name):
    w, h, rows = read(a.out / f"{name}.exr")
    return [sum(sum(row[j]) for row in rows)/(w*h) for j in range(80)]


def check(a):
    a.out.mkdir(parents=True, exist_ok=True)
    # A lamp one unit from a camera already inside the material.
    mesh = box("g", 2, 2) + quad("lamp", 0, 1)
    lamp = "newmtl lamp\nKd 0 0 0\nKe 1 1 1\n"
    curve = "380:0.25:h 500:0:h 600:2:h 780:2"
    absorb = f"lb_absorption_coefficient {curve}\n"
    for tag, extra, insert in (("clear", "", ""), ("beer", absorb, ""),
                               ("nested", absorb, box("air", 1, 0.25, 0.5))):
        mtl = glass("g", 1.5, extra) + glass("air", 1.5) + lamp
        render(a, tag, mesh+insert, mtl, fov=1, spp=32, eye="0 0 1")
        got = bands(a, tag)
        if tag == "clear":
            ref = got
            continue
        dist = 0.5 if insert else 1.0
        errors = []
        for j in range(80):
            nm = 380 + 5*j
            if nm in (495, 500, 595, 600):
                continue
            sigma = 0.25 if nm < 500 else 0 if nm < 600 else 2
            errors.append(abs(got[j]/ref[j] - math.exp(-sigma*dist)))
        print(f"{a.backend} {tag} worst band error {max(errors):.6f}")
        if not all(e < 0.002 for e in errors):
            raise ValueError("incorrect attenuation")
    render(a, "sky", quad("g", 10, 0.01), glass("g", 1.5), spp=512)
    y = bands(a, "sky")
    for tag, ss in (("mixture", "380:0.4:h 500:0.8:h 600:1.2:h 780:1.2"), ("hero", curve)):
        scattering = glass("g", 1.33, f"lb_scattering_coefficient {ss}\n")
        render(a, tag, ball("g", 1), scattering, spp=512)
        x = bands(a, tag)
        ratios = [sum(x[i:i+10])/sum(y[i:i+10]) for i in range(0, 80, 10)]
        print(f"{a.backend} {tag} furnace {sum(x)/sum(y):.6f}, worst {max(abs(t-1) for t in ratios):.6f}")
        if not all(abs(t-1) < 0.025 for t in ratios):
            raise ValueError(ratios)

    # Absorption makes the change in path length from scattering observable.
    doc = a.out / "glass.mtlx"
    doc.write_text(f"""<materialx version="1.39">
<lightbsdf_spectral_surface name="s" type="surfaceshader">
<input name="transmission_weight" type="float" value="1"/>
<input name="specular_roughness" type="float" value="0"/>
<input name="absorption_coefficient" type="string" value="0.5"/>
<input name="scattering_coefficient" type="string" value="{curve}"/>
</lightbsdf_spectral_surface>
<surfacematerial name="mat" type="material">
<input name="surfaceshader" type="surfaceshader" nodename="s"/>
</surfacematerial>
<look name="check"><materialassign name="a" geom="plate" material="mat"/></look>
</materialx>""")
    slab = "g plate\n" + box("g", 2, 0.5)
    base = "lb_absorption_coefficient 0.5\n"
    control = plate_render(a, "control", slab, glass("g", 1.5, base), 2, 64)
    mtl = glass("g", 1.5, base + f"lb_scattering_coefficient {curve}\n")
    ref = plate_render(a, "both", slab, mtl, 2, 64)
    twin = plate_render(a, "graph", slab, "newmtl g\n", 2, 64, ("--mtlx", str(doc)))
    delta = sum(abs(x-y) for x, y in zip(ref, control))/sum(control)
    err = sum(abs(x-y) for x, y in zip(ref, twin))/sum(ref)
    print(f"{a.backend} scattering effect {delta:.6f}, MaterialX difference {err:.6f}")
    if not (delta > 0.05 and err < 0.005):
        raise ValueError("incorrect scattering response")
    if a.backend == "cpu":
        try:
            render(a, "invalid", mesh, glass("g",1.5,absorb+"lb_transmission_depth 1\n")+lamp, spp=1)
        except subprocess.CalledProcessError as exc:
            if b"direct coefficients" in exc.stderr:
                return
            raise
        raise ValueError("conflicting coefficient and tint models accepted")


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--bin", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--backend", default="cpu")
    check(p.parse_args())
