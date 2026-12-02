#include "tsql_tokenizer.hpp"

#include "duckdb/common/string_util.hpp"

namespace duckdb {

namespace {

bool IsWordChar(char c) {
	return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || c == '@' || c == '#' || c == '$' ||
	       static_cast<unsigned char>(c) >= 0x80;
}

bool IsHexDigit(char c) {
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

class RewriteBuilder {
public:
	explicit RewriteBuilder(const string &sql_p) : sql(sql_p) {
		out.text.reserve(sql.size() + 16);
		out.source_offset.reserve(sql.size() + 17);
	}

	void Copy(idx_t pos) {
		Emit(sql[pos], pos);
	}
	void Emit(char c, idx_t source) {
		out.text.push_back(c);
		out.source_offset.push_back(source);
	}
	void Emit(const string &s, idx_t source) {
		for (auto c : s) {
			Emit(c, source);
		}
	}
	TsqlRewrittenText Finish() {
		out.source_offset.push_back(sql.size());
		return std::move(out);
	}

	const string &sql;
	TsqlRewrittenText out;
};

} // namespace

TsqlRewrittenText TsqlRewriteSource(const string &sql) {
	RewriteBuilder b(sql);
	idx_t i = 0;
	idx_t n = sql.size();
	while (i < n) {
		char c = sql[i];
		bool word_start = i == 0 || !IsWordChar(sql[i - 1]);
		// string literal, copied verbatim ('' is the escape)
		if (c == '\'') {
			b.Copy(i++);
			while (i < n) {
				b.Copy(i);
				if (sql[i] == '\'') {
					if (i + 1 < n && sql[i + 1] == '\'') {
						b.Copy(++i);
					} else {
						i++;
						break;
					}
				}
				i++;
			}
			continue;
		}
		// "quoted identifier", copied verbatim
		if (c == '"') {
			b.Copy(i++);
			while (i < n) {
				b.Copy(i);
				if (sql[i] == '"') {
					if (i + 1 < n && sql[i + 1] == '"') {
						b.Copy(++i);
					} else {
						i++;
						break;
					}
				}
				i++;
			}
			continue;
		}
		// -- comment
		if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
			while (i < n && sql[i] != '\n') {
				b.Copy(i++);
			}
			continue;
		}
		// /* nested */ comment
		if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
			idx_t depth = 0;
			while (i < n) {
				if (sql[i] == '/' && i + 1 < n && sql[i + 1] == '*') {
					depth++;
					b.Copy(i++);
					b.Copy(i++);
					continue;
				}
				if (sql[i] == '*' && i + 1 < n && sql[i + 1] == '/') {
					b.Copy(i++);
					b.Copy(i++);
					if (--depth == 0) {
						break;
					}
					continue;
				}
				b.Copy(i++);
			}
			continue;
		}
		// [bracket identifier] -> "identifier"
		if (c == '[') {
			idx_t start = i;
			b.Emit('"', start);
			i++;
			while (i < n) {
				if (sql[i] == ']') {
					if (i + 1 < n && sql[i + 1] == ']') {
						b.Emit(']', i);
						i += 2;
						continue;
					}
					i++;
					break;
				}
				if (sql[i] == '"') {
					b.Emit("\"\"", i);
					i++;
					continue;
				}
				b.Copy(i++);
			}
			b.Emit('"', i - 1);
			continue;
		}
		if (word_start && (c == '@' || c == '#') && i + 1 < n && IsWordChar(sql[i + 1])) {
			// @variable, @@global, #temp, ##global_temp: T-SQL regular identifiers, kept whole as "@name"
			idx_t start = i;
			b.Emit('"', start);
			while (i < n && IsWordChar(sql[i])) {
				b.Copy(i++);
			}
			b.Emit('"', i - 1);
			continue;
		}
		if (word_start && c == '0' && i + 1 < n && (sql[i + 1] == 'x' || sql[i + 1] == 'X')) {
			// 0x1F -> from_hex('1F')
			idx_t start = i;
			i += 2;
			idx_t hex_start = i;
			while (i < n && IsHexDigit(sql[i])) {
				i++;
			}
			if (i < n && IsWordChar(sql[i])) {
				// not a binary literal after all
				i = start;
				b.Copy(i++);
				continue;
			}
			b.Emit("from_hex('" + sql.substr(hex_start, i - hex_start) + "')", start);
			continue;
		}
		if (IsWordChar(c)) {
			// copy a whole word so that '@' or '#' inside it is left alone
			while (i < n && IsWordChar(sql[i])) {
				b.Copy(i++);
			}
			continue;
		}
		b.Copy(i++);
	}
	return b.Finish();
}

namespace {

//! Tokenizes the rewritten text into tokens of its own. The caller's hooks append to the caller's vector, so the
//! tokens made so far are moved there first, with their offsets mapped back to the T-SQL source.
class RewrittenTextBehavior : public TokenizerBehavior {
public:
	RewrittenTextBehavior(const TsqlRewrittenText &rewritten_p, TokenizerBehavior &outer_p)
	    : TokenizerBehavior(rewritten_p.text), rewritten(rewritten_p), outer(outer_p) {
	}

	void OnStatementEnd(idx_t pos) override {
		Flush();
		outer.OnStatementEnd(rewritten.Map(pos));
	}
	void OnLastToken(const Tokenizer &tokenizer, TokenizeState state, string last_word, idx_t last_pos) override {
		Flush();
		outer.OnLastToken(tokenizer, state, std::move(last_word), rewritten.Map(last_pos));
	}
	TokenType GetTerminator() const override {
		return outer.GetTerminator();
	}

	void Flush() {
		for (auto &token : tokens) {
			token.offset = rewritten.Map(token.offset);
			outer.tokens.push_back(std::move(token));
		}
		tokens.clear();
		if (has_block_comment) {
			outer.has_block_comment = true;
			outer.last_block_comment_position = rewritten.Map(last_block_comment_position);
		}
	}

private:
	const TsqlRewrittenText &rewritten;
	TokenizerBehavior &outer;
};

} // namespace

bool TsqlTokenizer::TokenizeInput(TokenizerBehavior &behavior) const {
	auto rewritten = TsqlRewriteSource(behavior.sql);
	RewrittenTextBehavior inner(rewritten, behavior);
	auto result = Tokenizer::TokenizeInput(inner);
	inner.Flush();
	return result;
}

} // namespace duckdb
