"""Reads the images spectral_pt writes (ZIP, 32-bit float bands) with the standard library."""
import array
import math
import struct
import sys
import zlib


def read(path):
    """(width, height, rows): rows[y][band] is an array of the floats of one scanline."""
    b = open(path, "rb").read()
    p, attr = 8, {}
    while b[p]:
        e = b.index(0, p)
        t = b.index(0, e + 1)
        n = struct.unpack_from("<i", b, t + 1)[0]
        attr[b[p:e].decode()] = b[t + 5:t + 5 + n]
        p = t + 5 + n
    assert attr["compression"] == b"\3" and b[4:8] == b"\2\0\0\0", "not a ZIP scanline image"
    x0, y0, x1, y1 = struct.unpack("<4i", attr["dataWindow"])
    w, h, bands, q, c = x1 - x0 + 1, y1 - y0 + 1, 0, 0, attr["channels"]
    while c[q]:
        q = c.index(0, q) + 1
        assert struct.unpack_from("<i", c, q)[0] == 2, "a band is not 32-bit float"
        bands, q = bands + 1, q + 16
    rows = [None] * h
    for off in struct.unpack_from(f"<{(h + 15) // 16}Q", b, p + 1):
        y, n = struct.unpack_from("<2i", b, off)
        lines = min(16, h - (y - y0))
        raw, size = b[off + 8:off + 8 + n], lines * w * bands * 4
        if n < size:
            d, v = bytearray(zlib.decompress(raw)), 0
            for i, x in enumerate(d):  # undo the predictor, then the split into two halves
                v = (v + x - 128) & 255 if i else x
                d[i] = v
            raw = bytearray(size)
            raw[0::2], raw[1::2] = d[:(size + 1) // 2], d[(size + 1) // 2:]
        f = array.array("f", bytes(raw))
        if sys.byteorder == "big":
            f.byteswap()
        for k in range(lines):
            rows[y - y0 + k] = [f[(k * bands + j) * w:(k * bands + j + 1) * w] for j in range(bands)]
    return w, h, rows


def blocks(path, n):
    """Means over n x n blocks and groups of ten 5 nm bands, as one flat list."""
    w, h, rows = read(path)
    return [sum(sum(rows[y][j][x:x + n]) for y in range(v, v + n) for j in range(g, g + 10)) / (n * n * 10)
            for v in range(0, h, n) for x in range(0, w, n) for g in range(0, len(rows[0]), 10)]


def compare(a, b):
    """RMS difference and mean ratio less one, both relative to the mean of b."""
    m = sum(b) / len(b)
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)) / len(b)) / m, sum(a) / sum(b) - 1
