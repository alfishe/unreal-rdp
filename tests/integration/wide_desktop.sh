#!/bin/bash
# Integration test: a desktop larger than the encoders take is split into
# tiles within their limits before any encoder is made, so every tile gets
# the hardware encoder instead of a failed creation and a software fallback.
#
# Two connections to a headless server:
#   1. 7680x2160 (wider than a Maxwell NVENC's 4096), AVC444 (the views
#      split from each tile): the server's own limits (its "NVENC limits").
#   2. 3840x2160, AVC420 (the encoder's own copy of each tile), with
#      URDP_TEST_ENCODER_CAPS=1920x1080: limits below the desktop on any
#      GPU, four tiles at least.
#   3. 3840x2160, AVC420, the server's limits (NVENC only): a band per encoder
#      engine the server's "NVENC limits" names, no more (more sessions would
#      only share the engines).
#   4. as 3, with NVENC refusing the limits query's first two sessions
#      (URDP_TEST_NVENC_CAPS_FAIL=2, as seen once on an RTX 5060 Ti): the
#      server asks again and still makes a band per engine.
# Each surface's stream (--dump-h264) decodes at the surface's size (AVC444:
# aligned to 16, as both views are encoded).
# Checks per connection: the client got pictures; its surfaces (urdpc-probe's
# "surface N: WxH" and "mapped at X,Y") cover the desktop once, each within
# the limits; every tile on the encoder the server would take for a desktop
# that fits (NVENC where there is one: no software fallback).
#
# Needs: a GPU (NVENC for the "no fallback" check), gnome-shell, ffprobe and
# urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/wide_desktop.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3409)
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3409}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/wide_desktop.XXXXXX")
srv=
cleanup() {
    [ -z "$srv" ] || kill -TERM "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' TERM INT HUP

fail=0
check() {
    if [ "$1" -eq 0 ]; then echo "PASS  $2"; else echo "FAIL  $2"; fail=1; fi
}

# NAME WxH MAX_W MAX_H AVC444(v2|off) [ENV...]: one server, one connection of 5 s
run() {
    local name=$1 size=$2 max_w=$3 max_h=$4 avc444=$5
    shift 5
    local w=${size%x*} h=${size#*x} log=$work/$name-server.log frames
    env "$@" "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth --avc444 "$avc444" >"$log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$log" && break; sleep 0.5; done
    mkdir -p "$work/$name"
    "$probe" -s "$size" -t 5 --dump-h264 "$work/$name" 127.0.0.1:"$port" >"$work/$name.log" 2>&1
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    srv=
    frames=$(wc -l <"$work/$name/frames.txt" 2>/dev/null || echo 0)
    [ "$frames" -gt 0 ]
    check $? "$name: the client got pictures ($frames frames)"

    # the client's surfaces of the last layout: id w h x y
    python3 - "$work/$name.log" "$w" "$h" "$max_w" "$max_h" >"$work/$name.surfaces" <<'EOF'
import re, sys
log, W, H, MW, MH = sys.argv[1], *map(int, sys.argv[2:])
size, at = {}, {}
for line in open(log, errors='replace'):
    m = re.search(r'surface (\d+): (\d+)x(\d+)', line)
    if m:
        size[m[1]] = (int(m[2]), int(m[3]))
    m = re.search(r'surface (\d+) mapped at (\d+),(\d+)', line)
    if m:
        at[m[1]] = (int(m[2]), int(m[3]))
# the last layout: the surfaces whose rectangles cover the desktop, newest ids
ids = sorted((k for k in size if k in at), key=int)
tiles, area = [], 0
for k in reversed(ids):
    if area >= W * H:
        break
    tiles.append((k, *size[k], *at[k]))
    area += size[k][0] * size[k][1]
ok = area == W * H
for i, a in enumerate(tiles):
    ok &= a[1] <= MW and a[2] <= MH and a[3] + a[1] <= W and a[4] + a[2] <= H
    for b in tiles[i + 1:]:
        ok &= (a[3] + a[1] <= b[3] or b[3] + b[1] <= a[3] or a[4] + a[2] <= b[4] or b[4] + b[2] <= a[4])
for t in tiles:
    print(*t)
sys.exit(0 if ok and tiles else 1)
EOF
    check $? "$name: $(wc -l <"$work/$name.surfaces") surfaces cover ${size} once, each within ${max_w}x${max_h} ($(awk '{printf "%sx%s@%s,%s ", $2, $3, $4, $5}' "$work/$name.surfaces"))"

    local bad=0
    while read -r id sw sh _ _; do
        local got want=${sw}x${sh}
        [ "$avc444" = off ] || want=$(((sw + 15) / 16 * 16))x$(((sh + 15) / 16 * 16))
        got=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0:s=x \
            "$work/$name/surface-$id.h264" 2>/dev/null)
        [ "$got" = "$want" ] || { echo "  surface $id: stream $got, want $want"; bad=1; }
    done <"$work/$name.surfaces"
    [ $bad -eq 0 ]
    check $? "$name: each surface's stream decodes at its size"

    if [ "$nvenc" = yes ]; then
        ! grep -aq "falling back to software" "$log" &&
            [ "$(grep -ac "tile [0-9]*: .*NVENC" "$log")" -eq "$(wc -l <"$work/$name.surfaces")" ]
        check $? "$name: every tile on NVENC, no software fallback"
    fi
}

command -v ffprobe >/dev/null || { echo "SKIP: no ffprobe"; exit 0; }
nvenc=no
nvidia-smi -L >/dev/null 2>&1 && nvenc=yes

# the server's limits: ask a server once (the log line comes with a session)
run wide 7680x2160 99999 99999 v2
read -r lw lh < <(grep -aoE "NVENC limits: [0-9]+x[0-9]+" "$work/wide-server.log" | tail -1 |
    sed -E 's/.* ([0-9]+)x([0-9]+)/\1 \2/')
if [ -n "${lw:-}" ]; then
    awk -v mw="$lw" -v mh="$lh" '$2 > mw || $3 > mh { bad = 1 } END { exit bad }' "$work/wide.surfaces"
    check $? "wide: each surface within NVENC's limits (${lw}x${lh})"
fi
run narrow 3840x2160 1920 1080 off URDP_TEST_ENCODER_CAPS=1920x1080
[ "$(wc -l <"$work/narrow.surfaces")" -ge 4 ]
check $? "narrow: at least four tiles"

if [ "$nvenc" = yes ]; then
    engines=$(grep -aoE "[0-9]+ engine\(s\)" "$work/wide-server.log" | tail -1 | cut -d' ' -f1)
    run fits 3840x2160 4096 4096 off
    [ -n "$engines" ] && [ "$engines" -ge 1 ] && [ "$(wc -l <"$work/fits.surfaces")" -eq "$engines" ]
    check $? "fits: a band per NVENC engine ($(wc -l <"$work/fits.surfaces") for ${engines:-?})"
    run refused 3840x2160 4096 4096 off URDP_TEST_NVENC_CAPS_FAIL=2
    [ "$(grep -ac "no session to ask its limits.*asked again" "$work/refused-server.log")" -eq 2 ] &&
        grep -aq "NVENC limits" "$work/refused-server.log"
    check $? "refused: the limits asked again after two refusals"
    [ -n "$engines" ] && [ "$(wc -l <"$work/refused.surfaces")" -eq "$engines" ]
    check $? "refused: still a band per NVENC engine ($(wc -l <"$work/refused.surfaces") for ${engines:-?})"
fi

if [ $fail -ne 0 ]; then
    grep -ahE "tile|limits|encoder|NVENC|desktop|\[error\]" "$work"/*-server.log | tail -30
    exit 1
fi
echo PASS
