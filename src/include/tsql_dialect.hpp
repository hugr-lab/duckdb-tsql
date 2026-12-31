#pragma once

#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/statement/transaction_statement.hpp"

namespace duckdb {

class ClientContext;
struct CompiledGrammar;

namespace tsql {
namespace parser {

//! T-SQL as a DuckDB PEG dialect: DuckDB's grammar plus the T-SQL syntax, transformed into DuckDB's AST.
//! The statement `TSQL <literal>` reads its text with it; it is never made the session's dialect.
class TsqlDialect : public DialectExtension {
public:
	static constexpr const char *NAME = "tsql";
	//! The same for a text that begins with SET QUOTED_IDENTIFIER OFF in force
	static constexpr const char *NAME_QUOTED_IDENTIFIER_OFF = "tsql_quoted_identifier_off";

	explicit TsqlDialect(string name = NAME, bool quoted_identifier_p = true)
	    : DialectExtension(std::move(name)), quoted_identifier(quoted_identifier_p) {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override;
	unique_ptr<Tokenizer> CreateTokenizer(CreateTokenizerInput &input) override;

private:
	const bool quoted_identifier;
};

//! The list of declarations a client sends beside a text: "@a int, @b nvarchar(50) = N'x' OUTPUT"
class TsqlDeclarationsDialect : public TsqlDialect {
public:
	static constexpr const char *NAME = "tsql_declarations";

	TsqlDeclarationsDialect() : TsqlDialect(NAME) {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override;
};

//! One of them as it is written
struct TsqlDeclaration {
	//! With the @
	string name;
	string type;
	vector<string> modifiers;
	optional<Value> default_value;
};

//! What the declarations' dialect reads a text into
class TsqlDeclarationsStatement : public SQLStatement {
public:
	TsqlDeclarationsStatement() : SQLStatement(TYPE) {
	}

	vector<TsqlDeclaration> declarations;

public:
	string ToString() const override;
	unique_ptr<SQLStatement> Copy() const override;
};

//! The compiled dialects, for what is read before a connection may be used: only one thread uses it at a time
struct TsqlGrammars {
	TsqlGrammars() = default;
	explicit TsqlGrammars(ClientContext &context);

	shared_ptr<CompiledGrammar> batch;
	shared_ptr<CompiledGrammar> declarations;
};

//! What DuckDB's transaction statement has no words for. The door acts on it, elsewhere it is DuckDB's own
class TsqlTransactionStatement : public TransactionStatement {
public:
	static constexpr const char *REFUSED_IN_ATOMIC = "a transaction is not begun or ended within an ATOMIC text";

	explicit TsqlTransactionStatement(TransactionType type);

	string name;
	//! IF @@TRANCOUNT > 0 before it
	bool only_if_open = false;
	//! Not the client's: ATOMIC puts it around the text (spec 017)
	bool of_text = false;

public:
	unique_ptr<SQLStatement> Copy() const override;

protected:
	TsqlTransactionStatement(const TsqlTransactionStatement &other) = default;
};

//! Parses a T-SQL batch with the tsql grammar into DuckDB statements (a batch needs no ';' between statements)
vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, const string &batch);
//! The same without a connection: to look at the statements, not to run them
vector<unique_ptr<SQLStatement>> TsqlRead(const shared_ptr<CompiledGrammar> &grammar, const string &text);
//! The procedure in "[master].[sys].[sp_executesql];1", as EXEC reads it. An exception when it is no name
QualifiedName TsqlProcedureName(const shared_ptr<CompiledGrammar> &grammar, const string &written);
//! The same for a table, which is written the same way
QualifiedName TsqlTableName(ClientContext &context, const string &written);

//! The text of 'x', and of N'x', which DuckDB's grammar reads as a cast to a plain VARCHAR. False for anything else
bool TsqlReadLiteral(const ParsedExpression &expr, string &text, bool &unicode);

//! Maps the T-SQL meaning of a parsed statement onto DuckDB: variables, functions, collations, TOP's position
void TsqlRewriteStatement(SQLStatement &statement);

} // namespace parser
} // namespace tsql
} // namespace duckdb
