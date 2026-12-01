# judder: is motion smooth, and where does it stop being so

A test application for the session under test, and a tool that reads what came
out of it from the pictures themselves. It answers, with numbers and not by
eye: is the content drawn evenly, what did the client receive, what did the
screen show at every refresh.

## Parts

| File | What |
|---|---|
| `judder.cpp` | the application: SDL3 + Vulkan (FIFO present), one picture per swap |
| `qr4l.h` | the QR encoder it uses (one shape: version 4-L, byte mode, 78 bytes) |
| `qr_check.py` | checks `qr4l.h`: 500 random texts, read back by ZXing |
| `judder_screen.py` | reads a recording (and the client's frame log) |
| `host_sample.py` | on the server host: which processes got CPU every 50 ms, to see what a stall coincides with |

Build: with the server (`cmake --build build --target judder`), where Vulkan and
SDL3 development files are. Python: `numpy`, `zxingcpp`, `ffmpeg` on the path.

## The picture

A white block crossing a dark band (SPEED px/s), yellow bars every 120 px
(SPEED / 2), 60 cells with one lit per frame drawn, and top right a QR code:

```
f=<app frame> t=<drawn at, CLOCK_MONOTONIC us> x=<block left> o=<bar offset> s=<speed> <w>x<h> fps=<app fps>
```

Positions are computed from `t`, so a recorded picture says exactly what it
shows and when it was drawn. Rectangles are `vkCmdClearAttachments` in one
render pass: no shaders, nothing of its own that could be slow.

## Use

```
judder SECONDS [SPEED [LOG]]    in the session under test (WAYLAND_DISPLAY of it); SPEED 960
                                LOG: every frame drawn (loop start, drawn, submitted, presented, us)
```

It keeps itself full screen (the size is checked against the display twice a
second: a client reconnecting replaces the session's monitor and the window comes
back shrunk). A hidden window gets no frames from the compositor; the program
still handles events and stops on time. Run only one at a time: a second one
covers the first.

Record on the client and read:

```
URDPC_FRAME_LOG=run.log urdpc --dump-h264 run.h264 ...     # writes run.h264 and run.h264.ids
python3 judder_screen.py run.h264 run.log
```

- `stream:` the pictures as they came: the content time between one picture and
  the next (ideal 16.7 ms at 60 pictures a second), app frames skipped between
  them (the app draws faster than the server sends). Unevenness here is the
  server's side: it is in the video before the client does anything.
- `screen:` each present's screen time (`presentedTime`) with the content time
  of the picture it showed. A jerk is a refresh that kept the old picture
  (held) or a new picture whose content moved more than 3 ms more or less than
  the refresh (uneven).

The dump holds the first surface band only (the server encodes a desktop in
bands); the QR code and the moving things are placed to be in it.

## Finding a stall's origin

Give `judder` a LOG file: a gap between frames drawn, with the time spent inside
`presented - submitted`, means the compositor or the GPU held the application,
not the application itself. All logs use CLOCK_MONOTONIC on the server host (this
one, the server's frame log, `host_sample.py`, `journalctl -o short-monotonic`),
and the QR code carries the same clock into the video.

## Notes

- Compare runs of the same length (the first 5 s are left out), one after the
  other, with nothing else changing; note the load of both machines.
- The server's compositor frame limit (`--keep-rate-limit`) changes how the app
  is paced: with it the app runs at about the monitor's rate, without at several
  hundred frames a second and the server picks the newest at its send times.
- `judder.py` in `tests/bench/apps` is the older GTK version of the picture, with
  no stamp.
