#!/usr/bin/env python3
# Test application for tests/bench/max_fps.sh: a full screen picture that
# changes everywhere on every display refresh, drawn on the GPU (GTK 4 render
# nodes), so it keeps up with any refresh rate at any size. A gradient sweeps
# the whole screen and a grid of tiles changes colour each frame: every
# frame differs from the last one everywhere, like video.
#
# usage: motion.py SECONDS
import math
import sys

import gi

gi.require_version("Gdk", "4.0")
gi.require_version("Gtk", "4.0")
gi.require_version("Graphene", "1.0")
gi.require_version("Gsk", "4.0")
from gi.repository import Gdk, Gio, GLib, Graphene, Gsk, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 10.0
TILES_X, TILES_Y = 16, 9


def rgba(r, g, b):
    c = Gdk.RGBA()
    c.red, c.green, c.blue, c.alpha = r, g, b, 1.0
    return c


class Motion(Gtk.Widget):
    def __init__(self):
        super().__init__()
        self.n = 0
        self.add_tick_callback(self.tick)

    def tick(self, widget, clock):
        # how fast the content itself runs, to tell its limit from the
        # server's: frames per second, every 2 s
        now = clock.get_frame_time()
        if self.n == 0:
            self.t0, self.n0 = now, 0
        self.n += 1
        if now - self.t0 >= 2_000_000:
            print("motion: %.1f fps" % ((self.n - self.n0) * 1e6 / (now - self.t0)), flush=True)
            self.t0, self.n0 = now, self.n
        self.queue_draw()
        return GLib.SOURCE_CONTINUE

    def do_snapshot(self, snap):
        w, h = self.get_width(), self.get_height()
        t = self.n
        # a gradient sweeping across the screen, its colours turning
        stops = []
        for i in range(4):
            s = Gsk.ColorStop()
            s.offset = i / 3
            a = t * 0.05 + i * 2.1
            s.color = rgba(0.5 + 0.5 * math.sin(a), 0.5 + 0.5 * math.sin(a + 2.1), 0.5 + 0.5 * math.sin(a + 4.2))
            stops.append(s)
        x = (t * 7) % max(w, 1)
        rect = Graphene.Rect().init(0, 0, w, h)
        snap.append_linear_gradient(rect, Graphene.Point().init(x - w, 0), Graphene.Point().init(x + w, h), stops)
        # tiles of changing colour and size over it
        tw, th = w / TILES_X, h / TILES_Y
        for j in range(TILES_Y):
            for i in range(TILES_X):
                k = (i * 7 + j * 13 + t) % 64
                if k > 40:
                    continue
                v = ((i * 31 + j * 17 + t * 5) % 255) / 255
                inset = (k % 8) * tw / 20
                snap.append_color(rgba(v, 1 - v, (k * 4 % 255) / 255),
                                  Graphene.Rect().init(i * tw + inset, j * th + inset, tw - 2 * inset, th - 2 * inset))


def activate(app):
    win = Gtk.ApplicationWindow(application=app, title="motion")
    win.set_child(Motion())
    win.fullscreen()
    win.present()
    GLib.timeout_add(int(seconds * 1000), app.quit)


app = Gtk.Application(application_id="org.unrealrdp.bench.motion", flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", activate)
app.run([])
