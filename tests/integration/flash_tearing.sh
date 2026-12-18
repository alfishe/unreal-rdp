#!/bin/bash
# Integration test: full screen colour flashes must arrive whole.
#
# Plays a full screen video in the headless session whose every frame is a
# different solid colour (white, black, red, blue), records what a client
# receives (urdpc-probe --dump-h264: one H.264 stream per band, and which
# bands each frame updated), decodes it and puts the frames back together.
# Every frame the client would show must be one colour over the whole
# desktop: a frame that is part one colour and part another is tearing
# (bands from different moments, or a capture of a half drawn frame); one
# far from all four colours is an encoder artefact.
#
# Needs: a GPU, gnome-shell, ffmpeg, ffplay, python3 and urdpc-probe
# from unreal-rdp-client.
#
# usage: tests/integration/flash_tearing.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        SIZE (3840x2160), DURATION in seconds (10)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3409), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
size=${SIZE:-3840x2160}
secs=${DURATION:-10}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3409}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/flash_tearing.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT
mkdir "$work/dump"

"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
display=$(grep -aoE "wayland display [^ ,]+" "$work/server.log" | cut -d' ' -f3)
# the session's own bus: a portal of the caller's bus may hang a GTK app
bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$work/server.log" | tail -1)

"$probe" -s "$size" -t $((secs + 4)) --dump-h264 "$work/dump" 127.0.0.1:"$port" >"$work/probe.log" 2>&1 &
cl=$!
sleep 3
no_overview "$bus"
# solid colour per frame: white, black, red, blue (studio range YUV)
src="color=c=black:s=64x36:r=50,format=yuv444p,geq=lum='st(0,mod(N,4));if(eq(ld(0),0),235,if(eq(ld(0),1),16,if(eq(ld(0),2),81,41)))':cb='if(eq(mod(N,4),2),90,if(eq(mod(N,4),3),240,128))':cr='if(eq(mod(N,4),2),240,if(eq(mod(N,4),3),110,128))'"
XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)} DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display SDL_VIDEODRIVER=wayland \
    ffplay -loglevel error -fs -an -f lavfi "$src" >"$work/ffplay.log" 2>&1 &
fp=$!
wait "$cl"
kill "$fp" 2>/dev/null
kill -TERM "$srv"
wait "$srv" 2>/dev/null

w=${size%x*}
cols=8
for f in "$work"/dump/surface-*.h264; do
    n=$(basename "$f" .h264)
    # each band: 8 columns, one row per 8 lines, area averaged
    h=$(ffprobe -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$f")
    python3 "$(dirname "$0")/lib/main_view.py" "$work/dump" "${n#surface-}" "$work/$n.rgb" $((cols * (h / 8) * 3)) \
        -vf "scale=$cols:$((h / 8)):flags=area" -pix_fmt rgb24 || exit 1
    echo "$n $h" >>"$work/surfaces.txt"
done

python3 - "$work" "$cols" <<'EOF'
import sys, os
work, cols = sys.argv[1], int(sys.argv[2])
COLOURS = {"white": (255, 255, 255), "black": (0, 0, 0), "red": (255, 0, 0), "blue": (0, 0, 255)}
pics, rows = {}, {}
for line in open(os.path.join(work, "surfaces.txt")):
    name, h = line.split()
    sid = int(name.split("-")[1])
    r = int(h) // 8
    data = open(os.path.join(work, name + ".rgb"), "rb").read()
    n = r * cols * 3
    pics[sid] = [data[i:i + n] for i in range(0, len(data) - n + 1, n)]
    rows[sid] = r
used = {s: -1 for s in pics}
def nearest(px):
    return min(COLOURS, key=lambda c: sum((a - b) ** 2 for a, b in zip(px, COLOURS[c])))
def dist(px, c):
    return max(abs(a - b) for a, b in zip(px, COLOURS[c]))
frames = torn = off = flashing = 0
examples = []
for line in open(os.path.join(work, "dump", "frames.txt")):
    parts = line.split()
    for s in parts[1:]:
        used[int(s)] += 1
    if any(used[s] < 0 or used[s] >= len(pics[s]) for s in pics):
        continue
    frames += 1
    # strip colours top to bottom over all bands (surface ids go top down)
    strips = []
    for s in sorted(pics):
        p = pics[s][used[s]]
        for r in range(rows[s]):
            row = p[r * cols * 3:(r + 1) * cols * 3]
            px = tuple(sum(row[c * 3 + k] for c in range(cols)) // cols for k in range(3))
            strips.append(px)
    names = {nearest(px) for px in strips}
    worst = max(dist(px, nearest(px)) for px in strips)
    # count from the first frame whose top band is all white, red or blue:
    # before it the desktop shows (a new monitor starts out black), and the
    # video is still starting. Only the top band, so that a frame torn from
    # the start still counts.
    top = strips[:rows[min(pics)]]
    top_names = {nearest(px) for px in top}
    if flashing == 0 and (len(top_names) > 1 or top_names == {"black"}
                          or max(dist(px, nearest(px)) for px in top) > 60):
        continue
    flashing += 1
    if len(names) > 1:
        torn += 1
        if len(examples) < 5:
            examples.append("frame %s: %s" % (parts[0], " ".join(sorted(names))))
    elif worst > 60:
        off += 1
        if len(examples) < 10:
            bad = [px for px in strips if dist(px, nearest(px)) > 60]
            examples.append("frame %s: %s, %d of %d strips off, e.g. %s" % (
                parts[0], " ".join(sorted(names)), len(bad), len(strips), bad[:3]))
print("frames %d, with flashes %d, torn %d, off colour %d" % (frames, flashing, torn, off))
print("decoded pictures: " + ", ".join("surface %d: %d" % (s, len(pics[s])) for s in sorted(pics))
      + "; used: " + ", ".join("%d" % (used[s] + 1) for s in sorted(pics)))
for e in examples:
    print("  " + e)
if flashing < 50:
    print("FAIL: too few flash frames")
    sys.exit(1)
if torn or off:
    print("FAIL")
    sys.exit(1)
print("PASS")
EOF
