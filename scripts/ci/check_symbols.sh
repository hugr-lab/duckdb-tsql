#!/usr/bin/env bash
# What an extension that builds tsql in gets from us has no visible names (spec 012): linked into a program, they would
# take the place of those of an mssql extension that is loaded there. Not for Windows, which exports by a list.
#
#   scripts/ci/check_symbols.sh [build/release/extension/tsql/test/embedding/libtsql_host.a]
set -euo pipefail
cd "$(dirname "$0")/../.."
library="${1:-build/release/extension/tsql/test/embedding/libtsql_host.a}"
[ -f "$library" ] || { echo "check_symbols: no $library: run make first" >&2; exit 1; }
ours='duckdb::(tsql|mssql|tds)::|duckdb::MSSQL'
list="$(mktemp)"
trap 'rm -f "$list"' EXIT
case "$(uname)" in
Darwin)
	nm -m "$library" 2>/dev/null | grep -v '(undefined)' | grep -E ' external ' | c++filt >"$list.all"
	grep -v 'private external' "$list.all" | sed 's/.* external //' >"$list" || true
	;;
*)
	readelf -sW "$library" | awk '$7 != "UND" && ($5 == "GLOBAL" || $5 == "WEAK") {print $6, $8}' | c++filt >"$list.all"
	{ grep -v '^HIDDEN' "$list.all" || true; } | cut -d' ' -f2- >"$list"
	;;
esac
all="$(grep -cE "$ours" "$list.all" || true)"
rm -f "$list.all"
[ "$all" -gt 500 ] || { echo "check_symbols: only $all names of ours: is this the right library?" >&2; exit 1; }
# a function of DuckDB made for one of our types is named after both
if grep -E "^(vtable for |typeinfo for |typeinfo name for |guard variable for )?($ours)" "$list" | sort -u | head -20 | grep .; then
	echo "check_symbols: the names above are visible" >&2
	exit 1
fi
echo "check_symbols: ok, $all names of ours, none visible"
