#!/bin/bash
# Integration test: the sound formats (--audio-codec) from the server's
# sound output to a client's decoder.
#
# For each codec: a server sending in it, a client (urdpc-probe) offering
# it, and a tone played into the server's sound output (440 Hz left,
# 1000 Hz right, each at half scale). Checks that both ends agree on the
# codec, that the sound arrives decoded with the tones' frequency and level,
# its noise (what is left after fitting the sine, per 20 ms) under a limit
# per codec, and nothing lost (the fitted phase runs on block to block).
# Then the fallbacks: a client that does not take the server's codec gets
# PCM; a client that takes no PCM gets its codec when the server prefers
# PCM (--audio-codec pcm: a preference, the client's formats decide).
#
# Needs: a GPU, gnome-shell, PipeWire with pipewire-pulse, paplay,
# ffmpeg, python3, urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/audio_codecs.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        CODECS (pcm alaw mulaw ima-adpcm ms-adpcm aac mp3 opus)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3402), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3402}
codecs=${CODECS:-pcm alaw mulaw ima-adpcm ms-adpcm aac mp3 opus}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/audio_codecs.XXXXXX")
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

ffmpeg -loglevel error -y -f lavfi -i "sine=f=440:r=48000:d=3" -f lavfi -i "sine=f=1000:r=48000:d=3" \
    -filter_complex "[0][1]amerge=inputs=2,volume=4.0[a]" -map "[a]" -c:a pcm_s16le "$work/tone.wav"
# (lavfi's sine is at 1/8 scale: x4 is half scale)

# NAME SERVER_CODEC CLIENT_CODECS [SERVER_ARGS...]: one connection; leaves
# NAME/ behind
run()
{
    local name=$1 server_codec=$2 client_codecs=$3
    shift 3
    mkdir -p "$work/$name"
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" --cert "$cert" --key "$key" \
        --insecure-no-auth --audio-codec "$server_codec" "$@" >"$work/$name/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/$name/server.log" && break; sleep 0.5; done
    local sink
    sink=$(grep -aoE "sound output unreal-rdp-[0-9]+" "$work/$name/server.log" | head -1 | cut -d' ' -f3)
    "$probe" -s 1280x720 -t 9 --audio-codecs "$client_codecs" --audio "$work/$name/sound.wav" \
        127.0.0.1:"$port" >"$work/$name/probe.log" 2>&1 &
    local cl=$!
    # the sound channel opens once the session is up
    for _ in $(seq 1 40); do grep -aq "sound: .*Hz" "$work/$name/server.log" && break; sleep 0.25; done
    sleep 1
    if [ -n "$sink" ]; then
        # a name of its own: WirePlumber restores what was set for an
        # application name (a "paplay" muted once stays muted), and 0.4
        # ignores state.restore-props=false (compares a string to false)
        paplay --device="$sink" --property=application.name=unreal-rdp-audio-test "$work/tone.wav" ||
            bad "$name: paplay failed"
    else
        bad "$name: no sound output"
    fi
    wait "$cl"
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    srv=
}

# NAME MIN_SNR_DB
check()
{
    local name=$1 min=$2
    python3 - "$work/$name/sound.wav" "$min" <<'PY' || bad "$name: sound not as played"
import math, struct, sys
path, min_snr = sys.argv[1], float(sys.argv[2])
raw = open(path, "rb").read()
if len(raw) < 44 + 4 * 48000:
    print("  %s: %d bytes of sound" % (path, len(raw))); sys.exit(1)
rate = struct.unpack_from("<I", raw, 24)[0]
bits = struct.unpack_from("<H", raw, 34)[0]
s = struct.unpack("<%dh" % ((len(raw) - 44) // 2), raw[44 : 44 + (len(raw) - 44) // 2 * 2])
ok = bits == 16 and rate == 48000
for ch, freq in ((0, 440.0), (1, 1000.0)):
    x = s[ch::2]
    # the tone: the loud part, less 100 ms at either end (fades, PipeWire
    # starting and draining)
    loud = [i for i in range(len(x)) if abs(x[i]) > 8000]
    if not loud:
        print("  channel %d: no tone" % ch); ok = False; continue
    a, b = loud[0] + rate // 10, loud[-1] - rate // 10
    w = rate // 50
    snrs, amps, phases = [], [], []
    for start in range(a, b - w, w):
        seg = x[start : start + w]
        # least squares: c*cos + d*sin + e
        cs = [math.cos(2 * math.pi * freq * (start + k) / rate) for k in range(w)]
        sn = [math.sin(2 * math.pi * freq * (start + k) / rate) for k in range(w)]
        n = float(w)
        scc = sum(c * c for c in cs); sss = sum(v * v for v in sn); scs = sum(c * v for c, v in zip(cs, sn))
        sc = sum(cs); ss = sum(sn)
        yc = sum(y * c for y, c in zip(seg, cs)); ys = sum(y * v for y, v in zip(seg, sn)); y1 = sum(seg)
        # 3x3 normal equations
        m = [[scc, scs, sc, yc], [scs, sss, ss, ys], [sc, ss, n, y1]]
        for i in range(3):
            p = max(range(i, 3), key=lambda r: abs(m[r][i])); m[i], m[p] = m[p], m[i]
            for r in range(3):
                if r != i:
                    f = m[r][i] / m[i][i]
                    m[r] = [u - f * v for u, v in zip(m[r], m[i])]
        c, d, e = (m[i][3] / m[i][i] for i in range(3))
        fit = [c * cs[k] + d * sn[k] + e for k in range(w)]
        sig = sum(f * f for f in fit); noise = sum((y - f) ** 2 for y, f in zip(seg, fit))
        snrs.append(200.0 if noise == 0 else 10 * math.log10(sig / noise))
        amps.append(math.hypot(c, d)); phases.append(math.atan2(d, c))
    worst = min(snrs); med = sorted(snrs)[len(snrs) // 2]
    amp = sorted(amps)[len(amps) // 2]
    jump = max(abs(math.remainder(q - p, 2 * math.pi)) for p, q in zip(phases, phases[1:]))
    print("  channel %d (%g Hz): %.2f s, level %.3f, noise %.1f dB down (worst 20 ms %.1f), phase jumps %.3f rad"
          % (ch, freq, (b - a) / rate, amp / 32768, med, worst, jump))
    if b - a < 2 * rate:
        print("  channel %d: tone only %.2f s" % (ch, (b - a) / rate)); ok = False
    if abs(amp / 32768 - 0.5) > 0.05:
        print("  channel %d: level %.3f, played at 0.5" % (ch, amp / 32768)); ok = False
    if worst < min_snr:
        print("  channel %d: noise %.1f dB down in the worst 20 ms, want %g" % (ch, worst, min_snr)); ok = False
    # samples lost or doubled shift the phase of the fit
    if jump > 0.2:
        print("  channel %d: the phase jumps %.2f rad: samples lost or doubled" % (ch, jump)); ok = False
sys.exit(0 if ok else 1)
PY
}

# the noise left after the fit, at least (dB below the tone; measured:
# PCM 78, A-law 39, mu-law 37, IMA 38, MS ADPCM 54): PCM only rounds, G.711
# keeps ~13 bits, the ADPCMs 4 bits per sample (on a pure tone; on music
# they do worse)
min_snr()
{
    case $1 in
    pcm) echo 70 ;;
    alaw | mulaw) echo 34 ;;
    ima-adpcm) echo 34 ;;
    ms-adpcm) echo 45 ;;
    aac) echo 50 ;;  # measured 64-66
    mp3) echo 60 ;;  # 74-78
    opus) echo 35 ;; # 44-47
    esac
}

for c in $codecs; do
    echo "$c:"
    run "$c" "$c" "$c,pcm"
    grep -aq "sound: 48000 Hz $c .*Wave2 with timestamps" "$work/$c/server.log" || bad "$c: the server did not send $c"
    grep -aq "^sound: $c, 48000 Hz, 2 channels, 16 bits, stamped" "$work/$c/probe.log" ||
        bad "$c: the client did not get $c"
    grep -aq "sound: .*; 0 frames dropped" "$work/$c/server.log" || bad "$c: sound dropped on the server"
    check "$c" "$(min_snr "$c")"
done

# a client without the server's codec: PCM
echo "fallback:"
run fallback ms-adpcm pcm,alaw
grep -aq "the client does not take ms-adpcm, sending PCM" "$work/fallback/server.log" || bad "fallback: not logged"
grep -aq "sound: 48000 Hz pcm " "$work/fallback/server.log" || bad "fallback: not PCM"
grep -aq "^sound: pcm, 48000 Hz" "$work/fallback/probe.log" || bad "fallback: the client did not get PCM"
check fallback "$(min_snr pcm)"

# PCM preferred, the client takes Opus only: Opus
echo "pcm-opus:"
run pcm-opus pcm opus
grep -aq "the client does not take PCM, sending opus" "$work/pcm-opus/server.log" ||
    bad "pcm-opus: not logged"
grep -aq "sound: 48000 Hz opus .*Wave2 with timestamps" "$work/pcm-opus/server.log" ||
    bad "pcm-opus: the server did not send opus"
grep -aq "^sound: opus, 48000 Hz, 2 channels, 16 bits, stamped" "$work/pcm-opus/probe.log" ||
    bad "pcm-opus: the client did not get opus"
check pcm-opus "$(min_snr opus)"

if [ $fail -ne 0 ]; then
    for f in "$work"/*/server.log; do
        echo "--- $f"
        grep -aE "sound|error" "$f" | tail -6
    done
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
