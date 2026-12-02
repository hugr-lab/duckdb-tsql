#!/bin/bash
# Elastic Query bench: resource group, Azure SQL Database (free offer, else Basic) as the head database, ACI with SQL
# Server + the TLS proxy + certbot, the backend database and the external data source/table. The local bench
# (docker/up.sh) must be up: its sqlcmd does the setup. Delete everything with azure/down.sh.
. "$(dirname "$0")/common.sh"
[ "$(az provider show -n Microsoft.ContainerInstance --query registrationState -o tsv)" = Registered ] || \
  az provider register -n Microsoft.ContainerInstance --wait
az group create -n "$AZ_RG" -l "$AZ_LOC" --tags purpose=tsql-elastic-query-bench -o none
az sql server create -g "$AZ_RG" -n "tsql-eq-$AZ_SUFFIX" -l "$AZ_LOC" --admin-user "$SQLDB_ADMIN" \
  --admin-password "$SQLDB_ADMIN_PASSWORD" --minimal-tls-version 1.2 -o none
az sql db create -g "$AZ_RG" -s "tsql-eq-$AZ_SUFFIX" -n eqhead -e GeneralPurpose -f Gen5 -c 2 --compute-model Serverless \
  --use-free-limit --free-limit-exhaustion-behavior AutoPause -o none 2>/dev/null || \
  az sql db create -g "$AZ_RG" -s "tsql-eq-$AZ_SUFFIX" -n eqhead --service-objective Basic -o none
MYIP=$(curl -s https://api.ipify.org)
az sql server firewall-rule create -g "$AZ_RG" -s "tsql-eq-$AZ_SUFFIX" -n bench --start-ip-address "$MYIP" \
  --end-ip-address "$MYIP" -o none
YAML=$(mktemp)
trap 'rm -f "$YAML"' EXIT
PROXY_B64=$(base64 < proxy.py | tr -d '\n') LOC="$AZ_LOC" SUFFIX="$AZ_SUFFIX" FQDN="$FQDN" python3 -c '
import os, sys
s = open("azure/aci.yaml.in").read()
for k in ("LOC", "SUFFIX", "FQDN", "PROXY_B64", "ACI_SA_PASSWORD"):
    s = s.replace("{{%s}}" % k, os.environ[k])
sys.stdout.write("\n".join(l for l in s.splitlines() if not l.startswith("#")) + "\n")
' > "$YAML"
az container create -g "$AZ_RG" --file "$YAML" -o none
rm -f "$YAML"
for _ in $(seq 1 30); do
  st=$(az container show -g "$AZ_RG" -n tsql-eq --query "containers[?name=='certbot'].instanceView.currentState.state | [0]" -o tsv)
  [ "$st" = Terminated ] && break
  sleep 10
done
backend_setup
cat <<SQL | head_sql -b -i /dev/stdin >/dev/null
SET NOCOUNT ON;
IF NOT EXISTS (SELECT * FROM sys.symmetric_keys WHERE name = '##MS_DatabaseMasterKey##')
    CREATE MASTER KEY ENCRYPTION BY PASSWORD = '$MASTER_KEY_PASSWORD';
IF NOT EXISTS (SELECT * FROM sys.database_scoped_credentials WHERE name = 'duckcred')
    CREATE DATABASE SCOPED CREDENTIAL duckcred WITH IDENTITY = 'eq_user', SECRET = '$EQ_USER_PASSWORD';
IF NOT EXISTS (SELECT * FROM sys.external_data_sources WHERE name = 'duck')
    CREATE EXTERNAL DATA SOURCE duck WITH (TYPE = RDBMS, LOCATION = '$FQDN', DATABASE_NAME = 'capdb', CREDENTIAL = duckcred);
GO
IF OBJECT_ID('dbo.t1') IS NULL
    CREATE EXTERNAL TABLE dbo.t1 (id int NOT NULL, name nvarchar(50) NULL, code varchar(10) NULL, amount decimal(18,4) NULL,
        created datetime2(3) NULL, flag bit NULL, uid uniqueidentifier NULL, f float NULL, d date NULL, big bigint NULL)
    WITH (DATA_SOURCE = duck, SCHEMA_NAME = 'dbo', OBJECT_NAME = 't1');
SQL
echo "elastic query bench up: head $SQLDB/eqhead -> $FQDN (azure/query.sh runs the scenarios)"
