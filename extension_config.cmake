# This file is included by DuckDB's build system. It specifies which extension to load

# Extension from this repo
duckdb_extension_load(tsql
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)

# test/sql/tsql_exec.test needs ICU (now() - INTERVAL)
duckdb_extension_load(icu)
