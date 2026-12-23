#!/bin/bash
# Integration test: a new headless desktop opens on the desktop, never on the
# shell's overview.
#
# A shell opens the overview with its startup animation and keeps it if it
# can grab the input at the animation's end. A headless shell draws nothing
# before the first client's virtual monitor, so the animation runs then, with
# the server's virtual input devices there: the overview stays (3 runs in 4).
# The server closes an overview that is open in the first seconds after the
# desktop's first virtual monitor (SessionManager). Checks that:
#   - the client, connecting 16 s after the server started (a desktop that
#     waited for its first client), gets the desktop: an overview opened 3 s
#     after the connect (as the startup animation keeps it) is closed within
#     2 s and stays closed
#   - an overview opened after that window (the user's) stays open
# CONTROL=1 also runs the first check with URDP_AB_STARTUP_OVERVIEW=1 (the
# server leaves it alone), where it must fail.
#
# Needs: a GPU, gnome-shell, gdbus and urdpc-probe from unreal-rdp-client.
#
# usage: tests/integration/startup_overview.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3417), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3417}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/startup_overview.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

fail=0
bad() {
    echo "FAIL: $*"
    fail=1
}

# overview BUS [true|false]: prints the overview's state, or sets it
overview() {
    if [ $# -eq 2 ]; then
        timeout 2 gdbus call --address "$1" -d org.gnome.Shell -o /org/gnome/Shell \
            -m org.freedesktop.DBus.Properties.Set org.gnome.Shell OverviewActive "<$2>" >/dev/null 2>&1
        return
    fi
    timeout 2 gdbus call --address "$1" -d org.gnome.Shell -o /org/gnome/Shell \
        -m org.freedesktop.DBus.Properties.Get org.gnome.Shell OverviewActive 2>/dev/null |
        grep -oE 'true|false'
}

# holds BUS STATE TENTHS: the overview is STATE for TENTHS reads 0.1 s apart
# (what was read goes to $seen)
seen=
holds() {
    local v
    for _ in $(seq 1 "$3"); do
        v=$(overview "$1")
        seen="$seen ${v:-none}"
        [ "$v" = "$2" ] || return 1
        sleep 0.1
    done
}

# start NAME DELAY [ENV...]: one server, its client after DELAY s; sets bus
# and t0 (the connect, s since the epoch)
srv=
cl=
start() {
    local name=$1 delay=$2
    shift 2
    env "$@" "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth >"$work/$name-server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/$name-server.log" && break; sleep 0.5; done
    local display shell
    display=$(grep -aoE "wayland display [^ ,]+" "$work/$name-server.log" | head -1 | cut -d' ' -f3)
    shell=$(session_shell "$display")
    bus=$([ -n "$shell" ] && tr '\0' '\n' <"/proc/$shell/environ" | sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p')
    for _ in $(seq 1 100); do
        [ -n "$bus" ] && [ -n "$(overview "$bus")" ] && break
        sleep 0.1
    done
    sleep "$delay"
    t0=$(date +%s)
    "$probe" -s 1280x720 -t 40 127.0.0.1:"$port" >"$work/$name-probe.log" 2>&1 &
    cl=$!
    [ -n "$bus" ] && [ -n "$(overview "$bus")" ] && kill -0 "$cl" 2>/dev/null
}
stop() {
    kill -TERM "$cl" "$srv" 2>/dev/null
    wait "$cl" 2>/dev/null
    wait "$srv" 2>/dev/null
}

# startup NAME DELAY [ENV...]: the overview, opened 3 s after the connect, is
# closed by the server: 0 when it was
startup() {
    local name=$1
    if ! start "$@"; then
        echo "FAIL: $name: the shell did not answer"
        cat "$work/$name-server.log"
        stop
        return 2
    fi
    sleep 3
    overview "$bus" true
    seen=
    local closed=1 v
    for _ in $(seq 1 20); do
        v=$(overview "$bus")
        seen="$seen ${v:-none}"
        [ "$v" = false ] && closed=0 && break
        sleep 0.1
    done
    if [ $closed -eq 0 ] && ! holds "$bus" false 10; then
        closed=1
    fi
    [ $closed -eq 0 ] || echo "$name: the overview read every 0.1 s:$seen"
    return $closed
}

startup main 16
r=$?
[ $r -eq 2 ] && exit 1
[ $r -eq 0 ] || bad "the overview open 3 s after the first connect stays open"
grep -q "closing the overview the shell opened at its start" "$work/main-server.log" ||
    bad "the server did not log closing the overview"
# after the window: the user's overview stays
sleep $((t0 + 12 - $(date +%s)))
overview "$bus" true
holds "$bus" true 20 || bad "the overview the user opened after the start was closed"
stop
grep -a "\[error\]" "$work/main-server.log" && bad "errors in the server log"

if [ -n "${CONTROL:-}" ]; then
    startup control 0 URDP_AB_STARTUP_OVERVIEW=1
    r=$?
    stop
    [ $r -eq 0 ] && bad "control: the overview was closed with URDP_AB_STARTUP_OVERVIEW=1"
    [ $r -eq 1 ] && echo "control: the overview stays open without the server's check (as it must)"
fi

[ $fail -eq 0 ] && echo PASS
exit $fail
