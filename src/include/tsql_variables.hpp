#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {

//! A variable of a text, declared beside it as in sp_executesql
struct TsqlVariable {
	//! Without the @
	string name;
	LogicalType type;
	optional<Value> default_value;
};

//! "@a int, @b nvarchar(50) = N'x'". A varchar(n) is VARCHAR: the client counts n in its own code page
vector<TsqlVariable> ParseTsqlVariables(const string &declarations);

//! Turns the parameters of a rewritten statement into casts to their declared types, so its columns are known before
//! any value. Without `undeclared` an unknown name is an error, otherwise it stays as it is and is added there each
//! time
void TsqlDeclareVariables(SQLStatement &statement, const vector<TsqlVariable> &variables,
                          optional_ptr<vector<string>> undeclared = nullptr);

//! name := value beside a TSQL statement
struct TsqlArgument {
	Identifier name;
	unique_ptr<ParsedExpression> value;
};

//! Puts the values in the place of the variables. One without a value is an error
void TsqlReplaceVariables(SQLStatement &statement, const vector<TsqlArgument> &arguments);

//! Lists the statement's parameters in it, as DuckDB's parser does
void TsqlNumberParameters(SQLStatement &statement);

} // namespace duckdb
