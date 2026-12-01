#!/usr/bin/env python3
# Test application for judging smooth motion by eye: things that move at a
# constant speed in screen pixels per second, placed by the frame clock's
# time (not by counting frames), so any unevenness between drawing and the
# client's screen (frames dropped, shown twice, or shown at uneven
# intervals) shows as a hitch or a doubled edge.
#   - a bright block crossing a dark band at SPEED px/s (like a UFO test)
#   - vertical bars scrolling at SPEED / 2 px/s
#   - a row of 60 cells, one lit per frame drawn: a skipped cell or two lit
#     at once on a screenshot is a frame missing or shown twice
#   - the frame rate drawn, top left (printed every 2 s too)
#
# usage: judder.py SECONDS [SPEED]   (SPEED: px/s, 960)
import sys

import gi

gi.require_version("Gdk", "4.0")
gi.require_version("Gtk", "4.0")
gi.require_version("Graphene", "1.0")
from gi.repository import Gdk, Gio, GLib, Graphene, Gtk  # noqa: E402

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 10.0
speed = float(sys.argv[2]) if len(sys.argv) > 2 else 960.0
CELLS = 60


def rgba(r, g, b):
    c = Gdk.RGBA()
    c.red, c.green, c.blue, c.alpha = r, g, b, 1.0
    return c


class Judder(Gtk.Widget):
    def __init__(self):
        super().__init__()
        self.n = 0
        self.t_start = None
        self.t = 0.0
        self.fps = 0.0
        self.add_tick_callback(self.tick)

    def tick(self, widget, clock):
        now = clock.get_frame_time()
        if self.t_start is None:
            self.t_start, self.t0, self.n0 = now, now, 0
        self.n += 1
        self.t = (now - self.t_start) / 1e6
        if now - self.t0 >= 2_000_000:
            self.fps = (self.n - self.n0) * 1e6 / (now - self.t0)
            print("judder: %.1f fps" % self.fps, flush=True)
            self.t0, self.n0 = now, self.n
        self.queue_draw()
        return GLib.SOURCE_CONTINUE

    def do_size_allocate(self, width, height, baseline):
        # the size, to tell a full screen window from one that lost it
        # (a monitor replaced on reconnecting)
        print("judder: size %dx%d" % (width, height), flush=True)

    def do_snapshot(self, snap):
        w, h = self.get_width(), self.get_height()
        if w <= 0 or h <= 0:
            return
        snap.append_color(rgba(0.12, 0.12, 0.12), Graphene.Rect().init(0, 0, w, h))
        # the block on a dark band
        band_y, band_h = h * 0.15, h * 0.25
        snap.append_color(rgba(0.02, 0.02, 0.02), Graphene.Rect().init(0, band_y, w, band_h))
        bs = band_h * 0.6
        x = (self.t * speed) % (w + bs) - bs
        snap.append_color(rgba(1, 1, 1), Graphene.Rect().init(x, band_y + (band_h - bs) / 2, bs, bs))
        # scrolling bars
        bars_y, bars_h = h * 0.45, h * 0.3
        period = 120.0
        off = (self.t * speed / 2) % period
        k = -1
        while k * period < w + period:
            bx = k * period + off
            snap.append_color(rgba(0.85, 0.75, 0.2), Graphene.Rect().init(bx, bars_y, period / 3, bars_h))
            k += 1
        # one cell lit per frame drawn
        cw = w / CELLS
        cy, ch = h * 0.82, h * 0.08
        lit = self.n % CELLS
        for i in range(CELLS):
            v = 1.0 if i == lit else 0.25 if i % 10 == 0 else 0.15
            snap.append_color(rgba(v, v if i != lit else 0.2, v if i != lit else 0.2),
                              Graphene.Rect().init(i * cw + 1, cy, cw - 2, ch))
        # the frame rate as bars of 10 fps (no text rendering needed)
        for i in range(int(self.fps // 10)):
            snap.append_color(rgba(0.3, 0.8, 0.3), Graphene.Rect().init(10 + i * 14, 10, 10, 30))


def activate(app):
    win = Gtk.ApplicationWindow(application=app, title="judder")
    win.set_child(Judder())
    win.fullscreen()
    win.present()
    GLib.timeout_add(int(seconds * 1000), app.quit)


app = Gtk.Application(application_id="org.unrealrdp.bench.judder", flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", activate)
app.run([])
