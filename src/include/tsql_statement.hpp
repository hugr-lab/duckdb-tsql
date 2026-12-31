#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {
namespace parser {

//! TSQL <literal> [(name := value, ...)]: a T-SQL batch as one statement of DuckDB's grammar, on every connection
void RegisterTsqlStatement(ExtensionLoader &loader);

//! The statement for a text, whatever is in it
string TsqlStatementOf(const string &text);

//! Whether DuckDB reads texts on this connection with the statement TSQL and the limits of the depth
bool TsqlGrammarIsInUse(ClientContext &context);

} // namespace parser
} // namespace tsql
} // namespace duckdb
