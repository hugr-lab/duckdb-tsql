#pragma once

#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {

class ClientContext;
struct CompiledGrammar;

namespace tsql {
namespace parser {

//! Whether `word` is the first one of a text, after blanks and comments, with a blank or a comment after it
bool TsqlBeginsWith(const string &text, const string &word);
//! Such a text with blanks in place of the word, so that an error's place stays that in the client's text
string TsqlWithoutWord(const string &text, const string &word);
//! Whether the first word of a text is QUACK: what follows is DuckDB's own SQL (spec 005)
bool TsqlIsQuack(const string &text);
//! Reads such a text with DuckDB's built-in grammar, without those of extensions. @name is a variable, as in T-SQL
vector<unique_ptr<SQLStatement>> TsqlParseQuack(ClientContext &context, const shared_ptr<CompiledGrammar> &grammar,
                                                const string &text);

} // namespace parser
} // namespace tsql
} // namespace duckdb
