#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

//! TSQL <literal> [(name := value, ...)]: a T-SQL batch as one statement of DuckDB's grammar, on every connection
void RegisterTsqlStatement(ExtensionLoader &loader);

} // namespace duckdb
