# unreal-rdp user documentation

| Page | Covers |
|---|---|
| [install-ubuntu-24.04.md](install-ubuntu-24.04.md) | Installing the server side on Ubuntu 24.04 LTS: unreal-rdp, optionally mutter-rt, and the client |
| [install-ubuntu-26.04.md](install-ubuntu-26.04.md) | The same on Ubuntu 26.04 LTS (GNOME 50): mutter-rt and gnome-shell-rt as packages, the udev rule for two-GPU machines |
| [running.md](running.md) | First setup (certificate, PAM, packages), starting the server for daily use, connecting, stopping, what to do after a crash |
| [options.md](options.md) | Every command line option, environment variable and file the server uses, and what a connection gets from the client's side |
| [tuning/](tuning/README.md) | Host settings that change latency, A/V sync and reliability: PipeWire, GPU, encoder, key repeat, power, network, and what to watch in the logs |

## How a connection works

1. The client connects over TCP and TLS, using the certificate given with
   `--cert` / `--key`.
2. It sends the user name and password. The server checks them through PAM
   (service `unreal-rdp`). Only the user the server runs as may log in.
3. The desktop:
   - `--session console` (the default) mirrors the GNOME session on the
     physical monitor (`--connector` picks the monitor).
   - `--session headless` starts a private headless GNOME Shell at the
     client's window size, running the user's desktop session. When the
     client's window changes size, the desktop follows (display control).
     Log Out in the desktop ends the session, and the next connection gets
     a new one.
4. Video goes over the graphics pipeline as H.264: AVC444v2 if the client
   supports graphics pipeline 10.x, else AVC420. Sound goes as the format
   the client takes that comes closest to `--audio-codec`. The clipboard
   is shared both ways.
5. Every 5 s the log has lines with the frame rate, encoding time,
   bitrate, round trips and the client's own timings (`[stats]`, `[flow]`,
   `[qoe]`).

The server does not have quality presets of its own. What a connection
gets depends on what the client offers (AVC444, sound formats, refresh
rate). The server balances the bitrate itself.
