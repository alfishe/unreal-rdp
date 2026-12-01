#!/usr/bin/env python3
# Test application for the input to screen round trip: full screen, black
# while no key is down, white while one is (a mouse button too). A client
# that presses a key and waits for the picture to turn white measures what
# a user feels: input over the network, the compositor, the application,
# capture, encoding, the network back, decoding and presenting
# (urdpc --script 2:latency=40).
#
# pointer mode: white while the pointer is in the right half, black in the
# left; a client moving the pointer across the middle in a stream of moves,
# as a drag does, measures whether moves queue up on the way
# (urdpc --script 2:latency-move=40).
#
# usage: react.py SECONDS [keys|pointer]
import sys

import gi

gi.require_version("Gdk", "4.0")
gi.require_version("Gtk", "4.0")
gi.require_version("Graphene", "1.0")
from gi.repository import Gdk, Gio, GLib, Graphene, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
pointer_mode = len(sys.argv) > 2 and sys.argv[2] == "pointer"


def rgba(v):
    c = Gdk.RGBA()
    c.red = c.green = c.blue = v
    c.alpha = 1.0
    return c


class Flash(Gtk.Widget):
    def __init__(self):
        super().__init__()
        self.down = 0
        self.set_focusable(True)
        keys = Gtk.EventControllerKey()
        keys.connect("key-pressed", self.on_press)
        keys.connect("key-released", self.on_release)
        self.add_controller(keys)
        click = Gtk.GestureClick(button=0)
        click.connect("pressed", lambda *a: self.on_press())
        click.connect("released", lambda *a: self.on_release())
        self.add_controller(click)
        self.right = False
        if pointer_mode:
            motion = Gtk.EventControllerMotion()
            motion.connect("motion", self.on_motion)
            self.add_controller(motion)

    def on_motion(self, ctl, x, y):
        right = x >= self.get_width() / 2
        if right != self.right:
            self.right = right
            self.queue_draw()

    def on_press(self, *args):
        if pointer_mode:
            return False
        self.down += 1
        self.queue_draw()
        return True

    def on_release(self, *args):
        self.down = max(0, self.down - 1)
        self.queue_draw()
        return True

    def do_snapshot(self, snap):
        lit = self.right if pointer_mode else self.down
        snap.append_color(rgba(1.0 if lit else 0.0),
                          Graphene.Rect().init(0, 0, self.get_width(), self.get_height()))


def activate(app):
    win = Gtk.ApplicationWindow(application=app, title="react")
    flash = Flash()
    win.set_child(flash)
    win.fullscreen()
    win.present()
    flash.grab_focus()
    GLib.timeout_add(int(seconds * 1000), app.quit)


app = Gtk.Application(application_id="org.unrealrdp.bench.react", flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", activate)
app.run([])
