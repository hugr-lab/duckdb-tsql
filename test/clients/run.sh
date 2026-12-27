#!/usr/bin/env bash
# Real clients against the door: ODBC and FreeTDS from Python, go-mssqldb and sqlcmd. What they print is compared with
# expected/, which the same programs printed for SQL Server 2025.
#
#   test/clients/run.sh [<extension file>] [<duckdb binary>]
#   TSQL_CLIENTS_PASSWORD=... test/clients/run.sh record <host> <port> <user>     writes expected/ from a SQL Server
#
# pushdown.py asks what a linked server pushes; linked_pushdown.py writes its queries, by hand.
# Then many connections at once (go/load): more than a door lets wait before their login.
#
# Needs python3 with venv, go 1.26 and, on Linux, the ODBC driver's libltdl7, libkrb5-3 and libgssapi-krb5-2. The clients, at the versions of requirements.txt, go/go.mod and SQLCMD, go to build/clients.
set -euo pipefail
SQLCMD=v1.11.0

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="$root/build/clients"
mkdir -p "$work"
export GOWORK=off PYTHONDONTWRITEBYTECODE=1

[ -x "$work/venv/bin/python" ] || python3 -m venv "$work/venv"
"$work/venv/bin/pip" install --quiet --disable-pip-version-check -r "$here/requirements.txt"
(cd "$here/go" && go build -o "$work/go-client" . && go build -o "$work/go-load" ./load &&
	go build -o "$work/go-token" ./token)
[ -x "$work/sqlcmd-$SQLCMD" ] ||
	{ GOBIN="$work" go install "github.com/microsoft/go-sqlcmd/cmd/modern@$SQLCMD" && mv "$work/modern" "$work/sqlcmd-$SQLCMD"; }

# <directory> <host> <port> <user>: all clients at once, each into a file of its own
clients() {
	local out=$1 host=$2 port=$3 user=$4 failed=0 pids=()
	(cd "$here" && exec "$work/venv/bin/python" odbc.py "$host" "$port" "$user") >"$out/odbc.txt" 2>&1 & pids+=($!)
	(cd "$here" && exec "$work/venv/bin/python" freetds.py "$host" "$port" "$user") >"$out/freetds.txt" 2>&1 & pids+=($!)
	(cd "$here" && exec "$work/venv/bin/python" pushdown.py "$host" "$port" "$user") >"$out/pushdown.txt" 2>&1 & pids+=($!)
	(cd "$here/go" && exec "$work/go-client" "$host" "$port" "$user") >"$out/go.txt" 2>&1 & pids+=($!)
	(cd "$here" && SQLCMDPASSWORD="$TSQL_CLIENTS_PASSWORD" exec "$work/sqlcmd-$SQLCMD" -S "tcp:$host,$port" -U "$user" \
		-C -W -s '|' -i sqlcmd.sql) >"$out/sqlcmd.txt" 2>&1 & pids+=($!)
	for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
	return $failed
}

if [ "${1:-}" = record ]; then
	clients "$here/expected" "$2" "$3" "$4"
	exit
fi

ext="${1:-$root/build/release/extension/tsql/tsql.duckdb_extension}"
duckdb="${2:-$root/build/release/duckdb}"
[ -f "$ext" ] || { echo "clients: no extension at $ext" >&2; exit 1; }
[ -x "$duckdb" ] || { echo "clients: no duckdb CLI at $duckdb" >&2; exit 1; }
export TSQL_CLIENTS_PASSWORD=a-test-password

tmp="$(mktemp -d)"
door=
trap '[ -z "$door" ] || { kill "$door" && wait "$door"; } 2>/dev/null || true; rm -rf "$tmp"' EXIT
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$tmp/key.pem" -out "$tmp/cert.pem" -days 2 -subj /CN=localhost 2>/dev/null
mkfifo "$tmp/in"
# before their writers, which open them only when this side has opened the pipe, and may be slower than the first look
touch "$tmp/door.log" "$tmp/toy.log"
# -batch: the answers come at once, not when the CLI ends
"$duckdb" -unsigned -batch -csv -noheader <"$tmp/in" >"$tmp/door.log" 2>&1 & door=$!
exec 3>"$tmp/in"
cat >&3 <<SQL
SET memory_limit = '4GB';
SET secret_directory = '$tmp/secrets';
LOAD '$ext';
CREATE SECRET r (TYPE tsql_login, USER 'reader', PASSWORD '$TSQL_CLIENTS_PASSWORD');
CALL tsql_serve('tds://127.0.0.1:0', cert := '$tmp/cert.pem', key := '$tmp/key.pem');
SQL
port=
for _ in $(seq 100); do
	port="$(sed -n 's|.*tds://127.0.0.1:\([0-9]*\).*|\1|p' "$tmp/door.log")"
	[ -z "$port" ] || break
	sleep 0.1
done
[ -n "$port" ] || { echo "clients: the door did not open:" >&2; cat "$tmp/door.log" >&2; exit 1; }

mkdir "$tmp/out"
status=0
clients "$tmp/out" 127.0.0.1 "$port" reader || { echo "clients: a client ended with an error" >&2; status=1; }
for expected in "$here"/expected/*.txt; do
	name="$(basename "$expected")"
	if diff -u "$expected" "$tmp/out/$name"; then
		echo "clients: $name ok, $(wc -l <"$expected" | tr -d ' ') lines"
	else
		status=1
	fi
done
"$work/go-load" 127.0.0.1 "$port" reader 250 5 || status=1

# a sign-in by token needs a platform: the C++ test's
door_test="$root/build/release/extension/tsql/tsql_door_test"
[ -x "$door_test" ] || { echo "clients: no door test at $door_test" >&2; exit 1; }
mkfifo "$tmp/toy"
(cd "$tmp" && exec "$door_test" --serve a-password a.test.token <"$tmp/toy" >"$tmp/toy.log" 2>&1) & toy=$!
exec 4>"$tmp/toy"
port=
for _ in $(seq 100); do
	port="$(sed -n 's|.*tds://127.0.0.1:\([0-9]*\).*|\1|p' "$tmp/toy.log")"
	[ -z "$port" ] || break
	sleep 0.1
done
"$work/go-token" 127.0.0.1 "$port" a.test.token || status=1
"$work/venv/bin/python" "$here/odbc_token.py" 127.0.0.1 "$port" a.test.token || status=1
exec 4>&-
wait "$toy" || { cat "$tmp/toy.log" >&2; status=1; }
exit $status
