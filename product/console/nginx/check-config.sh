#!/bin/sh
# Let an nginx built like the shipped one load both profiles. Nothing is started.
set -eu
umask 077

[ "$#" -eq 1 ] && [ -x "$1" ] || { echo "usage: $0 /path/to/nginx" >&2; exit 64; }
nginx=$1
profiles=$(CDPATH='' cd "$(dirname "$0")" && pwd)
support=$(CDPATH='' cd "$(dirname "$nginx")/../conf" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/aula-nginx-check.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir "$work/ui" "$work/log" "$work/tls"
cp "$support/mime.types" "$support/fastcgi_params" "$work/"
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=console.invalid \
    -keyout "$work/tls/server.key" -out "$work/tls/server.crt" 2>/dev/null
for profile in nginx.conf nginx-qemu-dev.conf; do
    sed -e "s#/var/lib/aula-console/ui#$work/ui#g" -e "s#/var/log/aula-console#$work/log#g" \
        -e "s#/etc/aula-console/tls#$work/tls#g" -e "s#/run/aula-nginx.pid#$work/nginx.pid#" \
        "$profiles/$profile" > "$work/$profile"
    "$nginx" -p "$work" -e "$work/log/start.log" -c "$work/$profile" -t
done
