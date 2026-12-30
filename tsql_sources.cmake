# What tsql compiles and links: for its own build, and for an extension that builds tsql into itself (spec 012).
#
#   set(TSQL_EMBEDDED ON)                               an embedder only: no entry point, tsql's own version
#   include(<duckdb-tsql>/tsql_sources.cmake)           -> TSQL_SOURCES; finds OpenSSL and simdutf
#   build_static_extension / build_loadable_extension   the embedder's targets, TSQL_SOURCES among their sources
#   tsql_configure_targets(<target> ...)                -> tsql's headers and libraries on them
#
# and in C++ tsql_embedding.hpp. Needed of the submodules: third_party/mssql-extension.
#
# Include it from the directory that creates the targets: what belongs to tsql's sources alone is set on them, and only
# the targets of that directory see it.

set(TSQL_ROOT ${CMAKE_CURRENT_LIST_DIR})
# The TDS codecs: files of mssql-extension, compiled as they are (spec 002)
set(TSQL_MSSQL_ROOT ${TSQL_ROOT}/third_party/mssql-extension)
if(NOT EXISTS ${TSQL_MSSQL_ROOT}/src/copy/bcp_writer.cpp)
  message(
    FATAL_ERROR
      "mssql-extension is not checked out: git submodule update --init third_party/mssql-extension, in ${TSQL_ROOT}"
  )
endif()
set(OPENSSL_USE_STATIC_LIBS ON)
find_package(OpenSSL REQUIRED)
find_package(simdutf CONFIG REQUIRED)

set(TSQL_CODEC_SOURCES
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
    mssql_counted_bytes.cpp
    mssql_pooled_memory.cpp
    tds/encoding/bcp_row_encoder.cpp
    tds/encoding/datetime_encoding.cpp
    tds/encoding/decimal_encoding.cpp
    tds/encoding/guid_encoding.cpp
    tds/encoding/type_converter.cpp
    tds/encoding/utf16.cpp
    tds/tds_column_metadata.cpp
    tds/tds_row_reader.cpp
    tds/tds_types.cpp)
list(TRANSFORM TSQL_CODEC_SOURCES PREPEND ${TSQL_MSSQL_ROOT}/src/)

set(TSQL_SOURCES
    tsql_extension.cpp
    tsql_tokenizer.cpp
    tsql_dialect.cpp
    tsql_depth.cpp
    tsql_rewriter.cpp
    tsql_number.cpp
    tsql_operators.cpp
    tsql_quack.cpp
    tsql_schema.cpp
    tsql_aggregate.cpp
    tsql_binary.cpp
    tsql_convert.cpp
    tsql_text.cpp
    tsql_time.cpp
    tsql_metadata.cpp
    tsql_statement.cpp
    tsql_types.cpp
    tsql_row_stream.cpp
    mssql_codec_stubs.cpp
    tsql_variables.cpp
    tds_call.cpp
    tds_certificate.cpp
    tds_channel.cpp
    tds_connection.cpp
    tds_platform_link.cpp
    tds_describe.cpp
    tds_door.cpp
    tds_lane.cpp
    tds_login.cpp
    tds_scrypt.cpp
    tds_memory.cpp
    tds_value_size.cpp
    tds_ticket.cpp
    tds_session.cpp
    tds_socket.cpp
    tds_thread.cpp
    tds_wire.cpp
    tds_worker.cpp
    tds_worker_calls.cpp)
list(TRANSFORM TSQL_SOURCES PREPEND ${TSQL_ROOT}/src/)
list(APPEND TSQL_SOURCES ${TSQL_CODEC_SOURCES})

# mssql-extension's headers have common names: they are for these sources only
set_property(
  SOURCE ${TSQL_SOURCES}
  APPEND
  PROPERTY INCLUDE_DIRECTORIES ${TSQL_ROOT}/src/include
           ${TSQL_MSSQL_ROOT}/src/include)
# Linked into a program, visible names would take the place of those of an mssql
# extension that is loaded there
if(NOT MSVC)
  set_property(
    SOURCE ${TSQL_SOURCES}
    APPEND
    PROPERTY COMPILE_OPTIONS -fvisibility=hidden -fvisibility-inlines-hidden)
endif()

# GCC for Win64 does not realign the stack for the x86 code-page kernels: as
# mssql-extension's own CMakeLists.txt
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-Wa,-muse-unaligned-vector-move"
                          TSQL_HAS_UNALIGNED_VECTOR_MOVE)
  if(TSQL_HAS_UNALIGNED_VECTOR_MOVE)
    set_property(
      SOURCE ${TSQL_MSSQL_ROOT}/src/codec/code_page/code_page_avx2.cpp
             ${TSQL_MSSQL_ROOT}/src/codec/code_page/code_page_avx512.cpp
      APPEND
      PROPERTY COMPILE_OPTIONS "-Wa,-muse-unaligned-vector-move")
  else()
    set_property(
      SOURCE ${TSQL_MSSQL_ROOT}/src/codec/code_page/code_page.cpp
      APPEND
      PROPERTY COMPILE_DEFINITIONS MSSQL_CODE_PAGE_NO_X86_KERNELS)
  endif()
endif()
# UBSan's vptr check would need the type information of mssql-extension's
# catalog
if(NOT MSVC)
  set_property(
    SOURCE ${TSQL_MSSQL_ROOT}/src/copy/target_resolver.cpp
    APPEND
    PROPERTY COMPILE_OPTIONS "-fno-sanitize=vptr")
endif()

if(TSQL_EMBEDDED)
  set_property(
    SOURCE ${TSQL_ROOT}/src/tsql_extension.cpp
    APPEND
    PROPERTY COMPILE_DEFINITIONS TSQL_EMBEDDED)
  # DuckDB names the version of the extension it builds, which is the embedder's
  set(TSQL_EMBEDDED_VERSION "")
  if(COMMAND duckdb_extension_generate_version)
    duckdb_extension_generate_version(TSQL_EMBEDDED_VERSION ${TSQL_ROOT})
  endif()
  if(NOT "${TSQL_EMBEDDED_VERSION}" STREQUAL "")
    set_property(
      SOURCE ${TSQL_ROOT}/src/tsql_extension.cpp
      APPEND
      PROPERTY COMPILE_DEFINITIONS EXT_VERSION_TSQL="${TSQL_EMBEDDED_VERSION}")
  endif()
endif()

function(tsql_configure_targets)
  foreach(TSQL_TARGET ${ARGN})
    target_include_directories(${TSQL_TARGET} PRIVATE ${TSQL_ROOT}/src/include)
    target_link_libraries(${TSQL_TARGET} OpenSSL::SSL OpenSSL::Crypto
                          simdutf::simdutf)
    if(WIN32)
      # sockets, and what OpenSSL needs
      target_link_libraries(${TSQL_TARGET} ws2_32 crypt32)
    endif()
  endforeach()
endfunction()
