cmake_minimum_required(VERSION 2.8.12...3.29)

project(TsqlExtension)

set_extension_version_sources(tsql src/tsql_extension.cpp)

include_directories(src/include)

build_extension_library(tsql src/tsql_extension.cpp src/tsql_tokenizer.cpp
                        src/tsql_dialect.cpp src/tsql_rewriter.cpp src/tsql_types.cpp)

install(
  TARGETS tsql_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
