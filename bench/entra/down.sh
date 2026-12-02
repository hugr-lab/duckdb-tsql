#!/bin/bash
# Entra bench, cleanup: the job, DUCK_ENTRA, hugr_automation and the FEDAUTH proxy; the app registrations are deleted
# and purged from the tenant's deleted items (otherwise restorable for 30 days, secret included).
set -uo pipefail
cd "$(dirname "$0")/.."
set -a; . ./.env; [ -f .env.entra ] && . ./.env.entra; set +a
BENCH=${BENCH:-tdscap}
./sql.sh -Q "SET NOCOUNT ON;
  IF EXISTS (SELECT 1 FROM msdb.dbo.sysjobs WHERE name = N'hugr_probe') EXEC msdb.dbo.sp_delete_job @job_name = N'hugr_probe';
  IF EXISTS (SELECT 1 FROM sys.servers WHERE name = N'DUCK_ENTRA') EXEC sp_dropserver N'DUCK_ENTRA', 'droplogins';
  IF SUSER_ID(N'hugr_automation') IS NOT NULL DROP LOGIN hugr_automation;" >/dev/null
docker rm -f "$BENCH-proxy-fed" >/dev/null 2>&1
for app in "${DOOR_APP:-}" "${AGENT_APP:-}"; do
  [ -n "$app" ] || continue
  name=$(az ad app show --id "$app" --query displayName -o tsv 2>/dev/null) || continue
  az ad app delete --id "$app"
  id=$(az rest --method GET --url "https://graph.microsoft.com/v1.0/directory/deletedItems/microsoft.graph.application?\$filter=appId eq '$app'" --query 'value[0].id' -o tsv)
  [ -n "$id" ] && az rest --method DELETE --url "https://graph.microsoft.com/v1.0/directory/deletedItems/$id"
  echo "deleted and purged: $name"
done
rm -f .env.entra
