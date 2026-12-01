#!/bin/sh
# Creates a self-signed TLS certificate and key for unreal-rdp.
# usage: tools/make-cert.sh [DIR]   (default: ~/.config/unreal-rdp)
set -eu
dir=${1:-"${XDG_CONFIG_HOME:-$HOME/.config}/unreal-rdp"}
mkdir -p "$dir"
umask 077
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/CN=$(hostname)" \
    -keyout "$dir/tls.key" -out "$dir/tls.crt" 2>/dev/null
echo "certificate: $dir/tls.crt"
echo "key:         $dir/tls.key"
