#!/bin/bash
# Runs every scenario (or the ones given) through the DUCK linked server, one capture segment each.
# Output: logs/capture.log, logs/capture.jsonl (proxy), logs/results/<scenario>.out (sqlcmd).
cd "$(dirname "$0")"
mkdir -p logs/results
for f in ${@:-scenarios/[0-2]*.sql}; do
  name=$(basename "$f" .sql)
  echo "setup" > logs/scenario
  ./sql.sh -Q "DBCC FREEPROCCACHE WITH NO_INFOMSGS" >/dev/null 2>&1
  echo "$name" > logs/scenario
  ./sql.sh -d localdb -i /dev/stdin < "$f" > "logs/results/$name.out" 2>&1
  echo "$name: exit $? $(grep -c '^Msg ' "logs/results/$name.out") errors"
  sleep 1
done
echo "idle" > logs/scenario
