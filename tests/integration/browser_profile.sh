#!/bin/bash
# Integration test: a browser started in the headless desktop opens there.
#
# Chrome keeps one process per profile, on the display it started on. If the
# user has Chrome open in another session, starting it in the headless
# desktop with the same profile only asks that process for a window, which
# then opens in the other session. The headless desktop therefore has its
# own browser profiles (CHROME_CONFIG_HOME).
#
# Starts unreal-rdp in headless mode, starts google-chrome with the
# environment gnome-shell gives the applications it launches, and checks that
# Chrome keeps running with its profile under CHROME_CONFIG_HOME, connected
# to the headless compositor. Skipped without google-chrome.
#
# Needs: an NVIDIA GPU, gnome-shell, google-chrome.
#
# usage: tests/integration/browser_profile.sh BUILD_DIR
# env:   TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3404), KEEP=1 keeps the work directory
set -u
build=${1:?usage: $0 BUILD_DIR}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3404}
if ! command -v google-chrome >/dev/null; then
    echo "SKIP: no google-chrome"
    exit 0
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/browser_profile.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

# the test's own profile directory: the default one may be in use by a
# headless desktop of a running server
CHROME_CONFIG_HOME=$work/config "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
display=$(grep -aoE "wayland display [^ ,]+" "$work/server.log" | cut -d' ' -f3)
shell=$(for p in $(pgrep -x gnome-shell); do
        tr '\0' ' ' <"/proc/$p/cmdline" | grep -qE -- "--wayland-display=$display( |\$)" && echo "$p"
    done | head -1)

fail=0
# what gnome-shell passes on: its environment, and the display it serves
mapfile -d '' shell_env <"/proc/$shell/environ"
if ! printf '%s\n' "${shell_env[@]}" | grep -qx "CHROME_CONFIG_HOME=$work/config"; then
    echo "FAIL: CHROME_CONFIG_HOME=$work/config is not in the shell's environment"
    fail=1
fi
env -i "${shell_env[@]}" WAYLAND_DISPLAY="$display" \
    google-chrome --no-first-run --no-default-browser-check about:blank >"$work/chrome.log" 2>&1 &
launcher=$!
sleep 8

lock=$(readlink "$work/config/google-chrome/SingletonLock" 2>/dev/null)
pid=${lock##*-}
if [ -z "$lock" ] || ! kill -0 "$pid" 2>/dev/null; then
    echo "FAIL: no Chrome running with the profile in $work/config"
    tail -5 "$work/chrome.log"
    fail=1
elif ! ss -xp 2>/dev/null | grep "pid=$pid," | grep -q .; then
    echo "FAIL: Chrome $pid has no unix sockets"
    fail=1
else
    # its Wayland connection: Chrome's end has as peer the inode of a socket
    # the compositor accepted on its display socket path
    peers=$(ss -xpH 2>/dev/null | awk -v p="pid=$pid," 'index($0, p) {print $8}' | sort -u)
    accepted=$(ss -xpH 2>/dev/null | awk -v p="pid=$shell," -v d="/$display" \
        'index($0, p) && substr($5, length($5) - length(d) + 1) == d {print $6}' | sort -u)
    if [ -n "$(comm -12 <(echo "$peers") <(echo "$accepted"))" ]; then
        echo "ok: Chrome $pid runs with its own profile, connected to $display"
    else
        echo "FAIL: Chrome $pid is not connected to $display"
        fail=1
    fi
fi
kill "$launcher" 2>/dev/null
[ -n "$pid" ] && kill "$pid" 2>/dev/null
sleep 1
kill -TERM "$srv"
wait "$srv" 2>/dev/null
[ $fail -eq 0 ] && echo PASS
exit $fail
