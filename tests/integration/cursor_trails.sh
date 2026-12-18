#!/bin/bash
# Integration test: the headless session must not leave cursor trails.
#
# Starts unreal-rdp in headless mode, connects a client and runs
# tests/integration/apps/busy.py: a full screen window of one colour with
# the animated busy cursor over it. The client moves the pointer along a
# path (urdpc-probe --mouse), then the server writes the captured frame
# (SIGUSR1). Along the path, away from where the pointer ends, the frame must
# show only the window's colour.
#
# Needs: a GPU, gnome-shell, python3 with GTK 3 bindings and Pillow,
# urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/cursor_trails.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        SERVER_ARGS  more unreal-rdp options (--cursor embedded shows the
#                     trails mutter leaves in a headless session)
#        PORT (3406), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3406}
W=1920
H=1080
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/cursor_trails.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

URDP_DUMP_DIR=$work "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth ${SERVER_ARGS:-} >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
display=$(grep -aoE "wayland display [^ ,]+" "$work/server.log" | head -1 | cut -d' ' -f3)
# the session's own bus: a portal of the caller's bus may hang a GTK app
bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$work/server.log" | tail -1)

# the window opens about 3 s after the session; then the pointer goes from
# (300, 300) to (1200, 570) in 60 steps, 30 ms apart
python3 - >"$work/mouse.txt" <<'PY'
t = 6000
for i in range(1, 61):
    print("%d move %d %d" % (t + i * 30, 300 + i * 15, 300 + (i % 10) * 30))
PY
"$probe" -s ${W}x$H -t 14 --mouse "$work/mouse.txt" 127.0.0.1:"$port" >"$work/probe.log" 2>&1 &
cl=$!
sleep 3
no_overview "$bus"
XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)} DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland \
    python3 "$here/apps/busy.py" 11 >"$work/busy.log" 2>&1 &
app=$!
sleep 7.5
kill -USR1 "$srv"
sleep 1
wait "$cl"
wait "$app"
kill -TERM "$srv"
wait "$srv"

frame="$work/urdp-frame-0.ppm"
if [ ! -f "$frame" ]; then
    echo "FAIL: no frame dumped"
    tail -20 "$work/server.log"
    exit 1
fi
python3 - "$frame" <<'EOF'
import sys
from PIL import Image
img = Image.open(sys.argv[1]).convert("RGB")
want = (0x33, 0x66, 0x99)  # busy.py's window
# the pointer path spans x 300..1200, y 300..570; it ends at (1200, 570)
box = img.crop((290, 290, 1210, 590))
px = box.load()
off = 0
for y in range(box.height):
    for x in range(box.width):
        if abs(x + 290 - 1200) < 40 and abs(y + 290 - 570) < 40:
            continue  # the pointer itself
        if sum(abs(a - b) for a, b in zip(px[x, y], want)) > 30:
            off += 1
print(f"pixels along the path that are not the window's colour: {off}")
sys.exit(0 if off < 200 else 1)
EOF
rc=$?
[ $rc -eq 0 ] && echo PASS || echo "FAIL: cursor trails in the captured frame"
exit $rc
