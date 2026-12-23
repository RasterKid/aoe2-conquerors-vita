#!/usr/bin/env python3
"""Convert an RGBA/RGB PNG to a PS Vita LiveArea-safe PNG.

The Vita firmware rejects VPKs (error 0x8010113D) when icon0/bg/startup PNGs
are not 8-bit indexed palette (IHDR bit depth 8, color type 3). This script
decodes the input without Pillow, flattens alpha on a solid color, quantizes
to 256 colors with median cut + ordered (Bayer) dithering, and writes a
palette PNG with no alpha channel.

Usage: python3 tools/png_to_vita_palette.py in.png out.png [r,g,b]
"""
import struct
import sys
import zlib
from collections import Counter

BAYER8 = [
    0, 32, 8, 40, 2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44, 4, 36, 14, 46, 6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
    3, 35, 11, 43, 1, 33, 9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47, 7, 39, 13, 45, 5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
]


def read_png(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', 'not a PNG'
    pos = 8
    idat = b''
    plte = None
    while pos < len(d):
        ln = struct.unpack('>I', d[pos:pos + 4])[0]
        t = d[pos + 4:pos + 8]
        dat = d[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if t == b'IHDR':
            w, h, bd, ct, _, _, il = struct.unpack('>IIBBBBB', dat)
        elif t == b'PLTE':
            plte = dat
        elif t == b'IDAT':
            idat += dat
    assert bd == 8 and il == 0, 'only 8-bit non-interlaced PNG'
    raw = zlib.decompress(idat)
    if ct == 6:
        bpp = 4
    elif ct == 2:
        bpp = 3
    elif ct == 3:
        bpp = 1
    else:
        raise SystemExit('unsupported color type %d' % ct)
    stride = w * bpp
    prev = bytearray(stride)
    rows = []
    p = 0
    for _ in range(h):
        f = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if f:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                b = prev[x]
                c = prev[x - bpp] if x >= bpp else 0
                if f == 1:
                    line[x] = (line[x] + a) & 255
                elif f == 2:
                    line[x] = (line[x] + b) & 255
                elif f == 3:
                    line[x] = (line[x] + ((a + b) >> 1)) & 255
                elif f == 4:
                    pa = abs(b - c)
                    pb = abs(a - c)
                    pc = abs(a + b - 2 * c)
                    pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                    line[x] = (line[x] + pr) & 255
        rows.append(line)
        prev = line
    return w, h, ct, plte, rows


def flatten(w, h, ct, plte, rows, bg):
    """Return list of RGB tuples with alpha composited on bg."""
    out = []
    br, bgc, bb = bg
    for r in rows:
        for x in range(w):
            if ct == 6:
                R, G, B, A = r[x * 4:x * 4 + 4]
            elif ct == 2:
                R, G, B = r[x * 3:x * 3 + 3]
                A = 255
            else:
                i = r[x]
                R, G, B = plte[i * 3:i * 3 + 3]
                A = 255
            if A != 255:
                R = (R * A + br * (255 - A) + 127) // 255
                G = (G * A + bgc * (255 - A) + 127) // 255
                B = (B * A + bb * (255 - A) + 127) // 255
            out.append((R, G, B))
    return out


def palette_median_cut(hist, max_colors=256):
    colors = [(cnt, r, g, b) for (r, g, b), cnt in hist.items()]
    boxes = [colors]
    while len(boxes) < max_colors:
        best = -1
        best_score = -1
        best_axis = 0
        for i, box in enumerate(boxes):
            if len(box) < 2:
                continue
            for axis in range(3):
                vals = [c[1 + axis] for c in box]
                rng = max(vals) - min(vals)
                if rng > best_score:
                    best_score = rng
                    best = i
                    best_axis = axis
        if best < 0 or best_score == 0:
            break
        box = boxes.pop(best)
        box.sort(key=lambda c: c[1 + best_axis])
        total = sum(c[0] for c in box)
        acc = 0
        cut = len(box)
        for j, c in enumerate(box):
            acc += c[0]
            if acc * 2 >= total:
                cut = j + 1
                break
        cut = max(1, min(len(box) - 1, cut))
        boxes.append(box[:cut])
        boxes.append(box[cut:])
    pal = []
    for box in boxes:
        total = sum(c[0] for c in box)
        r = sum(c[0] * c[1] for c in box) // total
        g = sum(c[0] * c[2] for c in box) // total
        b = sum(c[0] * c[3] for c in box) // total
        pal.append((r, g, b))
    while len(pal) < max_colors:
        pal.append((0, 0, 0))
    return pal


def make_lut(pal):
    lut = [0] * 32768
    pr = [p[0] for p in pal]
    pg = [p[1] for p in pal]
    pb = [p[2] for p in pal]
    for i in range(32768):
        r = ((i >> 10) & 31) * 8 + 4
        g = ((i >> 5) & 31) * 8 + 4
        b = (i & 31) * 8 + 4
        best = 0
        bd = 1 << 30
        for k in range(256):
            dr = r - pr[k]
            dg = g - pg[k]
            db = b - pb[k]
            d = dr * dr + dg * dg + db * db
            if d < bd:
                bd = d
                best = k
        lut[i] = best
    return lut


def chunk(tag, data):
    return (struct.pack('>I', len(data)) + tag + data +
            struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff))


def encode_png(w, h, pal, indices):
    out = b'\x89PNG\r\n\x1a\n'
    out += chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 3, 0, 0, 0))
    plte = bytearray()
    for p in pal:
        plte += bytes(p)
    out += chunk(b'PLTE', bytes(plte))
    scan = bytearray()
    for y in range(h):
        scan.append(0)
        scan += indices[y * w:(y + 1) * w]
    out += chunk(b'IDAT', zlib.compress(bytes(scan), 9))
    out += chunk(b'IEND', b'')
    return out


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    bg = (11, 23, 67)
    if len(sys.argv) > 3:
        bg = tuple(int(v) for v in sys.argv[3].split(','))
    w, h, ct, plte, rows = read_png(src)
    px = flatten(w, h, ct, plte, rows, bg)
    hist = Counter(px)
    pal = palette_median_cut(hist)
    lut = make_lut(pal)
    idx = bytearray(len(px))
    for y in range(h):
        base = y * w
        brow = (y & 7) * 8
        for x in range(w):
            r, g, b = px[base + x]
            t = (BAYER8[brow + (x & 7)] - 31.5) * 0.35
            r = min(255, max(0, int(r + t)))
            g = min(255, max(0, int(g + t)))
            b = min(255, max(0, int(b + t)))
            idx[base + x] = lut[((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)]
    data = encode_png(w, h, pal, idx)
    open(dst, 'wb').write(data)
    print('%s -> %s  %dx%d  8-bit palette, %d colors, %d bytes' %
          (src, dst, w, h, len(hist) if len(hist) < 256 else 256, len(data)))


if __name__ == '__main__':
    main()
