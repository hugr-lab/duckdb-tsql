# An extension that has tsql built in, as duckdb-acl has (spec 012): the test of
# the door against it
set(TSQL_EMBEDDED ON)
include(${CMAKE_CURRENT_LIST_DIR}/../../tsql_sources.cmake)

add_library(tsql_host STATIC EXCLUDE_FROM_ALL ${TSQL_SOURCES})
tsql_configure_targets(tsql_host)

add_executable(tsql_host_test ../cpp/test_door.cpp)
target_include_directories(
  tsql_host_test
  PRIVATE ${TSQL_ROOT}/src/include ${TSQL_MSSQL_ROOT}/src/include
          ${DuckDB_SOURCE_DIR}/extension/core_functions/include)
target_compile_definitions(tsql_host_test PRIVATE TSQL_TEST_HOST)
target_link_libraries(tsql_host_test tsql_host core_functions_extension)
# the loadable tsql beside it
if(TARGET duckdb_loadable_extensions AND TARGET tsql_loadable_extension)
  target_compile_definitions(
    tsql_host_test
    PRIVATE TSQL_TEST_LOADABLE="$<TARGET_FILE:tsql_loadable_extension>")
  target_link_libraries(tsql_host_test duckdb_loadable_extensions)
  add_dependencies(tsql_host_test tsql_loadable_extension)
endif()
target_link_libraries(tsql_host_test duckdb_static)
