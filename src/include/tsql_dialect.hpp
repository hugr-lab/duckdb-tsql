#pragma once

#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/statement/transaction_statement.hpp"

namespace duckdb {

class ClientContext;

//! T-SQL as a DuckDB PEG dialect: DuckDB's grammar plus the T-SQL syntax, transformed into DuckDB's AST.
//! Registered under the name "tsql" but never made the session dialect: the `TSQL` statement prefix selects it.
class TsqlDialect : public DialectExtension {
public:
	TsqlDialect() : DialectExtension("tsql") {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override;
	unique_ptr<Tokenizer> CreateTokenizer(CreateTokenizerInput &input) override;
};

//! What DuckDB's transaction statement has no words for. The door acts on it, elsewhere it is DuckDB's own
class TsqlTransactionStatement : public TransactionStatement {
public:
	explicit TsqlTransactionStatement(TransactionType type);

	string name;
	//! IF @@TRANCOUNT > 0 before it
	bool only_if_open = false;

public:
	unique_ptr<SQLStatement> Copy() const override;

protected:
	TsqlTransactionStatement(const TsqlTransactionStatement &other) = default;
};

//! Parses a T-SQL batch with the tsql grammar into DuckDB statements (a batch needs no ';' between statements)
vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, const string &batch);
//! The same, starting from the caller's parser options (a parser override passes its own)
vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, ParserOptions options, const string &batch);

//! Maps the T-SQL meaning of a parsed statement onto DuckDB: variables, functions, collations, TOP's position
void TsqlRewriteStatement(SQLStatement &statement);

} // namespace duckdb
