#!/bin/bash
# Integration test: no encoder is no reason to end a session, and no client
# means no encoding.
#
# A GPU's encoder sessions and memory are shared with every other process:
# creating an encoder can fail (NVENC: NV_ENC_ERR_OUT_OF_MEMORY at a resize
# to 4K) and used to disconnect the client. Three connections to one
# headless server, each for a few seconds:
#   1. URDP_TEST_NVENC_FAIL=1: the first NVENC encoder fails; that band falls
#      back to software and the client gets pictures.
#   2. URDP_TEST_ENCODER_FAIL=3 (every backend's first three, across the
#      run's connections): the pipeline has no encoders at first, keeps the
#      session and tries again until it has them; the client gets pictures.
#   3. after a client left, the server holds no NVENC session; the next
#      connection gets pictures again.
# Checks per connection: the client stayed for its whole run time and got
# frames (urdpc-probe --dump-h264), and the server log says what happened.
#
# Needs: an NVIDIA GPU, gnome-shell, nvidia-smi and urdpc-probe from
# unreal-rdp-client.
#
# usage: tests/integration/encoder_shortage.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3408)
set -u
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3408}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/encoder_shortage.XXXXXX")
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

# one connection of SECS seconds; frames received into $work/$1
connect() {
    local name=$1 secs=$2 t0 t1 frames
    mkdir -p "$work/$name"
    t0=$(date +%s)
    "$probe" -s 1920x1080 -t "$secs" --dump-h264 "$work/$name" 127.0.0.1:"$port" >"$work/$name.log" 2>&1
    t1=$(date +%s)
    frames=$(wc -l <"$work/$name/frames.txt" 2>/dev/null || echo 0)
    [ $((t1 - t0)) -ge "$secs" ]
    check $? "$name: the client stayed connected for $secs s ($((t1 - t0)) s)"
    [ "$frames" -gt 0 ]
    check $? "$name: the client got pictures ($frames frames)"
}

URDP_TEST_NVENC_FAIL=1 URDP_TEST_ENCODER_FAIL=0 \
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done

connect nvenc-fails 5
grep -aq "NVENC fails (URDP_TEST_NVENC_FAIL)" "$work/server.log" &&
    grep -aq "falling back to software" "$work/server.log"
check $? "nvenc-fails: NVENC failed once and the band went to software"
kill -TERM "$srv"
wait "$srv" 2>/dev/null
srv=

URDP_TEST_ENCODER_FAIL=3 \
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server2.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server2.log" && break; sleep 0.5; done

connect no-encoders 6
# a retry by the timer doubles the wait; the encoders come on a retry or
# on the compositor's next format, whichever is first
grep -aq "the session stays; trying again in 500 ms" "$work/server2.log"
check $? "no-encoders: no encoders at first, the session stayed and the pipeline tried again"

# no client: no encoding (no NVENC session of the server's)
sleep 2
# (encodersessions repeats its table until interrupted)
sessions=$(timeout -s INT 3 nvidia-smi encodersessions -l 1 2>/dev/null | awk -v p="$srv" '$3 == p' | wc -l)
[ "$sessions" -eq 0 ]
check $? "no client: the server holds no NVENC session ($sessions)"

connect reconnect 4
kill -TERM "$srv"
for _ in $(seq 1 40); do kill -0 "$srv" 2>/dev/null || break; sleep 0.5; done
! kill -0 "$srv" 2>/dev/null
check $? "the server exits on SIGTERM"
wait "$srv" 2>/dev/null
srv=

if [ $fail -ne 0 ]; then
    grep -ahE "encoder|NVENC|session stays|after all|closed|\[error\]" "$work"/server*.log | tail -30
    exit 1
fi
echo PASS
