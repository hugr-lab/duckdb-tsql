cmake_minimum_required(VERSION 3.5...3.29)

project(TsqlExtension)

set_extension_version_sources(tsql src/tsql_extension.cpp)

include(${CMAKE_CURRENT_LIST_DIR}/tsql_sources.cmake)
build_extension_library(tsql ${TSQL_SOURCES})
tsql_configure_targets(tsql_extension)

install(
  TARGETS tsql_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# --- C++ tests of what SQL cannot reach (make test-cpp) ---
if(BUILD_UNITTESTS
   AND NOT EXTENSION_TESTS_ONLY
   AND NOT EMSCRIPTEN)
  add_executable(tsql_cpp_test test/cpp/test_row_stream.cpp)
  add_executable(tsql_door_test test/cpp/test_door.cpp)
  foreach(TSQL_TEST tsql_cpp_test tsql_door_test)
    target_include_directories(
      ${TSQL_TEST}
      PRIVATE ${TSQL_ROOT}/src/include ${TSQL_MSSQL_ROOT}/src/include
              ${DuckDB_SOURCE_DIR}/extension/core_functions/include)
    target_link_libraries(${TSQL_TEST} tsql_extension core_functions_extension
                          duckdb_static)
  endforeach()
  # the time zone of the door's connections is ICU's setting. Its target comes
  # after ours, and the sanitizers' build has none
  target_include_directories(tsql_door_test
                             PRIVATE ${DuckDB_SOURCE_DIR}/extension/icu/include)
  target_compile_definitions(
    tsql_door_test PRIVATE $<$<TARGET_EXISTS:icu_extension>:TSQL_TEST_ICU>)
  target_link_libraries(tsql_door_test
                        $<$<TARGET_EXISTS:icu_extension>:icu_extension>)
  # tsql inside of another extension
  add_subdirectory(test/embedding)
endif()
