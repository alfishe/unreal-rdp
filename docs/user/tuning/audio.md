# Audio: PipeWire, the server's sink, the client's queue

Sound goes: application -> PipeWire graph -> the server's sink node
`unreal-rdp-PID` -> `AudioRing` -> blocks of `--audio-block` ms over rdpsnd
-> the client's queue -> its output device. Every hop that holds sound in
bursts adds that much delay, and with A/V sync on (urdpc `--av-sync`) the
pictures wait for the sound as well.

## The PipeWire quantum

PipeWire processes the whole graph in cycles of `quantum` frames. A cycle's
sound reaches the server's sink only when the cycle is done, so the sound
comes in bursts of one quantum: 256 frames at 48 kHz are 5.3 ms, 2048 are
42.7 ms. The graph runs at the smallest `node.latency` any active node asks
for, within `clock.min-quantum`..`clock.max-quantum`, unless
`clock.force-quantum` is set, which overrides everything.

The server's sink asks for `--audio-quantum` frames (256 by default):

```
[info] sound output unreal-rdp-PID (48000 Hz, 256 frames per cycle)
```

See what the graph really does:

```sh
pw-metadata -n settings 0          # clock.force-quantum must be 0
pw-top -b -n 2                     # QUANT of the driver and the nodes, ERR = xruns
pw-cli info <id> | grep node.latency
```

A healthy state while something plays (the driver runs at the smallest
request, here an application asking 118/44100, rounded to 128):

```
S   ID  QUANT   RATE    WAIT    BUSY   W/Q   B/Q  ERR FORMAT           NAME
R   29    128  48000 178.3us   0.4us  0.07  0.00    0                  Dummy-Driver
R   57    256  48000  61.7us  13.0us  0.02  0.00    0    S16LE 2 48000  + unreal-rdp-1978944
```

`Dummy-Driver` is the graph's clock on a machine without a sound card (a
headless server): a timer, fine for this purpose.

### The forced quantum (xrdp)

xrdp's PipeWire module (package `pipewire-module-xrdp`) starts
`/usr/libexec/pipewire-module-xrdp/load_pw_modules.sh` from
`/etc/xdg/autostart/pipewire-xrdp.desktop` at every desktop login. In an
xrdp session (`XRDP_SESSION` set) it runs:

```sh
QUANTUMVAL=2048
pw-metadata -n settings 0 clock.force-quantum $QUANTUMVAL
pw-metadata -n settings 0 default.clock.force-quantum $((QUANTUMVAL * 2))
pw-metadata -n settings 0 default.clock.quantum $((QUANTUMVAL * 2))
pw-metadata -n settings 0 default.clock.min-quantum $((QUANTUMVAL * 2))
pw-metadata -n settings 0 default.clock.rate 44100
pactl set-default-sink xrdp-sink
```

PipeWire runs once per user, not per session, so this changes the graph of
every session of that user, the unreal-rdp desktop included, and it stays
until PipeWire restarts. Of these, `clock.force-quantum` is what matters:
the graph then runs 42.7 ms cycles, unreal-rdp gets sound in 43 ms bursts,
and a client's queue has to hold that much more to never run dry. Measured:
urdpc's queue sat at 100..150 ms, and with A/V sync the pictures were
~180 ms late. (The `default.clock.*` keys are not read from the settings
metadata at run time; `pactl set-default-sink` moves the default output of
the console session to `xrdp-sink`, which the unreal-rdp desktop does not
use: its applications get `PULSE_SINK`.)

The server warns when it sees it (src/audio/cycle_watch.h):

```
[warn] sound: PipeWire runs cycles of 2048 frames (42.7 ms), 256 asked for: something forces the quantum ...
[info] sound: PipeWire cycles are back to 256 frames (5.3 ms)
```

A node cannot defend itself: the global setting beats a node's own
`node.force-quantum` and `node.lock-quantum` (PipeWire 1.0
`src/pipewire/context.c`, the node's value is used only
`if (!global_force_quantum && s->force_quantum > 0 ...)`; measured too).
What does work is PipeWire's own check of the settings metadata: with
`settings.check-quantum = true`, a `clock.force-quantum` outside
`clock.min-quantum`..`clock.max-quantum` is refused
(`src/pipewire/settings.c`):

```
[I] ... invalid clock.force-quantum: 2048 not in (32-1024)
```

So the fix stays in the system's PipeWire and leaves xrdp alone: a user
configuration file, no root.

`~/.config/pipewire/pipewire.conf.d/50-low-latency.conf`:

```
# Low latency sound for remote desktops.
# check-quantum: a clock.force-quantum outside min..max (xrdp's module sets
# 2048 on every xrdp login, for the whole graph) is refused, so the graph
# keeps the short cycles its nodes ask for.
context.properties = {
    default.clock.rate          = 48000
    default.clock.allowed-rates = [ 48000 ]
    default.clock.min-quantum   = 32
    default.clock.max-quantum   = 1024
    settings.check-quantum      = true
    settings.check-rate         = true
}
```

- `max-quantum` 1024 (21 ms) is the ceiling of any cycle and the limit of
  what may be forced. xrdp's own sink asks for 2048 and gets 1024: its
  stream keeps a long buffer of its own, which is all the forcing was for.
  Lower it (512, 256) to refuse smaller forced values too, at the cost of
  more wake-ups for applications that ask for long cycles.
- `check-rate` likewise refuses a `clock.force-rate` not in
  `allowed-rates`.
- The `check-*` settings are read when PipeWire starts: restart it once
  (this interrupts all sound of the user for a moment; unreal-rdp
  connects its sink again by itself, see below):
  ```sh
  systemctl --user restart pipewire pipewire-pulse wireplumber
  ```
- Check it took: a forced value is refused and the graph keeps its cycle.
  ```sh
  pw-metadata -n settings 0 | grep max-quantum        # 1024
  pw-metadata -n settings 0 clock.force-quantum 2048  # stored, but not applied
  pw-top -b -n 3 | grep Driver                        # QUANT stays at 256 or less
  pw-metadata -n settings 0 clock.force-quantum 0
  ```

Until PipeWire has been restarted with it, undo a forced quantum by hand
(takes effect within a cycle):

```sh
pw-metadata -n settings 0 clock.force-quantum 0
```

### PipeWire restarting under the server

The sink connects again by itself when PipeWire goes away (restart,
update, crash): every second, under the same node name, so the
session's applications that reconnect find it by `PULSE_SINK` again:

```
[warn] sound output: lost PipeWire, connecting again every second
[info] sound output unreal-rdp-PID: connected again
```

`tests/test_audio_sink.cpp` kills and restarts a PipeWire daemon of its own
under a sink and checks it comes back. Applications in the session handle
it their own way: most PulseAudio clients reconnect, some need restarting.

## Rate

The sink is 48 kHz stereo S16; PipeWire resamples what applications play
(an emulator at 44.1 kHz is converted on the way, at the cost of a few
frames). A graph forced to another rate (`clock.force-rate`) resamples
everything twice: leave `clock.force-rate` at 0 and `clock.allowed-rates`
including 48000.

```sh
pw-metadata -n settings 0 | grep -E "clock.rate|allowed-rates|force-rate"
```

Persistent graph defaults, if wanted, go in
`~/.config/pipewire/pipewire.conf.d/10-clock.conf` (restart PipeWire to
apply: `systemctl --user restart pipewire pipewire-pulse wireplumber`,
which interrupts all sound of the user):

```
context.properties = {
    default.clock.rate          = 48000
    default.clock.allowed-rates = [ 48000 ]
    default.clock.quantum       = 1024
    default.clock.min-quantum   = 32
    default.clock.max-quantum   = 2048
}
```

These are defaults: nodes asking for less (the sink's 256) still get it,
and a later `clock.force-quantum` still overrides them.

## Realtime scheduling

PipeWire's data loops run SCHED_RR (RTKit). Without it, xruns (`ERR` in
`pw-top`) appear under load, and the cure people reach for is a larger
quantum, which is the delay above. Check:

```sh
systemctl is-active rtkit-daemon
ps -eLo pid,tid,cls,rtprio,comm | grep pw-data-loop    # RR 20 expected
```

## The server's switches

| Option | Default | Effect | When to change |
|---|---|---|---|
| `--audio-quantum N` | 256 (5.3 ms) | the sink's `node.latency` | 128 on an idle fast host for less delay; 512..1024 if `pw-top` shows xruns on a loaded host |
| `--audio-block MS` | 10 | sound per rdpsnd PDU | 5 on a LAN for less delay; 20 on a link with costly packets |
| `--audio-codec NAME` | opus | opus (CELT, low delay: 2.5 ms look-ahead, blocks as PCM's, 128 kbit/s) when the client takes it, else PCM; `pcm` (lossless, 1536 kbit/s), `alaw`/`mulaw` (2:1), `ima-adpcm`/`ms-adpcm` (~4:1), `aac`, `mp3` | the codec's delay is far below a video frame's encode |
| `--no-audio` | | no sink, no sound | A/B: does sound cost frame rate or delay |

## The client's queue (urdpc)

| Option | Default | Effect |
|---|---|---|
| `--audio-prebuffer MS` | 40 | cushion collected before playing, and again after running dry |
| `--audio-max MS` | 100 | more queued than this (a burst): new sound dropped until back at the cushion |
| `--audio-device-frames N` | 256 | the output's buffer (two of them are ahead of what is heard); 0 = the system's default (1024 on macOS) |
| `--audio-drc` | off | playback speed follows the queue by up to 0.5 %, against clock drift between server and client |
| `--av-sync` | off | each picture waits for its sound: adds the sound's delay (~50 ms) to the pictures |
| `--audio-latency MS` | 0 | an output delay the system does not report (Bluetooth), for `--av-sync` |

`urdpc --stats` prints `queued_ms`, `device_ms`, `dropped` and `underruns`
once a second; a steady `queued_ms` near the cushion and no new
`underruns` is the goal.

## Recommended settings

| Situation | Server | Client |
|---|---|---|
| LAN, lowest delay (default) | `--audio-quantum 256 --audio-block 10` | defaults |
| LAN, idle fast host, games | `--audio-quantum 128 --audio-block 5` | `--audio-prebuffer 20 --audio-max 60` |
| loaded host (xruns in `pw-top`) | `--audio-quantum 512` | `--audio-prebuffer 60 --audio-max 150` |
| Wi-Fi / jittery link | `--audio-block 20` | `--audio-prebuffer 80 --audio-max 200 --audio-drc` |
| slow link (< 5 Mbit/s) | defaults (opus, 128 kbit/s) | defaults |
| film watching, lip sync matters more than delay | defaults | `--av-sync` |

Always: the configuration file above (`settings.check-quantum`), so
nothing can force long cycles on the graph.
