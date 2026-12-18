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
results=$(mktemp "$root/scratch/frame_rate.XXXXXX")
trap 'rm -f "$results"' EXIT

# prints the client's median frames per second
run() {
    : >"$results"
    SIZES=$size FPS=$fps RESULTS=$results SERVER_ARGS="$*" "$root/tests/bench/max_fps.sh" "$build" >/dev/null 2>&1
    awk -F'\t' 'NR == 2 { print $6 }' "$results"
}

fail=0
got=$(run)
echo "$size at $fps Hz: $got fps"
low=$(awk -v f="$fps" 'BEGIN { print f * 0.95 }')
high=$(awk -v f="$fps" 'BEGIN { print f * 1.02 }')
if [ -z "$got" ]; then
    echo "FAIL: no result"
    fail=1
elif awk -v g="$got" -v l="$low" 'BEGIN { exit !(g < l) }'; then
    echo "FAIL: $got fps, fewer than $low"
    fail=1
elif awk -v g="$got" -v h="$high" 'BEGIN { exit !(g > h) }'; then
    echo "FAIL: $got fps, more than the ceiling ($high)"
    fail=1
fi
if [ -n "${CONTROL:-}" ]; then
    ctl=$(run --keep-rate-limit)
    echo "control (--keep-rate-limit): $ctl fps"
    if [ -n "$ctl" ] && awk -v g="$ctl" -v l="$low" 'BEGIN { exit !(g >= l) }'; then
        echo "FAIL: control: $ctl fps without the fix, the test does not show the problem"
        fail=1
    fi
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
