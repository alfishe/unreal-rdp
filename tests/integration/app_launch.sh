#!/bin/bash
# Integration test: applications start in the headless session.
#
# - D-Bus activated services (gnome-terminal-server) must see the
#   compositor: the private session bus gets WAYLAND_DISPLAY and DISPLAY.
#   Activation must succeed and the terminal server must stay up.
# - The secret service and the portal start on the session's bus at once
#   (no wait for the bus timeout); the secret service is the user's keyring
#   (session/bus_forward.h). Needs a keyring on the server's own session bus.
# - The document portal of the session's bus is the user's, with its files
#   at XDG_RUNTIME_DIR/doc (one of the session's own cannot mount there and
#   exits): a file added through it shows there.
#
# A client is connected first: without a stream the headless shell has no
# monitor and clients do not get a usable display.
#
# Needs: gnome-shell, gnome-terminal, gdbus, python3-gi, xdg-document-portal,
# Xvfb, xfreerdp with H.264.
# usage: tests/integration/app_launch.sh BUILD_DIR
# env:   XFREERDP (xfreerdp3), TLS_CERT, TLS_KEY (default:
#        ~/.config/unreal-rdp/tls.{crt,key}), PORT (3401), XDISPLAY (:79)
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=${1:?usage: $0 BUILD_DIR}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3401}
xd=${XDISPLAY:-:79}
client=${XFREERDP:-xfreerdp3}
work=$(mktemp -d)
srv=
xv=
cl=
cleanup()
{
    [ -n "$cl" ] && kill "$cl" 2>/dev/null
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "$xv" ] && kill "$xv" 2>/dev/null
    rm -rf "$work"
}
trap cleanup EXIT

"$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
line=$(grep "headless gnome-shell:" "$work/server.log")
bus=$(sed -n 's/.* bus \(.*\)$/\1/p' <<<"$line")
Xvfb "$xd" -screen 0 1344x832x24 >/dev/null 2>&1 &
xv=$!
sleep 1
DISPLAY=$xd timeout 120 "$client" /v:127.0.0.1:"$port" /cert:ignore /u:test /p:test \
    /size:1280x768 /gfx:AVC420 /log-level:WARN >"$work/client.log" 2>&1 &
cl=$!
sleep 5
echo "bus: $bus"
fail=0

# The terminal server exits with status 10 if it cannot open a display.
if timeout 30 gdbus call --address "$bus" --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.StartServiceByName org.gnome.Terminal 0 >/dev/null 2>&1; then
    echo "ok: org.gnome.Terminal activated"
else
    echo "FAIL: org.gnome.Terminal could not be activated"
    fail=1
fi

sleep 2
if timeout 5 gdbus call --address "$bus" --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.NameHasOwner org.gnome.Terminal | grep -q true; then
    echo "ok: terminal server is running"
else
    echo "FAIL: terminal server exited"
    grep -iE "terminal|display" "$work/server.log" | grep -v dbus-daemon | tail -5
    fail=1
fi

# The portal (GTK and SDL applications ask it for settings at start) needs
# the secret service of the session's bus. Regression: gnome-keyring
# activated on the session's bus handed the work to the user's daemon of
# another bus and left, so every activation waited for the bus timeout
# (25 s) and the first application of a session started that much later.
t0=$(date +%s%N)
if timeout 30 gdbus call --address "$bus" --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.StartServiceByName org.freedesktop.secrets 0 >/dev/null 2>&1; then
    echo "ok: org.freedesktop.secrets activated in $(( ($(date +%s%N) - t0) / 1000000 )) ms"
    # it is the user's keyring (served from the server's own bus): its collections
    if timeout 10 gdbus call --address "$bus" --dest org.freedesktop.secrets --object-path /org/freedesktop/secrets \
        --method org.freedesktop.DBus.Properties.Get org.freedesktop.Secret.Service Collections 2>&1 |
        grep -q "/org/freedesktop/secrets/collection/"; then
        echo "ok: the secret service lists its collections"
    else
        echo "FAIL: the secret service lists no collections"
        fail=1
    fi
else
    echo "FAIL: org.freedesktop.secrets not activated ($(( ($(date +%s%N) - t0) / 1000000 )) ms)"
    fail=1
fi
t0=$(date +%s%N)
if timeout 30 gdbus call --address "$bus" --dest org.freedesktop.portal.Desktop \
    --object-path /org/freedesktop/portal/desktop --method org.freedesktop.portal.Settings.Read \
    org.freedesktop.appearance color-scheme >/dev/null 2>&1; then
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))
    if [ "$ms" -gt 5000 ]; then
        echo "FAIL: the portal answered after $ms ms (at most 5000)"
        fail=1
    else
        echo "ok: the portal answered in $ms ms"
    fi
else
    echo "FAIL: the portal did not answer"
    fail=1
fi

# The document portal: sandboxed applications (snaps) get their files from
# XDG_RUNTIME_DIR/doc, which the user's portal holds. Regression: the
# session's bus activated a portal of its own, which could not mount there
# and exited at every call (NoReply).
doc_file=$(mktemp "${TMPDIR:-/tmp}/urdp-doc-XXXXXX")
echo urdp >"$doc_file"
if out=$(timeout 30 python3 - "$bus" "$doc_file" 2>&1 <<'PY'
import os, sys
from gi.repository import Gio, GLib
bus = Gio.DBusConnection.new_for_address_sync(
    sys.argv[1], Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION)
name, path, iface = 'org.freedesktop.portal.Documents', '/org/freedesktop/portal/documents', 'org.freedesktop.portal.Documents'
mount = bytes(bus.call_sync(name, path, iface, 'GetMountPoint', None, None, 0, 10000, None)[0]).rstrip(b'\0').decode()
want = os.path.join(os.environ['XDG_RUNTIME_DIR'], 'doc')
if mount != want:
    sys.exit('mount point %s, want %s' % (mount, want))
fds = Gio.UnixFDList.new()
h = fds.append(os.open(sys.argv[2], os.O_RDONLY | os.O_PATH))
doc = bus.call_with_unix_fd_list_sync(name, path, iface, 'Add', GLib.Variant('(hbb)', (h, False, False)),
                                      None, 0, 10000, fds, None)[0][0]
shown = os.path.join(mount, doc, os.path.basename(sys.argv[2]))
ok = open(shown).read() == 'urdp\n'
bus.call_sync(name, path, iface, 'Delete', GLib.Variant('(s)', (doc,)), None, 0, 10000, None)
sys.exit(0 if ok else 'not shown at ' + shown)
PY
); then
    echo "ok: the document portal is the user's ($XDG_RUNTIME_DIR/doc)"
else
    echo "FAIL: the document portal: $(tail -1 <<<"$out")"
    fail=1
fi
rm -f "$doc_file"

[ $fail -eq 0 ] && echo PASS
exit $fail
