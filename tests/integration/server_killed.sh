#!/bin/bash
# Integration test: the headless desktop must not outlive the server.
#
# Starts unreal-rdp in headless mode twice. The first time it is stopped
# with SIGTERM, the second time killed with SIGKILL (no chance to clean up).
# Both times everything in the desktop session (gnome-shell, the session bus
# and what they started, also daemons in their own process group like
# ibus-daemon) must go away. A leftover shell keeps a desktop, its
# applications and its GPU memory alive with nobody to reach them.
#
# Needs: an NVIDIA GPU and gnome-shell.
#
# usage: tests/integration/server_killed.sh BUILD_DIR
# env:   TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3415)
set -u
build=${1:?usage: $0 BUILD_DIR}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3415}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/server_killed.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

fail=0
for sig in TERM KILL; do
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth >"$work/server-$sig.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/server-$sig.log" && break; sleep 0.5; done
    display=$(grep -aoE "wayland display [^ ,]+" "$work/server-$sig.log" | cut -d' ' -f3)
    if [ -z "$display" ]; then
        echo "FAIL: server did not start"
        cat "$work/server-$sig.log"
        kill -KILL "$srv" 2>/dev/null
        exit 1
    fi
    shell=$(for p in $(pgrep -x gnome-shell); do
        tr '\0' ' ' <"/proc/$p/cmdline" | grep -qE -- "--wayland-display=$display( |\$)" && echo "$p"
    done | head -1)
    sid=$(ps -o sid= -p "$shell" | tr -d ' ')
    sleep 3  # let the session start its daemons
    echo "SIG$sig: server $srv, display $display, session $sid with $(pgrep -s "$sid" | wc -l) processes"

    kill -"$sig" "$srv"
    wait "$srv" 2>/dev/null
    left=
    for _ in $(seq 1 30); do
        left=$(ps -o pid=,stat=,cmd= -s "$sid" | grep -v " Z")
        [ -z "$left" ] && break
        sleep 0.5
    done
    if [ -n "$left" ]; then
        echo "FAIL: the session is still running 15 s after SIG$sig to the server:"
        echo "$left"
        pkill -KILL -s "$sid"
        fail=1
    fi
done
[ $fail -eq 0 ] && echo PASS
exit $fail
