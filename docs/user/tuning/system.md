# System: network, power, load, and what to watch

## Network

The session is one TCP connection (FreeRDP's transport). What helps:

- **Wired, not Wi-Fi, on both ends.** Wi-Fi power saving and channel scans
  hold packets for tens of ms; the server's `[qoe]` line shows it as
  `one-way delay over best`, and audio as client underruns.
- **Queue discipline.** `fq_codel` (Ubuntu's default) or `fq` keeps a bulk
  transfer on the same link from adding queueing delay to the session:
  ```sh
  sysctl net.core.default_qdisc          # fq_codel
  tc qdisc show dev <iface>
  ```
- **Bitrate.** A 4K desktop at `--qp 23` takes about 1 Mbit/s when mostly
  still (an emulator window at 20 fps measured 1.0 Mbit/s) and many times
  that with full-screen motion; sound (opus by default) adds 128 kbit/s, PCM 1.5 Mbit/s (`--audio-codec`,
  [audio.md](audio.md)). The `[stats]` line has the bitrate.

Flow control (frames in flight limited by the round trip) keeps a slow link
from queueing frames: the client gets the newest picture, at a lower frame
rate, rather than old ones late.

## Power and idle

A desktop session that locks, blanks or suspends breaks the remote session
or stops the stream. For the user the server runs as:

```sh
gsettings set org.gnome.desktop.session idle-delay 0                        # no blanking
gsettings set org.gnome.desktop.screensaver lock-enabled false              # no lock
gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-ac-type 'nothing'
```

and for the machine (root), so it does not suspend while nobody is at its
console:

```sh
sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target
```

CPU frequency: the `schedutil` / `powersave` governors ramp up within
milliseconds and did not show in the frame latency measured here; a host
with deep C-states and nothing else to do may show a few ms of jitter in
`encode p95`, which `performance` removes at the cost of power.

```sh
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
```

## Load from other sessions

The server shares the machine: other desktops, other encoders, builds.
What shows up where:

| Load | Symptom | Where |
|---|---|---|
| another NVENC user | `encode p95` 15..20 ms instead of ~8 | `[stats]` |
| GPU 3D load | `capture->encoded` and `in` fps drop | `[stats]` |
| CPU overload (load average far above the core count) | late sound cycles, xruns, jittery frames | `pw-top` ERR, `[stats]` p95 |
| xrdp login of the same user | sound in 43 ms bursts | `[warn] sound: PipeWire runs cycles of 2048 frames` ([audio.md](audio.md#the-forced-quantum-xrdp)) |

## What to watch

Server log, every 5 s:

```sh
grep -aE "\[stats\]|\[flow\]|\[qoe\]" server.log | tail -6
grep -aE "warn|error" server.log | tail
```

Client (urdpc `--stats`, once a second):

```
stats fps 19 rate 965 kbit/s decode_ms 4.62 errors 0 desktop 3840x2020 window 3840x2020 textures 47/5
stats frames shown 19 start_to_end_ms 4.8 end_to_screen_avg_ms 0.8 end_to_screen_max_ms 1 qoe on
stats audio blocks 5130 queued_ms 41 device_ms 10 dropped 9 underruns 1 ratio 1.0000 av_late_avg_ms 0.0 av_late_max_ms 0
```

Healthy: `end_to_screen_avg_ms` a few ms (much more means the pictures
wait for something: `--av-sync`, or the display), `queued_ms` near the
cushion (40), `underruns` and `dropped` not growing.
