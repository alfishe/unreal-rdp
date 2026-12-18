#!/bin/bash
# Integration test: sound and pictures reach the client in step.
#
# Plays a video in the headless session (ffplay, with its sound going to the
# server's sound output) that flashes white for 50 ms once a second (from the
# first second on, after the window has appeared), with a
# 1 kHz beep of the same length at the same moments. The client
# (urdpc-probe) records the pictures with their Start Frame timestamps and
# the sound with its Wave2 timestamps - both the server's time of the moment
# it was shown / played. The test finds every flash and every beep and
# checks that their timestamps agree: that is what lets a client play them
# in step (urdpc shows each picture when the sound of the same moment is
# heard).
#
# Also checks that the sound is continuous: within a beep no samples are
# missing (the sine's phase runs on), and the sound's timestamps advance as
# fast as its samples.
#
# The switches are checked too: a client that does not take sound, and the
# server's --no-audio.
#
# CONTROL=1 also plays a copy whose sound is 100 ms late, and the test must
# measure that 100 ms (so it can see an offset at all).
#
# Needs: a GPU, gnome-shell, PipeWire, ffmpeg, GStreamer (gst-launch-1.0 with
# the good plugins and glimagesink or waylandsink) or ffplay, python3 and
# urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/av_sync.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TOLERANCE_MS (10): largest allowed offset between flash and beep
#        PLAYER gst (default) or ffplay. GStreamer here runs on the system
#        clock and plays the sound without adjusting it, so what it shows
#        and plays is in step to the millisecond. ffplay is not: it does not
#        count the sound server's buffering and shows pictures 70 ms and more
#        before their sound (also on a local desktop), so with it the test
#        measures ffplay.
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        CODEC: the server's --audio-codec (pcm); the codecs' delays are
#        in the timestamps, so the offset must stay 0 with any
#        REFRESH (240): the virtual monitor's refresh. A picture is shown
#        at the first refresh after its time, its sound is not: at 60 Hz
#        every flash came 0..16.7 ms after its beep, by the phase between
#        the player's clock and the monitor's (a run at -14 for five
#        flashes, then 0: 9 of 9 runs failed on one host). At 240 Hz the
#        step is 4.2 ms, inside the tolerance.
#        PORT (3403), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3403}
tolerance=${TOLERANCE_MS:-10}
refresh=${REFRESH:-240}
player=${PLAYER:-gst}
codec=${CODEC:-pcm}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/av_sync.XXXXXX")
srv=
cleanup()
{
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

fail=0
bad()
{
    echo "FAIL: $*"
    fail=1
}

secs=12
# NAME AUDIO_DELAY_MS: the test video
make_media()
{
    local delay=$2
    ffmpeg -loglevel error -y \
        -f lavfi -i "color=c=black:s=1280x720:r=60:d=$secs,format=yuv420p,geq=lum='if(gte(T,1)*lt(mod(T,1),0.05),235,16)':cb=128:cr=128" \
        -f lavfi -i "aevalsrc='if(gte(t,1)*lt(mod(t,1),0.05),0.5*sin(2*PI*1000*t),0)':s=48000:d=$secs" \
        -filter_complex "[1]adelay=${delay}|${delay},aformat=channel_layouts=stereo[a]" \
        -map 0:v -map "[a]" -c:v mjpeg -q:v 2 -pix_fmt yuvj420p -c:a pcm_s16le -t $secs "$work/$1.mkv"
}

# NAME MEDIA: runs a server, the probe and the video; leaves NAME/ behind
run()
{
    local name=$1 media=$2
    mkdir -p "$work/$name/dump"
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --bands 1 \
        --refresh "$refresh" --fps "$refresh" --cert "$cert" --key "$key" --insecure-no-auth --audio-codec "$codec" >"$work/$name/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/$name/server.log" && break; sleep 0.5; done
    local display sink
    display=$(grep -aoE "wayland display [^ ,]+" "$work/$name/server.log" | cut -d' ' -f3)
    # the session's own bus: a portal of the caller's bus may hang a GTK app
    bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$work/$name/server.log" | tail -1)
    sink=$(grep -aoE "sound output unreal-rdp-[0-9]+" "$work/$name/server.log" | head -1 | cut -d' ' -f3)
    [ -n "$sink" ] || bad "$name: no sound output"
    "$probe" -s 1280x720 -t $((secs + 6)) --dump-h264 "$work/$name/dump" --audio "$work/$name/sound.wav" \
        127.0.0.1:"$port" >"$work/$name/probe.log" 2>&1 &
    local cl=$!
    sleep 3
    no_overview "$bus"
    export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
    if [ "$player" = gst ]; then
        local videosink=glimagesink
        gst-inspect-1.0 glimagesink >/dev/null 2>&1 || videosink="waylandsink fullscreen=true"
        # GStreamer: both sinks on one clock, their latencies taken into account
        DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland timeout $((secs + 5)) gst-launch-1.0 -q \
            filesrc location="$work/$media.mkv" ! matroskademux name=d \
            d.video_0 ! queue ! jpegdec ! videoconvert ! $videosink \
            d.audio_0 ! queue ! audioconvert ! pulsesink device="$sink" provide-clock=false slave-method=none >"$work/$name/player.log" 2>&1
    else
        # pulseaudio: SDL's PipeWire output would not take PULSE_SINK
        DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display SDL_VIDEODRIVER=wayland SDL_AUDIODRIVER=pulseaudio PULSE_SINK=$sink \
            ffplay -loglevel error -fs -autoexit "$work/$media.mkv" >"$work/$name/player.log" 2>&1
    fi
    wait "$cl"
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    srv=
    local f
    f=$(ls "$work/$name"/dump/surface-*.h264 2>/dev/null | head -1)
    if [ -z "$f" ]; then
        bad "$name: no pictures"
        return
    fi
    # one number per picture: its mean brightness
    f=$(basename "$f" .h264)
    python3 "$root/tests/integration/lib/main_view.py" "$work/$name/dump" "${f#surface-}" "$work/$name/luma.raw" 1 \
        -vf "scale=1:1:flags=area,format=gray" || bad "$name: the pictures do not decode"
}

# NAME EXPECTED_MS: compares flashes and beeps; prints the offsets
check()
{
    local name=$1 want=$2
    python3 - "$work/$name" "$want" "$tolerance" <<'EOF' || bad "$name: flashes and beeps out of step"
import math, struct, sys, os
d, want, tol = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
ok = True
def fail(m):
    global ok
    print("  " + m)
    ok = False

# pictures: brightness and timestamp of each
luma = open(os.path.join(d, "luma.raw"), "rb").read()
pics = [int(l.split()[0]) for l in open(os.path.join(d, "dump", "frames.txt")) if len(l.split()) > 1]
# frame_times has every frame; frames.txt the ones with a picture, in order
ft = {int(l.split()[0]): int(l.split()[1]) for l in open(os.path.join(d, "dump", "frame_times.txt"))}
stamps = [ft[i] for i in pics][:len(luma)]
# a flash: brighter than halfway between the usual picture (the median) and
# the brightest. Not the darkest: the session's first pictures are black, and
# with the player's window small (a flash a tenth of the desktop) halfway from
# black was below the desktop itself: no flash found (2 of 11 seen, flaky)
mid = (sorted(luma)[len(luma) // 2] + max(luma)) / 2 if luma else 0
flashes = [stamps[i] for i in range(1, len(stamps)) if luma[i] > mid and luma[i - 1] <= mid]

# sound: samples and the time of each block
raw = open(os.path.join(d, "sound.wav"), "rb").read()[44:]
left = struct.unpack("<%dh" % (len(raw) // 2), raw[: len(raw) // 2 * 2])[0::2]
blocks = [l.split() for l in open(os.path.join(d, "sound.wav.blocks"))]
if any(b[0] == "-" for b in blocks):
    fail("sound without timestamps (not Wave2)")
rate = int(blocks[0][2])
starts, at = [], 0
for b in blocks:
    starts.append((at, int(b[0])))
    at += int(b[1])
def time_of(sample):
    lo = 0
    for i, (s, t) in enumerate(starts):
        if s <= sample:
            lo = i
        else:
            break
    s, t = starts[lo]
    return t + (sample - s) * 1000.0 / rate
# timestamps advance with the samples (within a run of sound)
for (s0, t0), (s1, t1) in zip(starts, starts[1:]):
    dt = (t1 - t0) % 86400000
    exp = (s1 - s0) * 1000.0 / rate
    if dt < 200 and abs(dt - exp) > 6:
        fail("block timestamps step %d ms for %.1f ms of sound" % (dt, exp))
        break
# beeps: the sound starts after a silence
beeps, quiet, i = [], 0, 0
while i < len(left):
    if abs(left[i]) > 400:
        if quiet > rate // 5:
            beeps.append(time_of(i))
            # continuity inside the beep: 1 kHz, phase runs on (no samples
            # lost or doubled): a rising zero crossing every 48 samples
            seg = left[i : i + rate * 40 // 1000]
            ups = [k for k in range(1, len(seg)) if seg[k - 1] < 0 <= seg[k]]
            steps = [b - a for a, b in zip(ups, ups[1:])]
            if steps and (min(steps) < rate // 1000 - 1 or max(steps) > rate // 1000 + 1):
                fail("beep at %.0f: broken waveform (zero crossings %d..%d samples apart)"
                     % (beeps[-1], min(steps), max(steps)))
        quiet = 0
    else:
        quiet += 1
    i += 1

print("  %d flashes, %d beeps" % (len(flashes), len(beeps)))
offsets = []
for f in flashes:
    near = min(beeps, key=lambda b: abs(((b - f + 43200000) % 86400000) - 43200000), default=None)
    if near is None:
        continue
    off = ((near - f + 43200000) % 86400000) - 43200000
    if abs(off) < 400:
        offsets.append(off)
print("  sound - picture: " + " ".join("%+.0f" % o for o in offsets) + " ms")
if len(offsets) < 4:
    fail("only %d flash/beep pairs" % len(offsets))
else:
    srt = sorted(offsets)
    med = srt[len(srt) // 2]
    if abs(med - want) > tol:
        fail("median offset %+.0f ms, want %+.0f +- %.0f" % (med, want, tol))
    # a picture the player shows late now and then (the desktop was busy)
    # is the player's; most must be in step
    off = [o for o in offsets if abs(o - want) > tol]
    if len(off) * 5 > len(offsets):
        fail("%d of %d pairs out of step" % (len(off), len(offsets)))
    elif off:
        print("  (%d of %d off, tolerated)" % (len(off), len(offsets)))
sys.exit(0 if ok else 1)
EOF
}

make_media synced 0
run synced synced
check synced 0
grep -q "sound: 48000 Hz $codec .*Wave2 with timestamps" "$work/synced/server.log" || bad "no Wave2 $codec sound"
grep -aq "sound: .*; 0 frames dropped" "$work/synced/server.log" || bad "sound dropped on the server"

# the switches: a client that takes no sound, a server with --no-audio
mkdir -p "$work/off"
"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --cert "$cert" --key "$key" \
    --insecure-no-auth >"$work/off/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/off/server.log" && break; sleep 0.5; done
"$probe" -s 1280x720 -t 4 127.0.0.1:"$port" >"$work/off/probe.log" 2>&1
grep -q "sound: the client has no sound channel" "$work/off/server.log" || bad "client without sound: not seen"
kill -TERM "$srv"
wait "$srv" 2>/dev/null
"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --cert "$cert" --key "$key" \
    --insecure-no-auth --no-audio >"$work/off/server-noaudio.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/off/server-noaudio.log" && break; sleep 0.5; done
"$probe" -s 1280x720 -t 4 --audio "$work/off/sound.wav" 127.0.0.1:"$port" >"$work/off/probe-noaudio.log" 2>&1
grep -q "sound off (--no-audio)" "$work/off/server-noaudio.log" || bad "--no-audio: not logged"
grep -q "sound output" "$work/off/server-noaudio.log" && bad "--no-audio: a sound output was made"
grep -q "^sound:" "$work/off/probe-noaudio.log" && bad "--no-audio: the client got sound"
kill -TERM "$srv"
wait "$srv" 2>/dev/null
srv=

if [ -n "${CONTROL:-}" ]; then
    make_media late 100
    run late late
    check late 100
fi

if [ $fail -ne 0 ]; then
    for f in "$work"/*/server.log; do
        echo "--- $f"
        grep -aE "sound|error" "$f" | tail -8
    done
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
