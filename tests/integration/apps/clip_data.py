#!/usr/bin/env python3
# Test data for tests/integration/clipboard.sh, without image libraries.
#
#   clip_data.py png OUT W H     an RGBA PNG with a pattern (every pixel
#                                differs from its neighbours, alpha varies)
#   clip_data.py pixels FILE     "W H SHA256" of a PNG's RGBA pixels (8-bit
#                                RGB or RGBA, not interlaced: what the
#                                clipboard code writes)
#   clip_data.py bytes OUT N     N pseudo-random bytes
#   clip_data.py text OUT N      about N bytes of UTF-8 text in lines
import hashlib
import struct
import sys
import zlib


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def make_png(path, w, h):
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        for x in range(w):
            rows += bytes(((x * 7 + y) & 255, (y * 13 + x * 3) & 255, (x ^ y) & 255, 128 + ((x + y) & 127)))
    data = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b""))
    open(path, "wb").write(data)


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def pixels(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("not a PNG")
    pos, idat = 8, b""
    while pos < len(data):
        n, = struct.unpack(">I", data[pos:pos + 4])
        kind, body = data[pos + 4:pos + 8], data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    if depth != 8 or ctype not in (2, 6) or interlace:
        raise SystemExit("unsupported PNG")
    bpp = 4 if ctype == 6 else 3
    raw = zlib.decompress(idat)
    stride = w * bpp
    prev = bytearray(stride)
    out = bytearray()
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + ((a + b) >> 1)) & 255
            elif f == 4:
                line[i] = (line[i] + paeth(a, b, c)) & 255
        prev = line
        for x in range(w):
            px = line[x * bpp:(x + 1) * bpp]
            out += px if bpp == 4 else px + b"\xff"
    print(w, h, hashlib.sha256(bytes(out)).hexdigest())


def main():
    cmd = sys.argv[1]
    if cmd == "png":
        make_png(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    elif cmd == "pixels":
        pixels(sys.argv[2])
    elif cmd == "bytes":
        n, x, out = int(sys.argv[3]), 12345, bytearray()
        while len(out) < n:
            x = (x * 1103515245 + 12345) & 0x7FFFFFFF
            out.append((x >> 16) & 255)
        open(sys.argv[2], "wb").write(bytes(out))
    elif cmd == "text":
        n, i, out = int(sys.argv[3]), 0, []
        size = 0
        while size < n:
            line = "line %d: Grüße, привет, 日本語 ✓\n" % i
            out.append(line)
            size += len(line.encode())
            i += 1
        open(sys.argv[2], "w", encoding="utf-8").write("".join(out))


main()
