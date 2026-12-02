#!/bin/bash
# Entra bench, step 2: the proxy that ends the client's login itself (the front's job): its own PRELOGIN answer
# (FEDAUTHREQUIRED, MARS echoed), TLS, FEDAUTHINFO with this tenant's STS and api://<door> as SPN, the FEDAUTH_TOKEN
# (claims logged, never the token), then its own SQL login upstream. <BENCH>-proxy-fed on :14333, logs in logs-fed.
set -euo pipefail
cd "$(dirname "$0")/.."
set -a; . ./.env; . ./.env.entra; set +a
BENCH=${BENCH:-tdscap}
[ -f tls/key.pem ] || ./docker/proxy_tls.sh >/dev/null
docker rm -f "$BENCH-proxy-fed" >/dev/null 2>&1 || true
UPSTREAM_PASSWORD="$MSSQL_SA_PASSWORD" docker run -d --name "$BENCH-proxy-fed" --network "$BENCH" -v "$PWD":/cap \
  -e LISTEN_PORT=14333 -e LOGDIR=/cap/logs-fed -e UPSTREAM_HOST="$BENCH-mssql" \
  -e TLS_CERT=/cap/tls/cert.pem -e TLS_KEY=/cap/tls/key.pem \
  -e FEDAUTH_STS="https://login.microsoftonline.com/$ENTRA_TENANT" -e FEDAUTH_SPN="api://$DOOR_APP" \
  -e UPSTREAM_USER=sa -e UPSTREAM_PASSWORD python:3.11-slim python -u /cap/proxy.py >/dev/null
echo "fedauth proxy: $BENCH-proxy-fed:14333"
