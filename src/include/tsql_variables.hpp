#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

struct TsqlGrammars;

//! A variable of a text, declared beside it as in sp_executesql
struct TsqlVariable {
	//! Without the @
	string name;
	LogicalType type;
	optional<Value> default_value;
};

//! "@a int, @b nvarchar(50) = N'x'". A varchar(n) is VARCHAR: the client counts n in its own code page
vector<TsqlVariable> ParseTsqlVariables(const TsqlGrammars &grammars, const string &declarations);

//! name := value beside a TSQL statement
using TsqlArguments = identifier_map_t<unique_ptr<ParsedExpression>>;

//! Puts the values in the place of the variables. One without a value is an error, or with `undeclared` it stays and is
//! added there each time
void TsqlReplaceVariables(SQLStatement &statement, const TsqlArguments &arguments,
                          optional_ptr<vector<string>> undeclared = nullptr);

//! Lists the statement's parameters in it, as DuckDB's parser does
void TsqlNumberParameters(SQLStatement &statement);

} // namespace parser
} // namespace tsql
} // namespace duckdb
