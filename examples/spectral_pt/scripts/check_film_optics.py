#!/usr/bin/env python3
"""Compare polished gold under a uniform sky with a complex characteristic matrix."""
import argparse
import cmath
import math
import subprocess
from pathlib import Path
from types import SimpleNamespace

from check_thin_film import quad, render

GOLD = Path(__file__).resolve().parents[1] / "data/gold-johnson-christy.nk"
MTLX = """<materialx version="1.39">
<lightbsdf_spectral_surface name="s" type="surfaceshader">
<input type="float" name="base_metalness" value="1"/>
<input name="specular_roughness" type="float" value="0.02"/>
<input name="metal_nk" type="filename" value="gold.nk"/>
<input name="thin_film_thickness_nm" type="float" value="250"/>
<input name="thin_film_ior" type="float" value="2.2"/>
</lightbsdf_spectral_surface>
<surfacematerial name="mat" type="material">
<input name="surfaceshader" type="surfaceshader" nodename="s"/>
</surfacematerial>
<look name="check"><materialassign name="a" geom="plate" material="mat"/></look>
</materialx>"""
BASE = "newmtl m\nKd 0.5 0.5 0.5\nlb_metalness 1\nlb_roughness 0.02\nlb_metal_nk gold.nk\n"


def index(table, nm):
    # Interpolate the source measurements directly, bypassing the renderer's grid.
    for (x, n, k), (y, m, l) in zip(table, table[1:]):
        if x <= nm <= y:
            return complex(n, k) + complex(m - n, l - k) * ((nm - x) / (y - x))
    raise ValueError(nm)


def power(n, nm, degrees, thickness):
    """Propagate tangential electric and magnetic fields from gold back to air."""
    angle = math.radians(degrees)
    s2 = math.sin(angle) ** 2
    film = 2.2
    a, b, c = math.cos(angle), math.sqrt(film ** 2 - s2), cmath.sqrt(n ** 2 - s2)
    phase = 2 * math.pi * thickness * b / nm
    u, v = math.cos(phase), -1j * math.sin(phase)
    total = 0
    for air, layer, metal in ((a, b, c), (1 / a, film ** 2 / b, n ** 2 / c)):
        e = u + v * metal / layer
        h = v * layer + u * metal
        total += abs((air * e - h) / (air * e + h)) ** 2
    return total / 2


def reference(table, angle, thickness, weight):
    def sample(nm):
        n = index(table, nm)
        return ((1 - weight) * power(n, nm, angle, 0) +
                weight * power(n, nm, angle, thickness))
    return [sum(sample(start + j + 0.5) for j in range(50)) / 50
            for start in range(380, 780, 50)]


def plate(degrees):
    z = math.tan(math.radians(degrees))
    return (f"g plate\nusemtl m\nv -1 -1 {z}\nv 1 -1 {-z}\nv 1 1 {-z}\nv -1 1 {z}\n"
            "f 1 2 3\nf 1 3 4\n")


def reject_invalid(a):
    for row in ("381 1 1", "380 0 1", "380 1 -1", "380 nan 1", "380 1 inf",
                "380 1", "380 1 1 junk", "380 1 1\n380 2 1", "380 1 1\n379 1 1"):
        (a.out / "bad.nk").write_text(row + "\n780 1 1\n")
        reject(a, "bad.nk")
    (a.out / "bad.nk").write_text("380 1 1\n779 1 1\n")
    reject(a, "bad.nk")
    reject(a, "missing.nk")


def reject(a, filename):
    try:
        render(a, "invalid", plate(0), BASE.replace("gold.nk", filename), 2, 1)
    except subprocess.CalledProcessError as error:
        if b"metal_nk" in error.stderr:
            return
        raise
    raise ValueError(f"accepted invalid optical constants in {filename}")


def stack_power(substrate, layers, nm):
    """Propagate complex tangential fields from substrate to air at normal incidence."""
    e, h = 1, substrate
    for n, d in reversed(layers):
        phase = 2 * math.pi * n * d / nm
        u, v = math.cos(phase), -1j * math.sin(phase)
        e, h = u * e + v * h / n, v * n * e + u * h
    return abs((e - h) / (e + h)) ** 2


def stacks(a, table, sky):
    layers = [(1.38, 92), (2.2, 57), (1.45, 126), (1.9, 53)]
    pairs = " ".join(f"{n} {d}" for n, d in layers)
    glass = "newmtl m\nlb_transmission 1\nlb_ior 1.5\nlb_roughness 0\n"
    coat = "newmtl m\nKd 0 0 0\nlb_coat 1\nlb_coat_ior 1.5\nlb_coat_roughness 0\nlb_specular 0\n"
    for tag, mtl in (("gold_stack", BASE + f"lb_film_stack {pairs}\n"),
                     ("coat_stack", coat + f"lb_coat_film_stack {pairs}\n"),
                     ("glass_stack", glass + f"lb_film_stack {pairs}\n")):
        mesh = plate(0)
        if tag == "glass_stack":
            mesh += quad("sink", -0.5, 2)
            mtl += "newmtl sink\nKd 0 0 0\nlb_specular 0\n"
        got = render(a, tag, mesh, mtl, 2, 256)
        errors = []
        for i in range(0, 80, 10):
            samples = [380.5+5*i+j for j in range(50)]
            want = sum(stack_power(index(table, nm) if tag == "gold_stack" else 1.5, layers, nm)
                       for nm in samples)/50
            errors.append(abs(sum(got[i:i+10])/sum(sky[i:i+10]) - want))
        print(f"{a.backend} {tag} worst absolute band error {max(errors):.6f}")
        if not all(e < 0.015 for e in errors):
            raise ValueError(errors)
    for label, scalar, stack in (("zero", "", "1.3 0"), ("one", "lb_thin_film_thickness 92\nlb_thin_film_ior 1.38\n", "1.38 92")):
        first = render(a, label+"_scalar", plate(0), BASE+scalar, 2, 16)
        second = render(a, label+"_stack", plate(0), BASE+f"lb_film_stack {stack}\n", 2, 16)
        if first != second:
            raise ValueError(f"{label}-layer reduction changed the image")
    if a.backend == "cpu":
        for bad in ("1.3 -1", "1.3", pairs+" 1.4 80", "nan 2"):
            try:
                render(a, "invalid_stack", plate(0), BASE+f"lb_film_stack {bad}\n", 2, 1)
            except subprocess.CalledProcessError as exc:
                if b"lb_film_stack" in exc.stderr:
                    continue
                raise
            raise ValueError("invalid stack accepted")


def grazing(a):
    # All four media have the same index. No reflected light should reach
    # the camera, even when 1-c*c rounds to one in some microfacet samples.
    (a.out / "matched.nk").write_text("380 1 0\n780 1 0\n")
    base = BASE.replace("gold.nk", "matched.nk").replace("lb_roughness 0.02", "lb_roughness 0")
    for cosine in (0.00013, 2**-14):
        grazing_plate(a, base, cosine)


def grazing_plate(a, base, cosine):
    mesh = plate(math.degrees(math.acos(cosine)))
    for tag, index in (("matched", 1), ("contrast", 1.5)):
        mtl = base + f"lb_film_stack {index} 50 {index} 50\n"
        bands = render(a, f"grazing_{cosine}_{tag}", mesh, mtl, 0.0005, 8)
        mean = sum(bands) / len(bands)
        print(f"{a.backend} grazing {cosine} {tag} mean {mean:.8g}")
        if not (0 <= mean < 1e-8 if index == 1 else 0.8 < mean < 1.1):
            raise ValueError("incorrect grazing stack response")


def check(a):
    a.out.mkdir(exist_ok=True, parents=True)
    grazing(a)
    data = GOLD.read_text()
    (a.out / "gold.nk").write_text(data)
    table = [tuple(map(float, line.split())) for line in data.splitlines() if line and not line.startswith("#")]
    if a.backend == "cpu":
        reject_invalid(a)
    sky = render(a, "sky", quad("m", 10, 0.001), "newmtl m\nKd 0 0 0\n", 2, 256)
    stacks(a, table, sky)
    for name, angle, thickness, weight in (("bare", 0, 0, 1), ("coated", 0, 250, 1),
                                           ("tilted", 45, 250, 1), ("partial", 45, 430, 0.35)):
        mtl = BASE + (f"lb_thin_film_thickness {thickness}\nlb_thin_film_weight {weight}\n"
                      "lb_thin_film_ior 2.2\n")
        got = render(a, name, plate(angle), mtl, 2, 256)
        want = reference(table, angle, thickness, weight)
        bands = [sum(got[i:i+10]) / sum(sky[i:i+10]) for i in range(0, 80, 10)]
        error = max(abs(x - y) for x, y in zip(bands, want))
        print(f"{a.backend} {name} worst absolute band error {error:.6f}")
        if not all(math.isfinite(x) for x in bands) or error > 0.01:
            raise ValueError((bands, want))
        if name == "coated":
            doc = a.out / "gold.mtlx"
            doc.write_text(MTLX)
            twin = render(a, "materialx", plate(0), "newmtl m\n", 2, 256, ("--mtlx", str(doc)))
            if not all(abs(x - y) < 1e-6 for x, y in zip(got, twin)):
                raise ValueError("MaterialX and MTL spectra differ")
        if a.backend != "cpu":
            cpu = SimpleNamespace(bin=a.bin, backend="cpu", out=a.out)
            other = render(cpu, name + "_cpu", plate(angle), mtl, 2, 256)
            if not all(abs(x - y) < 0.002 for x, y in zip(got, other)):
                raise ValueError(f"{name} differs from CPU")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--backend", choices=("cpu", "cuda", "vk"), default="cpu")
    check(parser.parse_args())
    print("check_film_optics: passed")
