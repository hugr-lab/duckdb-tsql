#!/usr/bin/env bash
# The C++ tests under a sanitizer, on Linux: our code instrumented, against the library of DuckDB's release.
#
#   scripts/ci/sanitize.sh address|thread [group of the door's test ...]
#
# Needs `make vcpkg-setup`. SANITIZE_BUILD_DIR: where to build (build/sanitize-<name>). SANITIZE_JOBS: how many groups run
# at once (half of the processors).
set -euo pipefail
cd "$(dirname "$0")/../.."
root="$PWD"

# with the duckdb submodule (docs/UPDATING.md): the version and the sha256 of duckdb-shared-libs-linux-<arch>.tar.gz
version=v2.0.1
case "$(uname -m)" in
x86_64) arch=amd64 sha256=e25502612fed533a243b61f23a2a574daad030e7e88906222a5f0ab30d06769e ;;
aarch64) arch=arm64 sha256=811e8b4d0226f5e531f583aadc798070ffb33b350e3823be563a2ebeb2c68593 ;;
*) echo "sanitize: no library for $(uname -m)" >&2; exit 1 ;;
esac

name="${1:?address or thread}"; shift
case "$name" in
address) flags=address,undefined run=() ;;
# without random addresses: the thread sanitizer cannot map its memory among them on every kernel
thread) flags=thread run=(setarch -R) ;;
*) echo "sanitize: address or thread, not $name" >&2; exit 1 ;;
esac
# the release library is not instrumented: its own synchronisation is unknown to the thread sanitizer
export TSAN_OPTIONS="ignore_noninstrumented_modules=1 ${TSAN_OPTIONS:-}"
export UBSAN_OPTIONS="print_stacktrace=1 ${UBSAN_OPTIONS:-}"

build="${SANITIZE_BUILD_DIR:-build/sanitize-$name}"
mkdir -p "$build/duckdb-$version"
build="$(cd "$build" && pwd)"
library="$build/duckdb-$version/libduckdb.so"
if [ ! -f "$library" ]; then
	archive="$build/duckdb.tar.gz"
	curl -fsSL --retry 3 -o "$archive" \
		"https://github.com/duckdb/duckdb/releases/download/$version/duckdb-shared-libs-linux-$arch.tar.gz"
	echo "$sha256  $archive" | sha256sum -c -
	tar xzf "$archive" -C "$build/duckdb-$version" libduckdb.so
	rm "$archive"
fi
# a library and headers of two versions would crash in odd ways
commit="$(git -C duckdb rev-parse --short=10 HEAD)"
grep -qa "$commit" "$library" || { echo "sanitize: $version is not the duckdb submodule ($commit)" >&2; exit 1; }

cmake -G Ninja -S test/sanitizers -B "$build" -DSANITIZER="$flags" -DDUCKDB_LIBRARY="$library" \
	-DCMAKE_TOOLCHAIN_FILE="${VCPKG_TOOLCHAIN_PATH:-$root/vcpkg/scripts/buildsystems/vcpkg.cmake}" \
	-DVCPKG_MANIFEST_DIR="$root"
cmake --build "$build" --target tsql_cpp_test tsql_door_test

# every group in a directory of its own: the test writes its certificate there
groups=("$@")
if [ ${#groups[@]} -eq 0 ]; then
	mapfile -t groups < <("$build/tsql/tsql_door_test" --list)
	[ ${#groups[@]} -ge 16 ] || { echo "sanitize: only ${#groups[@]} groups" >&2; exit 1; }
	groups=(row_stream "${groups[@]}")
fi
logs="$(mktemp -d)"
trap 'rm -rf "$logs"' EXIT
run_group() {
	local code=0 command=("$build/tsql/tsql_door_test" "$1")
	[ "$1" = row_stream ] && command=("$build/tsql/tsql_cpp_test")
	mkdir "$logs/$1"
	(cd "$logs/$1" && timeout 600 "${run[@]}" "${command[@]}") >"$logs/$1.log" 2>&1 || code=$?
	echo "$code" >"$logs/$1.code"
}
jobs="${SANITIZE_JOBS:-$((($(nproc) + 1) / 2))}"
for group in "${groups[@]}"; do
	while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do wait -n; done
	run_group "$group" &
done
wait
failed=0
for group in "${groups[@]}"; do
	code="$(cat "$logs/$group.code")"
	# a report fails its group whatever the exit code says
	if [ "$code" -ne 0 ] || grep -qE 'WARNING: ThreadSanitizer|ERROR: (Address|Leak)Sanitizer|runtime error:' "$logs/$group.log"; then
		failed=1
		echo "=== $group: exit code $code"
		cat "$logs/$group.log"
	else
		echo "$group: ok"
	fi
done
exit $failed
