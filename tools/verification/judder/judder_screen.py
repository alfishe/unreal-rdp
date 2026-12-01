#!/usr/bin/env python3
# What came and what the screen showed in a session of the judder test
# application (judder.cpp beside this file), from the pictures
# themselves: every picture carries a QR code with its app frame number and
# the time it was drawn.
#
#   URDPC_FRAME_LOG=run.log urdpc --dump-h264 run.h264 ...   (record both)
#   python3 tools/verification/judder/judder_screen.py run.h264 [run.log]
#
# stream: the pictures as they came (the dump; run.h264.ids names their
#         frames): how evenly their content was drawn, app frames between.
# screen: with the frame log, each present's screen time against the content
#         time of the picture it showed. A jerk the eye gets is
#           held     a refresh kept the old picture, or
#           uneven   a new picture at the next refresh whose content moved
#                    more than 3 ms more or less than the refresh.
# The first 5 s (connecting, the app coming up) are left out.
import subprocess
import sys

import numpy as np
import zxingcpp

REFRESH_MS = 1000 / 60


def pictures(path):
    """(app frame, drawn us) read from every picture of the stream; None where unread."""
    size = subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries',
                                    'stream=width,height', '-of', 'csv=p=0', path]).decode().split(',')
    width = int(size[0])
    side = 256  # the QR code top right: 41 modules of 6 px, 2 px in
    # -r before -i: the raw stream has no times of its own
    p = subprocess.Popen(['ffmpeg', '-v', 'error', '-r', '60', '-i', path, '-fps_mode', 'passthrough',
                          '-vf', 'crop=%d:%d:%d:0' % (side, side, width - side), '-f', 'rawvideo', '-pix_fmt',
                          'gray', '-'], stdout=subprocess.PIPE)
    out = []
    while True:
        raw = p.stdout.read(side * side)
        if len(raw) < side * side:
            return out
        got = zxingcpp.read_barcodes(np.frombuffer(raw, np.uint8).reshape(side, side))
        try:
            f = dict(w.split('=') for w in got[0].text.split() if '=' in w)
            out.append((int(f['f']), int(f['t'])))
        except (IndexError, KeyError, ValueError):
            out.append(None)


def spread(v):
    return 'p1 %.1f  p50 %.1f  p99 %.1f  max %.1f' % tuple(np.percentile(v, q) for q in (1, 50, 99, 100))


def main():
    path = sys.argv[1]
    pics = pictures(path)
    ids = [int(x) for x in open(path + '.ids').read().split()]
    read = [(i, p) for i, p in enumerate(pics) if p]
    if len(read) < 600:
        sys.exit('only %d of %d pictures have a readable QR code' % (len(read), len(pics)))
    t0 = read[0][1][1]
    use = [(i, p) for i, p in read if p[1] - t0 > 5e6]
    print('stream: %d pictures, QR read in %d' % (len(pics), len(read)))
    steps = np.array([(b[1][1] - a[1][1]) / 1000 for a, b in zip(use, use[1:]) if b[0] == a[0] + 1])
    skipped = [b[1][0] - a[1][0] - 1 for a, b in zip(use, use[1:]) if b[0] == a[0] + 1]
    print('  content step between pictures, ms: %s' % spread(steps))
    print('  off %.1f ms by more than 3 ms: %.1f%% (%.2f/s) | same app frame again: %d | app frames skipped '
          'between: %s' % (REFRESH_MS, 100 * np.mean(np.abs(steps - REFRESH_MS) > 3),
                           np.sum(np.abs(steps - REFRESH_MS) > 3) / (steps.sum() / 1000),
                           sum(s < 0 for s in skipped), spread(skipped)))
    if len(sys.argv) < 3:
        return
    at = {ids[i]: p[1] for i, p in use if i < len(ids)}
    pres, shown = {}, {}
    for line in open(sys.argv[2]):
        p = line.split()
        if p and p[0] == 'P' and len(p) >= 5:
            pres[int(p[1])] = int(p[2])
        elif p and p[0] == 'S' and len(p) == 3:
            shown[int(p[1])] = int(p[2])
    in_range = [n for n in sorted(pres) if pres[n] in at and n in shown]
    seq = [(shown[n] / 1e6, at[pres[n]] / 1000) for n in in_range if shown[n]]
    seq.sort()
    if len(seq) < 600:
        sys.exit('only %d shown pictures to look at' % len(seq))
    dropped = sum(1 for n in in_range if not shown[n])
    presented = {pres[n] for n in pres}
    never = sum(1 for f in at if f not in presented)
    held = uneven = refreshes = 0
    lag = []
    for (s0, c0), (s1, c1) in zip(seq, seq[1:]):
        n = int(round((s1 - s0) / REFRESH_MS))
        if n < 1:
            continue
        refreshes += n
        held += n - 1
        lag.append((c1 - c0) - (s1 - s0))
        if n == 1 and abs((c1 - c0) - REFRESH_MS) > 3:
            uneven += 1
    secs = refreshes / 60
    print('screen: %.0f s: %.2f jerks/s = held refreshes %.2f/s + uneven content %.2f/s | presents dropped by '
          'macOS %d, pictures never presented %d' % (secs, (held + uneven) / secs, held / secs, uneven / secs,
                                                     dropped, never))
    print('  content moved minus screen moved, per step, ms: %s' % spread(np.array(lag)))


if __name__ == '__main__':
    main()
