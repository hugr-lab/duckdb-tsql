#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! n of MSSQL_VARCHAR(n) and TSQL_VARCHAR(n), or no value: a plain VARCHAR, the MAX form, another type
optional_idx TsqlVarcharLength(const LogicalType &type);

//! TSQL_VARCHAR(n) and TSQL_NVARCHAR(n): text cut to n as SQL Server cuts it, and sent as exactly that. An
//! MSSQL_VARCHAR(n) may be of another code page, so it is sent and told with room to spare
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
//! The types a text may have, by their names
vector<LogicalType> TsqlTextTypes();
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

//! The type MSSQL_VARCHAR(n), its casts and the common type of two of them; tsql_length
void RegisterTsqlVarchar(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
