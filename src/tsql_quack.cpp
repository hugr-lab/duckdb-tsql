#include "tsql_quack.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/simplified_token.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

constexpr const char *QUACK = "QUACK";
constexpr idx_t QUACK_LENGTH = 5;

//! The place after spaces and comments, which T-SQL and DuckDB write alike
idx_t SkipSpace(const string &text, idx_t pos) {
	while (pos < text.size()) {
		if (StringUtil::CharacterIsSpace(text[pos])) {
			pos++;
		} else if (text.compare(pos, 2, "--") == 0) {
			pos = MinValue<idx_t>(text.find('\n', pos), text.size());
		} else if (text.compare(pos, 2, "/*") == 0) {
			idx_t depth = 0;
			do {
				if (text.compare(pos, 2, "/*") == 0) {
					depth++;
					pos += 2;
				} else if (text.compare(pos, 2, "*/") == 0) {
					depth--;
					pos += 2;
				} else {
					pos++;
				}
			} while (depth > 0 && pos < text.size());
		} else {
			break;
		}
	}
	return pos;
}

//! Where the word begins, or nothing
optional_idx FindQuack(const string &text) {
	auto start = SkipSpace(text, 0);
	auto end = start + QUACK_LENGTH;
	if (end >= text.size() || !StringUtil::CIEquals(text.substr(start, QUACK_LENGTH), QUACK) ||
	    SkipSpace(text, end) == end) {
		return optional_idx();
	}
	return start;
}

//! @name -> $name. DuckDB reads @ as the absolute value of all that follows: @a + 1 would be abs(a + 1)
void MarkVariables(string &text) {
	auto tokens = Parser::Tokenize(text);
	for (idx_t i = 1; i < tokens.size(); i++) {
		auto start = tokens[i].start;
		if (tokens[i - 1].type != SimplifiedTokenType::SIMPLIFIED_TOKEN_OPERATOR || text[start - 1] != '@' ||
		    (start > 1 && text[start - 2] == '@')) {
			continue;
		}
		// a quoted name, a number and an operator are no variables
		auto first = text[start];
		if (StringUtil::CharacterIsAlpha(first) || first == '_' || static_cast<uint8_t>(first) >= 0x80) {
			text[start - 1] = '$';
		}
	}
}

} // namespace

bool TsqlIsQuack(const string &text) {
	return FindQuack(text).IsValid();
}

vector<unique_ptr<SQLStatement>> TsqlParseQuack(ClientContext &context, const shared_ptr<CompiledGrammar> &grammar,
                                                const string &text) {
	// the text keeps its length, so an error's place is that in the client's text
	auto sql = text;
	sql.replace(FindQuack(text).GetIndex(), QUACK_LENGTH, QUACK_LENGTH, ' ');
	MarkVariables(sql);

	auto options = ParserOptions::Builtin();
	options.identifier_case_mode = Settings::Get<PreserveIdentifierCaseSetting>(context);
	options.integer_division = Settings::Get<IntegerDivisionSetting>(context);
	options.regex_match_operator_semantics = Settings::Get<RegexMatchOperatorSemanticsSetting>(context);
	options.max_expression_depth = Settings::Get<MaxExpressionDepthSetting>(context);
	options.compiled_grammar = grammar;
	Parser parser(options);
	parser.ParseQuery(sql);
	return std::move(parser.statements);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
