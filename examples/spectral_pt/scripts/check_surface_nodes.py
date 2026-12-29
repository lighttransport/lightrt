#!/usr/bin/env python3
"""Surface nodes and USD texture nodes against surfaces that must look the same.

The plate, lamp and sky of check_bsdf_graphs.py:
* UsdUVTexture with UsdTransform2d and UsdPrimvarReader: the image, scale, bias and rotation
  written out, bit for bit; its single channels too;
* a connection to a graph's only output without the output's name: bit for bit;
* blackbody: as a colour, constants computed here; where the temperature varies over the plate,
  mtlxrender's evaluator (--check-graph); as the emission of a surface, Planck's law;
* randomcolor, chiang_hair_roughness and the hair absorption nodes: constants computed here;
* surface_unlit: a black surface with that emission, bit for bit;
* a mix of surfaces, also nested, with emission and glass: the weighted sum of its parts;
* hair on a GPU: the CPU's image.

usage: check_surface_nodes.py --bin build/spectral_pt --out DIR [--backend cpu] [--spp 1024]
"""
import argparse
import colorsys
import math
import pathlib
import subprocess
import struct
import sys
import zlib

import check_bsdf_graphs as base
from check_bsdf_graphs import C, F, GOLD, PBR, RED, S
from spectral_exr import blocks, compare, read

N = lambda n, t, v, o="": f'<input name="{n}" type="{t}" nodename="{v}"' + (f' output="{o}"/>' if o else "/>")
V = lambda n, t, v: f'<input name="{n}" type="{t}" value="{v}"/>'
M = 0xffffffff


def png(path, w, h, colour):
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t+d))
    rows = b"".join(b"\0" + b"".join(bytes(colour(x, y)) for x in range(w)) for y in range(h))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def random01(x, y):
    """MaterialX's cellnoise hash of two integers (Jenkins' final mix)."""
    rot = lambda v, k: ((v << k) | (v >> (32-k))) & M
    a = b = c = (0xdeadbeef + (2 << 2) + 13) & M
    a, b = (a+x) & M, (b+y) & M
    for k, (p, q) in zip((14, 11, 25, 16, 4, 14, 24), ("cb", "ac", "ba", "cb", "ac", "ba", "cb")):
        w = {"a": a, "b": b, "c": c}
        w[p] = ((w[p] ^ w[q]) - rot(w[q], k)) & M
        a, b, c = w["a"], w["b"], w["c"]
    return c/M


def random_colour(x, seed):
    hue, sat, val = (random01(math.floor(x*4096), math.ceil(seed+k)) for k in (413.3, 1522.4, 1813.8))
    return colorsys.hsv_to_rgb(hue, .825+.175*sat, 1)


def blackbody(k):
    """mx_blackbody.glsl: Rec. 709 colour of luminance 1."""
    t = 1000/min(max(k, 800), 25000)
    x = (-.2661239*t**3 - .2343580*t**2 + .8776956*t + .179910 if k < 4000 else
         -3.0258469*t**3 + 2.1070379*t**2 + .2226347*t + .240390)
    y = (-1.1063814*x**3 - 1.34811020*x**2 + 2.18555832*x - .20219683 if k < 2222 else
         -.9549476*x**3 - 1.37418593*x**2 + 2.09137015*x - .16748867 if k < 4000 else
         3.0817580*x**3 - 5.87338670*x**2 + 3.75112997*x - .37001483)
    X, Z = x/y, (1-x-y)/y
    return [max(v, 0) for v in (3.2406*X - 1.5372 - .4986*Z, -.9689*X + 1.8758 + .0415*Z, .0557*X - .2040 + 1.0570*Z)]


def planck(nm, k):
    return nm**-5/(math.exp(1.438776877e7/(nm*k)) - 1)


def ybar(nm):
    """Wyman, Sloan and Shirley 2013"""
    g = lambda m, a, b: math.exp(-.5*((nm-m)/(a if nm < m else b))**2)
    return .821*g(568.8, 46.9, 40.5) + .286*g(530.9, 16.3, 31.1)


def hair_roughness(lon, azi):
    v = (.726*lon + .812*lon**2 + 3.7*lon**20)**2
    s = .265*azi + 1.194*azi**2 + 5.372*azi**22
    return (v, s), (.25*v, s), (4*v, s)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--spp", type=int, default=1024)
    a = ap.parse_args()
    ok = True

    def render(tag, body, seed=1, backend=a.backend, spp=a.spp, ball=False):
        d = a.out/tag
        base.write(d, body, ball)
        png(d/"t.png", 8, 8, lambda x, y: (31*x+7, 29*y+20, (x*y*13+40) % 256))
        r = subprocess.run([str(a.bin), str(d/"s.obj"), "--mtlx", str(d/"s.mtlx"), "--cam", str(d/"s.cam"), "--env",
                            str(d/"s.env"), "--backend", backend, "--w", "64", "--h", "48", "--depth", "8", "--spp",
                            str(spp), "--seed", str(seed), "--out", str(d/backend)], capture_output=True, text=True)
        assert r.returncode == 0 and "t.png" not in r.stderr, r.stderr  # a missing texture is named
        return d/f"{backend}.exr"

    pbr = lambda *i, name="s": PBR(*i).replace('name="s"', f'name="{name}"')
    rough = F("specular_roughness", .3)
    file = '<input name="file" type="filename" value="t.png" colorspace="srgb_texture"/>'
    usd = ('<UsdPrimvarReader name="st" type="vector2"><input name="varname" type="string" value="st"/></UsdPrimvarReader>'
           '<UsdTransform2d name="xf" type="vector2">' + N("in", "vector2", "st") + F("rotation", 30) +
           V("scale", "vector2", "2, 3") + V("translation", "vector2", "0.1, 0.2") + '</UsdTransform2d>'
           '<UsdUVTexture name="tex" type="multioutput" nodedef="ND_UsdUVTexture_23">' + file + N("st", "vector2", "xf") +
           S("wrapS", "mirror") + V("scale", "color4", "0.5, 0.6, 0.7, 1") + V("bias", "color4", "0.1, 0.05, 0, 0") +
           '</UsdUVTexture>')
    plain = ('<texcoord name="st" type="vector2"/><multiply name="sc" type="vector2">' + N("in1", "vector2", "st") +
             V("in2", "vector2", "2, 3") + '</multiply><rotate2d name="ro" type="vector2">' + N("in", "vector2", "sc") +
             F("amount", -30) + '</rotate2d><add name="xf" type="vector2">' + N("in1", "vector2", "ro") +
             V("in2", "vector2", "0.1, 0.2") + '</add><image name="im" type="color3">' + file + N("texcoord", "vector2", "xf") +
             S("uaddressmode", "mirror") + '</image><multiply name="mu" type="color3">' + N("in1", "color3", "im") +
             C("in2", "0.5, 0.6, 0.7") + '</multiply><add name="tex" type="color3">' + N("in1", "color3", "mu") +
             C("in2", "0.1, 0.05, 0") + '</add><separate3 name="ch" type="multioutput">' + N("in", "color3", "tex") + '</separate3>')
    graph = ('<nodegraph name="gr"><constant name="k" type="color3">' + C("value", RED) + '</constant>'
             '<output name="tone" type="color3" nodename="k"/></nodegraph>')
    fmt = lambda v: ", ".join(f"{x:.9g}" for x in v)
    hair = lambda *i: ('<chiang_hair_bsdf name="fibre" type="BSDF">' + F("ior", 1.55) + "".join(i) + '</chiang_hair_bsdf>'
                       '<surface name="s" type="surfaceshader"><input name="bsdf" type="BSDF" nodename="fibre"/></surface>')
    r_, tt_, trt_ = hair_roughness(.3, .4)
    b = .4
    b_fac = 5.969 - .215*b + 2.532*b**2 - 10.73*b**3 + 5.574*b**4 + .245*b**5
    sigma = [(math.log(c)/b_fac)**2 for c in (.7, .4, .2)]
    mel = -math.log(1-.6)
    melanin = [mel*.7*-math.log(e) + mel*.3*-math.log(p) for e, p in zip((.657704, .498077, .254107), (.829444, .67032, .349938))]
    lobes = [V("roughness_"+n, "vector2", fmt(v)) for n, v in (("R", r_), ("TT", tt_), ("TRT", trt_))]
    rough_node = ('<chiang_hair_roughness name="hr" type="multioutput">' + F("longitudinal", .3) + F("azimuthal", .4) +
                  '</chiang_hair_roughness>')
    lobe_nodes = [N("roughness_"+n, "vector2", "hr", "roughness_"+n) for n in ("R", "TT", "TRT")]
    exact = {
        "usd_texture": (usd + pbr(N("base_color", "color3", "tex", "rgb"), rough),
                        plain + pbr(N("base_color", "color3", "tex"), rough)),
        "usd_channel": (usd + pbr(N("specular_roughness", "float", "tex", "g"), N("base_metalness", "float", "tex", "r")),
                        plain + pbr(N("specular_roughness", "float", "ch", "outg"), N("base_metalness", "float", "ch", "outr"))),
        "only_output": (graph + pbr('<input name="base_color" type="color3" nodegraph="gr"/>', rough),
                        pbr(C("base_color", RED), rough)),
        "randomcolor": ('<randomcolor name="rc" type="color3">' + F("in", .37) + V("seed", "integer", 5) + '</randomcolor>' +
                        pbr(N("base_color", "color3", "rc"), rough), pbr(C("base_color", fmt(random_colour(.37, 5))), rough)),
        "unlit": ('<surface_unlit name="s" type="surfaceshader">' + F("emission", 2) + C("emission_color", GOLD) + '</surface_unlit>',
                  pbr(C("base_color", "0,0,0"), F("specular_weight", 0), F("specular_roughness", 1), F("emission_luminance", 2),
                      C("emission_color", GOLD))),
        "hair_colour": (rough_node + '<chiang_hair_absorption_from_color name="ab" type="vector3">' + C("color", "0.7, 0.4, 0.2") +
                        F("azimuthal_roughness", b) + '</chiang_hair_absorption_from_color>' +
                        hair(N("absorption_coefficient", "vector3", "ab"), *lobe_nodes),
                        hair(V("absorption_coefficient", "vector3", fmt(sigma)), *lobes)),
        "hair_melanin": ('<deon_hair_absorption_from_melanin name="ab" type="vector3">' + F("melanin_concentration", .6) +
                         F("melanin_redness", .3) + '</deon_hair_absorption_from_melanin>' +
                         hair(N("absorption_coefficient", "vector3", "ab"), *lobes),
                         hair(V("absorption_coefficient", "vector3", fmt(melanin)), *lobes))}
    # Same metal and film in three source conventions. OpenPBR uses micrometres.
    metal = (C("base_color", GOLD), F("base_metalness", 1), rough)
    coated = pbr(*metal, F("thin_film_weight", 1), F("thin_film_thickness", .25), F("thin_film_ior", 2))
    exact["film_std"] = ('<standard_surface name="s" type="surfaceshader">' + C("base_color", GOLD) +
                         F("metalness", 1) + rough + F("thin_film_thickness", 250) +
                         F("thin_film_IOR", 2) + '</standard_surface>', coated)
    exact["film_gltf"] = ('<gltf_pbr name="s" type="surfaceshader">' + C("base_color", GOLD) +
                          F("metallic", 1) + F("roughness", .3) + F("iridescence", 1) +
                          F("iridescence_thickness", 250) + F("iridescence_ior", 2) + '</gltf_pbr>', coated)
    # Drive all three film parameters per hit from a linear data image.
    tex = ('<image name="data" type="color3"><input name="file" type="filename" value="t.png"/></image>'
           '<separate3 name="ch" type="multioutput">' + N("in", "color3", "data") + '</separate3>'
           '<add name="idx" type="float">' + N("in1", "float", "ch", "outy") + F("in2", 1.2) + '</add>')
    def thickness(scale):
        return ('<multiply name="thickness" type="float">' + N("in1", "float", "ch", "outx") +
                F("in2", scale) + '</multiply>')

    def mapped(category, scale, weight, index, depth):
        inputs = N(index, "float", "idx") + N(depth, "float", "thickness")
        if weight:
            inputs += N(weight, "float", "ch", "outz")
        if category == "open_pbr_surface":
            node = pbr(*metal, inputs)
        else:
            gltf = category == "gltf_pbr"
            node = (f'<{category} name="s" type="surfaceshader">' + C("base_color", GOLD) +
                    F("metallic" if gltf else "metalness", 1) + (F("roughness", .3) if gltf else rough) +
                    inputs + f'</{category}>')
        return tex + thickness(scale) + node

    exact["film_map"] = (mapped("gltf_pbr", 500, "iridescence", "iridescence_ior", "iridescence_thickness"),
                         mapped("open_pbr_surface", .5, "thin_film_weight", "thin_film_ior", "thin_film_thickness"))
    exact["film_map_std"] = (mapped("standard_surface", 500, None, "thin_film_IOR", "thin_film_thickness"),
                             mapped("open_pbr_surface", .5, None, "thin_film_ior", "thin_film_thickness")
                             .replace('</open_pbr_surface>', F("thin_film_weight", 1) + '</open_pbr_surface>'))
    for k in (600, 1500, 3000, 6500):
        exact[f"blackbody{k}"] = (f'<blackbody name="bb" type="color3">{F("temperature", k)}</blackbody><multiply name="hb" type="color3">' +
                                  N("in1", "color3", "bb") + F("in2", .25) + '</multiply>' + pbr(N("base_color", "color3", "hb"), rough),
                                  pbr(C("base_color", fmt([.25*v for v in blackbody(k)])), rough))
    for name, (x, y) in exact.items():
        p, q = (render(name+t, body, spp=64) for t, body in (("", x), ("_twin", y)))
        if name == "film_std":
            film_image = q
        if name == "film_map":
            map_image = q
        if name.startswith("film_"):
            for scene in (p.parent, q.parent):
                subprocess.run([str(a.bin), "--check-graph", str(scene/"s.obj"), str(scene/"s.mtlx"),
                                a.backend], check=True)
        same = p.read_bytes() == q.read_bytes()
        e, _ = compare(blocks(p, 1), blocks(q, 1))
        ok &= same or e < 1e-5
        print(f"    {name:12} against its twin: " + ("identical" if same else f"rel RMSE {e:.1e}"))

    bare = render("film_disabled", pbr(*metal), spp=64)
    delta, _ = compare(blocks(bare, 1), blocks(film_image, 1))
    print(f"    film against bare metal: rel RMSE {delta:.3%}")
    ok &= delta > .01
    mapped_delta, _ = compare(blocks(bare, 1), blocks(map_image, 1))
    print(f"    mapped film against bare metal: rel RMSE {mapped_delta:.3%}")
    ok &= mapped_delta > .01

    ramp = ('<texcoord name="st" type="vector2"/><dotproduct name="tk" type="float">' + N("in1", "vector2", "st") + V("in2", "vector2", "26000, 1500") +
            '</dotproduct><blackbody name="bb" type="color3">' + N("temperature", "float", "tk") + '</blackbody>')
    d = render("blackbody_ramp", ramp + pbr(N("base_color", "color3", "bb"), rough), spp=4).parent
    out = subprocess.run([str(a.bin), "--check-graph", str(d/"s.obj"), str(d/"s.mtlx"), a.backend], capture_output=True, text=True)
    ok &= out.returncode == 0
    print("    blackbody_ramp against mtlxrender:", (out.stdout.strip().splitlines() or [out.stderr])[-1])

    def plate(name, k, colour):
        """Radiance of the plate's middle in each band, for an emission of strength 2."""
        node = f'<blackbody name="bb" type="color3">{F("temperature", k)}</blackbody>' if k else ""
        rows = read(render(name, node + '<surface_unlit name="s" type="surfaceshader">' + F("emission", 2) + colour + '</surface_unlit>'))[2]
        return [sum(sum(rows[y][j][26:38]) for y in range(26, 32))/72 for j in range(80)]
    white, lum = plate("white", 0, C("emission_color", "1, 1, 1")), lambda s: sum(v*ybar(382.5 + 5*j) for j, v in enumerate(s))
    for k in (1500, 3000, 6500):
        got = plate(f"planck{k}", k, N("emission_color", "color3", "bb"))
        law = [planck(382.5 + 5*j, k) for j in range(80)]
        group = lambda s: [sum(s[g:g+10])/sum(s) for g in range(0, 80, 10)]
        e, m = max(abs(x - y) for x, y in zip(group(got), group(law))), lum(got)/lum(white) - 1
        ok &= e < .003 and abs(m) < .01
        print(f"    emission at {k} K against Planck's law: shares of the 50 nm bands within {e:.2%}, luminance against white {m:+.2%}")

    part = {"red": (C("base_color", RED), rough), "gold": (C("base_color", GOLD), F("base_metalness", 1), rough),
            "glow": (C("base_color", "0,0,0"), F("specular_weight", 0), F("emission_luminance", .5), C("emission_color", GOLD)),
            "glass": (F("transmission_weight", 1), rough)}
    mix = lambda n, bg, fg, t: f'<mix name="{n}" type="surfaceshader">' + N("bg", "surfaceshader", "m_"+bg) + N("fg", "surfaceshader", "m_"+fg) + F("mix", t) + '</mix>'
    both = "".join(pbr(*v, name="m_"+k) for k, v in part.items())
    image = {k: blocks(render("part_"+k, pbr(*v)), 8) for k, v in part.items() if k != "glass"}
    for name, body, sums in (("mix", mix("s", "red", "gold", .3), {"red": .7, "gold": .3}),
                             ("mix_glow", mix("s", "gold", "glow", .4), {"gold": .6, "glow": .4}),
                             ("mix_nested", mix("m_inner", "red", "gold", .5) + mix("s", "inner", "glow", .4),
                              {"red": .3, "gold": .3, "glow": .4})):
        want = [sum(w*image[p][i] for p, w in sums.items()) for i in range(len(image["red"]))]
        e, m = compare(blocks(render(name, both+body, 2), 8), want)
        ok &= e < .02 and abs(m) < .004
        print(f"    {name:12} against {' + '.join(f'{w:g} {p}' for p, w in sums.items())}: block RMS {e:.2%}, mean {m:+.3%}")
    if a.backend != "cpu":
        fibre = hair(V("absorption_coefficient", "vector3", fmt(sigma)), F("cuticle_angle", .52), *lobes)
        for name, body, ball in (("hair", fibre, False), ("hair_ball", fibre, True), ("mix_glass", both+mix("s", "red", "glass", .5), True)):
            x, y = (blocks(render("gpu_"+name, body, backend=b, spp=64, ball=ball), 1) for b in (a.backend, "cpu"))
            e, _ = compare(x, y)
            ok &= e < 1e-2
            print(f"    {name:12} {a.backend} against cpu: rel RMSE {e:.1e}")
    print("check_surface_nodes:", "passed" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
