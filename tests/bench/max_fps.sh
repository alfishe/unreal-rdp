#!/bin/bash
# Benchmark: the highest frame rate the server sends, per desktop size.
#
# For each size: starts unreal-rdp in headless mode with the virtual
# monitor at FPS Hz, runs a full screen animation in the session that is
# drawn on the GPU and changes everywhere on every refresh
# (tests/bench/apps/motion.py, so the compositor, not the content, sets the
# pace), and connects urdpc-probe, which acknowledges every frame
# at once. After a warm-up it reports, from the steady part:
#   client fps   frames the client received per second (median of seconds,
#                and the worst second)
#   server fps   frames encoded and sent, and frames captured
#   encode       per frame encode time p50/p95 (all bands), ms
#   latency      capture to encoded p95, and capture to the client p95, ms
#   Mbit/s       what the client received
# One line per size goes to stdout and is appended to RESULTS with the
# date, the commit and the GPU, to compare runs over time.
#
# Needs: a GPU, gnome-shell, python3 with GTK 4 (gi) and urdpc-probe from
# unreal-rdp-client. Another server encoding on the same GPU at the time
# takes encoder time from the benchmark.
#
# usage: tests/bench/max_fps.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        SIZES ("1920x1080 2560x1440 3840x2160"), FPS (240), DURATION (12 s,
#        the first 4 are warm-up)
#        MIN_FPS: fail if the client got fewer frames a second at any size
#        RESULTS (scratch/bench/max_fps.tsv), SERVER_ARGS (extra options)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3410), KEEP=1 keeps the work directory
#        WORK=DIR: the work directory (made if missing, kept), SIZE/app.log
#          has the test app's own frame rate ("motion: N fps" every 2 s)
#        CLIENT=external: no urdpc-probe here; waits (60 s) for a client from
#          another machine, for client side benchmarks (unreal-rdp-client's
#          tests/bench/decode.sh), and reports the server side only. Needs
#          BIND=ADDRESS (default 127.0.0.1). The benchmark server has no
#          login (--insecure-no-auth): bind it only where that is fine.
set -u
. "$(dirname "$0")/../integration/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
sizes=${SIZES:-1920x1080 2560x1440 3840x2160}
fps=${FPS:-240}
secs=${DURATION:-12}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3410}
bind=${BIND:-127.0.0.1}
external=${CLIENT:-}
root=$(cd "$(dirname "$0")/../.." && pwd)
results=${RESULTS:-$root/scratch/bench/max_fps.tsv}
mkdir -p "$root/scratch" "$(dirname "$results")"
if [ -n "${WORK:-}" ]; then
    work=$WORK
    mkdir -p "$work"
else
    work=$(mktemp -d "$root/scratch/max_fps.XXXXXX")
    [ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT
fi
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}

# numbers of an unoptimised build mean nothing
bt=$(sed -n 's/^CMAKE_BUILD_TYPE:STRING=//p' "$build/CMakeCache.txt" 2>/dev/null)
case "$bt" in
Release | RelWithDebInfo | MinSizeRel) ;;
*)
    echo "$build: build type \"$bt\" is not optimised (ALLOW_DEBUG=1 to measure anyway)" >&2
    [ -n "${ALLOW_DEBUG:-}" ] || exit 2
    ;;
esac
commit=$(git -C "$root" rev-parse --short HEAD 2>/dev/null || echo -)
git -C "$root" diff --quiet HEAD 2>/dev/null || commit="$commit+"
gpu=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -1 | tr ' ' '_')
[ -s "$results" ] || printf "date\tcommit\tgpu\tsize\ttarget\tclient_fps\tclient_min\tserver_out\tserver_in\tenc_p50\tenc_p95\tcap_enc_p95\tclient_lat_p95\tmbit\n" >"$results"

fail=0
printf "%-10s %6s %9s %9s %10s %9s %13s %12s %12s %7s\n" size target "client" "worst s" "server out" "in" "encode p50/95" "cap->enc p95" "->client p95" "Mbit/s"
for size in $sizes; do
    d=$work/$size
    mkdir -p "$d"
    # shellcheck disable=SC2086
    "$build/unreal-rdp" --session headless --bind "$bind" --port "$port" --fps "$fps" --refresh "$fps" \
        --no-audio ${SERVER_ARGS:-} --cert "$cert" --key "$key" --insecure-no-auth >"$d/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$d/server.log" && break; sleep 0.5; done
    display=$(grep -aoE "wayland display [^ ,]+" "$d/server.log" | cut -d' ' -f3)
    # the session's own bus: a portal of the caller's bus may hang a GTK app
    bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$d/server.log" | tail -1)
    if [ "$external" = external ]; then
        echo "waiting for a client on $bind:$port" >&2
        for _ in $(seq 1 120); do grep -q "connection from" "$d/server.log" && break; sleep 0.5; done
        : >"$d/probe.log"
        sleep 2
        DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland \
            python3 "$root/tests/bench/apps/motion.py" "$secs" >"$d/app.log" 2>&1 &
        fp=$!
        sleep "$secs"
    else
        "$probe" -s "$size" -t "$secs" 127.0.0.1:"$port" >"$d/probe.log" 2>&1 &
        cl=$!
        sleep 2
        DBUS_SESSION_BUS_ADDRESS=$bus WAYLAND_DISPLAY=$display GDK_BACKEND=wayland \
            python3 "$root/tests/bench/apps/motion.py" "$secs" >"$d/app.log" 2>&1 &
        fp=$!
        wait "$cl"
    fi
    kill "$fp" 2>/dev/null
    kill -TERM "$srv"
    wait "$srv" 2>/dev/null
    wait "$fp" 2>/dev/null

    line=$(python3 - "$d" "$size" "$fps" <<'PY'
import re, statistics, sys
d, size, target = sys.argv[1], sys.argv[2], sys.argv[3]
# client: one line a second; skip the warm-up (connect, the player starting)
per = [l for l in open(d + "/probe.log") if l.startswith("fps ")]
steady = per[4:-1] or per
cf = [float(l.split()[1]) for l in steady]
mbit = [float(l.split()[2]) for l in steady]
lat = [float(re.search(r"p95 +([0-9.]+)", l).group(1)) for l in steady]
# server: every 5 s; the ones after the warm-up
srv = [l for l in open(d + "/server.log", errors="replace") if "[stats] out" in l]
srv = [l for l in srv if " out 0.0 fps" not in l][1:] or srv
def nums(pat):
    return [float(m.group(1)) for l in srv for m in [re.search(pat, l)] if m]
out, inn = nums(r"out ([0-9.]+) fps"), nums(r"in ([0-9.]+) fps")
e50, e95 = nums(r"encode p50 ([0-9.]+)"), nums(r"encode p50 [0-9.]+ p95 ([0-9.]+)")
c95 = nums(r"capture->encoded p50 [0-9.]+ p95 ([0-9.]+)")
med = lambda v: statistics.median(v) if v else 0.0
print("\t".join([size, target, "%.1f" % med(cf), "%.1f" % (min(cf) if cf else 0), "%.1f" % med(out),
                 "%.1f" % med(inn), "%.2f" % med(e50), "%.2f" % med(e95), "%.1f" % med(c95),
                 "%.0f" % med(lat), "%.1f" % med(mbit)]))
PY
)
    IFS=$'\t' read -r s t cf cmin so si e50 e95 c95 lat mb <<<"$line"
    printf "%-10s %6s %9s %9s %10s %9s %13s %12s %12s %7s\n" "$s" "$t" "$cf" "$cmin" "$so" "$si" "$e50/$e95" "$c95" "$lat" "$mb"
    printf "%s\t%s\t%s\t%s\n" "$(date +%F_%T)" "$commit" "$gpu" "$line" >>"$results"
    if grep -aq "\[error\]" "$d/server.log"; then
        echo "FAIL: $size: errors in the server log"
        grep -a "\[error\]" "$d/server.log" | head -3
        fail=1
    fi
    if [ -n "${MIN_FPS:-}" ] && python3 -c "import sys; sys.exit(0 if float('$cf') >= float('$MIN_FPS') else 1)"; then :; elif [ -n "${MIN_FPS:-}" ]; then
        echo "FAIL: $size: $cf fps, below MIN_FPS $MIN_FPS"
        fail=1
    fi
done
echo "results: $results"
exit $fail
