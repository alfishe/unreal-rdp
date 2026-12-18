#!/bin/bash
# Integration test: the clipboard between the desktop and the client, both
# ways, for every kind: text (also a large one), HTML, RTF, an image, and
# files (directories, an empty file, one over several chunks).
#
# Starts unreal-rdp in headless mode on a loopback port. The desktop side
# is a second clipboard user of the compositor (apps/clip_peer.py, through
# mutter's RemoteDesktop clipboard: the headless seat has no keyboard, so
# Wayland clients cannot take the selection); the client side is
# urdpc-probe (--clip-put, --clip-get). What arrives must equal what was
# copied (images: the same pixels). Then a server with --no-clipboard: the
# client must get no clipboard channel.
#
# Needs: a GPU, gnome-shell, python3 with gi, urdpc-probe from
# unreal-rdp-client.
#
# usage: tests/integration/clipboard.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3405), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
probe=${URDPC_PROBE:-urdpc-probe}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3405}
root=$(cd "$(dirname "$0")/../.." && pwd)
apps="$root/tests/integration/apps"
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/clipboard.XXXXXX")
srv=
cleanup()
{
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

start_server()
{
    URDP_CLIP_TRACE=1 "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" --insecure-no-auth --clip-cache "$work/cache" "$@" \
        >>"$work/server.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
    bus=$(sed -n 's/.*headless gnome-shell:.* bus \(.*\)$/\1/p' "$work/server.log" | tail -1)
}

stop_server()
{
    kill -TERM "$srv"
    for _ in $(seq 1 40); do kill -0 "$srv" 2>/dev/null || break; sleep 0.5; done
    if kill -0 "$srv" 2>/dev/null; then
        echo "FAIL: server did not exit within 20 s of SIGTERM"
        kill -KILL "$srv"
        fail=1
    fi
    wait "$srv" 2>/dev/null
    srv=
}

peer()
{
    DBUS_SESSION_BUS_ADDRESS=$bus timeout 60 python3 "$apps/clip_peer.py" "$@"
}

wait_for()  # FILE TEXT SECONDS
{
    for _ in $(seq 1 $(($3 * 4))); do grep -aq "$2" "$1" && return 0; sleep 0.25; done
    return 1
}

fail=0
n=0
ok()
{
    echo "ok: $1"
}
bad()
{
    echo "FAIL: $1"
    fail=1
}

# desktop -> client: the desktop holds FILE as MIME, a client connects and
# fetches KIND to OUT
d2c()  # KIND MIME FILE OUT
{
    n=$((n + 1))
    peer put 30 "$2" "$3" >"$work/peer$n.log" 2>&1 &
    local pp=$!
    wait_for "$work/peer$n.log" ready 20 || bad "$1 desktop->client: the desktop side did not start"
    "$probe" -s 1280x720 -t 30 --clip-get "$1:$4" --clip-stop 127.0.0.1:"$port" >"$work/probe$n.log" 2>&1
    local rc=$?
    kill "$pp" 2>/dev/null
    wait "$pp" 2>/dev/null
    [ $rc -eq 0 ] || { bad "$1 desktop->client: the client got nothing (exit $rc)"; return 1; }
}

# client -> desktop: a client holds FILE as KIND, the desktop pastes MIME
# to OUT
c2d()  # KIND MIME FILE OUT
{
    n=$((n + 1))
    "$probe" -s 1280x720 -t 40 --clip-put "$1:$3" 127.0.0.1:"$port" >"$work/probe$n.log" 2>&1 &
    local cl=$!
    wait_for "$work/probe$n.log" "clip: ready" 20 || bad "$1 client->desktop: the client has no clipboard"
    sleep 1
    peer get 30 "$2" "$4" >"$work/peer$n.log" 2>&1
    local rc=$?
    kill "$cl" 2>/dev/null
    wait "$cl" 2>/dev/null
    [ $rc -eq 0 ] || { bad "$1 client->desktop: the desktop got nothing"; return 1; }
}

same()  # WHAT A B
{
    if cmp -s "$2" "$3"; then ok "$1"; else bad "$1: differs ($(stat -c %s "$2") vs $(stat -c %s "$3") bytes)"; fi
}

same_pixels()  # WHAT A B
{
    local a b
    a=$(python3 "$apps/clip_data.py" pixels "$2" 2>&1)
    b=$(python3 "$apps/clip_data.py" pixels "$3" 2>&1)
    if [ "$a" = "$b" ]; then ok "$1 ($a)"; else bad "$1: pixels differ: $a vs $b"; fi
}

# test data
d=$work/data
mkdir -p "$d/tree/sub/deeper" "$d/tree/empty dir"
printf 'h\xc3\xa9llo from the desktop \xe2\x9c\x93' >"$d/text1.txt"
printf 'from the client: \xd0\xbf\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82' >"$d/text2.txt"
python3 "$apps/clip_data.py" text "$d/big.txt" 5000000
printf '<p>A <b>bold</b> caf\xc3\xa9</p>' >"$d/a.html"
printf '<ul><li>one</li><li>two \xe2\x9c\x93</li></ul>' >"$d/b.html"
printf '{\\rtf1\\ansi{\\fonttbl\\f0 Arial;}\\f0 Hello \\b bold\\b0 .}' >"$d/a.rtf"
printf '{\\rtf1\\ansi second}' >"$d/b.rtf"
python3 "$apps/clip_data.py" png "$d/a.png" 97 61
python3 "$apps/clip_data.py" png "$d/b.png" 300 200
printf 'small' >"$d/tree/small.txt"
: >"$d/tree/sub/empty.bin"
python3 "$apps/clip_data.py" bytes "$d/tree/sub/deeper/big.bin" 3300000
printf 'beside' >"$d/beside.txt"

start_server
o=$work/out
mkdir -p "$o"

# --- text ---
d2c text "text/plain;charset=utf-8" "$d/text1.txt" "$o/text1" && same "text desktop->client" "$d/text1.txt" "$o/text1"
c2d text "text/plain;charset=utf-8" "$d/text2.txt" "$o/text2" && same "text client->desktop" "$d/text2.txt" "$o/text2"
c2d text "UTF8_STRING" "$d/text2.txt" "$o/text2b" && same "text client->desktop as UTF8_STRING" "$d/text2.txt" "$o/text2b"
d2c text "text/plain;charset=utf-8" "$d/big.txt" "$o/big1" && same "5 MB text desktop->client" "$d/big.txt" "$o/big1"
c2d text "text/plain;charset=utf-8" "$d/big.txt" "$o/big2" && same "5 MB text client->desktop" "$d/big.txt" "$o/big2"

# --- HTML ---
d2c html "text/html" "$d/a.html" "$o/a.html" && same "html desktop->client" "$d/a.html" "$o/a.html"
c2d html "text/html" "$d/b.html" "$o/b.html" && same "html client->desktop" "$d/b.html" "$o/b.html"

# --- RTF ---
d2c rtf "text/rtf" "$d/a.rtf" "$o/a.rtf" && same "rtf desktop->client" "$d/a.rtf" "$o/a.rtf"
c2d rtf "text/rtf" "$d/b.rtf" "$o/b.rtf" && same "rtf client->desktop" "$d/b.rtf" "$o/b.rtf"

# --- image ---
d2c image "image/png" "$d/a.png" "$o/a.png" && same_pixels "image desktop->client" "$d/a.png" "$o/a.png"
c2d image "image/png" "$d/b.png" "$o/b.png" && same_pixels "image client->desktop" "$d/b.png" "$o/b.png"

# --- files ---
printf 'copy\nfile://%s\nfile://%s\n' "$d/tree" "$d/beside.txt" | sed 's/ /%20/g' >"$d/copied"
if d2c files "x-special/gnome-copied-files" "$d/copied" "$o/files1"; then
    if diff -r "$d/tree" "$o/files1/tree" >/dev/null && cmp -s "$d/beside.txt" "$o/files1/beside.txt"; then
        ok "files desktop->client ($(find "$o/files1" -mindepth 1 | wc -l) entries)"
    else
        bad "files desktop->client: differ"
        diff -r "$d/tree" "$o/files1/tree" | head -5
    fi
fi
if c2d files "text/uri-list" "$d/tree,$d/beside.txt" "$o/uris"; then
    mapfile -t paths < <(tr -d '\r' <"$o/uris" | grep '^file://' | sed 's|^file://||; s/%20/ /g')
    if [ "${#paths[@]}" -eq 2 ] && [[ "${paths[0]}" == "$work/cache/"* ]] &&
        diff -r "$d/tree" "${paths[0]}" >/dev/null && cmp -s "$d/beside.txt" "${paths[1]}"; then
        ok "files client->desktop (in ${paths[0]%/*})"
        mode=$(stat -c %a "${paths[0]}/sub/deeper/big.bin")
        [ "$mode" = 600 ] && ok "received files are 0600" || bad "received file mode $mode"
    else
        bad "files client->desktop: ${paths[*]:-none}"
    fi
fi
c2d files "x-special/gnome-copied-files" "$d/beside.txt" "$o/gnome" &&
    { head -1 "$o/gnome" | grep -qx copy && ok "files client->desktop as gnome-copied-files" ||
        bad "gnome-copied-files: $(head -c 80 "$o/gnome")"; }


# --- the client empties its clipboard, then the desktop copies ---
# Giving our offer up used to be DisableClipboard + EnableClipboard; mutter
# 46 refuses the second and drops its owner-changed handler, so the
# clipboard was dead for the rest of the connection: the desktop's next
# copy never reached the client. (When our offer goes, mutter's clipboard
# manager may own a copy of its text: an announcement of its own.)
n=$((n + 1))
"$probe" -s 1280x720 -t 16 --clip-put "text:$d/text2.txt" --clip-clear-after 4 127.0.0.1:"$port" \
    >"$work/probe$n.log" 2>&1 &
pc=$!
if wait_for "$work/probe$n.log" "clip: ready" 20; then
    sleep 1
    peer get 30 "text/plain;charset=utf-8" "$o/before-clear" >"$work/peer$n.log" 2>&1 &&
        same "clear: the client's text before it empties its clipboard" "$d/text2.txt" "$o/before-clear"
    if wait_for "$work/probe$n.log" "clip: cleared" 10; then
        sleep 2
        before=$(grep -ac "clip: remote has" "$work/probe$n.log")
        peer put 8 "text/plain;charset=utf-8" "$d/text1.txt" >"$work/peer$n-put.log" 2>&1 &
        pp=$!
        got=0
        for _ in $(seq 1 24); do
            [ "$(grep -ac "clip: remote has.* text" "$work/probe$n.log")" -gt 0 ] &&
                [ "$(grep -ac "clip: remote has" "$work/probe$n.log")" -gt "$before" ] && { got=1; break; }
            sleep 0.25
        done
        kill "$pp" 2>/dev/null
        wait "$pp" 2>/dev/null
        [ "$got" -eq 1 ] && ok "clear: the desktop's copy after the client emptied its clipboard reached it" ||
            bad "clear: the desktop's copy after the client emptied its clipboard never reached it"
    else
        bad "clear: the client did not empty its clipboard"
    fi
else
    bad "clear: the client has no clipboard"
fi
wait "$pc" 2>/dev/null

stop_server
left=$(find "$work/cache" -mindepth 1 2>/dev/null | wc -l)
[ "$left" -eq 0 ] && ok "cache directory empty after the server" || bad "$left entries left in the cache directory"

# --- off ---
start_server --no-clipboard
"$probe" -s 1280x720 -t 4 127.0.0.1:"$port" >"$work/probe-off.log" 2>&1
grep -aq "clip: ready" "$work/probe-off.log" && bad "--no-clipboard: the client got a clipboard" ||
    ok "--no-clipboard: no clipboard channel"
stop_server

if grep -aq "\[error\]" "$work/server.log"; then
    bad "errors in the server log"
    grep -a "\[error\]" "$work/server.log" | head -5
fi
if grep -aq "FATAL\|ERROR: AddressSanitizer\|runtime error" "$work/server.log"; then
    bad "the server crashed or a sanitizer reported"
    grep -a -A5 "FATAL\|ERROR: AddressSanitizer\|runtime error" "$work/server.log" | head -20
fi
# ThreadSanitizer (a TSan build): races whose access is in our code. GLib
# and FreeRDP are not instrumented, so their own locking is invisible and
# they report races among themselves; an access is ours when the first
# frame past the sanitizer's interceptors ("<null> (unreal-rdp+...)") is
# in our sources.
races=$(awk '/WARNING: ThreadSanitizer/ {inrep = 1; sect = 0; next}
             inrep && /^  (Write|Read|Atomic|Previous)/ {sect++; looking = 1; next}
             inrep && /^  (Location|Mutex|Thread)/ {looking = 0; next}
             inrep && looking && /^    #/ {
                 if ($0 ~ /<null> \(unreal-rdp\+/) next
                 looking = 0
                 if ($0 ~ /\/src\/unreal-rdp\/src\//) print
             }
             /^SUMMARY: ThreadSanitizer/ {inrep = 0}' "$work/server.log" | sort | uniq -c)
if [ -n "$races" ]; then
    bad "data races in our code"
    echo "$races" | head -10
fi
tsan=$(grep -ac "WARNING: ThreadSanitizer" "$work/server.log")
[ "$tsan" -gt 0 ] && echo "note: $tsan ThreadSanitizer report(s), none with an access in our code"
# LeakSanitizer (an ASan build): leaks with a frame of ours. The NVIDIA
# driver's own (from an unloaded module: "<unknown module>", tsearch) are
# not ours to fix.
ours=$(awk '/^(Direct|Indirect) leak/ {block = $0; mine = 0; next}
            block != "" && /^    #/ { if ($0 ~ /unreal-rdp\/src\/|urdp::/) mine = 1; next }
            block != "" { if (mine) print block; block = "" }
            END { if (block != "" && mine) print block }' "$work/server.log")
if [ -n "$ours" ]; then
    bad "memory leaks in our code"
    echo "$ours" | head -5
fi
if [ $fail -ne 0 ]; then
    echo "work directory: $work (kept)"
    KEEP=1
    exit 1
fi
echo PASS
