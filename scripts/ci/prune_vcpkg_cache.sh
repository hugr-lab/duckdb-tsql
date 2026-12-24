#!/usr/bin/env bash
# vcpkg's binary cache only grows: every rebuilt port adds an archive, and what actions/cache saves would in the end
# push other caches out of the repository's 10 GB. Archives untouched for two weeks go before it is saved.
set -euo pipefail
dir="${1:-vcpkg_bincache}"
if [ ! -d "$dir" ]; then
	echo "prune_vcpkg_cache: no $dir here - nothing to prune"
	exit 0
fi
before="$(du -sh "$dir" 2>/dev/null | cut -f1)"
find "$dir" -type f -mtime +14 -delete
echo "prune_vcpkg_cache: $dir $before -> $(du -sh "$dir" 2>/dev/null | cut -f1)"
