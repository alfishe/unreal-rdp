#!/bin/bash
# Integration test: windows that change size or close must not flicker.
#
# Runs tests/integration/apps/resizer.py (a red window resizing, closing and
# opening again) in the headless desktop, twice: the window resizing itself,
# and resized by the compositor while the client drags its corner with the
# mouse (urdpc-probe --mouse). Each time it records what a client receives
# (urdpc-probe --dump-h264) while acknowledging frames at a display's
# refresh rate like a real client does (--ack-hz; the server captures faster
# and has to hold frames back), decodes it and looks at consecutive frames. A
# frame that differs a lot from both neighbours while the neighbours are
# alike is a flicker: an old or unfinished picture between two good ones.
#
# Needs: a GPU, gnome-shell, ffmpeg, python3 with GTK 3 bindings and
# urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/window_flicker.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        SIZE (1280x720), DURATION in seconds (12), MODES ("auto drag")
#        ACK_HZ (60; 0 acknowledges every frame at once)
#        SERVER_ARGS  more unreal-rdp options (e.g. --settle 0 as a control)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3416), KEEP=1 keeps the work directory and the pictures
#        around each flicker
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
size=${SIZE:-1280x720}
secs=${DURATION:-12}
modes=${MODES:-auto drag}
ack_hz=${ACK_HZ:-60}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3416}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/window_flicker.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT
w=${size%x*}
h=${size#*x}
cols=32

# every 4 s: press in the middle, drag the corner by 15 % of the desktop over
# 1.5 s at 60 Hz, release. The application starts about 3 s after the client.
mouse_script() {
    python3 - "$w" "$h" "$secs" <<'EOF'
import sys
w, h, secs = int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3])
t = 5000
while t + 2000 < (secs + 3) * 1000:
    x, y = w // 2, h // 2
    print("%d move %d %d" % (t - 100, x, y))
    print("%d down %d %d" % (t, x, y))
    for i in range(1, 91):
        print("%d move %d %d" % (t + i * 1000 // 60, x + w * 15 * i // 9000, y + h * 15 * i // 9000))
    print("%d up %d %d" % (t + 1550, x + w * 15 // 100, y + h * 15 // 100))
    t += 4000
EOF
}

# DIR: prints frames, changing frames, flickers; exit 1 on a flicker or when
# the window hardly changed. The application's sizes (resizer.log) count as
# changes too: a drag grows the window a few pixels a frame, less than a cell
# of the comparison, so without the compositor's open and close animations
# (mutter-rt's core has none) the pictures alone hardly change.
check() {
    python3 - "$1" "$cols" <<'EOF'
import sys, os
work, cols = sys.argv[1], int(sys.argv[2])
try:
    sizes = len({l for l in open(os.path.join(work, "resizer.log")) if l.startswith("size ")})
except OSError:
    sizes = 0
pics = {}
for line in open(os.path.join(work, "surfaces.txt")):
    name, h = line.split()
    sid = int(name.split("-")[1])
    r = int(h) // 16
    data = open(os.path.join(work, name + ".y"), "rb").read()
    n = r * cols
    pics[sid] = [data[i:i + n] for i in range(0, len(data) - n + 1, n)]
used = {s: -1 for s in pics}
frames = []
ids = []
for line in open(os.path.join(work, "dump", "frames.txt")):
    parts = line.split()
    for s in parts[1:]:
        used[int(s)] += 1
    if any(used[s] < 0 or used[s] >= len(pics[s]) for s in pics):
        continue
    frames.append(b"".join(pics[s][used[s]] for s in sorted(pics)))
    ids.append(parts[0])
# difference of two frames: how many cells changed clearly (the window is
# small against a 4K desktop, an average would hide it)
def d(a, b):
    return sum(1 for x, y in zip(a, b) if abs(x - y) > 24)
flicker = []
for i in range(1, len(frames) - 1):
    a, b, c = frames[i - 1], frames[i], frames[i + 1]
    ab, bc, ac = d(a, b), d(b, c), d(a, c)
    if ab >= 4 and bc >= 4 and ac <= 0.35 * min(ab, bc):
        flicker.append((ids[i], ab, bc, ac))
        if os.environ.get("KEEP"):  # the three pictures, for a look
            h = len(b) // cols
            for k, pic in zip("abc", (a, b, c)):
                with open(os.path.join(work, "flicker-%s-%s.pgm" % (ids[i], k)), "wb") as f:
                    f.write(b"P5 %d %d 255\n" % (cols, h) + pic)
changes = sum(1 for i in range(1, len(frames)) if d(frames[i - 1], frames[i]) >= 2)
print("frames %d, changing %d, application sizes %d, flickering %d" % (len(frames), changes, sizes, len(flicker)))
for f in flicker[:10]:
    print("  frame %s: cells changed to previous %d, to next %d, previous to next %d" % f)
if changes < 30 and sizes < 30:
    print("  the window hardly changed, the test did not run")
    sys.exit(1)
sys.exit(1 if flicker else 0)
EOF
}

fail=0
for mode in $modes; do
    out=$work/$mode
    mkdir -p "$out/dump"
    mouse=()
    if [ "$mode" = drag ]; then
        mouse_script >"$out/mouse.txt"
        mouse=(--mouse "$out/mouse.txt")
    fi

    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth ${SERVER_ARGS:-} >"$out/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$out/server.log" && break; sleep 0.5; done
    display=$(grep -aoE "wayland display [^ ,]+" "$out/server.log" | cut -d' ' -f3)
    # the session's own bus: a portal of the caller's bus may hang a GTK app
    bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$out/server.log" | tail -1)

    "$probe" -s "$size" -t $((secs + 5)) "${mouse[@]}" --ack-hz "$ack_hz" --dump-h264 "$out/dump" 127.0.0.1:"$port" \
        >"$out/probe.log" 2>&1 &
    cl=$!
    sleep 3
    no_overview "$bus"
    XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)} DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland \
        python3 "$here/apps/resizer.py" "$secs" "$mode" >"$out/resizer.log" 2>&1
    wait "$cl"
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null

    for f in "$out"/dump/surface-*.h264; do
        n=$(basename "$f" .h264)
        sh=$(ffprobe -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$f")
        python3 "$here/lib/main_view.py" "$out/dump" "${n#surface-}" "$out/$n.y" $((cols * (sh / 16))) \
            -vf "scale=$cols:$((sh / 16)):flags=area" -pix_fmt gray || fail=1
        echo "$n $sh" >>"$out/surfaces.txt"
    done
    echo "$mode:"
    check "$out" || fail=1
done
if [ $fail -eq 0 ]; then echo PASS; else echo FAIL; fi
exit $fail
