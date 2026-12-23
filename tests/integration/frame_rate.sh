#!/bin/bash
# Integration test: the client gets the frame rate asked for (--fps), no
# fewer and no more, when the desktop draws faster than that.
#
# Regression: mutter's ScreenCast limit dropped every frame that came a
# little sooner than 1/fps after the previous one; with the usual jitter a
# 120 Hz desktop arrived at 95..105 fps (capture/rate_lift.h,
# pipeline/frame_pacer.h). Runs tests/bench/max_fps.sh at one size and
# checks the client's median frame rate is within 5 % below the rate and
# not above it. CONTROL=1 also runs it with --keep-rate-limit, where it must
# fall short, to show the test sees the problem.
#
# The test app reports how fast it draws itself. On a busy host it draws
# fewer frames than the rate (a desktop at 95..116 fps at load 110), and then
# the client gets fewer for that reason alone: such a run tells nothing. It
# is repeated (ATTEMPTS, 3) unless the app kept up in every 2 s of it; when
# it never did, the test ends with SKIP and the app's rate, not with a
# verdict on the server.
#
# Needs what tests/bench/max_fps.sh needs.
#
# usage: tests/integration/frame_rate.sh BUILD_DIR
# env:   SIZE (2560x1440), FPS (120), URDPC_PROBE, TLS_CERT, TLS_KEY, PORT
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
size=${SIZE:-2560x1440}
fps=${FPS:-120}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/frame_rate.XXXXXX")
trap 'rm -rf "$work"' EXIT
low=$(awk -v f="$fps" 'BEGIN { print f * 0.95 }')
high=$(awk -v f="$fps" 'BEGIN { print f * 1.02 }')
attempts=${ATTEMPTS:-3}

# SERVER_ARGS...: prints the client's median frames per second and the
# test app's own rate in its slowest 2 s (after its first report, the
# warm-up): a host busy for a moment costs the client frames too
run() {
    rm -rf "$work/run"
    SIZES=$size FPS=$fps RESULTS=$work/results WORK=$work/run SERVER_ARGS="$*" \
        "$root/tests/bench/max_fps.sh" "$build" >/dev/null 2>&1
    local got app
    got=$(awk -F'\t' 'NR > 1 { v = $6 } END { print v }' "$work/results" 2>/dev/null)
    app=$(sed -n 's/^motion: \([0-9.]*\) fps$/\1/p' "$work/run/$size/app.log" 2>/dev/null | tail -n +2 | sort -n | head -1)
    echo "${got:--} ${app:-0}"  # "-": no result
}

# true if the app drew at least the lower bound: the run can tell
kept_up() { awk -v a="$1" -v l="$low" 'BEGIN { exit !(a >= l) }'; }

fail=0
verdict=
for i in $(seq 1 "$attempts"); do
    read -r got app <<<"$(run)"
    echo "$size at $fps Hz: client $got fps, the app drew at least $app fps"
    kept_up "$app" || continue
    if [ "$got" = - ]; then
        verdict="FAIL: no result"
    elif awk -v g="$got" -v l="$low" 'BEGIN { exit !(g < l) }'; then
        verdict="FAIL: $got fps, fewer than $low"
    elif awk -v g="$got" -v h="$high" 'BEGIN { exit !(g > h) }'; then
        verdict="FAIL: $got fps, more than the ceiling ($high)"
    else
        verdict=ok
    fi
    break
done
if [ -z "$verdict" ]; then
    echo "SKIP: the app itself drew fewer than $low fps in $attempts runs (the host is too busy): no verdict"
    exit 0
fi
[ "$verdict" = ok ] || { echo "$verdict"; fail=1; }

if [ -n "${CONTROL:-}" ]; then
    ctl=
    for i in $(seq 1 "$attempts"); do
        read -r c app <<<"$(run --keep-rate-limit)"
        echo "control (--keep-rate-limit): client $c fps, the app drew at least $app fps"
        kept_up "$app" && { ctl=$c; break; }
    done
    if [ -z "$ctl" ]; then
        echo "SKIP: control: the app never kept up in $attempts runs (the host is too busy): no verdict"
    elif awk -v g="$ctl" -v l="$low" 'BEGIN { exit !(g >= l) }'; then
        echo "FAIL: control: $ctl fps without the fix, the test does not show the problem"
        fail=1
    fi
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
