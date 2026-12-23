#!/bin/bash
# Runs the integration tests (tests/integration/*.sh) one after another, a
# port of its own each, under a timeout, and prints a line per test: its
# exit status, how long it took, the load average when it started and its
# FAIL lines (SKIP and its reason for a test that could not run here).
# Logs go to LOG_DIR/NAME.log. Exit status 1 if any failed.
#
# Each test starts its own headless server; run on the test host, not
# where a desktop session of yours runs on the same ports. The tests are
# timing sensitive: a heavily loaded host (look at the load column) makes
# frame and sound tests fail; rerun those alone before blaming the code.
#
# usage: tools/verification/integration/run_all.sh BUILD_DIR [NAME...]
#        (NAME: a test's name, e.g. app_launch; default: all of them)
# env:   URDPC_PROBE  the client most tests use (default: urdpc-probe on
#                     PATH; unreal-rdp-client's build/urdpc-probe)
#        PORT_BASE    the first port (3431); test i gets PORT_BASE + i
#        TIMEOUT      seconds per test (900)
#        LOG_DIR      (scratch/integration)
set -u
build=$(cd "${1:?usage: $0 BUILD_DIR [NAME...]}" && pwd)
shift
root=$(cd "$(dirname "$0")/../../.." && pwd)
logs=${LOG_DIR:-$root/scratch/integration}
port=${PORT_BASE:-3431}
limit=${TIMEOUT:-900}
mkdir -p "$logs"

names=("$@")
if [ ${#names[@]} -eq 0 ]; then
    for t in "$root"/tests/integration/*.sh; do
        names+=("$(basename "$t" .sh)")
    done
fi

failed=0
for n in "${names[@]}"; do
    t=$root/tests/integration/$n.sh
    if [ ! -f "$t" ]; then
        echo "$n: no such test"
        failed=1
        continue
    fi
    load=$(cut -d' ' -f1 /proc/loadavg)
    start=$(date +%s)
    PORT=$port timeout "$limit" bash "$t" "$build" >"$logs/$n.log" 2>&1
    rc=$?
    took=$(($(date +%s) - start))
    if [ $rc -eq 0 ] && grep -aq '^SKIP' "$logs/$n.log"; then
        # passed nothing: it could not run here (missing tool, busy host)
        res="SKIP $(grep -aE '^SKIP' "$logs/$n.log" | head -1 | cut -c7-126)"
    elif [ $rc -eq 0 ]; then
        res=PASS
    elif [ $rc -eq 124 ]; then
        res="TIMEOUT after ${limit}s"
    else
        res="FAIL $(grep -aE '^FAIL' "$logs/$n.log" | head -3 | cut -c1-120 | tr '\n' ';')"
    fi
    [ $rc -eq 0 ] || failed=1
    printf '%-18s %4ss load %6s  %s\n' "$n" "$took" "$load" "$res"
    port=$((port + 1))
done
echo "logs: $logs"
exit $failed
