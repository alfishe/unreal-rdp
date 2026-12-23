# Options, environment and files

`unreal-rdp --cert FILE --key FILE [options]`. `unreal-rdp --help` prints
the same list in short form.

## Connection and login

| Option | Default | |
|---|---|---|
| `--cert FILE`, `--key FILE` | (required) | TLS certificate and key, PEM. `tools/make-cert.sh` makes a self-signed pair. |
| `--port N` | 3389 | Listen port. |
| `--bind ADDR` | all | Listen address. |
| `--pam-service NAME` | `unreal-rdp` | PAM service for the password check. Without `/etc/pam.d/NAME`, PAM uses its `other` service. |
| `--pam-confdir DIR` | | Read PAM service files from DIR (tests). |
| `--insecure-no-auth` | | Accept every connection without checking anything. Only for debugging on a trusted network, with `--bind`. |

Only the user the server runs as may log in. To serve several users, run
one server per user on its own port.

## Session

| Option | Default | |
|---|---|---|
| `--session console` | yes | Mirror the running GNOME session on the physical monitor. |
| `--session headless` | | Start a private headless GNOME Shell for the connection, at the client's size. |
| `--desktop NAME` | the user's choice at the login screen | Headless: the desktop session to run, a file in `wayland-sessions` without `.desktop` (for example `ubuntu`, `gnome`). |
| `--connector NAME` | primary | Console: the monitor to mirror. |
| `--bus-address ADDR` | `DBUS_SESSION_BUS_ADDRESS` | Console: the D-Bus of the console session. |
| `--no-resize` | | Headless: the desktop keeps the size the client connected with, and the client scales it (no display control). |
| `--no-secrets-forward` | | Headless: the session's bus starts its own secret service instead of using the user's keyring. |
| `--no-documents-forward` | | Headless: the session's bus starts its own document portal instead of using the user's; it cannot mount its files, so sandboxed applications (snaps) cannot open files. |
| `--render-node PATH` | NVIDIA's, else the first | The GPU render node for import and encoding. NVENC needs NVIDIA's: on a laptop with an integrated GPU as well, that is usually not `renderD128`. |

One connection is active at a time. A headless desktop outlives its
connection: when a client disconnects or the link drops, the applications
keep running and the next connection gets the same desktop at its own
size. The desktop ends when the user logs out in it (the server then
disconnects the client with "logged off by the user" and gets a fresh
desktop ready for the next connection), or when the server stops. Power off
and restart are not offered in the desktop.

Chromium based browsers keep one process per profile, so a browser already
open in the user's other session would open its windows over there. The
headless desktop therefore has browser profiles of its own:
`CHROME_CONFIG_HOME` is `$XDG_STATE_HOME/unreal-rdp/headless-PORT` unless
the server's environment sets it.

## Video

| Option | Default | |
|---|---|---|
| `--encoder KIND` | auto | `auto`: NVENC if the GPU has it, else the Rockchip encoder (MPP, builds made where `rockchip_mpp` is installed), else x264, else OpenH264 (OpenH264: AVC420 only). `nvenc`, `mpp`, `x264`, `openh264`: that one. |
| `--fps N` | 144 | Frame rate ceiling. |
| `--refresh HZ` | 60 | The virtual monitor's refresh and frame rate for clients that do not ask for one. urdpc asks for its display's rate. At most `--fps`. |
| `--keep-rate-limit` | | Headless: keep the compositor's own frame rate limit at the monitor refresh. It drops frames that come a little early, so fewer frames than the refresh rate are sent. |
| `--settle MS` | 4 | Time the compositor's drawing gets before a frame is read, on GPU drivers that give nothing to wait on (NVIDIA). |
| `--bands N` | one per NVENC engine (2 if not known) | Horizontal bands per frame, one encoder session each, encoded in parallel. The default gives each NVENC engine of the GPU a band (1 on most GeForce cards, 2 on a GTX 980 Ti or an RTX 5080, 3 on an RTX 5090; the table in [tuning/video.md](tuning/video.md#nvenc-engines-per-gpu)); more bands than engines only share them. At least N: a desktop larger than the encoder takes (a GTX 980 Ti's NVENC: 4096 wide) gets more bands and tiles side by side by itself. |
| `--qp N` | 23 | Constant H.264 QP: lower is finer and takes more bits. When the server's balancing caps the bitrate, QP is the floor. |
| `--preset N` | 1 | NVENC preset P1 (fastest) to P7. |
| `--depth N` | 2 | Pictures in each encoder at once. |
| `--avc444 MODE` | v2 | `v2`, `v1`: full colour (4:4:4 as two H.264 views) for clients that support graphics pipeline 10.x. `off`: AVC420 only. |
| `--avc444-adaptive on\|off` | off | `on`: frames that follow each other closely (moving pictures) go as AVC420, which doubles the frame rate from a busy encoder. The colour detail follows when the picture stops moving. |
| `--avc444-split on\|off` | off | Experimental. `on`: the main view is sent as soon as it is encoded and the colour detail in a frame of its own. Clients show 4:2:0 colour in between, so moving content flickers. |
| `--h264-color MODE` | bt709-full | `bt709-full`: what RDP clients decode. `nvenc`: the driver's limited range, which looks washed out (for comparison). |
| `--cursor MODE` | metadata | `metadata`: the pointer's shape is sent apart and the client draws it, so moving the mouse costs no frames. `embedded`: drawn into the video. `hidden`: not shown. |

## Sound

Headless sessions only: the server's own PipeWire sink is the session's
sound output. The client must ask for sound (urdpc does unless
`--no-audio`).

| Option | Default | |
|---|---|---|
| `--no-audio` | | No sound output. The client gets no sound. |
| `--audio-codec NAME` | opus | The preferred format. The server takes the client's offered format closest to it, else PCM. |
| `--audio-bitrate KBIT` | 128 (aac, opus), 192 (mp3) | Bitrate of aac, mp3 and opus, 16 to 512. |
| `--audio-block MS` | 10 | Sound goes in blocks of MS milliseconds, 5 to 100. |
| `--audio-quantum N` | 256 | Frames per PipeWire cycle of the sound output, 64 to 2048. Smaller means less delay and more wake-ups. |

Formats at 48 kHz stereo:

| Name | Bitrate | Note |
|---|---|---|
| `pcm` | 1536 kbit/s | Lossless. |
| `alaw`, `mulaw` | 768 | G.711, about 13 bits of a loud signal. |
| `ima-adpcm`, `ms-adpcm` | ~390 | 4 bits per sample. Fine for speech and system sounds, audible on music. |
| `opus` | 128 | 2.5 ms of codec delay. |
| `mp3` | 192 | The shine encoder (no psychoacoustics, hence the higher rate). |
| `aac` | 128 | Only in builds with `URDP_FDK_AAC=ON`. |

## Clipboard

| Option | Default | |
|---|---|---|
| `--no-clipboard` | | No clipboard. The channel is not offered. |
| `--no-client-quirks` | | Every client gets what it advertises, also where it is known not to decode it (A/B tests). The one rule today: Windows App on macOS advertises AVC444 but decodes only its luma view and disconnects on the first AVC444 frame (error 0x200d), so it gets AVC420. |
| `--clip-cache DIR` | `$XDG_CACHE_HOME/unreal-rdp/clipboard` | Where files copied on the client are kept while the desktop pastes them. |

Text, HTML, RTF, images and files (with directories) are shared both ways.
Files copied on the client are downloaded only when something on the
desktop pastes them.

## Environment variables

For debugging. None of them is needed for normal use.

| Variable | |
|---|---|
| `XDG_RUNTIME_DIR` | Must be set when started without a login session (over ssh): `/run/user/UID`. |
| `URDP_CLIP_TRACE=1` | Log every clipboard event. |
| `URDP_TRACE_FRAMES=1` | A log line per frame captured and sent. |
| `URDP_TRACE_LATENCY` | (any value) Latency trace lines. |
| `URDP_FRAME_LOG=FILE` | Write the timings of every frame sent to FILE (`CLOCK_MONOTONIC` ns: id, drawn, copied, encoded, sending, sent, bytes). |
| `URDP_DUMP_DIR=DIR` | Where debug dumps of captured frames go (`/tmp` by default). |

## Files

| Path | |
|---|---|
| `~/.config/unreal-rdp/tls.crt`, `tls.key` | The certificate written by `tools/make-cert.sh` (pass with `--cert`, `--key`). |
| `/etc/pam.d/unreal-rdp` | The PAM service (from `packaging/pam/unreal-rdp`). |
| `$XDG_CACHE_HOME/unreal-rdp/clipboard` | Files from the client's clipboard (`--clip-cache`). |
| `$XDG_STATE_HOME/unreal-rdp/headless-PORT` | Browser profiles of the headless desktop. |
| standard error | The log. Redirect it to a file (see [running.md](running.md)). |

## What the client decides

- **AVC444**: sent if the client supports graphics pipeline 10.x and
  `--avc444` is not `off`. urdpc's `--quality high` asks for AVC420 only.
- **Sound format**: one of the client's offered formats, the closest to
  `--audio-codec`.
- **Refresh rate**: the client may ask for its display's refresh rate
  (urdpc does). Otherwise `--refresh` applies.
- **Desktop size** (headless): the client's window, and later sizes through
  display control unless `--no-resize`.
