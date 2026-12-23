# Running the server

## Once: prerequisites

- Build it (see the README): `cmake -S . -B build -G Ninja && cmake --build build`.
- A TLS certificate: `tools/make-cert.sh` writes a self-signed
  `~/.config/unreal-rdp/tls.crt` and `tls.key`. Clients remember it on
  first use.
- Password login: install `packaging/pam/unreal-rdp` as
  `/etc/pam.d/unreal-rdp`. Without it PAM falls back to
  `/etc/pam.d/other`, which on Debian and Ubuntu checks the normal Linux
  password too.
- Sound: PipeWire with its PulseAudio server (pipewire-pulse) in the
  user's session.
- Video: the NVIDIA driver for NVENC. Without NVENC, install x264
  (`libx264-164` on Ubuntu 24.04, `libx264-165` on 26.04) or OpenH264
  (`libopenh264-7`, `libopenh264-8`) for encoding on the CPU.
- Two GPUs (a laptop with an integrated GPU and an NVIDIA one): the
  server works on NVIDIA's (`--render-node`), and the compositor must
  render on the same one, since a buffer of one GPU cannot be imported on
  the other. For `--session headless`, install
  `packaging/udev/61-unreal-rdp-headless-nvidia.rules` (how is in the
  file): the headless session then renders on NVIDIA's GPU, the desktop at
  the console is not affected. Without it the stream fails at once ("no
  more input formats" in the log). `--session console` mirrors the
  console's desktop on whichever GPU it renders: give that one's render
  node with `--render-node` (x264 or OpenH264 encode if it is not
  NVIDIA's).
- For `--session console`: a GNOME session on Wayland logged in at the
  console. For `--session headless`: GNOME installed. No one needs to be
  logged in.

## Start

Run from a copy of the binary, so that rebuilding does not replace the
file under the running server. Run it from a directory of its own, where
the log goes:

```sh
mkdir -p ~/unreal-rdp-run && cd ~/unreal-rdp-run
cp -p /path/to/unreal-rdp/build/unreal-rdp ./unreal-rdp
export XDG_RUNTIME_DIR=/run/user/$(id -u)
setsid nohup ./unreal-rdp \
    --session headless --port 3390 \
    --cert ~/.config/unreal-rdp/tls.crt --key ~/.config/unreal-rdp/tls.key \
    > server.log 2>&1 < /dev/null &
for i in $(seq 1 40); do grep -q listening server.log && break; sleep 0.5; done
grep -aE "listening|login:|sound output" server.log
```

Expected:

```
[info] login: user USER, password checked by PAM service unreal-rdp
[info] sound output unreal-rdp-PID (48000 Hz, 256 frames per cycle)
[info] listening on *:3390
```

| Part | Why |
|---|---|
| `--session headless` | A private GNOME Shell sized to the client, running the user's desktop session. It follows the client's window size. |
| `--port 3390` | Leaves 3389 to another RDP server (xrdp, gnome-remote-desktop). |
| `--cert`, `--key` | TLS. |
| no `--insecure-no-auth` | The user's Linux password is checked through PAM. |
| `setsid nohup ... &`, `< /dev/null` | Survives the ssh session or terminal that started it. |
| `XDG_RUNTIME_DIR` | Needed when started over ssh without a login session: the PipeWire, D-Bus and Wayland sockets live there. |

A systemd user unit works the same way: `ExecStart=` with the command
line above, `Restart=on-failure`.

## Connect

Any RDP client can connect: mstsc, Windows App (macOS, iOS, Android),
FreeRDP (`xfreerdp3 /v:HOST:3390 /u:USER /gfx:AVC444`), or
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client):

```sh
urdpc HOST:3390              # login form; "Remember password" keeps it
urdpc -u USER HOST:3390
urdpc --stats HOST:3390      # frame rate, bitrate, sound queue every second
```

Windows App on macOS gets AVC420 (4:2:0 colour): it advertises AVC444 but
decodes only the luma view (`--no-client-quirks` in [options.md](options.md)).

FreeRDP has to be built with H.264: the server sends nothing else and
disconnects a client without it. Ubuntu 24.04's `freerdp3-x11` since its
3.33.1 security update (December 2026) is built without it (`/gfx:AVC444`
fails with "Command line parsing failed at 'gfx'"). Check with
`xfreerdp3 /buildconfig | grep -E 'WITH_(FFMPEG|OPENH264)=ON'`; if neither
is on, build FreeRDP with `-DWITH_FFMPEG=ON` (or `-DWITH_OPENH264=ON`).

Log in with the Linux user name and password of the user the server runs
as. If the client offers NLA, the server declines it and continues with
TLS, as xrdp does. A refused login gets the reason "denied", and the
details go to the server's log.

## Check it is healthy

```sh
grep -aE "error|warn|sound:" server.log | tail
grep -aE "\[stats\]|\[flow\]|\[qoe\]" server.log | tail -6   # every 5 s
```

`[stats]`: frames in and out, encoding time (p50, p95), capture to encoded,
bitrate, round trip. `[qoe]`: what the client reports for decoding and
showing. Host settings that change these numbers are in
[tuning/](tuning/README.md).

## Stop and restart

Restarting ends the desktop session of whoever is connected, and open
applications are closed. Stop the server by its PID:

```sh
pgrep -a -u "$USER" unreal-rdp
kill -TERM PID               # closes the session and exits
```

## If it dies

A server that is gone without an exit message in its log crashed. The
kernel log has the thread and address:

```sh
journalctl -k --since "1 hour ago" | grep -E "segfault|unreal|urdp-"
```

Keep `server.log` and that line for the bug report. The last lines before
the crash (resizes, `stream ...` renegotiations, client connects) usually
show what triggered it.
