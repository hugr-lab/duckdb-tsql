#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! n of MSSQL_VARCHAR(n), or no value: a plain VARCHAR, the MAX form, another type
optional_idx TsqlVarcharLength(const LogicalType &type);

//! TSQL_NVARCHAR(n): a VARCHAR the door sends as nvarchar, whatever the client agreed to. For metadata, whose readers
//! know names only as nvarchar
struct TsqlNvarcharInfo {
	//! In UTF-16 units, 0: max
	int32_t length = 0;
	//! What the description of a column says. The value may be NULL all the same
	bool not_null = false;
};
LogicalType TsqlNvarchar(int32_t length, bool not_null = false);
//! False for any other type
bool TryGetTsqlNvarchar(const LogicalType &type, TsqlNvarcharInfo &result);
void RegisterTsqlNvarchar(ExtensionLoader &loader);

constexpr const char *SQL_VARIANT_NAME = "sql_variant";
//! A VARIANT the door sends as sql_variant; another VARIANT may hold what sql_variant cannot, so it goes as text
LogicalType TsqlSqlVariant();
bool IsTsqlSqlVariant(const LogicalType &type);
void RegisterTsqlSqlVariant(ExtensionLoader &loader);

//! The type MSSQL_VARCHAR(n), its casts and the common type of two of them; tsql_length
void RegisterTsqlVarchar(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
