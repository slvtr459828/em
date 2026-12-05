#!/usr/bin/env bash
# haproxy for bench/run.sh ONLY=http (plans/http.md): `http-request return` for the two paths of the common
# contract, nbthread 1, no logs, keep-alive. The 4096 B body comes from a file that haproxy loads into memory at
# startup (a config line is limited to 2 KiB). usage: bench/http/haproxy.sh port [workers [tls] [h2]]; execs haproxy in
# the foreground (apt: haproxy). The config is generated into build/$(uname -m)/bench-http/haproxy-$port/. tls: HTTPS
# with the certificate of bench/http/cert.sh, TLS 1.2+, TLS 1.3 suite AES-256-GCM only, group X25519 only, ALPN http/1.1 only
# (alpn http/1.1: haproxy offers h2 by default): the policy of every TLS server of the bench.
# h2 (ONLY=h2, plans/http2.md): the bind takes HTTP/2: with tls `alpn h2` (the rest of the TLS policy unchanged), without it
# `proto h2` (h2c prior knowledge: HTTP/2 only, no HTTP/1 on that port).
set -euo pipefail
PORT=${1:?usage: $0 port [workers]}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
D=$ROOT/build/$(uname -m)/bench-http/haproxy-$PORT
mkdir -p "$D"
bind='' tls=0 h2=0
for a in "${@:3}"; do
    case $a in tls) tls=1 ;; h2) h2=1 ;; *) echo "usage: $0 port [workers [tls] [h2]]" >&2; exit 2 ;; esac
done
if ((tls)); then
    bind=" ssl crt $("$ROOT/bench/http/cert.sh")/bundle.pem ssl-min-ver TLSv1.2 ciphersuites TLS_AES_256_GCM_SHA384 curves X25519 alpn $( ((h2)) && echo h2 || echo http/1.1)"
elif ((h2)); then bind=' proto h2'; fi
head -c 4096 /dev/zero | tr '\0' x >"$D/4k.txt"
cat >"$D/haproxy.cfg" <<CONF
global
    nbthread ${2:-1}
    maxconn 20000
defaults
    mode http
    timeout client 3600s
    timeout server 3600s
    timeout connect 5s
frontend f
    bind 127.0.0.1:$PORT$bind
    http-request return status 200 content-type text/plain string "Hello, World!" if { path / }
    http-request return status 200 content-type text/plain file $D/4k.txt if { path /4k }
    http-request return status 404
CONF
exec haproxy -db -f "$D/haproxy.cfg"
