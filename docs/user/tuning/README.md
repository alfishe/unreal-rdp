# Tuning a Linux host for unreal-rdp

What on the Linux side changes the timing, the A/V sync and the reliability
of a remote desktop session, what was changed while measuring it, and what
to set for which conditions. Each page has the reasons, the commands to see
the current state, and config snippets.

| Page | Covers |
|---|---|
| [audio.md](audio.md) | PipeWire quantum and rate, the forced quantum from xrdp, the sink's latency, block size, codecs, the client's queue |
| [video.md](video.md) | frame rate (`--fps`, mutter's limit), reading buffers (`--settle`), NVENC, colors, GPU clocks, other encoders on the GPU |
| [input.md](input.md) | key repeat (the compositor's, not the client's), pointer, held keys at disconnect |
| [system.md](system.md) | network, CPU and GPU power states, idle/lock/sleep, load from other sessions, what to watch in the logs |

## The latency budget

The goal: what the user sees is late by the video encoder and the network,
nothing else. Measured on a LAN, GTX 980 Ti, 4K desktop, Apple M-series
client (urdpc), with the settings recommended here:

| Stage | Time | Where it shows |
|---|---|---|
| compositor frame to encoded | 11.5 ms p50 (encode 7.3) | server `[stats] capture->encoded`, `encode` |
| network | 3.8 ms | server `[stats] rtt ... net` |
| decoding | 4.6 ms | urdpc `--stats` `decode_ms` |
| decoded to on screen | < 1 ms | urdpc `--stats` `end_to_screen_avg_ms`, server `[qoe] end->screen` |
| **total** | **~20 ms** | |
| sound: client queue + output | ~40 ms + ~10 ms | urdpc `--stats` `queued_ms`, `device_ms` |

Before the fixes described here the picture was ~180 ms late: the client
showed each picture with its sound (A/V sync on by default), and the sound
was ~150 ms late because PipeWire had been forced to 43 ms cycles (see
[audio.md](audio.md#the-forced-quantum-xrdp)) and the client kept
whatever a burst queued. Now pictures do not wait for sound unless asked
(`urdpc --av-sync`), the client drops a burst back to its 40 ms cushion,
PipeWire refuses forced long cycles (`settings.check-quantum`), and the
server warns when the graph's cycles are longer than it asked anyway.

## Quick check of a host

```sh
# sound graph: cycles not forced longer than unreal-rdp's 256 frames
pw-metadata -n settings 0 | grep -E "force-quantum|force-rate"
pw-top -b -n 2 | grep -E "QUANT|unreal-rdp"
# the server's own view
grep -aE "\[stats\]|\[qoe\]|sound: PipeWire" server.log | tail -5
# GPU: nobody else encoding, clocks up
nvidia-smi --query-gpu=pstate,clocks.gr,utilization.gpu,encoder.stats.sessionCount --format=csv
```

## What was changed while measuring (and why)

| Change | Why | Lasting? |
|---|---|---|
| `pw-metadata -n settings 0 clock.force-quantum 0` | xrdp's module had forced 2048-frame (43 ms) cycles on the user's PipeWire; sound came in 43 ms bursts | until PipeWire restarts with the file below |
| `~/.config/pipewire/pipewire.conf.d/50-low-latency.conf` with `settings.check-quantum = true`, `max-quantum` 1024 | PipeWire then refuses a forced quantum above 1024 (xrdp's 2048), xrdp itself unchanged | yes, from the next PipeWire start ([audio.md](audio.md#the-forced-quantum-xrdp)) |
| server: the sound sink connects again after PipeWire restarts | it used to stay silent until the server was restarted | in the server |
| urdpc: A/V sync off by default (`--av-sync` turns it on) | showing pictures with the sound adds the sound's delay to every picture | in the client |
| urdpc: queue over `--audio-max` (100 ms) is dropped back to the cushion (40 ms) | a burst used to stay queued (up to 300 ms) for the rest of the session | in the client |
| urdpc: output buffer 256 frames (`--audio-device-frames`) | SDL's default on macOS, 1024 frames, keeps ~43 ms in the device | in the client |
| server: warns `sound: PipeWire runs cycles of N frames` | the forced quantum was found only by measuring | in the server |
| H.264 VUI: BT.709 full range (`--h264-color`) | clients decode untagged streams as full range; NVENC's default looked washed out | in the server, [video.md](video.md#colors) |
