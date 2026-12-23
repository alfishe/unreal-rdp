#!/usr/bin/env python3
# Test application for tests/integration/window_flicker.sh: a solid red
# window that changes its size and closes, then opens again, over and over.
#
# usage: resizer.py SECONDS [auto|drag]
#   auto  the window resizes itself for about 2 s, then closes
#   drag  a left button press in the window starts an interactive resize from
#         the bottom right corner (the compositor's resize, as when the user
#         drags the corner); the window closes 2 s after the press
# The window is 60 % of the monitor, so wherever it is placed it covers the
# middle of the screen, where the test presses the button.
import sys

import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, GLib, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 12.0
mode = sys.argv[2] if len(sys.argv) > 2 else "auto"
css = Gtk.CssProvider()
css.load_from_data(b"window { background-color: #ff0000; }")
Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), css,
                                         Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
area = Gdk.Display.get_default().get_monitor(0).get_geometry()
base_w, base_h = int(area.width * 0.6), int(area.height * 0.6)

state = {"win": None, "tick": 0}


def close_window():
    if state["win"] is not None:
        state["win"].destroy()  # close animation
        state["win"] = None
        state["tick"] = 0
    return False


def on_press(w, ev):
    if ev.button == 1:
        w.begin_resize_drag(Gdk.WindowEdge.SOUTH_EAST, ev.button, int(ev.x_root), int(ev.y_root), ev.time)
        # the compositor has the pointer during the drag, the release does
        # not come here
        GLib.timeout_add(2000, close_window)
    return True


def open_window():
    w = Gtk.Window(title="resizer")
    w.set_default_size(base_w, base_h)
    if mode == "drag":
        w.add_events(Gdk.EventMask.BUTTON_PRESS_MASK)
        w.connect("button-press-event", on_press)
        # the sizes the compositor gives it while the corner is dragged
        w.connect("configure-event", lambda w, e: print("size", e.width, e.height, flush=True) and False)
    w.show_all()
    state["win"] = w
    state["tick"] = 0


def step():
    w = state["win"]
    t = state["tick"]
    state["tick"] = t + 1
    if w is None:
        if t >= 15:  # let the close animation finish
            open_window()
        return True
    if mode == "drag":
        return True
    if t < 60:  # about 2 s of resizing
        # grow, then jump back: going back the way it came would show the
        # same size two frames apart, which looks like a flicker to the test
        k = t % 30
        w.resize(base_w // 2 + 20 * k, base_h // 2 + 12 * k)
        return True
    close_window()
    return True


GLib.timeout_add(33, step)
GLib.timeout_add(int(seconds * 1000), Gtk.main_quit)
open_window()
Gtk.main()
