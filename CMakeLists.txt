cmake_minimum_required(VERSION 3.5...3.29)

project(TsqlExtension)

set_extension_version_sources(tsql src/tsql_extension.cpp)

# --- The TDS codecs: files of mssql-extension, compiled as they are (spec 002)
# ---
set(MSSQL_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mssql-extension)
if(NOT EXISTS ${MSSQL_ROOT}/src/copy/bcp_writer.cpp)
  message(
    FATAL_ERROR
      "mssql-extension is not checked out: git submodule update --init third_party/mssql-extension"
  )
endif()
set(OPENSSL_USE_STATIC_LIBS ON)
find_package(OpenSSL REQUIRED)
find_package(simdutf CONFIG REQUIRED)

set(MSSQL_CODEC_SOURCES
    backup/backup_xpress.cpp
    catalog/mssql_column_info.cpp
    codec/binary_codec.cpp
    codec/boolean_codec.cpp
    codec/clr/hierarchyid.cpp
    codec/clr/hierarchyid_codec.cpp
    codec/clr/spatial_codec.cpp
    codec/clr/spatial_validate.cpp
    codec/clr/ssclrt_wkb.cpp
    codec/clr/ssclrt_write.cpp
    codec/code_page/code_page.cpp
    codec/code_page/code_page_avx2.cpp
    codec/code_page/code_page_avx512.cpp
    codec/code_page/code_page_codec.cpp
    codec/code_page/code_page_tables.cpp
    codec/datetime_codec.cpp
    codec/decimal_codec.cpp
    codec/float_codec.cpp
    codec/integer_codec.cpp
    codec/json/json_binary.cpp
    codec/json/json_codec.cpp
    codec/literal_format.cpp
    codec/money_codec.cpp
    codec/sql_server_type_text.cpp
    codec/sql_vector/vector_bytes.cpp
    codec/sql_vector/vector_codec.cpp
    codec/string_codec.cpp
    codec/target_string_type.cpp
    codec/type_family.cpp
    codec/uuid_codec.cpp
    codec/variant/variant_codec.cpp
    codec/variant/variant_envelope.cpp
    codec/variant/variant_write.cpp
    codec/write_column_ops.cpp
    codec/xml/binxml.cpp
    codec/xml/xml_codec.cpp
    codec/xml/xml_compressed.cpp
    copy/bcp_writer.cpp
    copy/target_resolver.cpp
    dml/insert/mssql_value_serializer.cpp
    tds/encoding/bcp_row_encoder.cpp
    tds/encoding/datetime_encoding.cpp
    tds/encoding/decimal_encoding.cpp
    tds/encoding/guid_encoding.cpp
    tds/encoding/type_converter.cpp
    tds/encoding/utf16.cpp
    tds/tds_column_metadata.cpp
    tds/tds_row_reader.cpp
    tds/tds_types.cpp)
list(TRANSFORM MSSQL_CODEC_SOURCES PREPEND ${MSSQL_ROOT}/src/)

# GCC for Win64 does not realign the stack for the x86 code-page kernels: as
# mssql-extension's own CMakeLists.txt
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-Wa,-muse-unaligned-vector-move"
                          TSQL_HAS_UNALIGNED_VECTOR_MOVE)
  if(TSQL_HAS_UNALIGNED_VECTOR_MOVE)
    set_source_files_properties(
      ${MSSQL_ROOT}/src/codec/code_page/code_page_avx2.cpp
      ${MSSQL_ROOT}/src/codec/code_page/code_page_avx512.cpp
      PROPERTIES COMPILE_OPTIONS "-Wa,-muse-unaligned-vector-move")
  else()
    set_source_files_properties(
      ${MSSQL_ROOT}/src/codec/code_page/code_page.cpp
      PROPERTIES COMPILE_DEFINITIONS MSSQL_CODE_PAGE_NO_X86_KERNELS)
  endif()
endif()
# UBSan's vptr check would need the type information of mssql-extension's
# catalog
if(NOT MSVC)
  set_source_files_properties(${MSSQL_ROOT}/src/copy/target_resolver.cpp
                              PROPERTIES COMPILE_OPTIONS "-fno-sanitize=vptr")
endif()

include_directories(src/include)

build_extension_library(
  tsql
  src/tsql_extension.cpp
  src/tsql_tokenizer.cpp
  src/tsql_dialect.cpp
  src/tsql_rewriter.cpp
  src/tsql_operators.cpp
  src/tsql_quack.cpp
  src/tsql_dbo.cpp
  src/tsql_aggregate.cpp
  src/tsql_binary.cpp
  src/tsql_convert.cpp
  src/tsql_text.cpp
  src/tsql_metadata.cpp
  src/tsql_statement.cpp
  src/tsql_types.cpp
  src/tsql_row_stream.cpp
  src/mssql_codec_stubs.cpp
  src/tsql_variables.cpp
  src/tds_call.cpp
  src/tds_channel.cpp
  src/tds_connection.cpp
  src/tds_platform_link.cpp
  src/tds_describe.cpp
  src/tds_door.cpp
  src/tds_lane.cpp
  src/tds_login.cpp
  src/tds_memory.cpp
  src/tds_ticket.cpp
  src/tds_session.cpp
  src/tds_socket.cpp
  src/tds_thread.cpp
  src/tds_wire.cpp
  src/tds_worker.cpp
  src/tds_worker_calls.cpp
  ${MSSQL_CODEC_SOURCES})
target_include_directories(tsql_extension PRIVATE ${MSSQL_ROOT}/src/include)
target_link_libraries(tsql_extension OpenSSL::SSL OpenSSL::Crypto
                      simdutf::simdutf)
if(WIN32)
  # sockets, and what OpenSSL needs
  target_link_libraries(tsql_extension ws2_32 crypt32)
endif()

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
      PRIVATE ${MSSQL_ROOT}/src/include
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
endif()
