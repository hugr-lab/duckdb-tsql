# Sourced by the azure/*.sh scripts: settings, secrets (bench/.env.azure, chmod 600) and the helpers.
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
set -a; . ./.env; set +a
BENCH=${BENCH:-tdscap}
if [ ! -f .env.azure ]; then
  pw() { echo "$1$(openssl rand -base64 24 | tr -dc 'A-Za-z0-9' | head -c 20)"; }
  cat > .env.azure <<ENV
AZ_RG=${AZ_RG:-rg-tsql-eq}
AZ_LOC=${AZ_LOC:-germanywestcentral}
AZ_SUFFIX=$(openssl rand -hex 3)
ACI_SA_PASSWORD=$(pw 'Sa1!')
EQ_USER_PASSWORD=$(pw 'Eq1!')
SQLDB_ADMIN=eqadmin
SQLDB_ADMIN_PASSWORD=$(pw 'Db1!')
MASTER_KEY_PASSWORD=$(pw 'Mk1!')
ENV
fi
chmod 600 .env.azure
set -a; . ./.env.azure; set +a
FQDN="tsql-eq-$AZ_SUFFIX.$AZ_LOC.azurecontainer.io"
SQLDB="tsql-eq-$AZ_SUFFIX.database.windows.net"
# sqlcmd from the local bench container (it must be up): to the ACI SQL Server through the TLS proxy, as sa
aci_sql() { docker exec -i -e SQLCMDPASSWORD="$ACI_SA_PASSWORD" "$BENCH-mssql" /opt/mssql-tools18/bin/sqlcmd -S "$FQDN,1433" -U sa -N -b -W "$@"; }
# to the Elastic Query head database
head_sql() { docker exec -i -e SQLCMDPASSWORD="$SQLDB_ADMIN_PASSWORD" "$BENCH-mssql" /opt/mssql-tools18/bin/sqlcmd -S "$SQLDB" -d eqhead -U "$SQLDB_ADMIN" -N -l 120 -t 300 -W "$@"; }
# capdb and eq_user on the ACI SQL Server (empty after every start); the proxy redacts PASSWORD = '...' in its log
backend_setup() {
  for _ in $(seq 1 40); do aci_sql -l 10 -Q "SELECT 1" >/dev/null 2>&1 && break; sleep 10; done
  { sed -n '/^SET NOCOUNT ON/,/^CREATE VIEW/p' setup.sql.in | grep -v -i localdb; echo "GO"
    cat <<SQL
USE master;
IF SUSER_ID('eq_user') IS NULL CREATE LOGIN eq_user WITH PASSWORD = '$EQ_USER_PASSWORD', CHECK_POLICY = OFF;
GO
USE capdb;
IF USER_ID('eq_user') IS NULL CREATE USER eq_user FOR LOGIN eq_user;
ALTER ROLE db_datareader ADD MEMBER eq_user;
GRANT VIEW DEFINITION TO eq_user;
GO
SQL
  } | aci_sql -i /dev/stdin >/dev/null
  echo "backend ready: capdb and eq_user on $FQDN"
}
