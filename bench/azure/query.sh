#!/bin/bash
# Runs the Elastic Query scenarios in the head database and saves the proxy's log to logs/eq_capture.log.
# The idle-close scenario (31) touches the proxy's kill trigger 15 s in, through `az container exec`.
. "$(dirname "$0")/common.sh"
mkdir -p logs/results
head_sql -i /dev/stdin < scenarios/30_elastic_query.sql > logs/results/30_elastic_query.out 2>&1
( head_sql -i /dev/stdin < scenarios/31_elastic_query_kill_idle.sql > logs/results/31_elastic_query_kill_idle.out 2>&1 ) &
sleep 15
timeout 60 az container exec -g "$AZ_RG" -n tsql-eq --container-name proxy --exec-command "touch /cap/logs/kill" \
  </dev/null >/dev/null 2>&1 || true
wait
az container logs -g "$AZ_RG" -n tsql-eq --container-name proxy > logs/eq_capture.log
tail -n 3 logs/results/30_elastic_query.out logs/results/31_elastic_query_kill_idle.out
