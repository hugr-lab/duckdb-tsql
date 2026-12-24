#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

//! n of MSSQL_VARCHAR(n), or no value: a plain VARCHAR, the MAX form, another type
optional_idx TsqlVarcharLength(const LogicalType &type);

//! nvarchar(n), for what the door describes itself. SQL cannot name it
LogicalType TsqlNvarchar(int32_t length);

//! The type MSSQL_VARCHAR(n), its casts and the common type of two of them; tsql_length
void RegisterTsqlVarchar(ExtensionLoader &loader);

} // namespace duckdb
