#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! The most bytes a text of this type has, or no value: a plain VARCHAR, the MAX form, an nvarchar, another type
optional_idx TsqlVarcharLength(const LogicalType &type);

//! TSQL_VARCHAR(n) and TSQL_NVARCHAR(n): text cut to n as SQL Server cuts it, and sent as exactly that
struct TsqlTextInfo {
	//! nvarchar, whatever the client agreed to: the length is in UTF-16 units. Otherwise in bytes of UTF-8
	bool unicode = false;
	//! 0: max
	int32_t length = 0;
	//! char(n) and nchar(n): filled with blanks to n. Only a written cast gives it, no column has it
	bool fixed = false;
	//! What the description of a column says. The value may be NULL all the same
	bool not_null = false;
};
LogicalType TsqlText(const TsqlTextInfo &text);
LogicalType TsqlNvarchar(int32_t length);
//! The bytes of the longest prefix of a value the type has room for
idx_t TsqlTextPrefix(const string &value, const TsqlTextInfo &text);
//! A text of a number or a uniqueidentifier: a cast to a shorter one does not cut it but fails
LogicalType TsqlWholeText();
//! False for any other type
bool TryGetTsqlText(const LogicalType &type, TsqlTextInfo &result);
//! A column of an attached SQL Server, MSSQL_VARCHAR(n) or MSSQL_NVARCHAR(n), as the TSQL_VARCHAR that has room for it.
//! Its text is UTF-8 in DuckDB, whatever its collation, so n may be three times as many bytes; over 8000 it is max. The
//! type does not cut a value: only what comes from a table is sure to fit
bool TryGetMssqlText(const LogicalType &type, TsqlTextInfo &result);
//! The types a text may have, by their names
vector<LogicalType> TsqlTextTypes();
//! The types, their casts and common types; tsql_length
void RegisterTsqlText(ExtensionLoader &loader);

//! TSQL_VARBINARY(n) and TSQL_BINARY(n): what a cast to varbinary(n) and binary(n) gives
struct TsqlBinaryInfo {
	//! 0: max
	int32_t length = 0;
	//! Filled with zeros to n
	bool fixed = false;
};
LogicalType TsqlBinary(const TsqlBinaryInfo &binary);
//! False for any other type
bool TryGetTsqlBinary(const LogicalType &type, TsqlBinaryInfo &result);
void RegisterTsqlBinary(ExtensionLoader &loader);

constexpr const char *SQL_VARIANT_NAME = "sql_variant";
//! A VARIANT the door sends as sql_variant; another VARIANT may hold what sql_variant cannot, so it goes as text
LogicalType TsqlSqlVariant();
bool IsTsqlSqlVariant(const LogicalType &type);
void RegisterTsqlSqlVariant(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
