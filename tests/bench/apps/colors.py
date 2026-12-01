#!/usr/bin/env python3
# Test application for checking the colors of the stream end to end: eight
# full height bars of known colors over the whole screen, still. A client's
# snapshot of it (urdpc --script snapshot=FILE.bmp) must show the same RGB
# at each bar's centre, give or take the encoder's loss; a stream in the
# wrong range shows black as grey and every color paler.
#
# usage: colors.py SECONDS
import sys

import gi

gi.require_version("Gdk", "4.0")
gi.require_version("Gtk", "4.0")
gi.require_version("Graphene", "1.0")
from gi.repository import Gdk, Gio, GLib, Graphene, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 10.0
# the bars, left to right (tests/test_nvenc_color.cpp has the same)
COLORS = ["000000", "ffffff", "cacaca", "777777", "00fbfe", "ff0000", "00ff00", "0000ff"]


def rgba(hex_):
    c = Gdk.RGBA()
    c.red, c.green, c.blue = (int(hex_[i:i + 2], 16) / 255 for i in (0, 2, 4))
    c.alpha = 1.0
    return c


class Bars(Gtk.Widget):
    def do_snapshot(self, snap):
        w, h = self.get_width(), self.get_height()
        bw = w / len(COLORS)
        for i, c in enumerate(COLORS):
            snap.append_color(rgba(c), Graphene.Rect().init(i * bw, 0, bw + 1, h))


def activate(app):
    win = Gtk.ApplicationWindow(application=app, title="colors")
    win.set_child(Bars())
    win.fullscreen()
    win.present()
    GLib.timeout_add(int(seconds * 1000), app.quit)


# not unique: one still running (another session's) would otherwise take
# the activation and this one exit without a window
app = Gtk.Application(application_id="org.unrealrdp.bench.colors", flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", activate)
app.run([])
