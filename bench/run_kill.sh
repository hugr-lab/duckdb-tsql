#!/bin/bash
# ./run_kill.sh scenarios/26_kill_idle_same_session.sql [seconds]: runs a scenario and touches logs/kill after the
# given seconds (default 3) - the proxy then closes every connection (FIN), as a front closing idle connections would.
cd "$(dirname "$0")"
mkdir -p logs/results
name=$(basename "$1" .sql)
echo "$name" > logs/scenario
( sleep "${2:-3}"; touch logs/kill ) &
./sql.sh -d localdb -i /dev/stdin < "$1" > "logs/results/$name.out" 2>&1
echo "$name: exit $?"
wait
echo "idle" > logs/scenario
