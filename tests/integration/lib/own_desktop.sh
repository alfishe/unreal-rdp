# SPDX-License-Identifier: GPL-3.0-or-later
# Sourced by every integration test: its test desktops leave the user's other
# sessions alone. Ubuntu's desktop icons extension (DING), when a shell
# starts, kills the icons of every session of the same user (it looks for
# them in /proc), so each test server made the icons of the user's own
# desktop restart. The tests' shells get the same session modes without it,
# from a data directory of the tests' own that comes first.
_own_modes=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)/scratch/test-data/gnome-shell/modes
mkdir -p "$_own_modes"
for _f in /usr/local/share/gnome-shell/modes/*.json /usr/share/gnome-shell/modes/*.json; do
    [ -f "$_f" ] && grep -q 'ding@rastersoft\.com' "$_f" || continue
    python3 - "$_f" "$_own_modes/$(basename "$_f")" <<'PY' || { echo "no session mode without DING" >&2; exit 1; }
import json, os, sys
mode = json.load(open(sys.argv[1]))
mode["enabledExtensions"] = [e for e in mode["enabledExtensions"] if e != "ding@rastersoft.com"]
tmp = "%s.%d" % (sys.argv[2], os.getpid())
with open(tmp, "w") as f:
    json.dump(mode, f)
os.replace(tmp, sys.argv[2])  # tests may run side by side
PY
done
export XDG_DATA_DIRS=${_own_modes%/gnome-shell/modes}:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}
unset _own_modes _f

# The compositor of the session on Wayland display $1: gnome-shell, or the
# mutter of a split desktop (mutter-rt, its gnome-shell is a client). Waits
# for it, a wrapper may start it; nothing after 10 s.
session_shell() {
    local p
    for _ in $(seq 1 40); do
        for p in $(pgrep -x 'gnome-shell|mutter'); do
            # not a wrapper script named gnome-shell (mutter-rt's
            # session-shell.sh): the process must run the compositor itself
            case $(basename "$(readlink "/proc/$p/exe" 2>/dev/null)") in
            gnome-shell | mutter) ;;
            *) continue ;;
            esac
            tr '\0' '\n' <"/proc/$p/cmdline" 2>/dev/null | grep -qxF -- "--wayland-display=$1" && echo "$p" && return
        done
        sleep 0.25
    done
    return 1
}

# Waits until the shell's overview on the session bus $1 stays closed (1 s);
# call it after the client connected, before starting the app. A shell opens
# the overview when it starts and keeps it open if it can grab the input at
# the end of its startup animation, which it can when the server's virtual
# input devices came in time: the test's app then opened as a small window in
# the overview (a full screen video drawn a quarter of the desktop small, 1
# run in 20). The server closes it (startup_overview.sh); this only waits.
no_overview() {
    local v quiet=0
    for _ in $(seq 1 150); do
        v=$(DBUS_SESSION_BUS_ADDRESS=$1 timeout 2 gdbus call --session -d org.gnome.Shell -o /org/gnome/Shell \
            -m org.freedesktop.DBus.Properties.Get org.gnome.Shell OverviewActive 2>/dev/null)
        case $v in
        *false*)
            quiet=$((quiet + 1))
            [ $quiet -ge 10 ] && return 0
            ;;
        *) quiet=0 ;;  # open, or the shell is not on the bus yet
        esac
        sleep 0.1
    done
    echo "FAIL: the shell's overview does not stay closed"
    return 1
}
