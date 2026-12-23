# Video: frame rate, capture, encoder, colors

Pictures go: application -> mutter (headless virtual monitor) -> PipeWire
screencast buffer -> the server reads it on the GPU -> NVENC H.264 ->
RDPGFX over the connection -> the client decodes and presents. The parts
the host's settings change are below.

## Frame rate

mutter draws only on damage, so the stream's rate is the content's: an
emulator at 49 Hz gives 49 fps, an idle desktop next to nothing. The
headless monitor refreshes at the rate the client asks for (urdpc asks for
its display's, at connection time; standard clients ask for none and get
`--refresh`), and the server sends at most that many frames a second,
paced by a token bucket, never more than `--fps`.

| Option | Default | Effect |
|---|---|---|
| `--refresh HZ` | 60 | the monitor's refresh rate and the frame rate for clients that ask for none |
| `--fps N` | 144 | ceiling of both, whatever the client asks for |
| `--keep-rate-limit` | off | keeps mutter's own limit, which drops frames that come early by jitter (120 Hz became 95..105 fps): A/B only |

Why the client's refresh: content animating faster than the client's
display reaches its screen two or three frames apart (an uneven step: 144
Hz on a 60 Hz display moved 4 to 28 ms of motion per refresh), and a
headless monitor does not hold applications to its refresh (an animation
drew 260 fps on a 60 Hz monitor). So the frames sent are held to the
display's rate, each the newest drawn, which is why mutter's own limit is
lifted all the way: with every drawn
frame there, a frame sent is at most one drawn frame off its time.

Content that draws faster than the rate sent costs the compositor's and
its own time, not the encoder's; that is the application's to fix.

Check what goes out against what comes in:

```
[stats] out 20.9 fps, in 21.1 fps, held 0 | encode p50 7.32 p95 8.77 ms | capture->encoded p50 11.48 p95 13.04 ms | ...
```

`in` is frames from mutter, `out` frames sent; `held` counts frames kept
back on the GPU (flow control: the client acknowledging slower than
frames come, or the `--fps` pacing) and sent later as the newest picture.

## Reading the compositor's buffers

NVIDIA's driver puts no fences on the DMA-BUFs mutter 46 hands out, so the
server reads a buffer `--settle` ms (4) after mutter's timestamp on it;
earlier, an old frame flickers up now and then (1 ms did, 3 ms and more did
not, at 4K on a GTX 980 Ti). This is the main part of `capture->encoded`
minus `encode`. Lower it only after checking with
`tests/integration/window_flicker.sh` on the GPU in question; a driver
with fences on its buffers needs no wait (the server then waits for the
fences instead).

## Encoder

| Option | Default | Effect |
|---|---|---|
| `--encoder KIND` | auto | `auto`: NVENC if the GPU has it, else the Rockchip encoder (MPP), else x264, else OpenH264 (software); `nvenc`, `mpp`, `x264`, `openh264`: that one or none |
| `--bands N` | one per NVENC engine (2 if not known) | the frame is split into N horizontal bands, one encoder session each, encoded in parallel |
| `--qp N` | 23 | constant quantizer: lower is sharper and more bits |
| `--cursor MODE` | metadata | the pointer goes apart and the client draws it (no frame per pointer move); `embedded` draws it into the video |
| `--h264-color MODE` | bt709-full | see Colors |
| `--avc444 MODE` | v2 | `v2`, `v1`: full color resolution (AVC444v2 / AVC444) for clients that take it, see Colors |
| `--avc444-adaptive on\|off` | off | AVC444: `on` sends moving content as AVC420, the color detail follows once it stops (see Adaptive AVC444); `off`: every frame in full color |
| `--avc444-split on\|off` | off | AVC444: `on` (experimental) sends each frame's main view as soon as it is encoded and its color detail in a frame of its own |

All encoder libraries are loaded at run time (NVIDIA's driver,
`libx264.so.164` or `.165`, `libopenh264.so.7` or `.8`): none is needed to
build or to run.

### NVENC engines per GPU

The server asks the driver how many NVENC engines the GPU has
(`NV_ENC_CAPS_NUM_ENCODER_ENGINES`, in its "NVENC limits" log line) and
gives each a band; more sessions on one engine only share it. AVC444
takes two encodes a frame: about half the AVC420 frame rate per engine.
Measured end to end (`tests/bench/max_fps.sh`, a full screen animation,
240 Hz virtual monitor):

| GPU | Engines | AVC420 1080p / 1440p / 4K | AVC444 1080p / 1440p / 4K |
|---|---|---|---|
| GTX 980 Ti | 2 | 141 / 141 / 132 fps (at a 144 Hz monitor) | not measured |
| RTX 5060 Ti | 1 | 213 / 218 / 140 fps | 212 / 165 / 72 fps |

Desktop GPUs from the GTX 980 Ti on, after NVIDIA's [Video Encode and
Decode GPU Support Matrix](https://developer.nvidia.com/video-encode-and-decode-gpu-support-matrix-new)
(read 2026-12-05). "Sessions" is the matrix's limit of concurrent
encode sessions for the whole system; each connection takes one per band.
The GeForce driver 580 tested here allowed 8, not 12.

| GPU | Architecture | NVENC | Engines | Sessions | AV1 |
|---|---|---|---|---|---|
| GTX 980 Ti, GTX Titan X (Maxwell) | Maxwell 2nd gen | 5th gen | 2 | 12 | no |
| GTX 960 Ti / 970 / 980 | Maxwell 2nd gen | 5th gen | 2 | 12 | no |
| GTX 950 / 960 | Maxwell 2nd gen | 5th gen | 1 | 12 | no |
| GTX 1080 Ti, 1080, 1070 / 1070 Ti, Titan X / Titan Xp (Pascal) | Pascal | 6th gen | 2 | 12 | no |
| GTX 1060, 1050 / 1050 Ti | Pascal | 6th gen | 1 | 12 | no |
| GT 1030 | Pascal | none | 0 | 0 | no |
| Titan V | Volta | 6th gen | 3 | 12 | no |
| GTX 1630, 1650 (GDDR5, some GDDR6) | Turing | 6th gen | 1 | 12 | no |
| GTX 1650 (other GDDR6) / 1650 SUPER, 1660 / 1660 Ti / 1660 SUPER | Turing | 7th gen | 1 | 12 | no |
| RTX 2060 / 2060 SUPER / 2070 / 2070 SUPER / 2080 / 2080 SUPER / 2080 Ti, Titan RTX | Turing | 7th gen | 1 | 12 | no |
| RTX 3050 / 3060 / 3060 Ti / 3070 / 3070 Ti / 3080 / 3080 Ti / 3090 / 3090 Ti | Ampere | 7th gen | 1 | 12 | no |
| RTX 4060 / 4060 Ti / 4070 / 4070 SUPER | Ada Lovelace | 8th gen | 1 | 12 | yes |
| RTX 4070 Ti / 4070 Ti SUPER / 4080 / 4080 SUPER / 4090 | Ada Lovelace | 8th gen | 2 | 12 | yes |
| RTX 5050 / 5060 / 5060 Ti / 5070 | Blackwell | 9th gen | 1 | 12 | yes |
| RTX 5070 Ti / 5080 | Blackwell | 9th gen | 2 | 12 | yes |
| RTX 5090 | Blackwell | 9th gen | 3 | 12 | yes |
| RTX A6000 | Ampere | 7th gen | 1 | unrestricted | no |
| RTX 6000 Ada Generation | Ada Lovelace | 8th gen | 3 | unrestricted | yes |
| RTX PRO 6000 Blackwell (Workstation, Max-Q, Server Edition) | Blackwell | 9th gen | 4 | unrestricted | yes |

The server sends H.264 only (what RDP's graphics pipeline carries); every
GPU above with an engine encodes H.264 4:2:0, which AVC444 is built from.

### Software encoders

Without a usable hardware encoder the server encodes on the CPU. The GPU
still converts: the shader draws the band's NV12 (BT.709 full range) and
it is read back through a mapped buffer, the codec runs on its own thread
per band. x264 runs `ultrafast` with `zerolatency` and sliced threads:
every picture is cut into slices that all cores encode at once, so the
cores add no frames of delay (frame threads, which pipeline pictures,
would add one frame per thread). OpenH264 is the fallback for systems
without x264 (BSD license); it scales much worse with threads.

Both do every mode NVENC does (AVC420, AVC444 v1/v2, adaptive, split):
the views go in one stream, the codec keeps two reference pictures and
x264's motion search finds each view's own last picture (a still picture:
P pictures of a few hundred bytes, chroma 39-40 dB in
`tests/test_avc444_encoders.cpp`). Unlike NVENC's long-term references,
the auxiliary view's picture is gone after a run of frames without it: a
refine after motion is mostly intra blocks. OpenH264 only predicts from
the picture just before (the other view's): its AVC444 pictures are
about intra size each, valid but big.

3840x2160 on a 44-core Xeon E5-2696 v4 (busy with other jobs, load 10-45),
urdpc client, frames out of the server:

| | testsrc2 60 fps | moving test card (as fast as possible) |
|---|---|---|
| NVENC (GTX 980 Ti), AVC420 | 59 fps, encode 6.4 ms | 137 fps |
| x264, 2 bands (default) | 59 fps, encode 8.9 ms | 118..133 fps, 20 ms (about 13 cores) |
| x264, 4 bands | 60 fps, encode 6.9 ms | 138 fps, 11.7 ms |
| x264, 1 band | 58 fps, encode 9.8 ms | 95 fps, 35 ms |
| OpenH264, 8 bands | 41 fps, encode 70 ms | 30 fps, 90 ms |

Threads per band are three quarters of the CPUs divided by the bands
(`software_threads()`).

Things on the host that change encode time:

- **Other encoder sessions on the same GPU.** NVENC is shared: another
  unreal-rdp, a game streamer or a recorder turns 5 ms encodes into
  5..20 ms (the `encode p95` grows first). GeForce drivers also cap the
  number of concurrent sessions (see NVENC engines per GPU); each
  connection takes one per band.
  ```sh
  nvidia-smi --query-gpu=encoder.stats.sessionCount,encoder.stats.averageFps,encoder.stats.averageLatency --format=csv
  nvidia-smi encodersessions
  ```
- **GPU clocks.** The GPU drops to lower clocks when idle and takes a
  moment to come back. See the state and why clocks are held down:
  ```sh
  nvidia-smi --query-gpu=pstate,clocks.gr,clocks.max.gr,clocks.enc --format=csv
  nvidia-smi -q -d PERFORMANCE
  ```
  Persistence mode (`nvidia-smi -pm 1`, needs root) keeps the driver
  loaded between clients; it matters for headless machines where nothing
  else holds the GPU open. Not measured here to change frame latency.
- **Heavy GPU load from applications** (games, ML jobs): the encoder and
  the compositor wait for the 3D engine.

## Colors

RDP clients decode AVC as BT.709 full range whatever the stream says.
NVENC without VUI tags writes BT.709 limited range, which those clients
show washed out (black as 16, white as 235). The server tags the stream
BT.709 full range and NVENC converts to it (`--h264-color bt709-full`, the
default; `nvenc` is the old behaviour, for A/B). urdpc follows the stream's
tags and takes untagged streams as full range (`--video-range`).

Thin colored detail is paler than on the original with AVC420: it keeps
color at half resolution, so a 1-pixel yellow line on black has its color
averaged with the black around it. Wide areas are exact.

### AVC444

`--avc444 v2` (the default; `v1`, or `off` for AVC420 only) sends full color resolution to clients that
confirm GFX 10.x: the frame as two 4:2:0 views ([MS-RDPEGFX] 3.3.8.3),
the main view (what AVC420 sends) and an auxiliary view with the color
samples 4:2:0 drops. A compute shader on the GPU makes both views from the
captured frame (0.16 ms for a 3840x1080 band on a GTX 980 Ti, each pixel
converted once). Clients combine them (urdpc: on the GPU, with the reverse
filter of the specification).

Both views are one H.264 stream, as the specification has it: main N, aux
N, main N+1, ... Standard clients (FreeRDP, mstsc) decode them with one
decoder; two separate streams show garbage there. One NVENC session per
band encodes both: each view's last picture is kept as a long-term
reference (main as index 0, aux as index 1) and each picture predicts from
its own view's, so the views do not predict from each other. NVENC marks
index 1 without the MMCO 4 that H.264 requires before it; ffmpeg and
VideoToolbox take that, OpenH264 loses the references.
`src/encode/h264_ltr_fix.*` adds the MMCO 4 to the first picture after
each IDR (one byte, `tests/test_h264_ltr_fix.cpp`).

Checked with FreeRDP 3.10.3 (`/gfx:AVC444` and `AVC444v2`, FFmpeg
decoder): built without SIMD it shows the test card at 38-43 dB chroma
PSNR, like urdpc. Its default SIMD build (AVX2/SSE) shows dotted 1-pixel
lines (20-29 dB with v2, v1 close to AVC420): FreeRDP's SIMD combine, the
same stream is right in its plain C one.

One session against two, 1920x1080 testsrc2 at 60 fps, GTX 980 Ti, urdpc
client (encode p50 of the server's `[stats]`):

| | AVC420 | AVC444v2, two sessions | AVC444v2, one session |
|---|---|---|---|
| two bands (default) | 3.2 ms | 4.9 ms | 4.7 ms |
| one band | | 4.0 ms | 6.1 ms |

With one band the views of a frame wait for each other in one session.

Measured (`tests/test_nvenc_avc444.cpp`, screen content, qp 22): chroma
PSNR 38.6 dB against 14.7 dB for AVC420. 4K video, GTX 980 Ti, two bands
(with two sessions per band, before the one stream):

| | AVC420 | AVC444, split (experimental) | AVC444, together (default) |
|---|---|---|---|
| encode p50 (main view) | 6.3 ms | 6.7 ms (v2 7.0) | 12.2 ms |
| round trip (`rtt`) | 8.0 ms | 7.9 ms | 15.9 ms |
| NVENC / server CPU | 32% / 15% | 45% / 28% | 45% / 27% |

The auxiliary view costs as much encoder time as the main one. By default
both views of a band go in one command (LC 0) and the frame is complete
when both are encoded: every client shows only full color pictures.
`--avc444-split on` keeps the auxiliary view off the latency: the main
views of all bands are encoded first and sent at once as LC 1, the
auxiliary views follow as their own GFX frame (LC 2, id with the top bit
set, outside the flow control). Clients show each frame, so the changed
areas show with 4:2:0 color until their LC 2 comes: on moving content
(video, games, emulators) the color flickers and looks washed out. Hence
experimental, for A/B only. Bitrate grows by the auxiliary stream: on the test
pattern +150% with v1, +330% with v2.

### Adaptive AVC444

Off by default since 2026-12-01 (a client asking for AVC444 gets full color in motion too);
`--avc444-adaptive on` turns it on (`src/pipeline/avc444_motion.*`). The eye
does not see color detail in motion, and the auxiliary view doubles the
encode time; so a frame that comes within 50 ms of the last one, and
whose last main view was not small (changed little: under
256 + width x height / 1024 bytes, e.g. a player redrawing a still
picture), goes as a plain AVC420 frame. Once in motion, frames stay
AVC420 until they have changed little for 50 ms: content whose changes
hover around the threshold otherwise switched between 4:4:4 and 4:2:0
frame by frame (visible flicker, uneven encode times). 50 ms after the last frame
without the detail, the server sends the auxiliary view of that picture
alone (LC 2, a regular frame id with flow control); a frame that comes
alone, or after small changes, goes in full color (LC 0). Every frame is
one the specification allows, so standard clients need nothing new.

4K, GTX 980 Ti, urdpc:

| | AVC420 | AVC444v2, every frame | AVC444v2 adaptive |
|---|---|---|---|
| testsrc2 60 fps: fps / encode p50 / bitrate | 59 / 6.4 ms | 58 / 11.5 ms / 138 Mbit/s | 59.5 / 6.6 ms / 64 Mbit/s |
| moving test card, as fast as possible | 137 fps | 73..78 fps | 138..140 fps |

FreeRDP 3.33.1 (1280x720, video, then a still test card): the still card
shows at 43.0 / 35.9 / 39.1 dB (Y / U / V PSNR), as with every frame in
full color (42.95 / 35.9 / 38.9); AVC420 gives 28.4 / 13.6 / 16.5. The
server's `[avc444]` line counts frames in full color, without the detail,
and detail sent after.

## The client side

urdpc shows a picture as soon as it is decoded (`--av-sync` makes it wait
for its sound instead, adding ~50 ms). `--stats` prints `decode_ms`,
`end_to_screen_avg_ms` (decoded to on screen) and the frame rate; the
server's `[qoe]` line shows the same from the server's side
(`end->screen`) for clients that send QoE acknowledgements.

## Recommended settings

| Situation | Server |
|---|---|
| LAN, desktop and video (default) | `--fps 144 --qp 23` (a band per NVENC engine) |
| 60 Hz client displays only | `--fps 60` (less encoder time when content draws faster) |
| slow link | `--qp 28..32`, `--fps 30..60` |
| sharp text/pixel art matters more than bitrate | `--qp 16..20` |
| another encoder busy on the GPU | `--bands 1` (fewer sessions), or move one of them |
