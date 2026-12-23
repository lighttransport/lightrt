"""mtlxrender --vdb on the OpenVDB sample files (https://www.openvdb.org/download/).

LRT_VDB_SAMPLES=<folder with smoke.vdb, fire.vdb, explosion.vdb, smoke2.vdb> python3 tests/volume_render.py [binary]

- white furnace: a cloud that only scatters, under a sky of 1, is invisible;
- single scattering by path tracing against ray marching with steps of a quarter voxel;
- the same volume in 32, 16 and 8 bits, and refusal of a limit that is too small.
"""
import math, os, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

D = os.environ.get("LRT_VDB_SAMPLES")
if not D or not os.path.exists(os.path.join(D, "smoke.vdb")):
    print("SKIP: set LRT_VDB_SAMPLES to the folder of the OpenVDB sample files"); sys.exit(0)
B = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./mtlxrender")
W, H = 48, 60
tmp = tempfile.mkdtemp()

def exr(path):
    """Uncompressed or ZIP scanline EXR, float or half RGB; rows of [r, g, b, ...]."""
    import struct, zlib
    b = open(path, "rb").read(); p = 8; ch = []; comp = 0
    while b[p]:
        e = b.index(0, p); name = b[p:e].decode(); p = e + 1
        e = b.index(0, p); p = e + 1
        n, = struct.unpack_from("<i", b, p); p += 4; v = b[p:p + n]; p += n
        if name == "channels":
            q = 0
            while v[q]:
                e = v.index(0, q); ch.append((v[q:e].decode(), struct.unpack_from("<i", v, e + 1)[0])); q = e + 17
        elif name == "compression": comp = v[0]
        elif name == "dataWindow": x0, y0, x1, y1 = struct.unpack("<4i", v)
    p += 1; w, h = x1 - x0 + 1, y1 - y0 + 1
    lines = {0: 1, 2: 1, 3: 16}[comp]
    out = {c: [None] * h for c, _ in ch}
    for off in struct.unpack_from("<%dQ" % ((h + lines - 1) // lines), b, p):
        y, n = struct.unpack_from("<ii", b, off); d = b[off + 8:off + 8 + n]; y -= y0
        rows = min(lines, h - y); size = sum(4 if t == 2 else 2 for _, t in ch) * w * rows
        if comp and n < size:
            a = bytearray(zlib.decompress(d))
            for k in range(1, len(a)): a[k] = (a[k - 1] + a[k] - 128) & 255
            m = (len(a) + 1) // 2; z = bytearray(len(a)); z[0::2] = a[:m]; z[1::2] = a[m:]; d = bytes(z)
        q = 0
        for r in range(rows):
            for c, t in ch:
                out[c][y + r] = struct.unpack_from("<%d%s" % (w, "f" if t == 2 else "e"), d, q); q += w * (4 if t == 2 else 2)
    return [[out[c][y][x] for x in range(w) for c in "RGB"] for y in range(h)]

count = [0]
def render(name, *args, spp=64, threads=4, fail=False):
    count[0] += 1
    out = os.path.join(tmp, "%d.exr" % count[0])
    c = [B, "--vdb", os.path.join(D, name + ".vdb"), "--w", str(W), "--h", str(H), "--threads", str(threads), "--spp", str(spp),
         "--cam-dist", "0.9", "--cam-pitch", "5", "--out", out, *map(str, args)]
    r = subprocess.run(c, capture_output=True, text=True)
    if fail: return r.returncode != 0
    assert r.returncode == 0, r.stderr[-800:]
    return exr(out)

bad = 0
def check(what, got, limit):
    global bad
    ok = got <= limit; bad += not ok
    print("%-58s %.4f <= %.4f %s" % (what, got, limit, "ok" if ok else "FAIL"), flush=True)

def blocks(a, n=12):
    return [sum(a[y + v][3 * (x + u) + c] for v in range(n) for u in range(n)) / n ** 2
            for y in range(0, H, n) for x in range(0, W, n) for c in range(3)]
def rms(a, b): # relative, of block means
    d = [x / max(y, 1e-3) - 1 for x, y in zip(blocks(a), blocks(b))]
    return math.sqrt(sum(x * x for x in d) / len(d))

def furnace(mode, name):
    a = render(name, "--vdb-density", 0.5, "--vdb-albedo", "1,1,1", "--vdb-g", "0.6,-0.3,0.3", "--bounces", 100000, *mode, spp=256)
    return "furnace %s %s: mean" % (name, " ".join(mode)), abs(sum(map(sum, a)) / (3 * W * H) - 1), 0.005

def single(name, dens, extra, spp):
    a = ["--vdb-density", dens, "--vdb-g", 0.4, "--sun", "--sun-az", 60, *extra]
    x = render(name, *a, "--volume-mode", "single", spp=spp); y = render(name, *a, "--volume-mode", "march", "--volume-step", 0.5, spp=16)
    return "%s single scattering against marching: blocks rms" % name, rms(x, y), 0.01

jobs = [lambda: furnace([], "smoke"), lambda: furnace(["--spectral"], "smoke"), lambda: furnace([], "explosion"),
        lambda: single("smoke", 0.3, [], 1024), lambda: single("fire", 0.2, ["--vdb-fire", 0.3], 1024),
        lambda: single("explosion", 0.1, ["--spectral", "--vdb-fire", 0.1], 2048)]
with ThreadPoolExecutor(3) as ex:
    for r in ex.map(lambda f: f(), jobs): check(*r)
a = ["--vdb-density", 0.5]
ref = render("smoke", *a, spp=256)
for mb, lim in ((6, 0.01), (4, 0.01), (0.9, 0.05)): # 16 bits, 8 bits, half the resolution
    check("smoke within %g MB: blocks rms" % mb, rms(render("smoke", *a, "--volume-mb", mb, spp=256), ref), lim)
check("a limit of 0.05 MB is refused", 0.0 if render("smoke", *a, "--volume-mb", 0.05, fail=True) else 1.0, 0)
sys.exit(bad != 0)
