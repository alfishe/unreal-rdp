#!/usr/bin/env python3
# Test helper for tests/integration/clipboard.sh: a second clipboard user
# of the compositor, through its own mutter RemoteDesktop session (as an
# application would through Wayland, which needs a keyboard focus the
# headless seat cannot give).
#
#   clip_peer.py put SECONDS MIME FILE   offer FILE as MIME, answer pastes
#                                        for SECONDS
#   clip_peer.py get SECONDS MIME OUT    wait (up to SECONDS) until the
#                                        clipboard has MIME, read it to OUT
#
# The bus: DBUS_SESSION_BUS_ADDRESS. Prints "ready" once the clipboard is
# enabled (put: offered), "served N" per paste answered; exits 0 on
# success, 1 on failure.
import os
import sys
import time

from gi.repository import Gio, GLib

RD = "org.gnome.Mutter.RemoteDesktop"
RD_PATH = "/org/gnome/Mutter/RemoteDesktop"
SESSION = "org.gnome.Mutter.RemoteDesktop.Session"


def call(bus, path, method, args=None, fds=None, reply=None):
    return bus.call_with_unix_fd_list_sync(RD, path, SESSION, method, args,
                                           GLib.VariantType(reply) if reply else None,
                                           Gio.DBusCallFlags.NONE, 10000, fds, None)


def main():
    mode, seconds, mime, path = sys.argv[1], float(sys.argv[2]), sys.argv[3], sys.argv[4]
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    session = bus.call_sync(RD, RD_PATH, RD, "CreateSession", None, GLib.VariantType("(o)"),
                            Gio.DBusCallFlags.NONE, 10000, None).unpack()[0]
    loop = GLib.MainLoop()
    state = {"ok": False, "served": 0, "mimes": []}

    def on_signal(_bus, _sender, _path, _iface, name, params, _data):
        if name == "SelectionTransfer":
            want, serial = params.unpack()
            ret, fds = call(bus, session, "SelectionWrite", GLib.Variant("(u)", (serial,)), reply="(h)")
            fd = fds.get(ret.unpack()[0])
            os.set_blocking(fd, True)
            ok = want == mime
            if ok:
                with open(path, "rb") as f:
                    data = f.read()
                with os.fdopen(fd, "wb") as out:
                    out.write(data)
            else:
                os.close(fd)
            call(bus, session, "SelectionWriteDone", GLib.Variant("(ub)", (serial, ok)))
            if ok:
                state["served"] += 1
                print("served", state["served"], flush=True)
        elif name == "SelectionOwnerChanged":
            opts = params.unpack()[0]
            if not opts.get("session-is-owner", False):
                state["mimes"] = list(opts.get("mime-types", []))
                if mode == "get" and mime in state["mimes"]:
                    loop.quit()

    bus.signal_subscribe(None, SESSION, None, session, None, Gio.DBusSignalFlags.NONE, on_signal, None)
    call(bus, session, "Start")
    call(bus, session, "EnableClipboard", GLib.Variant("(a{sv})", ({},)))
    if mode == "put":
        call(bus, session, "SetSelection",
             GLib.Variant("(a{sv})", ({"mime-types": GLib.Variant("as", [mime])},)))
        print("ready", flush=True)
        GLib.timeout_add(int(seconds * 1000), loop.quit)
        loop.run()
        state["ok"] = state["served"] > 0
    else:
        print("ready", flush=True)
        GLib.timeout_add(int(seconds * 1000), loop.quit)
        deadline = time.monotonic() + seconds
        # the owner may have offered it before we came: try at once too
        while time.monotonic() < deadline and not state["ok"]:
            try:
                ret, fds = call(bus, session, "SelectionRead", GLib.Variant("(s)", (mime,)), reply="(h)")
                fd = fds.get(ret.unpack()[0])
                os.set_blocking(fd, True)  # mutter's pipe may come non-blocking
                chunks = []
                with os.fdopen(fd, "rb") as f:
                    while True:
                        b = f.read(65536)
                        if not b:
                            break
                        chunks.append(b)
                with open(path, "wb") as out:
                    out.write(b"".join(chunks))
                state["ok"] = True
            except GLib.Error as e:
                if "No selection owner" not in e.message and "mime type" not in e.message:
                    print("read:", e.message, file=sys.stderr, flush=True)
                state["mimes"] = []
                # wait for an owner with the type
                ctx = loop.get_context()
                until = time.monotonic() + 0.5
                while time.monotonic() < until and mime not in state["mimes"]:
                    ctx.iteration(False)
                    time.sleep(0.01)
    try:
        call(bus, session, "Stop")
    except GLib.Error:
        pass
    sys.exit(0 if state["ok"] else 1)


main()
