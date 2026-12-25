#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! n of MSSQL_VARCHAR(n), or no value: a plain VARCHAR, the MAX form, another type
optional_idx TsqlVarcharLength(const LogicalType &type);

//! nvarchar(n), for what the door describes itself. SQL cannot name it
LogicalType TsqlNvarchar(int32_t length);

constexpr const char *SQL_VARIANT_NAME = "sql_variant";
//! A VARIANT the door sends as sql_variant; another VARIANT may hold what sql_variant cannot, so it goes as text
LogicalType TsqlSqlVariant();
bool IsTsqlSqlVariant(const LogicalType &type);
void RegisterTsqlSqlVariant(ExtensionLoader &loader);

//! The type MSSQL_VARCHAR(n), its casts and the common type of two of them; tsql_length
void RegisterTsqlVarchar(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
