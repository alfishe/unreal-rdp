# Installing the server side on Ubuntu 26.04 LTS

The same three projects as on 24.04 ([install-ubuntu-24.04.md](install-ubuntu-24.04.md)):
unreal-rdp, optionally mutter-rt for its headless sessions, and the
client. Ubuntu 26.04 has GNOME 50; mutter-rt and gnome-shell-rt have a
branch `ubuntu-26.04` for it.

On 26.04 mutter-rt is installed as Ubuntu packages built from its branch:
they replace the system's mutter packages one for one (same names, same
library ABI, `libmutter-18`). The console desktop keeps working on them as
on stock mutter; the server's headless sessions run split (applications in
the real-time core, the GNOME shell as a separate UI process).

## 1. System

A GNOME desktop (`ubuntu-desktop` or `ubuntu-desktop-minimal`), and for
NVENC the NVIDIA driver:

```sh
sudo ubuntu-drivers install          # NVIDIA driver; reboot afterwards
```

Without an NVIDIA GPU the server encodes on the CPU. Install at least one
of the CPU encoders:

```sh
sudo apt install libx264-165 libopenh264-8
```

A machine with two GPUs (a laptop with an integrated GPU and an NVIDIA
one): the headless sessions have to render on the NVIDIA GPU, which the
server encodes on. Install the udev rule from this repository (the console
desktop is not affected):

```sh
sudo install -m 644 packaging/udev/61-unreal-rdp-headless-nvidia.rules /etc/udev/rules.d/
sudo udevadm control --reload
sudo udevadm trigger --action=change --subsystem-match=drm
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
[running.md](running.md). Open the port in the firewall if one is active:
`sudo ufw allow 3390/tcp`.

## 3. mutter-rt (optional, headless sessions)

Build mutter-rt's packages first (source repositories enabled for the
build dependencies), and install them in place of Ubuntu's:

```sh
sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
sudo apt update && sudo apt build-dep mutter
sudo apt install dpkg-dev fakeroot
git clone -b ubuntu-26.04 https://github.com/alfishe/mutter-rt.git
(cd mutter-rt && DEB_BUILD_OPTIONS=nocheck dpkg-buildpackage -b -uc -us)
sudo apt install ./gir1.2-mutter-18_*+rt*_amd64.deb ./libmutter-18-0_*+rt*_amd64.deb \
    ./mutter-common_*+rt*_all.deb ./mutter-common-bin_*+rt*_amd64.deb ./mutter_*+rt*_amd64.deb \
    ./libmutter-18-dev_*+rt*_amd64.deb
sudo apt-mark hold gir1.2-mutter-18 libmutter-18-0 mutter-common mutter-common-bin mutter libmutter-18-dev
```

Hold them: Ubuntu's updates of mutter have a higher version and would
replace them. (`libmutter-18-dev` is for building gnome-shell-rt: from the
archive it would pull Ubuntu's newer libmutter in.)

gnome-shell-rt is optional (Ubuntu's gnome-shell 50 works on mutter-rt);
it makes the shell's frames cheaper in the split session. Build it on the
installed mutter-rt:

```sh
sudo apt build-dep gnome-shell
git clone -b ubuntu-26.04 https://github.com/alfishe/gnome-shell-rt.git
(cd gnome-shell-rt && DEB_BUILD_OPTIONS=nocheck dpkg-buildpackage -b -uc -us)
sudo apt install ./gnome-shell_*+rt*_amd64.deb ./gnome-shell-common_*+rt*_all.deb
sudo apt-mark hold gnome-shell gnome-shell-common
```

Then let the server start split sessions: mutter-rt's `session-shell.sh`
stands in for `gnome-shell` on the server's PATH. It uses the installed
packages and the clone's `data/rt-ui-shell`, so keep the clone:

```sh
mkdir -p ~/.local/lib/unreal-rdp-shell
ln -s "$PWD/mutter-rt/tools/verification/rt-test/session-shell.sh" ~/.local/lib/unreal-rdp-shell/gnome-shell
PATH=~/.local/lib/unreal-rdp-shell:$PATH unreal-rdp --session headless --port 3390 \
    --cert ~/.config/unreal-rdp/tls.crt --key ~/.config/unreal-rdp/tls.key
```

With [running.md](running.md)'s systemd unit, put the PATH into the unit
(`Environment=PATH=%h/.local/lib/unreal-rdp-shell:/usr/local/bin:/usr/bin:/bin`).

Back to Ubuntu's packages: `sudo apt-mark unhold` the held packages, then
`sudo apt install --allow-downgrades` them from the archive and
`sudo apt purge mutter` if it was not installed before.

## 4. The client

As on 24.04: build
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) on the
machine you connect from and run `urdpc SERVER:3390`, or use any RDP client
with H.264 (mstsc, Windows App, FreeRDP with `/gfx:AVC444`).
