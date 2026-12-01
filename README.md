# unreal-rdp

An RDP server for GNOME on Wayland, built for speed. The desktop goes from
the compositor to the H.264 encoder without leaving the GPU, and the stream
is the one standard RDP clients already decode: mstsc, Windows App,
FreeRDP and the companion client
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) connect
without plugins.

Status: v0.1.0, first public release. It is used daily on a LAN. Video,
input, password login (PAM), sound, resizing and the clipboard work. NLA
(CredSSP) is not there yet: the login runs over TLS, as with xrdp.

## Works best together

unreal-rdp is one of three projects:

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | The compositor for the server's headless sessions: applications keep every frame while GNOME's UI stalls (Linux) |

Each works on its own: any RDP client connects to unreal-rdp, and urdpc
connects to other RDP servers. Together they add:

- **unreal-rdp + urdpc**: the server's monitor runs at the client's
  display refresh, and the server times its sending to the client's
  refreshes, so motion is even. AVC444v2 is shown in full colour, sound is
  in step with the picture, and the client's frame timings show up in the
  server's log (QoE).
- **unreal-rdp + mutter-rt**: in headless sessions, nothing the GNOME
  shell does (garbage collection, the overview, extensions, a hung shell)
  can delay an application's frame in the stream.

Installing the server side on Ubuntu 24.04 LTS (the only supported
release for now), with or without mutter-rt:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

## Goals

- **The picture late by the encoder and the network, nothing else.** On a
  LAN with a GTX 980 Ti and a 4K desktop: ~11.5 ms from the compositor's
  frame to the encoded picture, ~4 ms on the network, ~5 ms decoding on
  the client. About 20 ms in all.
- **High frame rates at high resolutions.** Up to 144 fps (`--fps`), 4K
  and more. The server's virtual monitor runs at the refresh rate of the
  client's display, so animations move evenly.
- **Full colour.** AVC444v2, so text and thin coloured lines stay sharp
  where 4:2:0 smears them.
- **A real desktop session per connection.** Each connection can get its
  own headless GNOME Shell, at the client's window size, that follows the
  window as it is resized.
- **Standard RDP, maximum compatibility.** Only standard RDP features,
  checked against the clients people use. Where the specification and the
  clients disagree, it follows what the clients actually decode.

## Problems and how they are solved

| Problem | Solution |
|---|---|
| Copying every frame through system memory costs CPU time and milliseconds per frame | PipeWire DMA-BUFs are imported into OpenGL, a shader converts the picture to NV12 (or the two AVC444 views) and NVENC reads it as a GL texture. Nothing goes through system memory. |
| One encoder session per frame leaves the second NVENC engine of many GPUs idle | The frame is split into horizontal bands (`--bands`, 2 by default), one encoder session per band, encoded in parallel. Each band is its own surface, and AVC444v2 is encoded per band too. |
| A queue builds up on a slow client or link, and everything shown is old | Flow control by the measured round trip. The number of frames in flight is bounded, the newest frame wins, and old ones are never queued. |
| Reading a buffer before the compositor has finished drawing it shows torn or old pictures on drivers without buffer fences (NVIDIA) | A short settle time (`--settle`) and fences where the driver has them. The frame that is read is the frame that was drawn. |
| mutter drops frames that come a little early, so a 60 Hz stream showed fewer than 60 distinct frames | The compositor's frame rate limit is lifted in headless sessions, and the server paces frames itself at the client's refresh rate (`--refresh`, `--keep-rate-limit` for the old behaviour). |
| AVC444 streams from NVENC broke in some decoders | NVENC marks long-term references without the MMCO 4 that H.264 requires before them. The server adds that one byte, so OpenH264, FFmpeg, VideoToolbox and the Windows decoders all decode the stream. |
| Washed out colours in RDP clients | The stream is tagged BT.709 full range in the H.264 VUI, which is what RDP clients decode (`--h264-color`). |
| Sound late, in bursts, or drifting away from the picture | A PipeWire sink of the server's own is the session's output. Sound goes out in 10 ms blocks (Wave2), each stamped with the moment it was played, as pictures are stamped with the moment they were drawn, so the client can show them in step. The server warns when another program has forced PipeWire into long cycles. |
| One remote user needs a desktop that is not the console's | `--session headless` starts a private GNOME Shell sized to the client, running the user's desktop session. Display control resizes it, and Log Out ends it. `--session console` mirrors the physical monitor instead. |
| Remote login without a separate password database | The user name and password are checked through PAM against the user's normal Linux password. Only the user the server runs as may log in. |
| A GPU without NVENC | x264 (`ultrafast`, `zerolatency`, sliced threads) or OpenH264 on the CPU, picked automatically (`--encoder`). Both are loaded at run time if installed. |

## Compared with other options

- **gnome-remote-desktop** is GNOME's own RDP server. unreal-rdp is
  aimed at frame rate and latency instead: zero-copy NVENC, banded
  parallel encoding, AVC444v2, flow control by round trip, refresh rate
  matched to the client, a desktop session per connection, and sound and
  pictures with timestamps.
- **xrdp** serves X11 sessions (Xorg with xorgxrdp). unreal-rdp serves
  GNOME on Wayland as it is, either the console session or headless
  sessions of its own.
- **Sunshine / Moonlight** stream games over a protocol of their own and
  need their own client. unreal-rdp speaks RDP, so the clients already on
  Windows, macOS, iOS, Android and Linux work. It is a desktop server with
  login, clipboard (files too), sound and resizing.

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
CPU encoders.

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
