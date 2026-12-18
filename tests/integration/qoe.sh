#!/bin/bash
# Integration test: the client's QoE frame acknowledgements ([MS-RDPEGFX]
# 2.2.2.21) reach the server's stats as sent.
#
# A headless server draws a moving picture (tests/bench/apps/motion.py) to
# urdpc-probe, which reports each frame as on screen RENDER ms after its
# acknowledgement (--qoe-render-ms). The server's "[qoe]" lines must show
# that end->screen time (to the millisecond, plus the probe's own few ms),
# a small start->end time, every acknowledgement matched to a frame sent,
# and the frames of the period. Then with no extra time (end->screen near
# 0), and with --no-qoe: no "[qoe]" lines at all.
#
# Needs: a GPU, gnome-shell, python3 with GTK 4 (gi), urdpc-probe
# from unreal-rdp-client.
#
# usage: tests/integration/qoe.sh BUILD_DIR
# env:   URDPC_PROBE, TLS_CERT, TLS_KEY, PORT (3413), KEEP=1 keeps the work
#        directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3413}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/qoe.XXXXXX")
srv=
app=
cleanup()
{
    [ -n "$app" ] && kill "$app" 2>/dev/null
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

fail=0
ok() { echo "ok: $1"; }
bad()
{
    echo "FAIL: $1"
    fail=1
}

# one run: NAME, then probe options; leaves $work/NAME.server.log
run()
{
    local name=$1
    shift
    local log=$work/$name.server.log
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --fps 60 --no-audio \
        --cert "$cert" --key "$key" --insecure-no-auth >"$log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$log" && break; sleep 0.5; done
    local display
    display=$(grep -aoE "wayland display [^ ,]+" "$log" | cut -d' ' -f3)
    # the session's own bus: a portal of the caller's bus may hang a GTK app
    bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$log" | tail -1)
    "$probe" -s 1280x720 -t 18 "$@" 127.0.0.1:"$port" >"$work/$name.probe.log" 2>&1 &
    local cl=$!
    sleep 2
    no_overview "$bus"
    DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland python3 "$root/tests/bench/apps/motion.py" 16 \
        >"$work/$name.app.log" 2>&1 &
    app=$!
    wait "$cl"
    kill "$app" 2>/dev/null
    wait "$app" 2>/dev/null
    app=
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    srv=
}

# the "[qoe]" lines (one per 5 s stats period) with enough frames:
# "frames unmatched start_end_p50 end_screen_p50 end_screen_p95"
qoe_lines()
{
    sed -n 's/.*\[qoe\] frames \([0-9]*\) (\([0-9]*\) unmatched) | client start->end p50 \([0-9.]*\) p95 [0-9.]* ms | end->screen p50 \([0-9.]*\) p95 \([0-9.]*\) .*/\1 \2 \3 \4 \5/p' \
        "$work/$1.server.log" | awk '$1 >= 100'
}

# NAME RENDER_MS
check()
{
    local lines
    lines=$(qoe_lines "$1")
    if [ -z "$lines" ]; then
        bad "$1: no [qoe] stats with frames"
        return
    fi
    echo "$lines" | awk -v want="$2" -v name="$1" '
        { n++; frames += $1; unmatched += $2
          if ($3 > 20) bad = bad sprintf(" start->end p50 %s ms;", $3)
          if ($4 < want || $4 > want + 8) bad = bad sprintf(" end->screen p50 %s ms (want %d);", $4, want) }
        END {
          if (unmatched > frames / 100) bad = bad sprintf(" %d of %d unmatched;", unmatched, frames)
          if (bad != "") { print "FAIL: " name ":" bad; exit 1 }
          printf "ok: %s: %d periods, %d frames, end->screen as reported\n", name, n, frames }' || fail=1
}

run render40 --qoe-render-ms 40
check render40 40
run render0
check render0 0
run off --no-qoe
if grep -aq "\[qoe\]" "$work/off.server.log"; then
    bad "--no-qoe: the server still got QoE acknowledgements"
else
    ok "--no-qoe: none"
fi
# the frames still came (QoE changes nothing else)
if grep -aq "^fps" "$work/off.probe.log"; then ok "--no-qoe: frames arrive"; else bad "--no-qoe: no frames"; fi

if grep -aq "FATAL\|ERROR: AddressSanitizer\|runtime error" "$work"/*.server.log; then
    bad "the server crashed or a sanitizer reported"
    grep -a -A5 "FATAL\|ERROR: AddressSanitizer\|runtime error" "$work"/*.server.log | head -20
fi
# ThreadSanitizer (a TSan build): races whose access is in our code. GLib
# and FreeRDP are not instrumented, so their own locking is invisible and
# they report races among themselves; an access is ours when the first
# frame past the sanitizer's interceptors ("<null> (unreal-rdp+...)") is
# in our sources.
races=$(awk '/WARNING: ThreadSanitizer/ {inrep = 1; sect = 0; next}
             inrep && /^  (Write|Read|Atomic|Previous)/ {sect++; looking = 1; next}
             inrep && /^  (Location|Mutex|Thread)/ {looking = 0; next}
             inrep && looking && /^    #/ {
                 if ($0 ~ /<null> \(unreal-rdp\+/) next
                 looking = 0
                 if ($0 ~ /\/src\/unreal-rdp\/src\//) print
             }
             /^SUMMARY: ThreadSanitizer/ {inrep = 0}' "$work"/*.server.log | sort | uniq -c)
if [ -n "$races" ]; then
    bad "data races in our code"
    echo "$races" | head -10
fi
tsan=$(cat "$work"/*.server.log | grep -ac "WARNING: ThreadSanitizer")
[ "$tsan" -gt 0 ] && echo "note: $tsan ThreadSanitizer report(s), none with an access in our code"
# LeakSanitizer (an ASan build): leaks with a frame of ours. The NVIDIA
# driver's own (from an unloaded module: "<unknown module>", tsearch) are
# not ours to fix.
ours=$(awk '/^(Direct|Indirect) leak/ {block = $0; mine = 0; next}
            block != "" && /^    #/ { if ($0 ~ /unreal-rdp\/src\/|urdp::/) mine = 1; next }
            block != "" { if (mine) print block; block = "" }
            END { if (block != "" && mine) print block }' "$work"/*.server.log)
if [ -n "$ours" ]; then
    bad "memory leaks in our code"
    echo "$ours" | head -5
fi

if [ $fail -ne 0 ]; then
    echo "work directory: $work (kept)"
    KEEP=1
    exit 1
fi
echo PASS
