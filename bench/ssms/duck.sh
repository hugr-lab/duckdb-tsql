#!/bin/bash
# After prepare.sh: a build of the extension from GitHub, a door and a linked server on the VM: duck.sh <run id of distribution.yml>
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
gh run download "$1" -n tsql-v2.0.1-extension-windows_amd64 -D "$work"
openssl req -x509 -newkey rsa:2048 -nodes -days 7 -subj /CN=localhost -keyout "$work/key.pem" -out "$work/cert.pem" 2>/dev/null
cp ssms/door.sql "$work/"
(cd "$work" && zip -q door.zip tsql.duckdb_extension cert.pem key.pem door.sql)
push_files "$work/door.zip" ssms/duck.sql ssms/walk.ps1
remote ssms/fetch.ps1 Url="$(files_url)" Names=door.zip,duck.sql,walk.ps1
remote ssms/door.ps1
