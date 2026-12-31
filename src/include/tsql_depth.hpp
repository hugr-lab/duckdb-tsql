#pragma once

#include "duckdb/parser/grammar_change.hpp"

namespace duckdb {

struct CompiledGrammar;

namespace tsql {
namespace parser {

//! DuckDB's grammar counts how deep an expression is, and refuses above max_expression_depth. A chain of tables, joins
//! or set operations, and a query inside of another, are as deep a tree and are not counted: DuckDB notices it as it
//! binds, after walks of ours, and copies and destroys the tree by recursion too. Counted here before the tree is made,
//! with the same limit and the same error
void TsqlCountChains(ParsedGrammar &grammar);
//! The same for a grammar extension of DuckDB's
vector<GrammarChange> TsqlDepthChanges();

//! DuckDB's own grammar for QUACK, with its chains counted
const shared_ptr<CompiledGrammar> &TsqlQuackGrammar();

} // namespace parser
} // namespace tsql
} // namespace duckdb
