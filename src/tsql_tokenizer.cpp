#include "tsql_tokenizer.hpp"

#include "duckdb/common/string_util.hpp"

#include <algorithm>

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

	//! A name begins here: the next part of a dotted one, or a new one
	void BeginName() {
		if (!after_dot) {
			name_start = out.text.size();
			parts.clear();
		}
		parts.push_back(out.text.size());
		in_name = true;
		after_dot = false;
	}
	void Dot() {
		if (in_name) {
			if (after_dot) {
				// the schema left out: tempdb..#t
				parts.push_back(out.text.size());
			}
			after_dot = true;
		}
	}
	void EndName() {
		in_name = false;
		after_dot = false;
	}
	//! dbo.#t and tempdb..#t: SQL Server ignores what stands before a temporary table's name
	void DropQualifiers() {
		if (!after_dot || parts.size() > 2) {
			return;
		}
		auto schema = out.text.substr(parts.back(), out.text.rfind('.') - parts.back());
		StringUtil::Trim(schema);
		if (schema.empty() || StringUtil::CIEquals(schema, "dbo") || StringUtil::CIEquals(schema, "\"dbo\"")) {
			out.text.resize(name_start);
			out.source_offset.resize(name_start);
			EndName();
		}
	}

	const string &sql;
	TsqlRewrittenText out;

private:
	idx_t name_start = 0;
	//! Where the parts of the name begin in the text
	vector<idx_t> parts;
	bool in_name = false;
	bool after_dot = false;
};

//! The end of the string, quoted name or comment that begins at `i`, or `i` itself when none does
idx_t SkipOpaque(const string &sql, idx_t i) {
	const idx_t n = sql.size();
	char c = sql[i];
	char next = i + 1 < n ? sql[i + 1] : '\0';
	if (c == '\'' || c == '"' || c == '[') {
		char end = c == '[' ? ']' : c;
		for (i++; i < n; i++) {
			if (sql[i] == end) {
				if (i + 1 < n && sql[i + 1] == end) {
					i++;
					continue;
				}
				return i + 1;
			}
		}
		return n;
	}
	if (c == '-' && next == '-') {
		auto end = sql.find('\n', i);
		return end == string::npos ? n : end;
	}
	if (c == '/' && next == '*') {
		idx_t depth = 0;
		while (i < n) {
			if (sql.compare(i, 2, "/*") == 0) {
				depth++;
				i += 2;
			} else if (sql.compare(i, 2, "*/") == 0) {
				i += 2;
				if (--depth == 0) {
					return i;
				}
			} else {
				i++;
			}
		}
		return n;
	}
	return i;
}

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
			b.EndName();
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
			b.BeginName();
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
			b.BeginName();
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
			if (c == '#') {
				b.DropQualifiers();
			}
			b.BeginName();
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
			b.EndName();
			b.Emit("from_hex('" + sql.substr(hex_start, i - hex_start) + "')", start);
			continue;
		}
		if (IsWordChar(c)) {
			// copy a whole word so that '@' or '#' inside it is left alone
			b.BeginName();
			while (i < n && IsWordChar(sql[i])) {
				b.Copy(i++);
			}
			continue;
		}
		if (c == '.') {
			b.Dot();
		} else if (!StringUtil::CharacterIsSpace(c)) {
			b.EndName();
		}
		b.Copy(i++);
	}
	return b.Finish();
}

string TsqlRewriteQuotes(const string &sql, bool quoted_identifier) {
	string out;
	out.reserve(sql.size());
	// SET [option,] QUOTED_IDENTIFIER [, option] ON | OFF
	bool in_set = false;
	bool names_option = false;
	for (idx_t i = 0; i < sql.size();) {
		auto end = SkipOpaque(sql, i);
		if (end > i) {
			bool comment = sql[i] == '-' || sql[i] == '/';
			in_set = in_set && comment;
			if (sql[i] == '"' && !quoted_identifier) {
				bool closed = std::count(sql.begin() + int64_t(i), sql.begin() + int64_t(end), '"') % 2 == 0;
				auto text = sql.substr(i + 1, end - i - (closed ? 2 : 1));
				text = StringUtil::Replace(StringUtil::Replace(text, "\"\"", "\""), "'", "''");
				out += "'" + text + (closed ? "'" : "");
			} else {
				out.append(sql, i, end - i);
			}
			i = end;
			continue;
		}
		if (!IsWordChar(sql[i])) {
			in_set = in_set && (sql[i] == ',' || StringUtil::CharacterIsSpace(sql[i]));
			out += sql[i++];
			continue;
		}
		while (end < sql.size() && IsWordChar(sql[end])) {
			end++;
		}
		auto word = StringUtil::Upper(sql.substr(i, end - i));
		out.append(sql, i, end - i);
		i = end;
		if (word == "SET") {
			in_set = true;
			names_option = false;
		} else if (in_set && (word == "QUOTED_IDENTIFIER" || word == "ANSI_DEFAULTS")) {
			names_option = true;
		} else if (in_set && (word == "ON" || word == "OFF")) {
			if (names_option) {
				quoted_identifier = word == "ON";
			}
			in_set = false;
		}
	}
	return out;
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
