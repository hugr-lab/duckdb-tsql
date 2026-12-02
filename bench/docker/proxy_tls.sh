#!/bin/bash
# A second proxy that terminates TLS inside PRELOGIN (as the door must): <BENCH>-proxy-tls on :14332, a self-signed
# certificate in bench/tls (gitignored), logs in bench/logs-tls. Try: sqlcmd -S <BENCH>-proxy-tls,14332 -N -C.
set -euo pipefail
cd "$(dirname "$0")/.."
set -a; . ./.env; set +a
BENCH=${BENCH:-tdscap}
mkdir -p tls && chmod 700 tls
[ -f tls/key.pem ] || openssl req -x509 -newkey rsa:2048 -nodes -keyout tls/key.pem -out tls/cert.pem -days 30 \
  -subj "/CN=$BENCH-proxy-tls" -addext "subjectAltName=DNS:$BENCH-proxy-tls,DNS:$BENCH-proxy-fed" 2>/dev/null
chmod 600 tls/key.pem
docker rm -f "$BENCH-proxy-tls" >/dev/null 2>&1 || true
docker run -d --name "$BENCH-proxy-tls" --network "$BENCH" -v "$PWD":/cap -e LISTEN_PORT=14332 -e LOGDIR=/cap/logs-tls \
  -e UPSTREAM_HOST="$BENCH-mssql" -e TLS_CERT=/cap/tls/cert.pem -e TLS_KEY=/cap/tls/key.pem \
  python:3.11-slim python -u /cap/proxy.py >/dev/null
echo "tls proxy: $BENCH-proxy-tls:14332"
