PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=tsql
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# openssl and simdutf come from vcpkg (vcpkg.json). Once: `make vcpkg-setup`, or point VCPKG_TOOLCHAIN_PATH at an
# existing checkout.
VCPKG_TOOLCHAIN_PATH ?= $(PROJ_DIR)vcpkg/scripts/buildsystems/vcpkg.cmake

# Named are the goals that need the toolchain, not the exceptions: CI's checkout goals run before any vcpkg exists.
GOALS := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
VCPKG_GOALS := all release debug reldebug relassert
ifeq ($(wildcard $(VCPKG_TOOLCHAIN_PATH)),)
ifneq ($(filter $(VCPKG_GOALS),$(GOALS)),)
$(error this build needs vcpkg: run 'make vcpkg-setup' first, or set VCPKG_TOOLCHAIN_PATH)
endif
endif

# The distribution workflow reads DuckDB's public vcpkg cache, which lacks our OpenSSL, and saves only ccache's
# directory (/ccache_dir in its Linux containers): the packages it builds are kept in there.
ifneq ($(findstring vcpkg-cache.duckdb.org,$(VCPKG_BINARY_SOURCES)),)
CI_CCACHE_DIR := $(or $(wildcard /ccache_dir),$(if $(GITHUB_WORKSPACE),$(subst \,/,$(GITHUB_WORKSPACE))/.ccache))
ifneq ($(CI_CCACHE_DIR),)
export VCPKG_BINARY_SOURCES := $(VCPKG_BINARY_SOURCES);files,$(CI_CCACHE_DIR)/vcpkg,readwrite
endif
endif

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

.PHONY: vcpkg-setup
vcpkg-setup:
	@test -d vcpkg || git clone https://github.com/microsoft/vcpkg.git vcpkg
	./vcpkg/bootstrap-vcpkg.sh -disableMetrics

# The code-quality workflow sets up no vcpkg, and ci-tools' tidy-check passes no manifest
tidy-check: vcpkg-setup
tidy-check: EXT_DEBUG_FLAGS += $(VCPKG_MANIFEST_FLAGS)

# --- C++ tests: built with the extension (CMakeLists.txt) ---
TEST_CPP_BUILD ?= release
.PHONY: test-cpp
test-cpp:
	@for name in tsql_cpp_test tsql_door_test test/embedding/tsql_host_test; do \
		bin=$$(ls build/$(TEST_CPP_BUILD)/extension/tsql/$$name* 2>/dev/null | grep -E 'test(\.exe)?$$' | head -1); \
		test -n "$$bin" || { echo "test-cpp: no $$name in build/$(TEST_CPP_BUILD): run make first" >&2; exit 1; }; \
		echo "$$bin"; "$$bin" || { echo "$$bin: exit code $$?" >&2; exit 1; }; \
	done
	@# No group, only the end: the process exits with a door open. glibc overwrites what is freed, so that a thread of the
	@# door that uses it crashes every time
	@for name in tsql_door_test test/embedding/tsql_host_test; do \
		bin=$$(ls build/$(TEST_CPP_BUILD)/extension/tsql/$$name* | grep -E 'test(\.exe)?$$' | head -1); \
		GLIBC_TUNABLES=glibc.malloc.tcache_count=0:glibc.malloc.perturb=85 "$$bin" exit || \
			{ echo "$$bin exit: exit code $$?" >&2; exit 1; }; \
	done
	@case "$$(uname)" in Linux|Darwin) \
		scripts/ci/check_symbols.sh build/$(TEST_CPP_BUILD)/extension/tsql/test/embedding/libtsql_host.a ;; esac

# The distribution runs `make test_release` on every platform. Its second Linux pass, on the host, cannot run what the
# container built (LINUX_CI_IN_DOCKER=0).
ifneq ($(LINUX_CI_IN_DOCKER),0)
ifneq ($(SKIP_TESTS),1)
test_release: test-cpp
endif
endif
