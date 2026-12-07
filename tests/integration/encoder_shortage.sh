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
#   4. URDP_TEST_NVENC_ENCODE_FAIL=30:1, two bands: one band's NVENC picture
#      fails mid-stream (out of memory, the GPU shared): the frame is dropped
#      in both bands, the stream stays on NVENC and goes on, and each band's
#      stream decodes without errors (the next frame is a key frame in both:
#      the other band's dropped picture is no reference).
#   5. URDP_TEST_NVENC_ENCODE_FAIL=30: every NVENC picture fails from the
#      30th on: after three in a row the encoders are made again without
#      NVENC and the client keeps getting pictures (it got none before).
# Checks per connection: the client stayed for its whole run time and got
# frames (urdpc-probe --dump-h264), and the server log says what happened.
#
# Needs: an NVIDIA GPU, gnome-shell, nvidia-smi, ffmpeg and urdpc-probe from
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
# the encoders come on a retry by the timer or on the compositor's next
# format, whichever is first (the timer's second retry, 500 ms, is not sure
# to come: 2026-12-06 three 250 ms waits, the format first each time)
grep -aq "the session stays; trying again in" "$work/server2.log"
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

# NAME FAIL_SPEC [SERVER ARGS]: a server whose NVENC fails pictures mid-stream, one connection
mid_stream() {
    local name=$1 spec=$2
    shift 2
    URDP_TEST_NVENC_ENCODE_FAIL=$spec \
        "$build/unreal-rdp" "$@" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth >"$work/server-$name.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/server-$name.log" && break; sleep 0.5; done
    connect "$name" 6
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    srv=
}

# frames the client got after the last one dropped (frames.txt: the frame id first)
after_drop() {
    local id
    id=$(grep -aoE "frame [0-9]+ not encoded" "$work/server-$1.log" | tail -1 | cut -d' ' -f2)
    awk -v d="${id:-999999}" '$1 > d' "$work/$1/frames.txt" 2>/dev/null | wc -l
}

mid_stream transient 30:1 --bands 2
l=$work/server-transient.log
[ "$(grep -ac "frame [0-9]* not encoded" "$l")" -eq 1 ] && ! grep -aq "encoders made again" "$l"
check $? "transient: one frame dropped, the encoders kept"
bad=0
command -v ffmpeg >/dev/null || { echo "  no ffmpeg: decoding not checked"; }
for s in "$work"/transient/surface-*.h264; do
    command -v ffmpeg >/dev/null || break
    [ -s "$s" ] || { bad=1; continue; }
    # (raw H.264 has no timestamps: the null muxer's dts complaints are no decoding errors)
    errs=$(ffmpeg -nostdin -v error -i "$s" -f null - 2>&1 | grep -vE "non monotonically|Last message repeated")
    [ -z "$errs" ] || { echo "  $(basename "$s"): $(echo "$errs" | head -2 | tr "\n" " ")"; bad=1; }
done
[ $bad -eq 0 ]
check $? "transient: each band's stream decodes without errors"
# the band that encoded the dropped frame referenced it next unless the next
# frame is a key frame (ffmpeg reports the gap at debug level only): in each
# band's stream the first picture after the drop is a key frame
id=$(grep -aoE "frame [0-9]+ not encoded" "$work/server-transient.log" | tail -1 | cut -d' ' -f2)
before=$(awk -v d="${id:-0}" '$1 < d' "$work/transient/frames.txt" 2>/dev/null | wc -l)
bad=0
for s in "$work"/transient/surface-*.h264; do
    kf=$(ffprobe -v error -show_entries frame=key_frame -of csv=p=0 "$s" 2>/dev/null | sed -n "$((before + 1))p")
    [ "$kf" = 1 ] || { echo "  $(basename "$s"): picture $((before + 1)) (after frame $id) key_frame=${kf:-none}"; bad=1; }
done
[ -n "$id" ] && [ $bad -eq 0 ]
check $? "transient: the frame after the dropped one is a key frame in every band"
n=$(after_drop transient)
[ "$n" -ge 3 ]
check $? "transient: the stream went on after the dropped frame ($n frames)"

mid_stream persistent 30
l=$work/server-persistent.log
grep -aq "encoders made again without NVENC" "$l" && grep -aqE "tile 0: .*(x264|OpenH264)" "$l"
check $? "persistent: encoders made again without NVENC after three failed frames"
n=$(after_drop persistent)
[ "$n" -ge 3 ]
check $? "persistent: the client kept getting pictures after the fallback ($n frames)"

if [ $fail -ne 0 ]; then
    grep -ahE "encoder|NVENC|session stays|after all|closed|not encoded|\[error\]" "$work"/server*.log | tail -30
    exit 1
fi
echo PASS
