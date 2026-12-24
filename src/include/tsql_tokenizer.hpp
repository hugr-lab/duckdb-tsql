#pragma once

#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

//! T-SQL source rewritten into text DuckDB's tokenizer understands, with a map back to the original offsets
struct TsqlRewrittenText {
	string text;
	//! original offset of every byte of `text`, plus one entry for the end
	vector<idx_t> source_offset;

	idx_t Map(idx_t offset) const {
		return offset < source_offset.size() ? source_offset[offset] : source_offset.back();
	}
};

//! Rewrites the lexical forms of T-SQL that DuckDB's tokenizer would split or misread, so that every T-SQL token
//! reaches the PEG grammar whole. Syntax stays in the grammar; this is lexing only:
//!   [name]                -> "name"            bracket-delimited identifier (may hold ', --, /*, spaces)
//!   dbo.#t, tempdb..#t    -> "#t"             a temporary table has no schema of its own
//!   @v, @@g, #t, ##t      -> "@v", "@@g", "#t" regular identifiers that start with @ or # in T-SQL
//!   0x1F                  -> from_hex('1F')    binary literal
TsqlRewrittenText TsqlRewriteSource(const string &sql);

//! After SET QUOTED_IDENTIFIER OFF "text" is a string: rewritten to 'text'. The option holds from where it is set, and
//! `quoted_identifier` is its value before the batch
string TsqlRewriteQuotes(const string &sql, bool quoted_identifier);

//! DuckDB's tokenizer over the rewritten text, with token offsets mapped back to the T-SQL source
class TsqlTokenizer : public Tokenizer {
public:
	explicit TsqlTokenizer(const PEGKeywordHelper &keyword_helper) : Tokenizer(keyword_helper) {
	}

	bool TokenizeInput(TokenizerBehavior &behavior) const override;
};

} // namespace duckdb
