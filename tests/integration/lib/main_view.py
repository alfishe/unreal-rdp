#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# The pictures a client shows of one surface, from urdpc-probe --dump-h264.
#
# With AVC444 one H.264 stream carries two views of every picture, and a
# client decodes both with one decoder. The main view's pictures alone
# (surface-N.h264) are no complete stream: where they refer to the picture
# before by number (Rockchip's MPP) a decoder that does not get the auxiliary
# ones (aux-N.h264) refers to a missing one and gives green pictures. So this
# decodes both-N.h264 and leaves the auxiliary pictures out.
#
# usage: main_view.py DUMP_DIR SURFACE OUT FRAME_BYTES FFMPEG_OUTPUT_OPTION...
#   OUT: raw video of FRAME_BYTES a picture, as the ffmpeg options make it
#   (filters, -pix_fmt)
import os
import re
import subprocess
import sys


def pictures(path):
    """The slices of each picture of an Annex B file, in order."""
    out = []
    if not os.path.exists(path):
        return out
    for nal in re.split(rb"\x00\x00\x01", open(path, "rb").read())[1:]:
        if nal and nal[0] & 31 in (1, 5):
            nal = nal.rstrip(b"\x00")
            if nal[1] & 0x80:  # first_mb_in_slice 0: a new picture
                out.append([nal])
            elif out:
                out[-1].append(nal)
    return out


def main():
    dump, surface, out, size = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
    path = os.path.join(dump, "%s-" + surface + ".h264")
    # a caller computes the size from the stream (ffprobe): without one it
    # is 0, and reading 0 bytes a picture never ends
    if size <= 0:
        sys.exit("surface %s: picture size %d (no stream?)" % (surface, size))
    if not os.path.exists(path % "both"):
        sys.exit("surface %s: no %s" % (surface, path % "both"))
    views = pictures(path % "surface")
    aux = len(pictures(path % "aux"))
    main_picture = []
    for p in pictures(path % "both"):
        n = sum(main_picture)
        main_picture.append(n < len(views) and p == views[n])
    if sum(main_picture) != len(views) or len(main_picture) != len(views) + aux:
        sys.exit("surface %s: %d main and %d auxiliary pictures do not make up the stream's %d" % (
            surface, len(views), aux, len(main_picture)))
    dec = subprocess.Popen(["ffmpeg", "-nostdin", "-loglevel", "error", "-framerate", "1000", "-i", path % "both",
                            *sys.argv[5:], "-fps_mode", "passthrough", "-f", "rawvideo", "-"],
                           stdout=subprocess.PIPE)
    n = 0
    with open(out, "wb") as f:
        while len(pic := dec.stdout.read(size)) == size:
            if n < len(main_picture) and main_picture[n]:
                f.write(pic)
            n += 1
    if dec.wait() != 0 or n != len(main_picture) or pic:
        sys.exit("surface %s: %d of %d pictures decoded" % (surface, n, len(main_picture)))


main()
