#!/usr/bin/env python3
# Test application for tests/integration/cursor_trails.sh: a full screen
# window of one colour (#336699) with the busy cursor ("wait", animated in
# the usual cursor themes) over it.
#
# usage: busy.py SECONDS
import sys

import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, GLib, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 10.0
css = Gtk.CssProvider()
css.load_from_data(b"window { background-color: #336699; }")
Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), css,
                                         Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
win = Gtk.Window(title="busy")
win.connect("realize", lambda w: w.get_window().set_cursor(
    Gdk.Cursor.new_from_name(w.get_display(), "wait")))
win.connect("destroy", Gtk.main_quit)
win.fullscreen()
win.show_all()
GLib.timeout_add(int(seconds * 1000), Gtk.main_quit)
Gtk.main()
