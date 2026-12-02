#!/bin/bash
# Run T-SQL in the bench SQL Server as sa: ./sql.sh [-d db] -i file.sql | ./sql.sh -Q "query"
set -a; . "$(dirname "$0")/.env"; set +a
docker exec -i -e SQLCMDPASSWORD="$MSSQL_SA_PASSWORD" "${BENCH:-tdscap}-mssql" /opt/mssql-tools18/bin/sqlcmd \
  -S localhost -U sa -C -b -W -s '|' "$@"
