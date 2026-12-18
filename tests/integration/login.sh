#!/bin/bash
# Integration test: login with a user name and password (TLS security, the
# password in the Client Info PDU, checked through PAM - as with xrdp).
#
# Most cases use PAM service files of the test's own (--pam-confdir) with the
# test module tests/pam/pam_urdp_test.so, so no real password is needed:
#   - right password: the session starts, also for "DOMAIN\user"
#   - wrong password, another user, no password, expired password, a second
#     prompt (one-time code): refused before the desktop is shown, with
#     Set Error Info "denied", and the reason in the server log
# Then with the system's PAM (pam_unix): a wrong password is refused. And
# --insecure-no-auth lets everyone in (the A/B switch).
# The same with xfreerdp (FreeRDP's client, under Xvfb) when XFREERDP is set:
# it negotiates like mstsc and Windows App (offers NLA and TLS, gets TLS).
#
# Needs: a GPU, gnome-shell, urdpc-probe from unreal-rdp-client;
# for xfreerdp: Xvfb (xvfb-run).
#
# usage: tests/integration/login.sh BUILD_DIR
# env:   URDPC_PROBE  client (default: urdpc-probe on PATH)
#        XFREERDP     xfreerdp binary (optional)
#        TLS_CERT, TLS_KEY (default: ~/.config/unreal-rdp/tls.{crt,key})
#        PORT (3411), KEEP=1 keeps the work directory
set -u
. "$(dirname "$0")/lib/own_desktop.sh"
build=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
probe=${URDPC_PROBE:-urdpc-probe}
xfreerdp=${XFREERDP:-}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3411}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/login.XXXXXX")
srv=
cleanup()
{
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

me=$(id -un)
module=$build/pam_urdp_test.so
[ -f "$module" ] || { echo "FAIL: no $module (build with tests)"; exit 1; }
mkdir -p "$work/pam"
users="users=$me:right-pw,someone:other-pw"
printf 'auth required %s %s\naccount required %s\n' "$module" "$users" "$module" >"$work/pam/urdp-test"
printf 'auth required %s %s\naccount required %s expired=%s\n' "$module" "$users" "$module" "$me" \
    >"$work/pam/urdp-expired"
printf 'auth required %s %s twoprompts\naccount required %s\n' "$module" "$users" "$module" >"$work/pam/urdp-otp"

fail=0
bad()
{
    echo "FAIL: $*"
    fail=1
}

# NAME SERVER-ARGS...: (re)starts the server
start_server()
{
    local name=$1
    shift
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    "$build/unreal-rdp" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$cert" --key "$key" "$@" >"$work/server-$name.log" 2>&1 &
    srv=$!
    slog=$work/server-$name.log
    for _ in $(seq 1 60); do grep -q listening "$slog" && break; sleep 0.5; done
}

# NAME USER PASSWORD: connects the probe; the session must start
ok()
{
    local n=$1
    "$probe" -s 1280x720 -t 4 -u "$2" -p "$3" 127.0.0.1:"$port" >"$work/$n.log" 2>&1 || bad "$n: the client failed"
    grep -q "^reset graphics" "$work/$n.log" || bad "$n: no session"
}

# NAME USER PASSWORD REASON: connects the probe; must be refused, REASON in
# the server log
refused()
{
    local n=$1
    local before
    before=$(grep -c "login refused" "$slog")
    "$probe" -s 1280x720 -t 10 -u "$2" -p "$3" 127.0.0.1:"$port" >"$work/$n.log" 2>&1
    grep -q "^reset graphics" "$work/$n.log" && bad "$n: the session started"
    grep -q "server denied the connection" "$work/$n.log" || bad "$n: the client was not told why"
    [ "$(grep -c "login refused" "$slog")" -gt "$before" ] || bad "$n: not refused by the server"
    grep "login refused" "$slog" | tail -1 | grep -q "$4" || bad "$n: reason is not '$4'"
}

start_server test --pam-confdir "$work/pam" --pam-service urdp-test
ok right "$me" right-pw
grep -q "user $me logged in" "$slog" || bad "right: not logged"
# the probe offers NLA too (as mstsc does) and gets TLS
grep -q "client offers TLS\(+NLA[^,]*\)\?, using TLS$" "$slog" || bad "right: security not logged"
ok domain "WORKSTATION\\$me" right-pw
refused wrong "$me" wrong-pw "wrong user name or password"
refused prefix "$me" right "wrong user name or password"
refused other someone other-pw "user not allowed"
refused empty "$me" "" "no credentials"
grep -q "right-pw\|wrong-pw\|other-pw" "$slog" && bad "a password is in the server log"

start_server expired --pam-confdir "$work/pam" --pam-service urdp-expired
refused expired "$me" right-pw "password expired"
start_server otp --pam-confdir "$work/pam" --pam-service urdp-otp
refused otp "$me" right-pw "wrong user name or password"

# the system's PAM: pam_unix through the "other" service
start_server system --pam-service urdp-no-such-service
refused system "$me" "surely-not-the-password" "wrong user name or password"

start_server noauth --insecure-no-auth
ok noauth "$me" ""

if [ -n "$xfreerdp" ]; then
    start_server xf --pam-confdir "$work/pam" --pam-service urdp-test
    # NAME PASSWORD: runs xfreerdp for a few seconds
    xf()
    {
        timeout 12 xvfb-run -a "$xfreerdp" /v:127.0.0.1:"$port" /u:"$me" /p:"$2" /cert:ignore \
            /size:1280x720 /gfx:AVC420 >"$work/xf-$1.log" 2>&1
    }
    xf right right-pw
    grep -q "user $me logged in" "$slog" || bad "xfreerdp: not logged in"
    grep -q "starting the stream\|client .* asks for" "$slog" || bad "xfreerdp: no session"
    # like mstsc and Windows App: offers NLA too, goes on with TLS
    grep -q "client offers TLS+NLA.*, using TLS$" "$slog" || bad "xfreerdp: not TLS after offering NLA"
    xf wrong wrong-pw
    [ "$(grep -c "login refused" "$slog")" -ge 1 ] || bad "xfreerdp: wrong password not refused"
    grep -q "ERRINFO_SERVER_DENIED_CONNECTION" "$work/xf-wrong.log" || bad "xfreerdp: not told why"
    grep -q "client_auto_reconnect\|Network disconnect" "$work/xf-wrong.log" && bad "xfreerdp: tries to reconnect"
    [ "$(grep -c "login refused" "$slog")" -eq 1 ] || bad "xfreerdp: more than one attempt"
fi

if [ $fail -ne 0 ]; then
    for f in "$work"/server-*.log; do
        echo "--- $f"
        grep -aE "login|refused|logged|error" "$f" | tail -8
    done
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
