#!/bin/bash
# Local bench: network <BENCH>, SQL Server 2025 <BENCH>-mssql (127.0.0.1:<MSSQL_PORT>, Agent on) and the logging proxy
# <BENCH>-proxy (plain TDS on :14330, bench/ mounted at /cap, logs in bench/logs), then setup.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
[ -f .env ] || cp .env.example .env
set -a; . ./.env; set +a
BENCH=${BENCH:-tdscap}; MSSQL_PORT=${MSSQL_PORT:-14331}
MSSQL_IMAGE=${MSSQL_IMAGE:-mcr.microsoft.com/mssql/server:2025-latest}
if [ -z "${MSSQL_SA_PASSWORD:-}" ]; then
  MSSQL_SA_PASSWORD="Sa1!$(openssl rand -base64 24 | tr -dc 'A-Za-z0-9' | head -c 20)"
  grep -v '^MSSQL_SA_PASSWORD=' .env > .env.tmp
  echo "MSSQL_SA_PASSWORD=$MSSQL_SA_PASSWORD" >> .env.tmp
  mv .env.tmp .env
fi
chmod 600 .env
export MSSQL_SA_PASSWORD
docker network inspect "$BENCH" >/dev/null 2>&1 || docker network create "$BENCH" >/dev/null
docker run -d --name "$BENCH-mssql" --network "$BENCH" -p "127.0.0.1:$MSSQL_PORT:1433" \
  -e ACCEPT_EULA=Y -e MSSQL_PID=Developer -e MSSQL_AGENT_ENABLED=true -e MSSQL_SA_PASSWORD "$MSSQL_IMAGE" >/dev/null
docker run -d --name "$BENCH-proxy" --network "$BENCH" -v "$PWD":/cap -e LOGDIR=/cap/logs \
  -e UPSTREAM_HOST="$BENCH-mssql" python:3.11-slim python -u /cap/proxy.py >/dev/null
for _ in $(seq 1 60); do
  ./sql.sh -Q "SELECT 1" >/dev/null 2>&1 && break
  sleep 2
done
./setup.sh
echo "bench up: $BENCH-mssql on 127.0.0.1:$MSSQL_PORT, proxy $BENCH-proxy:14330, logs in bench/logs"
