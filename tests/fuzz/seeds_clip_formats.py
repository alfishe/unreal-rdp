#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes the seed corpus of fuzz_clip_formats: one valid example per parser
# (first byte: the parser, as in fuzz_clip_formats.cpp).
# Usage: tests/fuzz/seeds_clip_formats.py DIR
import struct
import sys
import zlib
from pathlib import Path

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)


def seed(name, pick, data):
    (out / name).write_bytes(bytes([pick]) + data)


seed("unicode", 0, "a\r\nbé\U0001F600".encode("utf-16-le") + b"\0\0")
seed("ansi", 1, b"hi\xe9\r\nx\0")
body = "<b>xé</b>"
pre = "<html><body>\r\n<!--StartFragment-->"
post = "<!--EndFragment-->\r\n</body>\r\n</html>"
head_len = len("Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\n"
               "StartFragment:0000000000\r\nEndFragment:0000000000\r\n")
sf = head_len + len(pre)
ef = sf + len(body.encode())
eh = ef + len(post)
cf = ("Version:0.9\r\nStartHTML:%010d\r\nEndHTML:%010d\r\nStartFragment:%010d\r\n"
      "EndFragment:%010d\r\n" % (head_len, eh, sf, ef)) + pre + body + post
seed("cf_html", 2, cf.encode())


def dib(w, h, bpp, comp=0, extra=b"", pal=b"", hsize=40, masks_in_header=b""):
    stride = ((w * bpp + 31) // 32) * 4
    hdr = struct.pack("<IiiHHIIiiII", hsize, w, h, 1, bpp, comp, stride * abs(h), 2835, 2835,
                      len(pal) // 4, 0)
    hdr += masks_in_header
    hdr += b"\0" * (hsize - len(hdr))
    px = bytes((i * 37) & 0xFF for i in range(stride * abs(h)))
    return hdr + extra + pal + px


seed("dib24", 3, dib(5, 3, 24))
seed("dib32_topdown", 3, dib(4, -2, 32))
seed("dib8", 3, dib(3, 2, 8, pal=bytes(range(16))))
seed("dib1", 3, dib(9, 1, 1, pal=b"\0\0\0\0\xff\xff\xff\0"))
seed("dib16_fields", 3, dib(2, 2, 16, comp=3, extra=struct.pack("<III", 0xF800, 0x07E0, 0x1F)))
seed("dibv5", 3, dib(2, 2, 32, comp=3, hsize=124,
                     masks_in_header=struct.pack("<IIIII", 0xFF0000, 0xFF00, 0xFF, 0xFF000000, 0x73524742)))


def png(w, h):
    raw = b"".join(b"\0" + bytes((x * 50 + y) & 0xFF for x in range(w * 4)) for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


seed("png", 4, png(3, 2))
d = dib(3, 2, 24)
seed("bmp", 4, b"BM" + struct.pack("<IHHI", 14 + len(d), 0, 0, 14 + 40) + d)


def fd(name, attrs, size):
    n = name.encode("utf-16-le")
    return (struct.pack("<I", 0x80004064) + b"\0" * 32 + struct.pack("<I", attrs) + b"\0" * 16 +
            struct.pack("<QII", 133000000000000000, size >> 32, size & 0xFFFFFFFF) +
            n + b"\0" * (520 - len(n)))


seed("file_group", 5, struct.pack("<I", 2) + fd("dir", 0x10, 0) + fd("dir\\fé.txt", 0x80, 12345))
seed("uri_list", 6, b"# x\r\nfile:///home/u/a%20b\r\nfile://localhost/c\r\n")
seed("gnome_files", 6, b"copy\nfile:///a\nfile:///b%C3%A9")
seed("path", 7, "dir\\sub\\fé.txt".encode())
