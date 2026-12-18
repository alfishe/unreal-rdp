#!/bin/bash
# Integration test: a reconnecting client must get the same desktop.
#
# Starts unreal-rdp in headless mode on a loopback port, connects a client
# three times in a row and, while the third is connected, asks the headless
# compositor for its monitors: there must be exactly one, and there must
# never have been two at a time. The server must also shut down cleanly. A
# connection that leaves its virtual monitor behind gives the next client a
# second, empty monitor beside it, while the panel and the windows stay on
# the first one.
# The three connections ask for the same desktop (size and refresh): the
# virtual monitor is made once and taken over by each next connection
# (apps redraw when it goes and comes back). A fourth at another size gets
# a monitor of its own size in its place. A sixth replaces the fifth while
# that one is connected: the fifth is told the reason.
#
# Needs: a GPU, gnome-shell, gdbus and urdpc-probe from
# unreal-rdp-client.
#
# usage: tests/integration/reconnect.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3414)
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3414}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/reconnect.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done

for i in 1 2; do
    "$probe" -s 1280x720 -t 3 127.0.0.1:"$port" >"$work/client$i.log" 2>&1
done
# the third stays connected while the compositor is asked
"$probe" -s 1280x720 -t 8 127.0.0.1:"$port" >"$work/client3.log" 2>&1 &
cl=$!
sleep 4

bus=$(grep -aoE "bus unix:path=[^ ]+" "$work/server.log" | tail -1 | cut -c5-)
state=$(DBUS_SESSION_BUS_ADDRESS=$bus gdbus call --session -d org.gnome.Mutter.DisplayConfig \
    -o /org/gnome/Mutter/DisplayConfig -m org.gnome.Mutter.DisplayConfig.GetCurrentState)
wait "$cl"
# another size: a monitor of that size instead of the kept one
"$probe" -s 1920x1080 -t 3 127.0.0.1:"$port" >"$work/client4.log" 2>&1
# a connection that another one replaces is told so (a client that connects
# again by itself after a loss must not take the session back)
"$probe" -s 1920x1080 -t 12 127.0.0.1:"$port" >"$work/client5.log" 2>&1 &
replaced=$!
sleep 4
"$probe" -s 1920x1080 -t 3 127.0.0.1:"$port" >"$work/client6.log" 2>&1
wait "$replaced"
kill -TERM "$srv"
for _ in $(seq 1 40); do kill -0 "$srv" 2>/dev/null || break; sleep 0.5; done
fail=0
if kill -0 "$srv" 2>/dev/null; then
    echo "FAIL: server did not exit within 20 s of SIGTERM (stuck tearing a session down)"
    kill -KILL "$srv"
    fail=1
fi
wait "$srv" 2>/dev/null

# every monitor appears as ('Meta-N', vendor, product, serial)
monitors=$(grep -oE "\(\('Meta-[0-9]+'" <<<"$state" | sort -u | wc -l)
echo "virtual monitors after 3 connections: $monitors"
if [ "$monitors" -ne 1 ]; then
    echo "FAIL: expected 1"
    fail=1
fi
# a split desktop (mutter-rt) has two mutters, and each logs every monitor
mutters=1
grep -aq "mutter-rt: UI process started" "$work/server.log" && mutters=2
# a new connection takes the place of the old one: never two at a time
most=$(awk '/Added virtual monitor/ {n++; if (n > m) m = n} /Removed virtual monitor/ {n--} END {print m + 0}' \
    "$work/server.log")
most=$(((most + mutters - 1) / mutters))
echo "most virtual monitors at once: $most"
if [ "$most" -ne 1 ]; then
    echo "FAIL: a connection's monitor came up beside the previous one"
    fail=1
fi
# made once for the three alike, again for the fourth to the sixth
added=$(($(grep -ac "Added virtual monitor" "$work/server.log") / mutters))
taken=$(grep -ac "taken over from the previous connection" "$work/server.log")
echo "virtual monitors made: $added, taken over: $taken"
if [ "$added" -ne 2 ] || [ "$taken" -ne 4 ]; then
    echo "FAIL: want 2 made (the first connection, the fourth at another size) and 4 taken over"
    fail=1
fi
if ! grep -aq "1920x1080" "$work/client4.log" || grep -aq "surface [0-9]*: 1280x720" "$work/client4.log"; then
    echo "FAIL: the fourth connection did not get a 1920x1080 desktop"
    grep -aE "surface|desktop" "$work/client4.log" | head -5
    fail=1
fi
if ! grep -aq "error info 0x00000005" "$work/client5.log"; then
    echo "FAIL: the replaced connection was not told why"
    tail -5 "$work/client5.log"
    fail=1
fi
for i in 1 2 3 4 5 6; do
    grep -aq "surface [0-9]*:" "$work/client$i.log" || { echo "FAIL: connection $i got no surface"; fail=1; }
done
if grep -aq "\[error\]" "$work/server.log"; then
    echo "FAIL: errors in the server log"
    fail=1
fi
if grep -aq "recurse > 0" "$work/server.log"; then
    echo "FAIL: PipeWire thread loop lock imbalance"
    fail=1
fi
if [ $fail -ne 0 ]; then
    grep -aE "virtual monitor|closed|recurse|\[error\]" "$work/server.log"
    exit 1
fi
echo PASS
