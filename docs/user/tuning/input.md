# Input: keyboard and pointer

Keys arrive as RDP scancodes, are mapped to evdev codes and go to mutter's
RemoteDesktop session (`NotifyKeyboardKeycode`); the pointer moves in
absolute coordinates on the screencast stream; buttons and wheel map to
evdev buttons and discrete wheel steps.

## Key repeat is the compositor's

RDP clients send a held key as repeated key-down events. The server drops
those (src/rdp/peer.cpp): mutter repeats a held key on its own, by the
session's settings, and both together would type double. So repeat timing
is set on the Linux side, for the user:

```sh
gsettings get org.gnome.desktop.peripherals.keyboard repeat            # true
gsettings get org.gnome.desktop.peripherals.keyboard delay             # ms before repeating (500)
gsettings get org.gnome.desktop.peripherals.keyboard repeat-interval   # ms between repeats (30)
```

What this means remotely: the key-up travels the network too. If it is
delayed by more than `delay` (a stalled Wi-Fi link, a burst of packet
loss), the compositor starts repeating and the user gets extra
characters. On a LAN the delay is a few ms and nothing happens. On
jittery links:

```sh
gsettings set org.gnome.desktop.peripherals.keyboard delay 600
```

Turning `repeat` off removes the risk and the repeat both.

## Held keys at disconnect

Keys and buttons still down when the connection drops are released by the
server, so a lost connection does not leave Ctrl or a mouse button stuck
in the desktop.

## Pointer

`--cursor metadata` (the default) sends the pointer's shape apart and the
client draws it locally: pointer motion shows at the client's own frame
rate with no round trip and costs no video frames. `--cursor embedded`
draws it into the video (every move is a frame, delayed like the video):
only for clients that cannot draw a cursor, or for A/B.

## Things that make input feel late

Input itself takes the network one way (~2 ms on a LAN); what the user
feels is input plus the reaction on screen, i.e. the video path
([video.md](video.md)). With urdpc `--av-sync` the reaction also waits for
the sound; leave it off for interactive work.
