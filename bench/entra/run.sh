#!/bin/bash
# Entra bench, step 3: creates DUCK_ENTRA, hugr_automation and the Agent job, queries as hugr_automation, runs the job and
# prints its history and the token claims the proxy saw.
set -euo pipefail
cd "$(dirname "$0")/.."
set -a; . ./.env; . ./.env.entra; set +a
BENCH=${BENCH:-tdscap}
python3 -c '
import os, sys
s = open("entra/linked_server.sql.in").read()
for k in ("AUTO_PASSWORD", "AGENT_APP", "AGENT_SECRET"):
    s = s.replace("{{%s}}" % k, os.environ[k])
sys.stdout.write(s.replace("{{BENCH}}", os.environ.get("BENCH", "tdscap")))
' | ./sql.sh -i /dev/stdin >/dev/null
echo "--- hugr_automation, direct:"
docker exec -e SQLCMDPASSWORD="$AUTO_PASSWORD" "$BENCH-mssql" /opt/mssql-tools18/bin/sqlcmd -S localhost \
  -U hugr_automation -C -W -h -1 -Q "SET NOCOUNT ON; SELECT who FROM OPENQUERY(DUCK_ENTRA, 'SELECT SUSER_SNAME() AS who')"
echo "--- Agent job:"
./sql.sh -d msdb -Q "SET NOCOUNT ON; EXEC sp_start_job @job_name = N'hugr_probe'; WAITFOR DELAY '00:00:12';
  SELECT TOP 2 h.step_id, h.run_status, LEFT(h.message, 300) AS message FROM msdb.dbo.sysjobhistory h
  JOIN msdb.dbo.sysjobs j ON j.job_id = h.job_id WHERE j.name = N'hugr_probe' ORDER BY h.instance_id DESC"
echo "--- claims seen by the proxy:"
grep 'FEDAUTH_CLAIMS' logs-fed/capture.log | tail -1 | cut -c1-400
