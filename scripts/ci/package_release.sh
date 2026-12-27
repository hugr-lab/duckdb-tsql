#!/usr/bin/env bash
# The files of a release: for each platform an archive with the extension and the licenses, and the checksums.
#
#   scripts/ci/package_release.sh <version> <directory of the artifacts> <output directory>
#
# DuckDB takes an extension's name from its file, up to the first dot: `tsql-0.1.0-linux_amd64.duckdb_extension` would
# be installed as `tsql-0`. So the archive is named by version and platform, and the file in it is always tsql's.
#
# The extension has code of others compiled in, whose licenses go with it: THIRD_PARTY_LICENSES.txt is put together from
# the submodules duckdb and third_party/mssql-extension.
set -euo pipefail
PLATFORMS="linux_amd64 linux_arm64 osx_arm64 windows_amd64 windows_amd64_mingw"

version=$1
artifacts=$(cd "$2" && pwd)
mkdir -p "$3"
out=$(cd "$3" && pwd)
root="$(cd "$(dirname "$0")/../.." && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cd "$root"
licenses=(duckdb/LICENSE duckdb/third_party/*/LICENSE duckdb/third_party/*/NOTICES duckdb/third_party/thrift/thrift/LICENSE
	third_party/mssql-extension/LICENSE third_party/mssql-extension/LICENSES/{openssl-LICENSE,simdutf-LICENSE-MIT}.txt)
{
	echo "The tsql extension is under the license in LICENSE. It contains code of DuckDB, of libraries that DuckDB brings"
	echo "along, of mssql-extension, OpenSSL and simdutf, under the licenses below. Not every library is in every build."
	for file in "${licenses[@]}"; do
		printf '\n%s\n%s\n%s\n\n' "$(printf '=%.0s' {1..100})" "$file" "$(printf '=%.0s' {1..100})"
		cat "$root/$file"
	done
} >"$tmp/THIRD_PARTY_LICENSES.txt"

for platform in $PLATFORMS; do
	# one artifact per platform: tsql-<duckdb version>-extension-<platform>/tsql.duckdb_extension
	files=("$artifacts"/tsql-*-extension-"$platform"/tsql.duckdb_extension)
	if [ ${#files[@]} != 1 ] || [ ! -s "${files[0]}" ]; then
		echo "package_release: not one binary for $platform" >&2
		exit 1
	fi
	mkdir "$tmp/$platform"
	cp "${files[0]}" "$root/LICENSE" "$root/NOTICE" "$tmp/THIRD_PARTY_LICENSES.txt" "$tmp/$platform/"
	(cd "$tmp/$platform" && zip -q -X "$out/tsql-$version-$platform.zip" tsql.duckdb_extension LICENSE NOTICE \
		THIRD_PARTY_LICENSES.txt)
done
cd "$out"
if command -v sha256sum >/dev/null; then sha256sum -- *.zip; else shasum -a 256 -- *.zip; fi >SHA256SUMS.txt
cat SHA256SUMS.txt
