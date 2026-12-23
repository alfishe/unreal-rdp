# unreal-rdp

**A fast RDP server for GNOME on Wayland: 4K at up to 144 fps, about 20 ms
from the server's compositor to your screen on a LAN, full 4:4:4 colour,
and sound in step with the picture. Connect with the RDP client you
already have.**

Remote desktops on Linux usually feel remote: scrolling stutters, video
drops frames, coloured text blurs, and the sound drifts away from the
picture. unreal-rdp is built to feel like a local monitor. It serves your
real GNOME session, or a private session for each connection, over
standard RDP: mstsc, Windows App (Windows, macOS, iOS, Android) and FreeRDP
connect without plugins. The companion client
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) gets the
most out of it.

Status: v0.1.0, first public release, in daily use. Video, input, password
login (PAM), sound, resizing and the clipboard work. NLA (CredSSP) comes
next: the login runs over TLS, as with xrdp.

## What you get

| | Why it matters | How |
|---|---|---|
| **~20 ms from the compositor to your screen** (4K, LAN) | Typing, dragging and scrolling feel local. The delay is the encoder and the network, nothing else. | The picture never leaves the GPU: the compositor's buffer goes straight into NVENC. Flow control sends the newest frame only, so no queue builds up on a slow link. |
| **4K at 132 fps, 1440p and 1080p at 141 fps** on a 2015 GPU (GTX 980 Ti) | High-refresh displays get every frame. | Each frame is split into bands encoded in parallel on both NVENC engines. |
| **Every frame the desktop draws reaches you** | Stock mutter caps screen casting and drops frames that come a little early: up to 17 % of them at 4K and 120 Hz. unreal-rdp delivers 98-99 %. | The server lifts mutter's cap in its sessions and paces frames itself, at your display's rate. |
| **Full colour (4:4:4)** | Coloured text, syntax highlighting, thin lines and UI edges stay sharp, where 4:2:0 smears them: chroma PSNR 38.6 dB against 14.7 dB. | AVC444v2, the full colour mode of standard RDP, decoded by mstsc, FreeRDP and urdpc. |
| **Your display's refresh rate on the server** | A 120 Hz or 144 Hz display gets a 120 Hz or 144 Hz desktop, and frames arrive just before it refreshes: even motion. | Two optional extensions used by urdpc: the refresh rate on every platform, the frame timing in the macOS client. Other clients never ask for them and connect as usual. |
| **Sound in step with the picture** | No lip-sync drift, no bursts, no delay that grows over hours. | 10 ms blocks stamped with the moment they played, as frames are stamped with the moment they were drawn. The server warns when another program forces PipeWire into long cycles. |
| **A desktop per connection** | Connect from a laptop and get a desktop sized to its window, not the office monitor's 4K squeezed down. Resize the window, and the desktop follows. Log in with your Linux password. | `--session headless` starts a private GNOME Shell per connection, running your normal desktop session. `--session console` mirrors the physical monitor instead. |
| **Correct colour, in every decoder** | No washed-out greys, no green blocks or broken frames in VideoToolbox, FFmpeg, OpenH264 or Windows' decoder. | The stream is tagged BT.709 full range, as RDP clients decode it. The server adds the MMCO 4 marker that NVENC leaves out of AVC444 streams. |
| **Works without NVIDIA** | Any machine can serve: a many-core CPU still serves 4K at 60 fps. | x264 or OpenH264, loaded at run time. |

## Benchmarks

GTX 980 Ti (Maxwell, 2015), a full-screen animation that changes every
pixel on every refresh: the worst case, real desktops change far less.
Reproduce with `tests/bench/max_fps.sh` (client on the same host, so
without the network).

| Desktop | Monitor | Frames received / s (worst second) | Encode p50 | Capture to client p95 | Bitrate |
|---|---|---|---|---|---|
| 1920x1080 | 144 Hz | 141 (127) | 3.3 ms | 16 ms | 31 Mbit/s |
| 2560x1440 | 144 Hz | 141 (131) | 3.9 ms | 17 ms | 37 Mbit/s |
| 3840x2160 | 144 Hz | 132 (123) | 7.5 ms | 22 ms | 75 Mbit/s |

Frames delivered from a 120 Hz monitor:

| | 1920x1080 | 2560x1440 | 3840x2160 |
|---|---|---|---|
| unreal-rdp pacing | 119 | 119 | 118 |
| mutter's stock cap (`--keep-rate-limit`) | 112 | 101 | 99 |

**End to end on a LAN** (4K, GTX 980 Ti, urdpc on an Apple M-series Mac):

| Stage | Time |
|---|---|
| compositor frame to encoded picture | 11.5 ms (encode 7.3 ms) |
| network | 3.8 ms |
| decoding on the client | 4.6 ms |
| decoded to on screen | < 1 ms |
| **total** | **~20 ms** |

Every stage shows in the server's log every 5 s, the client's part
included (QoE acknowledgements): check your own setup the same way.

**Full colour costs little:** AVC444v2 at 1080p60 encodes in 4.7..4.9 ms,
against 3.2 ms for 4:2:0.

**CPU only** (x264, 4K, 44-core Xeon E5-2696 v4 under other load): 59 fps
for 60 fps content. As fast as possible: 118..133 fps on about 13 cores,
138 fps with four bands.

## Compared with other options

| | unreal-rdp | gnome-remote-desktop | xrdp | Sunshine + Moonlight |
|---|---|---|---|---|
| Serves | GNOME on Wayland: the console session or a session per connection | GNOME on Wayland | Its own X11 sessions (Xorg with xorgxrdp), not GNOME on Wayland | The session logged in on the host |
| Clients | Any RDP client | Any RDP client | Any RDP client | Moonlight only |
| Built for | Latency and frame rate at high resolutions, on a desktop | Integration with GNOME | Multi-user X11 servers | Games |
| Desktop login, clipboard with files, resizing | Yes | Yes | Yes | No: pairing by PIN, no clipboard |

Where unreal-rdp wins time: the frame stays on the GPU from compositor to
encoder; encoding runs on both NVENC engines at once; frames are paced at
your display's rate instead of mutter's cap; the newest frame always wins
over a queue; sound goes in 10 ms blocks with timestamps. The numbers
above are what that adds up to. Run the same measurements against
whatever you use now: the server's `[stats]` lines and urdpc's `--stats`
show every stage.

Sunshine and Moonlight are excellent for games and inspired parts of this
project. unreal-rdp brings that kind of latency to a desktop workflow,
with the clients already on every platform, a login, file copy through the
clipboard, and a desktop that resizes with your window.

## Works best together

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | Real-time GNOME compositor: GNOME Shell's JavaScript and GC can no longer cost applications a frame (Linux) |
| [gnome-shell-rt](https://github.com/alfishe/gnome-shell-rt) | gnome-shell 46 with cheaper UI frames for mutter-rt's split session (optional; the stock shell works) |

Each works on its own: any RDP client connects to unreal-rdp, and urdpc
connects to other RDP servers. Together they add:

- **unreal-rdp + urdpc**: the server's monitor runs at your display's
  refresh rate, frames arrive just before your display shows one (macOS
  client), sound
  plays in step with the picture, and the client's timings show in the
  server's log.
- **unreal-rdp + mutter-rt**: nothing GNOME Shell does (garbage
  collection, the overview, extensions, even a hung shell) can delay your
  applications' frames. At 240 Hz: 0 dropped frames instead of up to 33
  per 40 s.

Installing the server side, with or without mutter-rt: on Ubuntu 24.04 LTS
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md),
on Ubuntu 26.04 LTS (GNOME 50)
[install-ubuntu-26.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-26.04.md).

## Features

- Video: H.264 AVC420, AVC444 and AVC444v2 over the graphics pipeline
  ([MS-RDPEGFX]). NVENC with zero-copy GL input, x264 or OpenH264 as
  fallbacks. Constant QP, an optional bitrate cap, and no B-frames.
- Sessions: the console session mirrored, or a headless GNOME Shell per
  connection, resized by display control ([MS-RDPEDISP]).
- Input: keyboard (scancodes to evdev), absolute pointer, buttons and wheel.
  Keys still down when a connection drops are released.
- Pointer shapes sent apart and drawn by the client (no frame per mouse
  move), or drawn into the video.
- Sound ([MS-RDPEA] Wave2 with timestamps): PCM, G.711 A-law/mu-law, IMA
  ADPCM and Microsoft ADPCM (the server's own encoders), Opus and MP3,
  and AAC in builds with FDK AAC (see below). The server sends the format
  the client offers that comes closest to `--audio-codec`.
- Clipboard ([MS-RDPECLIP]) both ways: text, HTML, RTF, images, and files
  with directories.
- Login through PAM. The TLS certificate is your own (`tools/make-cert.sh`).
- Latency in the log every 5 s: encoding and capture, round trips, and
  the client's decoding and presenting from QoE acknowledgements.
- Realtime priority through rtkit for the sound output.
- Two optional extensions for unreal-rdp-client, each a static virtual
  channel: the client's display refresh rate for the server's monitor
  (`urhz`), and the client's refresh rhythm so the server sends each
  picture just before the client's display takes one (`urvsync`).
  Standard clients do not ask for these channels, so nothing changes for
  them.

## Build

Ubuntu 24.04 packages: `cmake ninja-build g++ pkg-config freerdp3-dev
libpipewire-0.3-dev libglib2.0-dev libgbm-dev libegl-dev libgl-dev
libdrm-dev libffmpeg-nvenc-dev libpam0g-dev`, plus the NVIDIA driver for
NVENC. Optional at run time: `libx264-164` and `libopenh264-7` for the
CPU encoders (on 26.04 `libx264-165` and `libopenh264-8`).

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build
```

Build options:

| Option | Default | |
|---|---|---|
| `URDP_FDK_AAC` | OFF | AAC sound through Fraunhofer FDK AAC (`3rdparty/fdk-aac`). The FDK AAC licence is not compatible with the GPL, so binaries built with it may not be distributed. Without it, AAC is neither offered nor accepted, and the other formats are unaffected. |

## Run

```sh
tools/make-cert.sh
build/unreal-rdp --cert ~/.config/unreal-rdp/tls.crt --key ~/.config/unreal-rdp/tls.key \
    --session headless --port 3390
```

Then connect with any RDP client to `HOST:3390` and log in with your
Linux user name and password.

User documentation is in [docs/user](docs/user/README.md): running the
server for daily use, every option, and host tuning for latency, sound and
reliability.

## Credits

- **FreeRDP 3** (Apache-2.0): the server links its server library
  (`freerdp-server3`, `winpr3`) for the RDP transport, TLS and channel
  plumbing. The graphics pipeline commands, AVC444 encoding, flow control,
  sound, clipboard and display control logic on top of it are this
  project's own.
- **Vendored code** in `3rdparty/`, each under its own licence: Opus
  (BSD-3-Clause), shine (LGPL-2.0), minimp3 (CC0), stb (MIT / public
  domain), the x264 and OpenH264 API headers (GPL-2.0-or-later,
  BSD-2-Clause; the libraries are loaded at run time), and FDK AAC (its own
  licence, built only with `URDP_FDK_AAC=ON`).
- **Inspired by** Sunshine and Moonlight (and RustDesk), studied for their
  encoder settings, frame pacing and dropping of late frames. The bands
  serve the same purpose as Sunshine's slices.
- The specifications: Microsoft's open specifications [MS-RDPBCGR],
  [MS-RDPEGFX], [MS-RDPEA], [MS-RDPECLIP] and [MS-RDPEDISP], and ITU-T H.264.

## License

GPL-3.0-or-later (see [LICENSE](LICENSE)). Vendored code keeps its own
licence.
