#!/bin/bash
# Integration test: the desktop follows the client's window (display
# control, [MS-RDPEDISP]).
#
# Starts unreal-rdp in headless mode and connects a client that asks for a
# few desktop sizes over display control (urdpc-probe --resize), among them
# an odd size and one wider than the encoder takes. Checks that:
#   - every request resets the graphics once, to the size asked for (made
#     even, at most 4096 wide)
#   - the pictures that follow are encoded at that size
# Then, with --no-resize, that the server offers no display control and the
# desktop keeps the client's first size. And that a frame lost right after a
# size change (mutter draws it before the new buffers are there, the desktop
# is still afterwards) is asked for again: the server drops what comes in the
# first 600 ms after a format change (URDP_TEST_DROP_AFTER_FORMAT_MS) and the
# client must still get pictures of the new size. And that 40 size changes
# 150 ms apart, with frames acknowledged 1000 times a second, leave the
# server running. CONTROL=1 also runs that
# without the recovery (URDP_TEST_NO_FRAME_WATCH), where it must fail.
#
# Needs: a GPU, gnome-shell, ffprobe and urdpc-probe from
# unreal-rdp-client.
#
# usage: tests/integration/display_control.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3407), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3407}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/display_control.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

# asked for, and what the desktop must become
requests="2500:1600x900,5000:1023x767,7500:5120x1440,10000:1280x720"
expected="1280x720 1600x900 1022x766 4096x1440 1280x720"

fail=0
bad() {
    echo "FAIL: $*"
    fail=1
}

"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
mkdir -p "$work/dump"
"$probe" -s 1280x720 -t 14 --resize "$requests" --dump-h264 "$work/dump" 127.0.0.1:"$port" \
    >"$work/probe.log" 2>&1 || bad "the client failed"
kill -TERM "$srv"
wait "$srv" 2>/dev/null

grep -q "^display control:" "$work/probe.log" || bad "no display control"
got=$(sed -n 's/^reset graphics \([0-9]*x[0-9]*\),.*/\1/p' "$work/probe.log" | tr '\n' ' ' | sed 's/ $//')
[ "$got" = "$expected" ] || bad "desktop sizes: got '$got', want '$expected'"

# the pictures of the surfaces of each size: encoded at that size
while read -r id w h; do
    f=$work/dump/surface-$id.h264
    if [ ! -s "$f" ]; then
        bad "no pictures for surface $id (${w}x$h)"
        continue
    fi
    size=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=s=x:p=0 "$f")
    # AVC444 (an auxiliary view came too): both views at the size aligned to 16
    want=${w}x$h
    [ -s "$work/dump/aux-$id.h264" ] && want=$(((w + 15) / 16 * 16))x$(((h + 15) / 16 * 16))
    [ "$size" = "$want" ] || bad "surface $id is ${w}x$h, its pictures are $size (want $want)"
done < <(sed -n 's/^surface \([0-9]*\): \([0-9]*\)x\([0-9]*\) .*/\1 \2 \3/p' "$work/probe.log")

grep -a "\[error\]" "$work/server.log" && bad "errors in the server log"

# --no-resize: no display control, the desktop stays as it was
"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --no-resize \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server2.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server2.log" && break; sleep 0.5; done
"$probe" -s 1280x720 -t 6 --resize 1000:1600x900 127.0.0.1:"$port" >"$work/probe2.log" 2>&1 ||
    bad "the client failed without display control"
kill -TERM "$srv"
wait "$srv" 2>/dev/null
grep -q "^display control:" "$work/probe2.log" && bad "--no-resize: display control offered"
got=$(sed -n 's/^reset graphics \([0-9]*x[0-9]*\),.*/\1/p' "$work/probe2.log" | tr '\n' ' ' | sed 's/ $//')
[ "$got" = "1280x720" ] || bad "--no-resize: desktop sizes '$got', want '1280x720'"

# LABEL ENV...: a lost frame after a resize; prints how many pictures of the
# new size the client got
lost_frame() {
    local label=$1
    shift
    mkdir -p "$work/$label"
    env "$@" "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth >"$work/$label/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/$label/server.log" && break; sleep 0.5; done
    "$probe" -s 1280x720 -t 8 --resize 2500:1600x900 --dump-h264 "$work/$label" 127.0.0.1:"$port" \
        >"$work/$label/probe.log" 2>&1
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    local id
    id=$(sed -n 's/^surface \([0-9]*\): 1600x.*/\1/p' "$work/$label/probe.log" | head -1)
    if [ -n "$id" ] && [ -s "$work/$label/surface-$id.h264" ]; then
        ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames -of csv=p=0 \
            "$work/$label/surface-$id.h264"
    else
        echo 0
    fi
}
n=$(lost_frame lost URDP_TEST_DROP_AFTER_FORMAT_MS=600)
[ "$n" -gt 0 ] || bad "lost frame after a resize: no pictures of the new size"
grep -q "asking the compositor again" "$work/lost/server.log" || bad "lost frame: not asked for again"
if [ -n "${CONTROL:-}" ]; then
    n=$(lost_frame control URDP_TEST_DROP_AFTER_FORMAT_MS=600 URDP_TEST_NO_FRAME_WATCH=1)
    [ "$n" -eq 0 ] || bad "control: $n pictures without asking again, the test does not show the problem"
fi
# Many size changes while frame acknowledgements stream in: those come from
# another thread than the resizes, and both queue work on the capture thread.
# Unlocked, that queue got corrupted and the capture thread crashed
# ("urdp-capture segfault"). The server must survive and keep sending. The
# race is too rare to show here reliably; tests/test_loop_call.cpp is the
# regression test for it, this is the end-to-end smoke check.
sizes=(1920x1080 3840x2024 1280x720 2560x1440 1600x900 3840x2160)
stress=""
for i in $(seq 1 40); do stress+="${stress:+,}$((1000 + i * 150)):${sizes[i % ${#sizes[@]}]}"; done
mkdir -p "$work/stress"
"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/stress/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/stress/server.log" && break; sleep 0.5; done
"$probe" -s 1920x1080 -t 12 --ack-hz 1000 --resize "$stress" 127.0.0.1:"$port" \
    >"$work/stress/probe.log" 2>&1 || bad "stress: the client failed"
if kill -0 "$srv" 2>/dev/null; then
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
else
    bad "stress: the server died during the size changes"
    tail -5 "$work/stress/server.log"
fi
n=$(grep -c "^reset graphics" "$work/stress/probe.log")
[ "$n" -ge 10 ] || bad "stress: only $n size changes reached the client"
grep -aq "queue xrun\|queue full" "$work/stress/server.log" && bad "stress: the capture thread's queue overflowed"

if [ $fail -ne 0 ]; then
    echo "--- server log"
    grep -aE "\[(info|warn|error)\]" "$work/server.log" | tail -30
    echo "--- client"
    grep -v "^fps" "$work/probe.log" | tail -30
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
