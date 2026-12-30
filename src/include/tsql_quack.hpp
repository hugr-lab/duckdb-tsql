#pragma once

#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {

class ClientContext;
struct CompiledGrammar;

namespace tsql {
namespace parser {

//! Whether the first word of a text is QUACK: what follows is DuckDB's own SQL (spec 005)
bool TsqlIsQuack(const string &text);
//! Reads such a text with DuckDB's built-in grammar, without those of extensions. @name is a variable, as in T-SQL
vector<unique_ptr<SQLStatement>> TsqlParseQuack(ClientContext &context, const shared_ptr<CompiledGrammar> &grammar,
                                                const string &text);

} // namespace parser
} // namespace tsql
} // namespace duckdb
