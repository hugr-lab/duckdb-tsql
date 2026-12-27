# Our code and the C++ tests under a sanitizer, linked against the library of
# DuckDB's release: DuckDB itself is neither built nor instrumented. The
# extension's own CMakeLists.txt says what to compile, and here stands what
# DuckDB's build gives it (scripts/ci/sanitize.sh)
cmake_minimum_required(VERSION 3.18)
project(TsqlSanitizers CXX)

set(SANITIZER
    ""
    CACHE STRING "address,undefined or thread")
set(DUCKDB_LIBRARY
    ""
    CACHE FILEPATH "libduckdb.so of the release the submodule is pinned to")
if(NOT SANITIZER OR NOT EXISTS "${DUCKDB_LIBRARY}")
  message(FATAL_ERROR "SANITIZER and DUCKDB_LIBRARY are needed")
endif()

get_filename_component(TSQL_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
set(DuckDB_SOURCE_DIR ${TSQL_ROOT}/duckdb)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# the release library exports no type information for the vptr check. Unused
# parts of mssql-extension name what is not linked: they are dropped
set(CMAKE_CXX_FLAGS
    "-O1 -g -DNDEBUG -w -ffunction-sections -fdata-sections -fno-omit-frame-pointer"
)
string(APPEND CMAKE_CXX_FLAGS " -fsanitize=${SANITIZER} -fno-sanitize=vptr"
       " -fno-sanitize-recover=undefined")
set(CMAKE_EXE_LINKER_FLAGS "-Wl,--gc-sections")

file(GLOB DUCKDB_THIRD_PARTY ${DuckDB_SOURCE_DIR}/third_party/*/include)
include_directories(
  # an empty core_functions_extension.hpp: the release library has it built in
  ${CMAKE_CURRENT_SOURCE_DIR} ${DuckDB_SOURCE_DIR}/src/include
  ${DuckDB_SOURCE_DIR}/third_party/fast_float ${DUCKDB_THIRD_PARTY})

add_library(duckdb_static SHARED IMPORTED GLOBAL)
set_target_properties(duckdb_static PROPERTIES IMPORTED_LOCATION
                                               ${DUCKDB_LIBRARY})
add_library(core_functions_extension INTERFACE)

function(set_extension_version_sources)

endfunction()
function(build_extension_library NAME)
  add_library(${NAME}_extension STATIC ${ARGN})
endfunction()
set(DUCKDB_EXPORT_SET TsqlSanitizers)
set(INSTALL_LIB_DIR lib)
set(BUILD_UNITTESTS ON)
add_subdirectory(${TSQL_ROOT} tsql)

if(SANITIZER STREQUAL "thread")
  # scrypt runs on one thread and reads 16 MB over and over: watched, a check of
  # a password takes longer than a client may take to sign in
  set_source_files_properties(
    ${TSQL_ROOT}/src/tds_scrypt.cpp DIRECTORY ${TSQL_ROOT}
    PROPERTIES COMPILE_OPTIONS -fno-sanitize=thread)
endif()
