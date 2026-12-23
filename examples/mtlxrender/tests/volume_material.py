"""Volume shaders on .vdb files (mtlxrender --vdb-mtlx, vdb_material.c).

LRT_VDB_SAMPLES=<folder with smoke.vdb and fire.vdb> [LIGHT_VOLUME_MTLX=<light_volume.mtlx>] python3 tests/volume_material.py [binary]

- light_volume and light_volume_spectral against the same volume from --vdb options;
- a stock `volume` of mixed anisotropic_vdf nodes against light_volume;
- a density that a graph splits into clamped halves, computed voxel by voxel, against the whole;
- the library's fallback graph of stock nodes against light_volume (LIGHT_VOLUME_MTLX);
- graphs that cannot be rendered are refused.
"""
import os, sys
sys.argv = sys.argv[:2]
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "volume_render.py")).read()
exec(src[:src.index("def furnace(")])
from concurrent.futures import ThreadPoolExecutor

def node(cat, name, type="float", **inputs):
    s = '<%s name="%s" type="%s">' % (cat, name, type)
    for k, v in inputs.items():
        t, v = v if isinstance(v, tuple) else ("float", v)
        s += '<input name="%s" type="%s" ' % (k, t) + ('nodename="%s"/>' % v[1:] if str(v)[0] == "@" else 'value="%s"/>' % v)
    return s + "</%s>" % cat
def field(name, grid): return node("geompropvalue", name, geomprop=("string", grid))
def doc(*nodes, lib=""):
    count[0] += 1
    p = os.path.join(tmp, "m%d.mtlx" % count[0])
    open(p, "w").write('<materialx version="1.39">' + lib + "".join(nodes) + "</materialx>")
    return p
def vol(vdf, edf=None):
    e = {"edf": ("EDF", edf)} if edf else {}
    return node("volume", "V", "volumeshader", vdf=("VDF", vdf), **e)

C, V = "color3", "vector3"
D0 = field("d", "density")
SMOKE = dict(density="@d", extinction=0.6, extinction_color=(C, "1,0.7,0.4"), scattering_albedo=(C, "0.95,0.8,0.5"), anisotropy=0.5, anisotropy2=-0.3, anisotropy_mix=0.25)
LV = node("light_volume", "V", "volumeshader", **SMOKE)
OPT = ["--vdb-density", 0.6, "--vdb-color", "1,0.7,0.4", "--vdb-albedo", "0.95,0.8,0.5", "--vdb-g", "0.5,-0.3,0.25"]
def m(path, *a): return ["--vdb-mtlx", path, *a]
T = [field("t", "temperature"), node("multiply", "s", in1="@t", in2=1 / 45.5400), node("multiply", "k", in1="@t", in2=2200 / 45.5400)]
FIRE = dict(density="@d", extinction=0.3, scattering_albedo=(C, "0.5,0.5,0.5"), soot="@s", soot_absorption=0.4, temperature="@k")
FOPT = ["--vdb-density", 0.3, "--vdb-albedo", "0.5,0.5,0.5", "--vdb-fire", 0.4, "--vdb-kelvin", 2200]
SPEC = dict(SMOKE, extinction_color=("spectrum8", "0.8"), scattering_albedo=("spectrum_curve", "380:0.9 500:0.9:h 600:0.9"))

def pair(what, name, a, b, limit, spp=256):
    return what, rms(render(name, *a, spp=spp), render(name, *b, spp=spp)), limit

# d = min(d, 1) + max(d - 1, 0), as two phase functions that are both isotropic to the eye
half = [D0, node("min", "lo", in1="@d", in2=1.0), node("subtract", "u", in1="@d", in2=1.0), node("max", "hi", in1="@u", in2=0.0)]
for n in ("lo", "hi"):
    half += [node("combine3", n + "3", V, in1="@" + n, in2="@" + n, in3="@" + n),
             node("anisotropic_vdf", n + "v", "VDF", scattering=(V, "@%s3" % n), anisotropy=0.0 if n == "lo" else 1e-4)]
half += [node("add", "sum", "VDF", in1=("VDF", "@lov"), in2=("VDF", "@hiv")), vol("@sum")]
# SMOKE from stock nodes: scattering 0.6 color albedo, absorption the rest
ss, sa = (0.57, 0.336, 0.12), (0.03, 0.084, 0.12)
def times(name, c): return node("multiply", name, V, in1=(V, "@d3"), in2=(V, "%g,%g,%g" % c))
stock = [D0, node("combine3", "d3", V, in1="@d", in2="@d", in3="@d"), times("S", ss), times("A", sa)]
stock += [node("anisotropic_vdf", n, "VDF", scattering=(V, "@S"), absorption=(V, "@A"), anisotropy=g) for n, g in (("p", 0.5), ("q", -0.3))]
stock += [node("mix", "pq", "VDF", bg=("VDF", "@p"), fg=("VDF", "@q"), mix=0.25), vol("@pq")]

jobs = [
    lambda: pair("light_volume, smoke", "smoke", m(doc(D0, LV)), OPT, 1e-5),
    lambda: pair("light_volume, fire", "fire", m(doc(D0, *T, node("light_volume", "V", "volumeshader", **FIRE))), FOPT, 1e-3),
    lambda: pair("light_volume_spectral", "smoke", m(doc(D0, node("light_volume_spectral", "V", "volumeshader", **SPEC)), "--spectral"),
                 ["--vdb-density", 0.48, "--vdb-g", "0.5,-0.3,0.25", "--spectral"], 0.003),
    lambda: pair("stock volume, mixed lobes", "smoke", m(doc(*stock)), OPT, 2e-3),
    lambda: pair("split and computed density", "smoke", m(doc(*half), "--vdb-density", 0.5), ["--vdb-density", 0.5, "--vdb-albedo", "1,1,1"], 0.012),
]
lib = os.environ.get("LIGHT_VOLUME_MTLX")
if lib:
    t = open(lib).read()
    t = t[t.index("<materialx"):].split(">", 1)[1].rsplit("</materialx>", 1)[0]
    g = t.replace('node="light_volume"', 'node="fallback"').replace("ND_light_volume_volumeshader", "ND_fallback")
    jobs += [
        lambda: pair("fallback graph, smoke", "smoke", m(doc(D0, LV.replace("light_volume", "fallback"), lib=g)), OPT, 0.003),
        lambda: pair("fallback graph, fire", "fire", m(doc(D0, *T, node("fallback", "V", "volumeshader", **FIRE), lib=g)), FOPT, 0.06),
        lambda: pair("the library in the document", "smoke", m(doc(D0, LV, lib=t)), OPT, 1e-5)]
bad_docs = {
    "albedo that varies": [D0, node("combine3", "a", C, in1="@d", in2="@d", in3="@d"), node("light_volume", "V", "volumeshader", scattering_albedo=(C, "@a"))],
    "unknown field": [field("x", "nothing"), node("light_volume", "V", "volumeshader", density="@x")],
    "texture": [node("image", "x"), node("light_volume", "V", "volumeshader", density="@x")],
    "anisotropy that varies": [D0, node("combine3", "d3", V, in1="@d", in2="@d", in3="@d"), node("anisotropic_vdf", "a", "VDF", scattering=(V, "@d3"), anisotropy="@d"), vol("@a")],
    "no volume": [D0]}
for k, v in bad_docs.items():
    jobs.append(lambda k=k, v=v: ("refused: " + k, 0 if render("smoke", *m(doc(*v)), spp=1, fail=True) else 1, 0))
with ThreadPoolExecutor(3) as ex:
    for r in ex.map(lambda f: f(), jobs): check(*r)
sys.exit(bad > 0)
