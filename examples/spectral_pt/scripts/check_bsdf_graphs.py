#!/usr/bin/env python3
"""BSDF graphs (mix, add, multiply, layer) against surfaces that must look the same.

A plate and a glass ball under a small lamp and a constant sky. Nothing else reflects
light onto the plate, so its image is linear in its BSDF:
* one stack: the image of the equivalent open_pbr_surface, bit for bit;
* several: the weighted sum of the images of the parts, within the noise;
* a node defined in the document: the image of its graph written out, bit for bit;
* a white translucent ball under a constant sky: the sky;
* there, white sheen of image e over a base of image b: e + (1 - e) b. (LightBSDF's white
  diffuse returns only about 0.95: it reserves the energy of a grazing reflection.);
* the lobes LightBSDF lacks, on a GPU: the CPU's image.

usage: check_bsdf_graphs.py --bin build/spectral_pt --out DIR [--backend cpu] [--spp 1024]
"""
import argparse
import math
import pathlib
import subprocess
import sys

from spectral_exr import blocks, compare, read

F = lambda n, v: f'<input name="{n}" type="float" value="{v}"/>'
C = lambda n, v: f'<input name="{n}" type="color3" value="{v}"/>'
S = lambda n, v: f'<input name="{n}" type="string" value="{v}"/>'
R = lambda a: f'<input name="roughness" type="vector2" value="{a}, {a}"/>'
B = lambda n, v: f'<input name="{n}" type="BSDF" nodename="{v}"/>'
node = lambda kind, name, *i: f'<{kind} name="{name}" type="BSDF">{"".join(i)}</{kind}>'
RED, GREY, GOLD = "0.7, 0.2, 0.1", "0.5, 0.5, 0.5", "0.9, 0.6, 0.3"
LEAVES = [node("oren_nayar_diffuse_bsdf", "red", C("color", RED)),
          node("oren_nayar_diffuse_bsdf", "grey", C("color", GREY)),
          node("dielectric_bsdf", "gloss", R(0.09), F("ior", 1.5)),
          node("dielectric_bsdf", "half_gloss", R(0.09), F("ior", 1.5), F("weight", 0.4)),
          node("dielectric_bsdf", "varnish", R(0.04), F("ior", 1.6)),
          node("dielectric_bsdf", "glass", R(0.04), F("ior", 1.5), S("scatter_mode", "RT")),
          node("generalized_schlick_bsdf", "gold", R(0.16), C("color0", GOLD)),
          node("layer", "plastic", B("top", "gloss"), B("base", "red")),
          node("layer", "lacquer", B("top", "varnish"), B("base", "gold")),
          node("layer", "two", B("top", "varnish"), B("base", "plastic")),
          node("layer", "thin_gloss", B("top", "half_gloss"), B("base", "red")),
          node("mix", "patina", B("bg", "gold"), B("fg", "plastic"), F("mix", 0.3)),
          node("layer", "deep", B("top", "varnish"), B("base", "patina")),
          node("multiply", "dim_red", B("in1", "red"), F("in2", 0.25)),
          node("add", "sum", B("in1", "dim_red"), B("in2", "thin_gloss_dim")),
          node("multiply", "thin_gloss_dim", B("in1", "gold"), F("in2", 0.5)),
          node("multiply", "black", B("in1", "red"), F("in2", 0)),
          node("multiply", "tinted", B("in1", "plastic"), C("in2", GOLD)),
          node("oren_nayar_diffuse_bsdf", "white", C("color", "1, 1, 1")),
          node("translucent_bsdf", "leaf", C("color", RED)),
          node("translucent_bsdf", "sheer", C("color", "1, 1, 1")),
          node("mix", "paper", B("bg", "red"), B("fg", "leaf"), F("mix", 0.4)),
          node("sheen_bsdf", "zfuzz", F("roughness", 0.4), S("mode", "zeltner")),
          node("sheen_bsdf", "cfuzz", F("roughness", 0.4), C("color", GOLD)),
          node("layer", "velvet", B("top", "zfuzz"), B("base", "white")),
          node("layer", "cloth", B("top", "cfuzz"), B("base", "red")),
          node("conductor_bsdf", "steel", '<input name="roughness" type="vector2" value="0.4, 0.05"/>'),
          node("mix", "worn", B("bg", "steel"), B("fg", "red"), F("mix", 0.3)),
          # the plastic above as a node of its own, inside another one; "depth" has no input in the instance
          '<nodedef name="ND_paint" node="paint"><input name="tone" type="color3" value="0, 1, 0"/>'
          '<input name="width" type="vector2" value="0.5, 0.5"/><input name="depth" type="float" value="1.5"/>'
          '<output name="out" type="BSDF"/></nodedef><nodegraph name="NG_paint" nodedef="ND_paint">'
          '<oren_nayar_diffuse_bsdf name="red" type="BSDF"><input name="color" type="color3" interfacename="tone"/>'
          '</oren_nayar_diffuse_bsdf><dielectric_bsdf name="gloss" type="BSDF"><input name="roughness" type="vector2" '
          'interfacename="width"/><input name="ior" type="float" interfacename="depth"/></dielectric_bsdf>'
          + node("layer", "both", B("top", "gloss"), B("base", "red")) +
          '<output name="out" type="BSDF" nodename="both"/></nodegraph>',
          '<nodedef name="ND_coated" node="coated"><input name="tone" type="color3" value="0, 0, 1"/>'
          '<output name="out" type="BSDF"/></nodedef><nodegraph name="NG_coated"><paint name="p" type="BSDF">'
          '<input name="tone" type="color3" interfacename="tone"/><input name="width" type="vector2" value="0.09, 0.09"/></paint>'
          '<output name="out" type="BSDF" nodename="p"/></nodegraph>'
          '<implementation name="IM_coated" nodedef="ND_coated" nodegraph="NG_coated"/>',
          f'<constant name="tone" type="color3">{C("value", RED)}</constant>',
          '<coated name="custom" type="BSDF"><input name="tone" type="color3" nodename="tone"/></coated>']
PBR = lambda *i: "<open_pbr_surface name=\"s\" type=\"surfaceshader\">" + "".join(i) + "</open_pbr_surface>"
SAME = {  # graph: the same surface
    "red": PBR(C("base_color", RED), F("specular_weight", 0), F("specular_roughness", 1)),
    "plastic": PBR(C("base_color", RED), F("specular_roughness", 0.3), F("specular_ior", 1.5)),
    "gold": PBR(C("base_color", GOLD), F("base_metalness", 1), F("specular_roughness", 0.4)),
    "lacquer": PBR(C("base_color", GOLD), F("base_metalness", 1), F("specular_roughness", 0.4), F("coat_weight", 1),
                   F("coat_roughness", 0.2), F("coat_ior", 1.6)),
    "two": PBR(C("base_color", RED), F("specular_roughness", 0.3), F("coat_weight", 1), F("coat_roughness", 0.2),
               F("coat_ior", 1.6)),
    "glass": PBR(C("base_color", GREY), F("transmission_weight", 1), F("specular_roughness", 0.2))}
SUM = {  # graph: weights of other graphs
    "patina": {"gold": 0.7, "plastic": 0.3}, "deep": {"lacquer": 0.7, "two": 0.3},
    "paper": {"red": 0.6, "leaf": 0.4}, "worn": {"steel": 0.7, "red": 0.3},
    "thin_gloss": {"plastic": 0.4, "red": 0.6}, "sum": {"red": 0.25, "gold": 0.5, "black": 0.25}}  # black: the sky and the lamp count once


def surface(name):
    return f'<surface name="s" type="surfaceshader">{B("bsdf", name)}</surface>'


def write(d, body, ball, lamp_on=True):
    d.mkdir(parents=True, exist_ok=True)
    o, quads = [], {"plate": [(-1, 0, 1), (1, 0, 1), (1, 0, -1), (-1, 0, -1)],
                    "lamp": [(-.5, 1.2, -.9), (.1, 1.2, -.9), (.1, 1.2, -.3), (-.5, 1.2, -.3)]}
    n = 0
    for name, q in quads.items():
        if (ball and name == "plate") or (name == "lamp" and not lamp_on):
            continue
        t = [f"{n+i}/{i}" for i in range(1, 5)]
        o += ["v %g %g %g" % p for p in q] + ["vt 0 0", "vt 1 0", "vt 1 1", "vt 0 1"]*(name == "plate")
        o += [f"o {name}"] + [f"f {x} {y} {z}" for x, y, z in ((t[0], t[1], t[2]), (t[0], t[2], t[3]))]
        n += 4
    if ball:
        a, b = 16, 32
        o += ["v %.7g %.7g %.7g" % (.5*math.sin(math.pi*i/a)*math.cos(2*math.pi*j/b), .5+.5*math.cos(math.pi*i/a),
                                   .5*math.sin(math.pi*i/a)*math.sin(2*math.pi*j/b)) for i in range(a+1) for j in range(b)]
        o.append("o plate")
        for i in range(a):
            for j in range(b):
                p, q, r, s = (n+1+x*b+y % b for x, y in ((i, j), (i, j+1), (i+1, j+1), (i+1, j)))
                o += [f"f {p} {q} {r}"]*(i > 0) + [f"f {p} {r} {s}"]*(i < a-1)
    (d/"s.obj").write_text("\n".join(o)+"\n")
    (d/"s.cam").write_text("eye 0.3 0.9 2.2\ntarget 0 0.1 0\nup 0 1 0\nfov 40\n")
    (d/"s.env").write_text("env_constant 380 400 0.5 0.5\n")
    lamp = PBR(C("base_color", "0,0,0"), F("specular_weight", 0), F("emission_luminance", 8)).replace('"s"', '"ls"')
    mat = "".join(f'<surfacematerial name="{m}" type="material"><input name="surfaceshader" type="surfaceshader" '
                  f'nodename="{s}"/></surfacematerial>' for m, s in (("pm", "s"), ("lm", "ls")))
    (d/"s.mtlx").write_text('<?xml version="1.0"?>\n<materialx version="1.39">' + "\n".join(LEAVES) + body + lamp + mat +
                            '<look name="l"><materialassign name="a" geom="plate" material="pm"/>'
                            '<materialassign name="b" geom="lamp" material="lm"/></look></materialx>\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=1024)
    a = ap.parse_args()
    ok, images = True, {}

    def render(tag, body, seed=1, ball=False, lamp=True, backend=a.backend, spp=a.spp):
        d = a.out/tag
        write(d, body, ball or "glass" in tag, lamp)
        r = subprocess.run([str(a.bin), str(d/"s.obj"), "--mtlx", str(d/"s.mtlx"), "--cam", str(d/"s.cam"), "--env",
                            str(d/"s.env"), "--backend", backend, "--w", "64", "--h", "48", "--depth", "8", "--spp",
                            str(spp), "--seed", str(seed), "--out", str(d/backend)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return d/f"{backend}.exr"

    for name, twin in SAME.items():
        images[name] = x = render(name, surface(name))
        y = render(name+"_pbr", twin)
        same = x.read_bytes() == y.read_bytes()
        e, _ = compare(blocks(x, 1), blocks(y, 1))
        ok &= same or e < 1e-6
        print(f"    {name:11} against open_pbr_surface: " + ("identical" if same else f"rel RMSE {e:.1e}"))
    same = render("custom", surface("custom")).read_bytes() == images["plastic"].read_bytes()
    ok &= same
    print("    custom      node against its graph written out:", "identical" if same else "DIFFERENT")
    for name in ("steel", "leaf"):
        images[name] = render(name, surface(name))
    e, b, x, sheer = (blocks(render("furnace_"+n, surface(n), ball=True, lamp=False), 1)
                      for n in ("zfuzz", "white", "velvet", "sheer"))
    for name, got, want in (("velvet", x, [.5*(2*p + (1-2*p)*2*q) for p, q in zip(e, b)]), ("sheer", sheer, [.5]*len(x))):
        rms, m = compare(got, want)
        ok &= rms < .03*math.sqrt(4096/a.spp) and abs(m) < .002  # noise
        print(f"    {name:11} ball under a constant sky: pixel RMS {rms:.2%}, mean {m:+.3%}")
    if a.backend != "cpu":
        for name in ("paper", "velvet", "cloth", "worn"):
            x, y = (blocks(render("gpu_"+name, surface(name), backend=b, spp=64), 1) for b in (a.backend, "cpu"))
            e, _ = compare(x, y)
            ok &= e < 1e-2
            print(f"    {name:11} {a.backend} against cpu: rel RMSE {e:.1e}")
    images["black"] = render("black", surface("black"))
    part = {k: blocks(p, 8) for k, p in images.items()}
    for name, parts in SUM.items():
        y = [sum(w*part[p][i] for p, w in parts.items()) for i in range(len(part["black"]))]
        e, m = compare(blocks(render(name, surface(name), 2), 8), y)
        ok &= e < .02 and abs(m) < .004
        print(f"    {name:11} against {' + '.join(f'{w:g} {p}' for p, w in parts.items())}: block RMS {e:.2%}, mean {m:+.3%}")
    w, h, black = read(images["black"])  # the plate is where the black one shows nothing
    plate = [(x, y) for y in range(h) for x in range(w) if not any(band[x] for band in black[y])]
    tinted, plastic = (read(p)[2] for p in (render("tinted", surface("tinted")), images["plastic"]))
    band = lambda rows, nm: sum(rows[y][(nm-380)//5][x] for x, y in plate)
    ratio = [band(tinted, nm)/band(plastic, nm) for nm in (620, 545, 450)]
    print("    tinted      against plastic, at 620, 545 and 450 nm: " + " ".join(f"{v:.3f}" for v in ratio) + f"; factor {GOLD}")
    ok &= all(abs(v-float(g)) < .08 for v, g in zip(ratio, GOLD.split(",")))
    print("check_bsdf_graphs:", "passed" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
