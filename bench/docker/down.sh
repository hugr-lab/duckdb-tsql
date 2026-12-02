#!/bin/bash
# Removes the local bench containers and network (logs and .env stay).
cd "$(dirname "$0")/.."
set -a; [ -f .env ] && . ./.env; set +a
BENCH=${BENCH:-tdscap}
docker rm -f "$BENCH-mssql" "$BENCH-proxy" "$BENCH-proxy-tls" "$BENCH-proxy-fed" >/dev/null 2>&1
docker network rm "$BENCH" >/dev/null 2>&1
echo "bench down: $BENCH"
