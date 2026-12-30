#pragma once

#include "duckdb/parser/peg/dialect_extension.hpp"

namespace duckdb {

class ParsedGrammar;

namespace tsql {
namespace parser {

//! DuckDB's grammar counts how deep an expression is, and refuses above max_expression_depth. A chain of tables, joins
//! or set operations is as deep a tree and is not counted: DuckDB notices it as it binds, after walks of ours, and
//! destroys the tree by recursion too. Counted here before the tree is made, with the same limit and the same error
void TsqlCountChains(ParsedGrammar &grammar);

//! DuckDB's own grammar for QUACK, with its chains counted
class TsqlQuackDialect : public DialectExtension {
public:
	static constexpr const char *NAME = "tsql_quack";

	TsqlQuackDialect() : DialectExtension(NAME) {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override;
};

} // namespace parser
} // namespace tsql
} // namespace duckdb
