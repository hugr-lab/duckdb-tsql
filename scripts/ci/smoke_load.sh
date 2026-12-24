#!/usr/bin/env bash
# The artifact must LOAD, not only compile: symbol visibility, a runtime dependency that resolved on the build
# machine only, an init that throws - all pass a build and fail the first user. The built file is copied out of
# the tree and loaded by the CLI from a different directory, as an operator would, then:
#   1. tsql_transpile turns T-SQL into DuckDB SQL;
#   2. a batch behind the TSQL marker runs through the dialect.
# Before that: it needs no library of the build machine (openssl and simdutf are linked in, from vcpkg).
#
#   scripts/ci/smoke_load.sh [<extension file>] [<duckdb binary>]
set -euo pipefail
ext="${1:-build/release/extension/tsql/tsql.duckdb_extension}"
duckdb="${2:-build/release/duckdb}"
[ -f "$ext" ] || { echo "smoke_load: no extension at $ext" >&2; exit 1; }
[ -x "$duckdb" ] || { echo "smoke_load: no duckdb CLI at $duckdb" >&2; exit 1; }
ext_abs="$(cd "$(dirname "$ext")" && pwd)/$(basename "$ext")"
duckdb_abs="$(cd "$(dirname "$duckdb")" && pwd)/$(basename "$duckdb")"

if command -v otool >/dev/null; then libs="$(otool -L "$ext_abs" | tail -n +2)"; else libs="$(ldd "$ext_abs")"; fi
if foreign="$(grep -iE 'libssl|libcrypto|simdutf|homebrew' <<<"$libs")"; then
	echo "smoke_load: the artifact needs libraries of the build machine:" >&2
	echo "$foreign" >&2
	exit 1
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
cp "$ext_abs" "$tmp/tsql.duckdb_extension"
cd "$tmp"

# A TSQL batch runs to the end of its text, so it gets a text of its own (in one -c text after other statements
# it does not parse); LOAD and SET go before it as -cmd.
run() {
	"$duckdb_abs" -unsigned -csv -noheader \
		-cmd "LOAD '$tmp/tsql.duckdb_extension';" \
		-cmd "SET allow_parser_override_extension = 'fallback';" -c "$1" 2>&1
}
out="$(run "SELECT 'transpiled=' || (tsql_transpile('SELECT TOP 1 [a] FROM t') IS NOT NULL);")" &&
	out+=$'\n'"$(run "TSQL SELECT TOP 2 ISNULL(NULL, i) AS v FROM range(5) t(i) ORDER BY v DESC")" ||
	{ echo "smoke_load: the artifact did not serve T-SQL:" >&2; echo "$out" >&2; exit 1; }
grep -q '^transpiled=true$' <<<"$out" || { echo "smoke_load: tsql_transpile wrong:" >&2; echo "$out" >&2; exit 1; }
[ "$(grep -cE '^[34]$' <<<"$out")" -eq 2 ] || { echo "smoke_load: the TSQL batch wrong:" >&2; echo "$out" >&2; exit 1; }

echo "smoke_load: ok (transpile and a TSQL batch; size $(wc -c <"$ext_abs" | tr -d ' ') bytes)"
