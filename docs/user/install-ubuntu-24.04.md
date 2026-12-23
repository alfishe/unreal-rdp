# Installing the server side on Ubuntu 24.04 LTS

The three projects work best together:

| Project | Role | Runs on |
|---|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server: captures the GNOME desktop, encodes it, sends it | the Linux machine |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | Optional compositor for the server's headless sessions: applications keep every frame while GNOME's UI stalls | the Linux machine |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The client (`urdpc`): AVC444v2, presentation on the display's refresh, A/V sync, and the server's extensions (monitor refresh, sending rhythm) | macOS, Linux, Windows |

Any RDP client works with unreal-rdp. With urdpc the server also
matches its monitor to the client's display refresh and times its sending
to the client's refreshes. With mutter-rt, nothing the GNOME shell does
(GC, overview, extensions) can delay a frame of the applications in the
session.

This page is for Ubuntu 24.04 LTS (GNOME 46); for Ubuntu 26.04 LTS (GNOME 50)
see [install-ubuntu-26.04.md](install-ubuntu-26.04.md).

## 1. System

A GNOME desktop (`ubuntu-desktop` or `ubuntu-desktop-minimal`), and for
NVENC the NVIDIA driver:

```sh
sudo ubuntu-drivers install          # NVIDIA driver; reboot afterwards
```

Without an NVIDIA GPU the server encodes on the CPU. Install at least one
of the CPU encoders:

```sh
sudo apt install libx264-164 libopenh264-7
```

## 2. unreal-rdp

```sh
sudo apt install git cmake ninja-build g++ pkg-config freerdp3-dev \
    libpipewire-0.3-dev libglib2.0-dev libgbm-dev libegl-dev libgl-dev \
    libdrm-dev libffmpeg-nvenc-dev libpam0g-dev openssl
git clone https://github.com/alfishe/unreal-rdp.git
cd unreal-rdp
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build                    # optional
sudo cmake --install build                # /usr/local/bin/unreal-rdp
sudo install -m 644 packaging/pam/unreal-rdp /etc/pam.d/unreal-rdp
tools/make-cert.sh                        # ~/.config/unreal-rdp/tls.{crt,key}
```

Run it as the user who will log in. That user's Linux password is the RDP
password:

```sh
unreal-rdp --session headless --port 3390 \
    --cert ~/.config/unreal-rdp/tls.crt --key ~/.config/unreal-rdp/tls.key
```

To keep it running after you log out, and to check its health, see
[running.md](running.md). For host settings (PipeWire quantum, GPU, power,
key repeat) see [tuning/](tuning/README.md).

Open the port in the firewall if one is active:
`sudo ufw allow 3390/tcp`.

## 3. mutter-rt (optional, headless sessions)

mutter-rt does not replace the system's mutter. It is built in its own
directory, and only the server's headless sessions use it, through a
private mount namespace. The steps are in
[mutter-rt's user guide](https://github.com/alfishe/mutter-rt/blob/main/docs/user/README.md).
In short:

```sh
sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
sudo apt update && sudo apt build-dep mutter
git clone https://github.com/alfishe/mutter-rt.git
cd mutter-rt
meson setup build-o2 -Dbuildtype=debugoptimized -Dtests=false -Dprofiler=false -Dinstalled_tests=false
ninja -C build-o2
```

Then start unreal-rdp as that guide shows: in a mount namespace where
mutter-rt's libraries replace `/usr/lib/x86_64-linux-gnu/mutter-14`, with
`session-shell.sh` as `gnome-shell` first on the PATH.

## 4. The client

On the machine you connect from, build
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) (see its
README), then:

```sh
urdpc SERVER:3390
```

Or use any RDP client: mstsc, Windows App, or FreeRDP
(`xfreerdp3 /v:SERVER:3390 /u:USER /gfx:AVC444`).

FreeRDP has to be built with H.264: the server sends nothing else and
disconnects a client without it. Ubuntu 24.04's `freerdp3-x11` since its
3.33.1 security update (December 2026) is built without it (`/gfx:AVC444`
fails with "Command line parsing failed at 'gfx'"). Check with
`xfreerdp3 /buildconfig | grep -E 'WITH_(FFMPEG|OPENH264)=ON'`; if neither
is on, build FreeRDP with `-DWITH_FFMPEG=ON` (or `-DWITH_OPENH264=ON`).
