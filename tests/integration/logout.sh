#!/bin/bash
# Integration test: Log Out in the headless desktop.
#
# Starts unreal-rdp in headless mode and connects a client. Then calls
# org.gnome.SessionManager on the desktop's bus as gnome-shell does: first
# Logout(0), which must open the shell's end session dialog; then
# Logout(1), no confirmation. Checks that:
#   - the client is disconnected with the reason "logged off by the user"
#     (Set Error Info PDU, ERRINFO_LOGOFF_BY_USER 0x0000000c)
#   - everything of the old desktop session goes away
#   - the server starts a new desktop, and a new connection shows it
#
# Needs: an NVIDIA GPU, gnome-shell, gdbus and urdpc-probe from
# unreal-rdp-client.
#
# usage: tests/integration/logout.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3412), KEEP=1 keeps the work directory
set -u
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3412}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/logout.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

fail=0
bad() {
    echo "FAIL: $*"
    fail=1
}
# the gnome-shell serving wayland display $1
shell_of() {
    for p in $(pgrep -x gnome-shell); do
        tr '\0' ' ' <"/proc/$p/cmdline" | grep -qE -- "--wayland-display=$1( |\$)" && echo "$p"
    done | head -1
}

"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
display=$(grep -aoE "wayland display [^ ,]+" "$work/server.log" | head -1 | cut -d' ' -f3)
shell=$(shell_of "$display")
if [ -z "$shell" ]; then
    echo "FAIL: server did not start"
    cat "$work/server.log"
    kill -KILL "$srv" 2>/dev/null
    exit 1
fi
sid=$(ps -o sid= -p "$shell" | tr -d ' ')
bus=$(tr '\0' '\n' <"/proc/$shell/environ" | sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p')

"$probe" -v -s 1280x720 -t 60 127.0.0.1:"$port" >"$work/probe1.log" 2>&1 &
cl=$!
sleep 6
logout() {
    gdbus call --address "$bus" --dest org.gnome.SessionManager --object-path /org/gnome/SessionManager \
        --method org.gnome.SessionManager.Logout "$1" >/dev/null
}

# asks the user first: the shell's dialog opens
logout 0 || bad "Logout(0) failed"
sleep 2
grep -q "asking the user to confirm" "$work/server.log" || bad "Logout(0) did not ask"
grep -q "end session dialog:" "$work/server.log" && bad "the shell's end session dialog did not open"
grep -q "starting a new desktop" "$work/server.log" && bad "logged out without confirmation"

logout 1 || bad "Logout(1) failed"
for _ in $(seq 1 40); do kill -0 "$cl" 2>/dev/null || break; sleep 0.5; done
if kill -0 "$cl" 2>/dev/null; then
    bad "the client is still connected after the log out"
    kill "$cl"
fi
wait "$cl" 2>/dev/null
grep -q "error info 0x0000000c" "$work/probe1.log" || bad "the client was not told it was logged off"

left=
for _ in $(seq 1 30); do
    left=$(ps -o pid=,stat=,cmd= -s "$sid" | grep -v " Z")
    [ -z "$left" ] && break
    sleep 0.5
done
[ -n "$left" ] && bad "the old desktop session is still running: $left"

for _ in $(seq 1 60); do
    display2=$(grep -aoE "wayland display [^ ,]+" "$work/server.log" | sed -n 2p | cut -d' ' -f3)
    [ -n "$display2" ] && [ -n "$(shell_of "$display2")" ] && break
    sleep 0.5
done
if [ -z "${display2:-}" ] || [ "$display2" = "$display" ]; then
    bad "no new desktop"
else
    "$probe" -s 1280x720 -t 6 127.0.0.1:"$port" >"$work/probe2.log" 2>&1 || bad "no frames from the new desktop"
    grep -q "^total: 0 frames" "$work/probe2.log" && bad "no frames from the new desktop"
fi

kill -TERM "$srv"
wait "$srv" 2>/dev/null
grep -a "\[error\]" "$work/server.log" && bad "errors in the server log"
if [ $fail -ne 0 ]; then
    echo "--- server log"
    grep -avE "^libmutter|GLib|DING" "$work/server.log" | tail -30
    echo "--- client"
    tail -5 "$work/probe1.log"
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
