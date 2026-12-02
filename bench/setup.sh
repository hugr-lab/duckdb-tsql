#!/bin/bash
# Creates capdb, localdb and the DUCK linked server (MSOLEDBSQL through <BENCH>-proxy:14330).
set -euo pipefail
cd "$(dirname "$0")"
set -a; . ./.env; set +a
python3 -c '
import os, sys
s = open("setup.sql.in").read()
sys.stdout.write(s.replace("{{SA_PASSWORD}}", os.environ["MSSQL_SA_PASSWORD"]).replace("{{BENCH}}", os.environ.get("BENCH", "tdscap")))
' | ./sql.sh -i /dev/stdin >/dev/null
echo "setup done: capdb, localdb, linked server DUCK"
