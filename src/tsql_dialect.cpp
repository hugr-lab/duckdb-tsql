#include "tsql_dialect.hpp"
#include "tsql_depth.hpp"
#include "tsql_types.hpp"
#include "tds_call.hpp"
#include "tds_session.hpp"
#include "tsql_convert.hpp"
#include "tsql_number.hpp"
#include "tsql_metadata.hpp"
#include "tsql_quack.hpp"
#include "tsql_schema.hpp"
#include "tsql_time.hpp"
#include "tsql_tokenizer.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/ast/distinct_clause.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/peg_parser.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/common/operator/cast_operators.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

//===--------------------------------------------------------------------===//
// Parse result helpers
//===--------------------------------------------------------------------===//

//! The alternative a choice rule matched (a rule's result wraps its body in a one-element list)
ParseResult &Unwrap(ParseResult &parse_result) {
	if (parse_result.type == ParseResultType::LIST) {
		auto &list = parse_result.Cast<ListParseResult>();
		if (list.GetChildren().size() == 1 && list.GetChild(0).type == ParseResultType::CHOICE) {
			return list.Child<ChoiceParseResult>(0).GetResult();
		}
	}
	if (parse_result.type == ParseResultType::CHOICE) {
		return parse_result.Cast<ChoiceParseResult>().GetResult();
	}
	return parse_result;
}

//! The items of an X* / X+ child, empty when it matched nothing
vector<reference<ParseResult>> RepeatItems(ParseResult &parse_result) {
	vector<reference<ParseResult>> items;
	if (parse_result.type == ParseResultType::OPTIONAL) {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			return RepeatItems(optional.GetResult());
		}
		return items;
	}
	if (parse_result.type == ParseResultType::REPEAT) {
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			items.push_back(child.get());
		}
		return items;
	}
	items.push_back(parse_result);
	return items;
}

optional_ptr<ParseResult> OptionalChild(ListParseResult &list, idx_t index) {
	auto &optional = list.Child<OptionalParseResult>(index);
	if (!optional.HasResult()) {
		return nullptr;
	}
	return &optional.GetResult();
}

//! The keyword a rule like `Kw <- 'A' / 'B'` matched
string MatchedKeyword(ParseResult &parse_result) {
	auto &inner = Unwrap(parse_result);
	if (inner.type == ParseResultType::KEYWORD) {
		return StringUtil::Upper(inner.Cast<KeywordParseResult>().keyword);
	}
	return StringUtil::Upper(inner.Name());
}

//! Every result of rule `name` under `parse_result`, in order, without descending into a match
void CollectNamed(ParseResult &parse_result, const char *name, vector<reference<ParseResult>> &out) {
	if (StringUtil::CIEquals(parse_result.Name(), name)) {
		out.push_back(parse_result);
		return;
	}
	switch (parse_result.type) {
	case ParseResultType::LIST:
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			CollectNamed(child.get(), name, out);
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			CollectNamed(child.get(), name, out);
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			CollectNamed(optional.GetResult(), name, out);
		}
		break;
	}
	case ParseResultType::CHOICE:
		CollectNamed(parse_result.Cast<ChoiceParseResult>().GetResult(), name, out);
		break;
	default:
		break;
	}
}

template <class T>
arena_ptr<TransformResultValue> FinalizePassthroughChoice(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<T>(transformer.Transform<T>(Unwrap(parse_result)));
}

template <arena_ptr<TransformResultValue> (*FINALIZE)(PEGTransformer &, ParseResult &)>
arena_ptr<TransformProcess> Start(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FINALIZE);
}

//===--------------------------------------------------------------------===//
// Batch: statements need no ';' between them
//===--------------------------------------------------------------------===//

// TsqlBatch <- Statement TsqlBatchTail*
// TsqlBatchTail <- ';'* Statement
arena_ptr<TransformResultValue> FinalizeBatch(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(0)));
	for (auto &tail : RepeatItems(list.GetChild(1))) {
		auto &tail_list = tail.get().Cast<ListParseResult>();
		statements.push_back(transformer.Transform<unique_ptr<SQLStatement>>(tail_list.GetChild(1)));
	}
	for (auto &statement : statements) {
		TsqlRewriteStatement(*statement);
	}
	if (statements.size() == 1) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statements[0]));
	}
	auto multi = make_uniq<MultiStatement>();
	multi->statements = std::move(statements);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(multi));
}

//===--------------------------------------------------------------------===//
// SELECT [DISTINCT] [TOP (n) [PERCENT] [WITH TIES]] targets
//===--------------------------------------------------------------------===//

unique_ptr<ResultModifier> TransformTop(PEGTransformer &transformer, ParseResult &parse_result) {
	// TsqlTopClause <- 'TOP' TsqlTopValue TsqlTopPercent? TsqlTopWithTies?
	auto &list = parse_result.Cast<ListParseResult>();
	auto value = transformer.Transform<unique_ptr<ParsedExpression>>(Unwrap(list.GetChild(1)));
	if (OptionalChild(list, 3)) {
		throw ParserException("T-SQL TOP ... WITH TIES is not supported");
	}
	auto modifier = make_uniq<LimitModifier>();
	modifier->limit_type = OptionalChild(list, 2) ? LimitValueType::PERCENTAGE : LimitValueType::ROW_COUNT;
	modifier->limit = std::move(value);
	return std::move(modifier);
}

// SelectClause <- 'SELECT' DistinctClause? TsqlTopClause? TargetList?
arena_ptr<TransformResultValue> FinalizeSelectClause(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto result = make_uniq<SelectNode>();
	if (auto distinct_pr = OptionalChild(list, 1)) {
		auto distinct = transformer.Transform<DistinctClause>(*distinct_pr);
		if (distinct.is_distinct) {
			auto modifier = make_uniq<DistinctModifier>();
			for (auto &target : distinct.distinct_targets) {
				modifier->distinct_on_targets.push_back(target->Copy());
			}
			result->modifiers.push_back(std::move(modifier));
		}
	}
	auto targets_pr = OptionalChild(list, 3);
	if (!targets_pr) {
		throw ParserException("SELECT clause without selection list");
	}
	auto targets = transformer.Transform<vector<unique_ptr<ParsedExpression>>>(*targets_pr);
	for (auto &target : targets) {
		result->select_list.push_back(std::move(target));
	}
	if (auto top_pr = OptionalChild(list, 2)) {
		// placed after ORDER BY by the rewriter, once the statement's modifiers are known
		result->modifiers.push_back(TransformTop(transformer, *top_pr));
	}
	return transformer.MakeResult<unique_ptr<SelectNode>>(std::move(result));
}

//! varchar(max), beside varchar, which is varchar(30) in a cast. DuckDB's name of the same type
constexpr const char *MAX_TEXT = "TEXT";

//! The words of a parse result, in upper case unless they are wanted as written
void CollectWords(ParseResult &parse_result, vector<string> &out, bool upper = true);

//===--------------------------------------------------------------------===//
// CAST(x AS varchar(n)): the text is cut to n
//===--------------------------------------------------------------------===//

//! The number in brackets after a type's name, `missing` when there is none
int32_t TypeNumber(const vector<unique_ptr<ParsedExpression>> &modifiers, const string &type, int32_t from, int32_t to,
                   int32_t missing) {
	if (modifiers.empty()) {
		return missing;
	}
	auto text = modifiers[0]->ToString();
	int32_t result;
	if (modifiers.size() > 1 || !TryCast::Operation<string_t, int32_t>(string_t(text), result, true) || result < from ||
	    result > to) {
		throw ParserException("%s(%s): the number has to be from %d to %d", StringUtil::Lower(type), text, from, to);
	}
	return result;
}

bool HasWord(const vector<string> &words, std::initializer_list<const char *> wanted) {
	for (auto &word : words) {
		for (auto &one : wanted) {
			if (word == one) {
				return true;
			}
		}
	}
	return false;
}

//! varbinary(n) and binary(n) as the target of a cast, by the words of the type: DuckDB's BLOB has no length
bool BinaryTarget(const vector<string> &words, LogicalType &result) {
	TsqlBinaryInfo binary;
	binary.fixed = HasWord(words, {"BINARY"});
	if (!binary.fixed && !HasWord(words, {"VARBINARY"})) {
		return false;
	}
	if (!HasWord(words, {"MAX"})) {
		vector<unique_ptr<ParsedExpression>> length;
		for (auto &word : words) {
			if (StringUtil::CharacterIsDigit(word[0])) {
				length.push_back(ConstantExpression::Number(word));
			}
		}
		binary.length = TypeNumber(length, binary.fixed ? "binary" : "varbinary", 1, 8000, 30);
	}
	result = TsqlBinary(binary);
	return true;
}

//! varchar(n) and its like as the target of a cast. A column of a table keeps a text of any length: SQL Server refuses
//! a longer one there, and the cast would cut it without a word
LogicalType CastTarget(const LogicalType &type, ParseResult &written) {
	if (!type.IsUnbound()) {
		return type;
	}
	auto &expression = *UnboundType::GetTypeExpression(type);
	if (expression.GetExpressionClass() != ExpressionClass::TYPE) {
		return type;
	}
	auto &named = expression.Cast<TypeExpression>();
	if (!named.GetSchema().empty()) {
		return type;
	}
	auto name = StringUtil::Upper(named.GetTypeName().GetIdentifierName());
	vector<string> words;
	CollectWords(written, words);
	LogicalType binary;
	if (name == "BLOB" && BinaryTarget(words, binary)) {
		return binary;
	}
	TsqlTextInfo text;
	if (name == MAX_TEXT) {
		text.unicode = HasWord(words, {"NVARCHAR", "NTEXT", "NATIONAL"});
		return TsqlText(text);
	}
	text.fixed = HasWord(words, {"CHAR", "CHARACTER", "NCHAR"}) && !HasWord(words, {"VARYING"});
	text.unicode = name == "NVARCHAR" || name == "NCHAR";
	if (!text.unicode && name != "VARCHAR" && name != "CHAR") {
		return type;
	}
	text.length = TypeNumber(named.GetChildren(), name, 1, text.unicode ? 4000 : 8000, 30);
	return TsqlText(text);
}

//===--------------------------------------------------------------------===//
// CAST and CONVERT, TRY_ or not: CONVERT(type, expression [, style])
//===--------------------------------------------------------------------===//

constexpr const char *DATE_TEXT = "tsql_date_text";
constexpr const char *FORMAT = "tsql_format";
constexpr const char *DATETIME = "tsql_datetime";
constexpr const char *TIME_SCALE = "tsql_time_scale";

bool IsTime(const TypeExpression &type) {
	for (auto known : {"DATE", "TIME", "DATETIME", "DATETIME2", "SMALLDATETIME", "DATETIMEOFFSET"}) {
		if (type.GetTypeName() == known) {
			return true;
		}
	}
	return false;
}

//! What applies a style on the way to a type, empty for a type that has none (tsql_convert.hpp)
string StyleFunction(const LogicalType &type) {
	TsqlTextInfo text;
	if (TryGetTsqlText(type, text)) {
		return FORMAT;
	}
	TsqlBinaryInfo binary;
	if (TryGetTsqlBinary(type, binary)) {
		return "tsql_bytes";
	}
	if (!type.IsUnbound()) {
		return string();
	}
	auto &expression = *UnboundType::GetTypeExpression(type);
	if (expression.GetExpressionClass() != ExpressionClass::TYPE) {
		return string();
	}
	auto &named = expression.Cast<TypeExpression>();
	if (named.GetTypeName() == "BLOB") {
		return "tsql_bytes"; // rowversion and image
	}
	return IsTime(named) ? DATE_TEXT : string();
}

//! The number a type of DuckDB is, by its name or that of money
TsqlNumber NumberNamed(const string &name) {
	struct Named {
		const char *name;
		TsqlNumber number;
	};
	// no map: a door may still read a batch when the process exits and has destroyed its static objects
	static constexpr Named NUMBERS[] = {
	    {"UTINYINT", TsqlNumber::TINYINT}, {"SMALLINT", TsqlNumber::SMALLINT}, {"INTEGER", TsqlNumber::INT},
	    {"INT", TsqlNumber::INT},          {"BIGINT", TsqlNumber::BIGINT},     {"BOOLEAN", TsqlNumber::BIT},
	    {"DECIMAL", TsqlNumber::DECIMAL},  {"REAL", TsqlNumber::REAL},         {"FLOAT", TsqlNumber::REAL},
	    {"DOUBLE", TsqlNumber::FLOAT},     {"MONEY", TsqlNumber::MONEY},       {"SMALLMONEY", TsqlNumber::SMALLMONEY}};
	for (auto &entry : NUMBERS) {
		if (StringUtil::CIEquals(name, entry.name)) {
			return entry.number;
		}
	}
	return TsqlNumber::NONE;
}

//! A type of a schema is somebody's own
TsqlNumber NumberNamed(const TypeExpression &type) {
	return type.GetSchema().empty() ? NumberNamed(type.GetTypeName().GetIdentifierName()) : TsqlNumber::NONE;
}

TsqlNumber NumberTarget(const LogicalType &type) {
	if (!type.IsUnbound()) {
		return NumberNamed(EnumUtil::ToString(type.id()));
	}
	auto &expression = *UnboundType::GetTypeExpression(type);
	return expression.GetExpressionClass() == ExpressionClass::TYPE ? NumberNamed(expression.Cast<TypeExpression>())
	                                                                : TsqlNumber::NONE;
}

//! A number written in the query, with a - before it or not, cut to a whole one. False for anything else
bool CutLiteral(unique_ptr<ParsedExpression> &expression) {
	if (expression->GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expression->Cast<FunctionExpression>();
		auto &arguments = function.GetArgumentsMutable();
		return function.IsOperator() && function.FunctionName() == "-" && arguments.size() == 1 &&
		       CutLiteral(arguments[0].GetExpressionMutable());
	}
	if (expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto value = expression->Cast<ConstantExpression>().GetLiteral().ToValue();
	if (value.IsNull() || value.type().IsIntegral()) {
		return true;
	}
	if (value.type().id() == LogicalTypeId::DECIMAL) {
		auto text = value.ToString();
		text = text.substr(0, text.find('.')); // of .5 nothing is left
		expression = ConstantExpression::Number(text.empty() ? "0" : text);
		return true;
	}
	int64_t whole;
	if (value.type().id() == LogicalTypeId::DOUBLE &&
	    TryCast::Operation<double, int64_t>(std::trunc(value.GetValue<double>()), whole, true)) {
		expression = ConstantExpression::Integer(whole);
		return true;
	}
	return false;
}

//! What stands under a cast to a number: a function that learns the type of x (tsql_number.hpp). It keeps DuckDB from
//! offering the query to an attached database, so there is none where the query itself tells what x is
unique_ptr<ParsedExpression> AsNumber(unique_ptr<ParsedExpression> expression, TsqlNumber type, bool try_cast) {
	const bool is_whole = TsqlIsWhole(type);
	string written;
	string text;
	bool unicode;
	if (TsqlReadLiteral(*expression, written, unicode)) {
		if (TsqlNumberText(written, type, text)) {
			return text == written ? std::move(expression) : ConstantExpression::FromValue(Value(text));
		}
		if (try_cast) {
			return ConstantExpression::Null();
		}
	} else if (expression->GetExpressionClass() == ExpressionClass::CAST) {
		// money is rounded, as DuckDB does
		const auto from = NumberNamed(expression->Cast<CastExpression>().TargetType());
		if (TsqlIsWhole(from) || from == TsqlNumber::BIT || from == TsqlNumber::MONEY ||
		    from == TsqlNumber::SMALLMONEY || (from != TsqlNumber::NONE && !is_whole)) {
			return expression;
		}
	} else if (is_whole && CutLiteral(expression)) {
		return expression;
	} else if (expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
		return expression;
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(expression));
	arguments.push_back(ConstantExpression::String(TsqlNumberName(type)));
	if (try_cast) {
		arguments.push_back(ConstantExpression::Boolean(true));
	}
	return make_uniq<FunctionExpression>(Identifier(is_whole ? "tsql_whole" : "tsql_number_text"),
	                                     std::move(arguments));
}

//! CAST(x AS money) as the query writes it: a column of money is a decimal for DuckDB
bool IsMoney(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::CAST) {
		return false;
	}
	const auto type = NumberNamed(expression.Cast<CastExpression>().TargetType());
	return type == TsqlNumber::MONEY || type == TsqlNumber::SMALLMONEY;
}

//! A text, a whole number or a decimal, by the query itself: DuckDB writes them as SQL Server does
bool KeepsItsText(const ParsedExpression &expression) {
	string text;
	bool unicode;
	if (TsqlReadLiteral(expression, text, unicode)) {
		return true;
	}
	if (expression.GetExpressionClass() == ExpressionClass::CONSTANT) {
		auto type = expression.Cast<ConstantExpression>().GetLiteral().ToValue().type();
		return type.id() != LogicalTypeId::DOUBLE;
	}
	if (expression.GetExpressionClass() != ExpressionClass::CAST) {
		return false;
	}
	auto &type = expression.Cast<CastExpression>().TargetType();
	const auto number = NumberNamed(type);
	return TsqlIsWhole(number) || number == TsqlNumber::BIT || number == TsqlNumber::DECIMAL ||
	       (StringUtil::StartsWith(type.GetTypeName().GetIdentifierName(), "TSQL_") && type.GetSchema().empty());
}

//! What takes a number or a time on the way to a datetime, and a datetimeoffset on the way to a time: DuckDB has no
//! such casts. Empty where there is no need, by the type or by the query
string TypeBeneath(const LogicalType &type, const ParsedExpression &expression) {
	auto &target = UnboundType::GetTypeExpression(type)->Cast<TypeExpression>().GetTypeName();
	const bool is_time = target == "TIME";
	if (!is_time && target != "DATETIME" && target != "SMALLDATETIME") {
		return string();
	}
	reference<const ParsedExpression> from(expression);
	if (from.get().GetExpressionClass() == ExpressionClass::FUNCTION &&
	    from.get().Cast<FunctionExpression>().FunctionName() == TIME_SCALE &&
	    from.get().Cast<FunctionExpression>().GetArguments().size() == 2) {
		from = from.get().Cast<FunctionExpression>().GetArguments()[0].GetExpression();
	}
	if (from.get().GetExpressionClass() == ExpressionClass::CAST) {
		auto &written = from.get().Cast<CastExpression>().TargetType();
		const char *missing = is_time ? "DATETIMEOFFSET" : "TIME";
		if (IsTime(written) && written.GetTypeName() != missing) {
			return string();
		}
	}
	return is_time ? "tsql_time" : DATETIME;
}

//! CAST(tsql_date_text(x, style) AS type) and its like. Without a style a text is read as with style 0, but a function
//! in the query keeps DuckDB from offering it to an attached database. So a literal is read here, and only TRY_CAST,
//! which would give NULL without a word, gets the function: CAST of a column fails instead
unique_ptr<ParsedExpression> CastTo(const LogicalType &type, unique_ptr<ParsedExpression> expression,
                                    unique_ptr<ParsedExpression> style, bool try_cast) {
	const auto number = NumberTarget(type);
	if (number != TsqlNumber::NONE) {
		return make_uniq<CastExpression>(type, AsNumber(std::move(expression), number, try_cast), try_cast);
	}
	string function = StyleFunction(type);
	string beneath;
	if (function == FORMAT) {
		if (IsMoney(*expression)) {
			function = "tsql_money_text";
			style = style ? std::move(style) : ConstantExpression::Integer(0);
		} else if (!style && !KeepsItsText(*expression)) {
			vector<unique_ptr<ParsedExpression>> argument;
			argument.push_back(std::move(expression));
			expression = make_uniq<FunctionExpression>(Identifier(function), std::move(argument));
		}
	}
	if (function == DATE_TEXT) {
		string written;
		string text;
		bool unicode;
		const bool literal = TsqlReadLiteral(*expression, written, unicode);
		if (!style && literal && TsqlDateText(written, text)) {
			return make_uniq<CastExpression>(type, ConstantExpression::FromValue(Value(text)), try_cast);
		}
		beneath = literal ? "" : TypeBeneath(type, *expression);
		if (!style && (literal || try_cast || !beneath.empty())) {
			style = ConstantExpression::Integer(0);
		}
	}
	if (style && !function.empty()) {
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(expression));
		arguments.push_back(std::move(style));
		if (try_cast) {
			arguments.push_back(ConstantExpression::FromValue(Value::BOOLEAN(true)));
		}
		expression = make_uniq<FunctionExpression>(Identifier(function), std::move(arguments));
	}
	if (!beneath.empty()) {
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(std::move(expression));
		if (try_cast && beneath == DATETIME) {
			arguments.push_back(ConstantExpression::Boolean(true));
		}
		expression = make_uniq<FunctionExpression>(Identifier(beneath), std::move(arguments));
	}
	return make_uniq<CastExpression>(type, std::move(expression), try_cast);
}

//! The digits of a second a type of a time keeps, by its words, where they are fewer than DuckDB's
bool TimeScale(const LogicalType &type, ParseResult &written, int32_t &scale) {
	if (StyleFunction(type) != DATE_TEXT) {
		return false;
	}
	vector<string> words;
	CollectWords(written, words);
	if (HasWord(words, {"SMALLDATETIME"})) {
		scale = TSQL_MINUTES;
		return true;
	}
	if (!HasWord(words, {"TIME", "DATETIME2", "DATETIMEOFFSET"})) {
		return false;
	}
	for (auto &word : words) {
		if (word.size() == 1 && word[0] >= '0' && word[0] < '6') {
			scale = word[0] - '0';
			return true;
		}
	}
	return false;
}

//! Whether a text of a time says no more than the scale keeps, as those that a linked server pushes
bool FitsScale(const string &text, int32_t scale) {
	auto first = text.find(':');
	if (first == string::npos) {
		return true;
	}
	if (scale == TSQL_MINUTES) {
		auto second = text.find(':', first + 1);
		return second == string::npos || StringUtil::StartsWith(text.substr(second + 1), "00");
	}
	auto point = text.find('.', first);
	idx_t digits = 0;
	while (point != string::npos && point + 1 + digits < text.size() &&
	       StringUtil::CharacterIsDigit(text[point + 1 + digits])) {
		digits++;
	}
	return digits <= UnsafeNumericCast<idx_t>(MaxValue<int32_t>(scale, 0));
}

//! The cast, and around one to datetime2(3) and its like what rounds to these digits
unique_ptr<ParsedExpression> CastToWritten(const LogicalType &type, ParseResult &written,
                                           unique_ptr<ParsedExpression> expression, unique_ptr<ParsedExpression> style,
                                           bool try_cast) {
	auto result = CastTo(type, std::move(expression), std::move(style), try_cast);
	int32_t scale;
	if (!TimeScale(type, written, scale)) {
		return result;
	}
	string text;
	bool unicode;
	if (TsqlReadLiteral(result->Cast<CastExpression>().Child(), text, unicode) && FitsScale(text, scale)) {
		return result;
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(result));
	arguments.push_back(ConstantExpression::Integer(scale));
	return make_uniq<FunctionExpression>(Identifier(TIME_SCALE), std::move(arguments));
}

// CastExpression <- CastOrTryCast '(' Expression 'AS' Type ')'
arena_ptr<TransformResultValue> FinalizeCast(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto try_cast = transformer.Transform<bool>(list.GetChild(0));
	auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(2));
	auto type = CastTarget(transformer.Transform<LogicalType>(list.GetChild(4)), list.GetChild(4));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    CastToWritten(type, list.GetChild(4), std::move(expression), nullptr, try_cast));
}

// TsqlConvertExpression <- TsqlConvertName '(' Type ',' Expression TsqlConvertStyle? ')'
arena_ptr<TransformResultValue> FinalizeConvert(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto try_cast = MatchedKeyword(list.GetChild(0)) == "TRY_CONVERT";
	auto type = CastTarget(transformer.Transform<LogicalType>(list.GetChild(2)), list.GetChild(2));
	auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(4));
	unique_ptr<ParsedExpression> style;
	if (auto written = OptionalChild(list, 5)) {
		style = transformer.Transform<unique_ptr<ParsedExpression>>(written->Cast<ListParseResult>().GetChild(1));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    CastToWritten(type, list.GetChild(2), std::move(expression), std::move(style), try_cast));
}

//===--------------------------------------------------------------------===//
// Types: bit is boolean, float and tinyint are not DuckDB's, (MAX) is a length. [float] is float
//===--------------------------------------------------------------------===//

using type_modifiers_t = vector<unique_ptr<ParsedExpression>>;

unique_ptr<ParsedExpression> TypeNamed(const char *name) {
	return make_uniq<TypeExpression>(Identifier(name), type_modifiers_t());
}

//! A type of SQL Server by its name, where DuckDB has another type of that name or refuses the number after it
unique_ptr<ParsedExpression> SystemType(const Identifier &name, type_modifiers_t modifiers) {
	auto type = StringUtil::Upper(name.GetIdentifierName());
	if (type == "BIT") {
		return TypeNamed("BOOLEAN");
	}
	if (type == "TINYINT") {
		return TypeNamed("UTINYINT");
	}
	if (type == "REAL") {
		// SQL Server pushes it to a linked server as real(24)
		TypeNumber(modifiers, type, 1, 24, 24);
		return TypeNamed("REAL");
	}
	if (type == "FLOAT") {
		// 8 bytes unless the precision fits in 4
		return TypeNamed(TypeNumber(modifiers, type, 1, 53, 53) < 25 ? "REAL" : "DOUBLE");
	}
	if (type == "DECIMAL" || type == "DEC" || type == "NUMERIC") {
		// without a precision (18,0), where DuckDB takes (18,3)
		if (modifiers.empty()) {
			modifiers.push_back(ConstantExpression::Integer(18));
		}
		return make_uniq<TypeExpression>(Identifier("DECIMAL"), std::move(modifiers));
	}
	if (type == "TIME") {
		// DuckDB keeps microseconds, as for datetime2(n)
		TypeNumber(modifiers, type, 0, 7, 7);
		return TypeNamed("TIME");
	}
	if (type == "TIMESTAMP") {
		// rowversion: 8 bytes, no time
		return TypeNamed("BLOB");
	}
	if (type == "BINARY" || type == "VARBINARY") {
		// the length is dropped, as that of varchar(n)
		TypeNumber(modifiers, type, 1, 8000, 1);
		return TypeNamed("BLOB");
	}
	if (type == "SYSNAME") {
		modifiers.push_back(ConstantExpression::Integer(128));
		return make_uniq<TypeExpression>(Identifier("NVARCHAR"), std::move(modifiers));
	}
	if (type == "NTEXT") {
		return TypeNamed(MAX_TEXT);
	}
	return make_uniq<TypeExpression>(name, std::move(modifiers));
}

type_modifiers_t TypeModifiers(PEGTransformer &transformer, ParseResult &type) {
	auto modifiers = OptionalChild(type.Cast<ListParseResult>(), 1);
	return modifiers ? transformer.Transform<type_modifiers_t>(*modifiers) : type_modifiers_t();
}

// BitType <- 'BIT'
arena_ptr<TransformResultValue> FinalizeBitType(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(SystemType(Identifier("BIT"), type_modifiers_t()));
}

// TsqlTimestampType <- 'TIMESTAMP'
arena_ptr<TransformResultValue> FinalizeTimestampType(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    SystemType(Identifier("TIMESTAMP"), type_modifiers_t()));
}

// 'FLOAT' TypeModifiers? and others whose names are keywords of DuckDB's grammar
arena_ptr<TransformResultValue> FinalizeKeywordType(PEGTransformer &transformer, ParseResult &parse_result) {
	auto name = MatchedKeyword(parse_result.Cast<ListParseResult>().GetChild(0));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    SystemType(Identifier(name), TypeModifiers(transformer, parse_result)));
}

// CharacterSimpleType <- CharacterType TypeModifiers?: varchar(5), nchar(5), national character varying(5)
arena_ptr<TransformResultValue> FinalizeCharacterType(PEGTransformer &transformer, ParseResult &parse_result) {
	vector<string> words;
	CollectWords(parse_result.Cast<ListParseResult>().GetChild(0), words);
	const bool unicode = StringUtil::StartsWith(words[0], "N");
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(make_uniq<TypeExpression>(
	    Identifier(unicode ? "NVARCHAR" : "VARCHAR"), TypeModifiers(transformer, parse_result)));
}

bool IsSystemType(const QualifiedName &name) {
	return name.Catalog().empty() && (name.Schema().empty() || name.Schema() == Identifier("sys"));
}

// QualifiedSimpleType <- QualifiedTypeName TypeModifiers?: tinyint, [float], [sys].[int]
arena_ptr<TransformResultValue> FinalizeNamedType(PEGTransformer &transformer, ParseResult &parse_result) {
	auto name = transformer.Transform<QualifiedName>(parse_result.Cast<ListParseResult>().GetChild(0));
	auto modifiers = TypeModifiers(transformer, parse_result);
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    IsSystemType(name) ? SystemType(name.Name(), std::move(modifiers))
	                       : unique_ptr<ParsedExpression>(make_uniq<TypeExpression>(name, std::move(modifiers))));
}

// TsqlMaxType <- 'VARCHAR' '(' 'MAX' ')'
arena_ptr<TransformResultValue> FinalizeMaxType(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(TypeNamed(MAX_TEXT));
}

// TsqlNamedMaxType <- QualifiedTypeName '(' 'MAX' ')': nvarchar(max), [varbinary](max)
arena_ptr<TransformResultValue> FinalizeNamedMaxType(PEGTransformer &transformer, ParseResult &parse_result) {
	auto name = transformer.Transform<QualifiedName>(parse_result.Cast<ListParseResult>().GetChild(0));
	auto type = StringUtil::Upper(name.Name().GetIdentifierName());
	bool binary = type == "VARBINARY";
	if (!IsSystemType(name) || (!binary && type != "VARCHAR" && type != "NVARCHAR")) {
		throw ParserException("%s(max): only varchar, nvarchar and varbinary have the length max",
		                      name.Name().GetIdentifierName());
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(TypeNamed(binary ? "BLOB" : MAX_TEXT));
}

//===--------------------------------------------------------------------===//
// EXEC[UTE] procedure [args] -> CALL procedure(args)
//===--------------------------------------------------------------------===//

// TsqlProcedureOfDatabase <- ColId '.' '.' ColId: master..sp_help, in the default schema
arena_ptr<TransformResultValue> FinalizeProcedureOfDatabase(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto database = transformer.Transform<Identifier>(list.GetChild(0));
	auto name = transformer.Transform<Identifier>(list.GetChild(3));
	return transformer.MakeResult<QualifiedName>(QualifiedName(database, Identifier(DEFAULT_SCHEMA), name));
}

//! What SQL Server takes as an argument: a constant, a number with a minus, a variable or a bare word
bool IsArgument(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
		return true;
	case ExpressionClass::COLUMN_REF:
		return !expr.Cast<ColumnRefExpression>().IsQualified();
	case ExpressionClass::CAST: // N'...', {d '...'}
		return IsArgument(expr.Cast<CastExpression>().Child());
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto &arguments = function.GetArguments();
		auto &name = function.FunctionName();
		// one of a schema is a client's own. The door names the others as the built-in ones (CallOf)
		return arguments.size() == 1 && function.GetQualifiedName().Schema().empty() &&
		       arguments[0].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT &&
		       (name == "from_hex" || (function.IsOperator() && name == "-")); // 0x1F, -1
	}
	default:
		return false;
	}
}

//! The door's own procedures compute nothing: no query runs for their arguments
void CheckArguments(const QualifiedName &procedure, const vector<FunctionArgument> &arguments) {
	if (door::TdsCall::SystemProcedure(procedure.Name().GetIdentifierName()).empty() && !TsqlIsMetadata(procedure)) {
		return;
	}
	for (auto &argument : arguments) {
		if (!IsArgument(argument.GetExpression())) {
			throw ParserException("Incorrect syntax near '%s'. An argument of %s is a constant or a variable.",
			                      argument.GetExpression().ToString(), procedure.Name().GetIdentifierName());
		}
	}
}

// TsqlExecStatement <- TsqlExecKeyword TsqlProcedure TsqlProcedureNumber? TsqlExecArgs?
// TsqlProcedureNumber <- ';' NumberLiteral
// TsqlExecArgs <- List(TsqlExecArg)
// TsqlExecArg <- TsqlExecNamedArg / Expression
// TsqlExecNamedArg <- ColId '=' Expression
arena_ptr<TransformResultValue> FinalizeExec(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto name = transformer.Transform<QualifiedName>(list.GetChild(1));
	if (auto number_pr = OptionalChild(list, 2)) {
		vector<string> words;
		CollectWords(*number_pr, words);
		if (words.back() != "1") {
			throw NotImplementedException("Numbered procedures are not supported");
		}
	}
	vector<FunctionArgument> arguments;
	if (auto args_pr = OptionalChild(list, 3)) {
		vector<reference<ParseResult>> args;
		CollectNamed(*args_pr, "TsqlExecArg", args);
		for (auto &arg : args) {
			auto &chosen = Unwrap(arg.get());
			if (StringUtil::CIEquals(chosen.Name(), "TsqlExecNamedArg")) {
				auto &named = chosen.Cast<ListParseResult>();
				auto parameter = transformer.Transform<string>(named.GetChild(0));
				if (StringUtil::StartsWith(parameter, "@")) {
					parameter = parameter.substr(1);
				}
				auto value = transformer.Transform<unique_ptr<ParsedExpression>>(named.GetChild(2));
				arguments.emplace_back(Identifier(parameter), std::move(value));
			} else {
				arguments.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(chosen));
			}
		}
	}
	CheckArguments(name, arguments);
	auto call = make_uniq<CallStatement>();
	auto function = make_uniq<FunctionExpression>(name, std::move(arguments));
	call->function = std::move(function);
	unique_ptr<SQLStatement> result = std::move(call);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(result));
}

//===--------------------------------------------------------------------===//
// SET option: recorded, never applied, so an option that would change what a batch means is refused
//===--------------------------------------------------------------------===//

void CollectWords(ParseResult &parse_result, vector<string> &out, bool upper) {
	auto add = [&](const string &word) {
		out.push_back(upper ? StringUtil::Upper(word) : word);
	};
	switch (parse_result.type) {
	case ParseResultType::LIST:
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			CollectWords(child.get(), out, upper);
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			CollectWords(child.get(), out, upper);
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			CollectWords(optional.GetResult(), out, upper);
		}
		break;
	}
	case ParseResultType::CHOICE:
		CollectWords(parse_result.Cast<ChoiceParseResult>().GetResult(), out, upper);
		break;
	case ParseResultType::KEYWORD:
		add(parse_result.Cast<KeywordParseResult>().keyword);
		break;
	case ParseResultType::IDENTIFIER:
		add(parse_result.Cast<IdentifierParseResult>().identifier.GetIdentifierName());
		break;
	case ParseResultType::NUMBER:
		out.push_back(parse_result.Cast<NumberParseResult>().number);
		break;
	case ParseResultType::STRING:
		add(parse_result.Cast<StringLiteralParseResult>().result);
		break;
	default:
		break;
	}
}

unique_ptr<SQLStatement> RecordOption(const string &option, const string &value) {
	return make_uniq<SetVariableStatement>(Identifier("tsql_set_" + StringUtil::Lower(option)),
	                                       ConstantExpression::FromValue(Value(value)), SetScope::VARIABLE);
}

void CheckOption(const string &option, const string &value) {
	struct Rule {
		const char *option;
		//! The values that change nothing here, or nullptr: all of them
		const char *accepted;
	};
	static constexpr const Rule RULES[] = {
	    {"NOCOUNT", nullptr},
	    {"QUOTED_IDENTIFIER", nullptr},
	    {"ANSI_PADDING", nullptr},
	    {"ANSI_WARNINGS", nullptr},
	    {"ANSI_NULL_DFLT_ON", nullptr},
	    {"ANSI_NULL_DFLT_OFF", nullptr},
	    {"ARITHABORT", nullptr},
	    {"ARITHIGNORE", nullptr},
	    {"NUMERIC_ROUNDABORT", nullptr},
	    {"XACT_ABORT", nullptr},
	    {"CURSOR_CLOSE_ON_COMMIT", nullptr},
	    {"STATISTICS IO", nullptr},
	    {"STATISTICS TIME", nullptr},
	    {"TEXTSIZE", nullptr},
	    {"LOCK_TIMEOUT", nullptr},
	    {"DEADLOCK_PRIORITY", nullptr},
	    {"ANSI_DEFAULTS", "ON"},
	    {"ANSI_NULLS", "ON"},
	    {"CONCAT_NULL_YIELDS_NULL", "ON"},
	    // on only through a door, see TsqlParse
	    {"IMPLICIT_TRANSACTIONS", nullptr},
	    {"FMTONLY", nullptr},
	    {"NOEXEC", "OFF"},
	    {"PARSEONLY", "OFF"},
	    {"SHOWPLAN_ALL", "OFF"},
	    {"SHOWPLAN_TEXT", "OFF"},
	    {"SHOWPLAN_XML", "OFF"},
	    {"STATISTICS XML", "OFF"},
	    {"STATISTICS PROFILE", "OFF"},
	    {"ROWCOUNT", "0"},
	    {"DATEFIRST", "7"},
	    {"DATEFORMAT", "MDY|YMD"},
	    {"LANGUAGE", "US_ENGLISH|ENGLISH"},
	    // DuckDB's transactions are snapshots: at least each of these, less than SERIALIZABLE
	    {"TRANSACTION ISOLATION LEVEL", "READ UNCOMMITTED|READ COMMITTED|REPEATABLE READ|SNAPSHOT"},
	};
	for (auto &rule : RULES) {
		if (option != rule.option) {
			continue;
		}
		if (!rule.accepted) {
			return;
		}
		for (auto &accepted : StringUtil::Split(rule.accepted, '|')) {
			if (value == accepted) {
				return;
			}
		}
		break;
	}
	throw ParserException("SET %s %s is not supported", option, value);
}

// TsqlSetStatement <- 'SET' TsqlSetOption
arena_ptr<TransformResultValue> FinalizeSet(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &option = Unwrap(parse_result.Cast<ListParseResult>().GetChild(1));
	vector<string> words;
	CollectWords(option, words);
	vector<string> names;
	string value;
	if (StringUtil::CIEquals(option.Name(), "TsqlSetSwitch")) {
		value = words.back();
		words.pop_back();
		for (auto &word : words) {
			if (word != ",") {
				names.push_back(word);
			}
		}
	} else {
		idx_t name_words = words[0] == "TRANSACTION" ? 3 : words[0] == "STATISTICS" ? 2 : 1;
		names.push_back(StringUtil::Join(vector<string>(words.begin(), words.begin() + int64_t(name_words)), " "));
		value = StringUtil::Join(vector<string>(words.begin() + int64_t(name_words), words.end()),
		                         words[name_words] == "-" ? "" : " ");
	}
	vector<unique_ptr<SQLStatement>> statements;
	for (auto &name : names) {
		CheckOption(name, value);
		statements.push_back(RecordOption(StringUtil::Replace(name, " ", "_"), value));
		if (name == "ANSI_DEFAULTS") {
			// the one of its options that the next batch reads
			statements.push_back(RecordOption("QUOTED_IDENTIFIER", value));
		}
	}
	if (statements.size() == 1) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statements[0]));
	}
	auto multi = make_uniq<MultiStatement>();
	multi->statements = std::move(statements);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(multi));
}

//===--------------------------------------------------------------------===//
// BEGIN, COMMIT and ROLLBACK [TRAN[SACTION] [name]]
//===--------------------------------------------------------------------===//

// TransactionStatement <- TsqlIfOpen? TsqlTransactionCommand
arena_ptr<TransformResultValue> FinalizeTransaction(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto condition = OptionalChild(list, 0);
	vector<string> words;
	if (condition) {
		CollectWords(*condition, words);
		if (words != vector<string> {"IF", "@@TRANCOUNT", ">", "0"}) {
			throw ParserException("IF is supported only as IF @@TRANCOUNT > 0 before COMMIT or ROLLBACK");
		}
		words.clear();
	}
	// the keyword, TRAN or WORK, the name
	CollectWords(list.GetChild(1), words);
	if (words[0] == "SAVE") {
		throw NotImplementedException("Savepoints are not supported");
	}
	auto type = words[0] == "BEGIN"    ? TransactionType::BEGIN_TRANSACTION
	            : words[0] == "COMMIT" ? TransactionType::COMMIT
	                                   : TransactionType::ROLLBACK;
	auto statement = make_uniq<TsqlTransactionStatement>(type);
	statement->only_if_open = condition;
	if (words.size() > 2) {
		statement->name = words[2];
	}
	unique_ptr<SQLStatement> result = std::move(statement);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(result));
}

//===--------------------------------------------------------------------===//
// Declarations beside a text
//===--------------------------------------------------------------------===//

// TsqlDeclarations <- TsqlDeclaration TsqlMoreDeclarations*
// TsqlMoreDeclarations <- ',' TsqlDeclaration
// TsqlDeclaration <- ColId 'AS'? TsqlDeclaredType TsqlDeclaredDefault? TsqlDeclaredOutput?
// TsqlDeclaredType <- TsqlDeclaredSchema? TsqlDeclaredName TsqlDeclaredSize?
arena_ptr<TransformResultValue> FinalizeDeclarations(PEGTransformer &transformer, ParseResult &parse_result) {
	auto words = [](ParseResult &part) {
		vector<string> result;
		CollectWords(part, result, false);
		return result;
	};
	auto result = make_uniq<TsqlDeclarationsStatement>();
	vector<reference<ParseResult>> items;
	CollectNamed(parse_result, "TsqlDeclaration", items);
	for (auto &item : items) {
		auto &list = item.get().Cast<ListParseResult>();
		auto &type = list.GetChild(2).Cast<ListParseResult>();
		TsqlDeclaration declaration;
		declaration.name = transformer.Transform<Identifier>(list.GetChild(0)).GetIdentifierName();
		declaration.type = StringUtil::Join(words(type.GetChild(1)), " ");
		if (auto size = OptionalChild(type, 2)) {
			vector<reference<ParseResult>> numbers;
			CollectNamed(*size, "TsqlDeclaredNumber", numbers);
			for (auto &number : numbers) {
				declaration.modifiers.push_back(words(number).front());
			}
		}
		if (auto value = OptionalChild(list, 3)) {
			vector<reference<ParseResult>> nulls;
			CollectNamed(*value, "TsqlDeclaredNull", nulls);
			auto text = words(value->Cast<ListParseResult>().GetChild(1));
			declaration.default_value = nulls.empty() ? Value(StringUtil::Join(text, "")) : Value();
		}
		result->declarations.push_back(std::move(declaration));
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(unique_ptr<SQLStatement>(std::move(result)));
}

// Statement <- TsqlDeclarations
arena_ptr<TransformResultValue> FinalizeOnlyDeclarations(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SQLStatement>>(
	    transformer.Transform<unique_ptr<SQLStatement>>(parse_result.Cast<ListParseResult>().GetChild(0)));
}

//===--------------------------------------------------------------------===//
// {d'...'}, {fn ...}, WITH (NOLOCK)
//===--------------------------------------------------------------------===//

// TsqlTypedLiteral <- '{' TsqlLiteralKind StringLiteral '}'
arena_ptr<TransformResultValue> FinalizeTypedLiteral(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	vector<string> kind;
	CollectWords(list.GetChild(1), kind);
	unique_ptr<ParsedExpression> result = ConstantExpression::String(transformer.Transform<string>(list.GetChild(2)));
	if (kind[0] == "GUID") {
		result = make_uniq<CastExpression>(LogicalType::UUID, std::move(result));
	} else if (kind[0] == "T") {
		// a datetime of today
		vector<unique_ptr<ParsedExpression>> parts;
		parts.push_back(
		    make_uniq<FunctionExpression>(Identifier("current_date"), vector<unique_ptr<ParsedExpression>>()));
		parts.push_back(make_uniq<CastExpression>(LogicalType::TIME, std::move(result)));
		result = make_uniq<FunctionExpression>(Identifier("+"), std::move(parts), nullptr, nullptr, false, true);
		result = make_uniq<CastExpression>(LogicalType::TIMESTAMP_MS, std::move(result));
	} else {
		result = make_uniq<CastExpression>(LogicalType::TIMESTAMP_MS, std::move(result));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(std::move(result));
}

// TsqlFunctionEscape <- '{' 'FN' Expression '}'
arena_ptr<TransformResultValue> FinalizeFunctionEscape(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(2)));
}

// TildeExpression <- AdditiveExpression
arena_ptr<TransformResultValue> FinalizeOnlyChild(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    transformer.Transform<unique_ptr<ParsedExpression>>(parse_result.Cast<ListParseResult>().GetChild(0)));
}

// TsqlHintedTable <- BaseTableName TsqlHintedAlias? TsqlTableHints
arena_ptr<TransformResultValue> FinalizeHintedTable(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto table = transformer.Transform<unique_ptr<BaseTableRef>>(list.GetChild(0));
	if (auto alias = OptionalChild(list, 1)) {
		table->alias = transformer.Transform<Identifier>(alias->Cast<ListParseResult>().GetChild(1));
	}
	// DuckDB reads a snapshot and plans by itself: the hints say nothing to it
	return transformer.MakeResult<unique_ptr<TableRef>>(std::move(table));
}

} // namespace

string TsqlDeclarationsStatement::ToString() const {
	vector<string> result;
	for (auto &declaration : declarations) {
		result.push_back(declaration.name + " " + declaration.type);
	}
	return StringUtil::Join(result, ", ");
}

unique_ptr<SQLStatement> TsqlDeclarationsStatement::Copy() const {
	return make_uniq<TsqlDeclarationsStatement>(*this);
}

TsqlTransactionStatement::TsqlTransactionStatement(TransactionType type)
    : TransactionStatement(make_uniq<TransactionInfo>(type)) {
}

unique_ptr<SQLStatement> TsqlTransactionStatement::Copy() const {
	return unique_ptr<TsqlTransactionStatement>(new TsqlTransactionStatement(*this));
}

//===--------------------------------------------------------------------===//
// The grammar
//===--------------------------------------------------------------------===//

void TsqlDialect::ApplyGrammarChanges(GrammarChangesInput &input) {
	auto &grammar = input.parsed_grammar;
	auto original = [&](const string &rule) {
		auto entry = grammar.GetRule(rule);
		if (!entry) {
			throw InternalException("tsql: DuckDB's grammar has no rule %s", rule);
		}
		return entry->transform_process;
	};

	// words that start a statement are reserved in T-SQL: in `SELECT a FROM t DELETE FROM u` DELETE is no alias
	for (auto &keyword : {"INSERT", "UPDATE", "DELETE", "MERGE", "EXECUTE", "SET", "USE", "BEGIN", "COMMIT", "ROLLBACK",
	                      "TRUNCATE", "DROP", "ALTER", "IF", "DECLARE"}) {
		auto is_keyword = [&](const PEGExpression &choice) {
			return choice.type == PEGExpression::Type::LITERAL &&
			       StringUtil::CIEquals(choice.text.GetString(), keyword);
		};
		grammar.RemoveChoice("UnreservedKeyword", is_keyword);
		grammar.RemoveChoice("BareLabelKeyword", is_keyword);
		grammar.AddChoice("ReservedKeyword", "'" + string(keyword) + "'");
	}
	grammar.AddChoice("ReservedKeyword", "'EXEC'");

	// a batch: statements one after another, ';' optional
	grammar.AddRule("TsqlBatch <- Statement TsqlBatchTail*", Start<FinalizeBatch>);
	grammar.AddRule("TsqlBatchTail <- ';'* Statement");
	grammar.ReplaceRule("TopLevelStatement <- TsqlBatch? (';'+ / EndOfInput)", original("TopLevelStatement"));

	// SELECT TOP
	grammar.AddRule("TsqlTopClause <- 'TOP' TsqlTopValue TsqlTopPercent? TsqlTopWithTies?");
	grammar.AddRule("TsqlTopValue <- ParensExpression / LiteralExpression / Parameter");
	grammar.AddRule("TsqlTopPercent <- 'PERCENT'");
	grammar.AddRule("TsqlTopWithTies <- 'WITH' 'TIES'");
	grammar.ReplaceRule("SelectClause <- 'SELECT' DistinctClause? TsqlTopClause? TargetList?",
	                    Start<FinalizeSelectClause>);

	// ~ stands before everything, and &, | and ^ beside + and -
	grammar.ReplaceRule("BitOperator <- '<<' / '>>'", original("BitOperator"));
	grammar.ReplaceRule("Term <- '+' / '-' / '&' / '|' / '^'", original("Term"));
	grammar.ReplaceRule("ExponentOperator <- '**'", original("ExponentOperator"));
	grammar.AddChoice("PrefixOperator", "TildePrefixOperator");
	// the level of its own ~ had; as DuckDB's, it stands for its only child and counts in the depth of an expression
	grammar.ReplaceRule("TildeExpression <- AdditiveExpression", Start<FinalizeOnlyChild>);
	grammar.SetTransformProcess("TildeExpression", Start<FinalizeOnlyChild>, true);
	grammar.SetExpressionDepth("TildeExpression", ExpressionDepthKind::CHAIN);

	// {guid'...'}, {d'...'}, {t'...'}, {ts'...'} and {fn ...} of ODBC
	grammar.AddRule("TsqlTypedLiteral <- '{' TsqlLiteralKind StringLiteral '}'", Start<FinalizeTypedLiteral>);
	grammar.AddRule("TsqlLiteralKind <- 'GUID' / 'D' / 'TS' / 'T'");
	grammar.PrependChoice("SingleExpression", "TsqlTypedLiteral");
	grammar.AddRule("TsqlFunctionEscape <- '{' 'FN' Expression '}'", Start<FinalizeFunctionEscape>);
	grammar.PrependChoice("SingleExpression", "TsqlFunctionEscape");

	// table hints, WITH left out as T-SQL still allows
	grammar.AddRule("TsqlHintedTable <- BaseTableName TsqlHintedAlias? TsqlTableHints", Start<FinalizeHintedTable>);
	grammar.AddRule("TsqlHintedAlias <- 'AS'? ColId");
	grammar.AddRule("TsqlTableHints <- 'WITH'? '(' TsqlTableHint TsqlMoreTableHints* ')'");
	grammar.AddRule("TsqlMoreTableHints <- ','? TsqlTableHint");
	grammar.AddRule("TsqlTableHint <- TsqlIndexHint / TsqlSeekHint / 'NOLOCK' / 'READUNCOMMITTED' / "
	                "'READCOMMITTEDLOCK' / 'READCOMMITTED' / 'REPEATABLEREAD' / 'SERIALIZABLE' / 'HOLDLOCK' / "
	                "'READPAST' / 'ROWLOCK' / 'PAGLOCK' / 'TABLOCKX' / 'TABLOCK' / 'UPDLOCK' / 'XLOCK' / 'NOWAIT' / "
	                "'SNAPSHOT' / 'FORCESCAN' / 'NOEXPAND'");
	grammar.AddRule("TsqlIndexHint <- 'INDEX' '='? TsqlIndexes");
	grammar.AddRule("TsqlIndexes <- TsqlIndexList / TsqlIndexName");
	grammar.AddRule("TsqlIndexList <- '(' TsqlIndexName TsqlMoreIndexNames* ')'");
	grammar.AddRule("TsqlMoreIndexNames <- ',' TsqlIndexName");
	grammar.AddRule("TsqlIndexName <- NumberLiteral / ColId");
	grammar.AddRule("TsqlSeekHint <- 'FORCESEEK' TsqlSeekIndex?");
	grammar.AddRule("TsqlSeekIndex <- '(' TsqlIndexName TsqlIndexList ')'");
	grammar.PrependChoice("InnerTableRef", "TsqlHintedTable");

	// CONVERT / TRY_CONVERT
	grammar.AddRule("TsqlConvertExpression <- TsqlConvertName '(' Type ',' Expression TsqlConvertStyle? ')'",
	                Start<FinalizeConvert>);
	grammar.AddRule("TsqlConvertName <- 'CONVERT' / 'TRY_CONVERT'");
	grammar.AddRule("TsqlConvertStyle <- ',' Expression");
	grammar.PrependChoice("SingleExpression", "TsqlConvertExpression");

	// CAST / TRY_CAST
	grammar.ReplaceRule("CastExpression <- CastOrTryCast '(' Expression 'AS' Type ')'", Start<FinalizeCast>);

	// types
	grammar.SetTransformProcess("CharacterSimpleType", Start<FinalizeCharacterType>);
	grammar.ReplaceRule("BitType <- 'BIT'", Start<FinalizeBitType>);
	for (string name : {"FloatType <- 'FLOAT'", "DecimalType <- 'DECIMAL'", "DecType <- 'DEC'",
	                    "NumericModType <- 'NUMERIC'", "TimeType <- 'TIME'"}) {
		grammar.ReplaceRule(name + " TypeModifiers?", Start<FinalizeKeywordType>);
	}
	grammar.AddRule("TsqlRealType <- 'REAL' TypeModifiers?", Start<FinalizeKeywordType>);
	grammar.PrependChoice("TypeVariations", "TsqlRealType");
	grammar.AddRule("TsqlTimestampType <- 'TIMESTAMP'", Start<FinalizeTimestampType>);
	grammar.PrependChoice("TypeVariations", "TsqlTimestampType");
	grammar.SetTransformProcess("QualifiedSimpleType", Start<FinalizeNamedType>);
	grammar.AddRule("TsqlNamedMaxType <- QualifiedTypeName '(' 'MAX' ')'", Start<FinalizeNamedMaxType>);
	grammar.PrependChoice("TypeVariations", "TsqlNamedMaxType");
	grammar.AddRule("TsqlMaxType <- 'VARCHAR' '(' 'MAX' ')'", Start<FinalizeMaxType>);
	grammar.PrependChoice("TypeVariations", "TsqlMaxType");

	// EXEC[UTE] procedure
	grammar.AddRule("TsqlExecStatement <- TsqlExecKeyword TsqlProcedure TsqlProcedureNumber? TsqlExecArgs?",
	                Start<FinalizeExec>);
	grammar.AddRule("TsqlProcedure <- TsqlProcedureOfDatabase / QualifiedName",
	                Start<FinalizePassthroughChoice<QualifiedName>>);
	grammar.AddRule("TsqlProcedureOfDatabase <- ColId '.' '.' ColId", Start<FinalizeProcedureOfDatabase>);
	grammar.AddRule("TsqlProcedureNumber <- ';' NumberLiteral");
	grammar.AddRule("TsqlExecKeyword <- 'EXEC' / 'EXECUTE'");
	grammar.AddRule("TsqlExecArgs <- List(TsqlExecArg)");
	grammar.AddRule("TsqlExecArg <- TsqlExecNamedArg / Expression");
	grammar.AddRule("TsqlExecNamedArg <- ColId '=' Expression");
	grammar.PrependChoice("Statement", "TsqlExecStatement");

	// SET option
	grammar.AddRule("TsqlSetStatement <- 'SET' TsqlSetOption", Start<FinalizeSet>);
	grammar.AddRule("TsqlSetOption <- TsqlSetIsolation / TsqlSetStatistics / TsqlSetSwitch / TsqlSetValue");
	grammar.AddRule("TsqlSetIsolation <- 'TRANSACTION' 'ISOLATION' 'LEVEL' TsqlIsolationLevel");
	grammar.AddRule("TsqlIsolationLevel <- TsqlReadLevel / TsqlRepeatableLevel / 'SNAPSHOT' / 'SERIALIZABLE'");
	grammar.AddRule("TsqlReadLevel <- 'READ' TsqlReadKind");
	grammar.AddRule("TsqlReadKind <- 'UNCOMMITTED' / 'COMMITTED'");
	grammar.AddRule("TsqlRepeatableLevel <- 'REPEATABLE' 'READ'");
	grammar.AddRule("TsqlSetStatistics <- 'STATISTICS' TsqlStatisticsKind TsqlOnOff");
	grammar.AddRule("TsqlStatisticsKind <- 'IO' / 'TIME' / 'XML' / 'PROFILE'");
	grammar.AddRule("TsqlSetSwitch <- List(ColId) TsqlOnOff");
	grammar.AddRule("TsqlOnOff <- 'ON' / 'OFF'");
	grammar.AddRule("TsqlSetValue <- TsqlSetValueName '-'? TsqlSetValueWord");
	grammar.AddRule("TsqlSetValueName <- 'TEXTSIZE' / 'ROWCOUNT' / 'LOCK_TIMEOUT' / 'DATEFIRST' / 'DATEFORMAT' / "
	                "'LANGUAGE' / 'DEADLOCK_PRIORITY'");
	grammar.AddRule("TsqlSetValueWord <- NumberLiteral / StringLiteral / ColId");
	grammar.PrependChoice("Statement", "TsqlSetStatement");

	// transactions: a bare BEGIN starts a block in T-SQL
	grammar.ReplaceRule("TransactionStatement <- TsqlIfOpen? TsqlTransactionCommand", Start<FinalizeTransaction>);
	grammar.AddRule("TsqlIfOpen <- 'IF' ColId '>' NumberLiteral");
	grammar.AddRule("TsqlTransactionCommand <- TsqlBeginTransaction / TsqlSaveTransaction / TsqlEndTransaction");
	grammar.AddRule("TsqlTransactionWord <- 'TRANSACTION' / 'TRAN'");
	grammar.AddRule("TsqlBeginTransaction <- 'BEGIN' TsqlTransactionWord ColId?");
	grammar.AddRule("TsqlSaveTransaction <- 'SAVE' TsqlTransactionWord ColId");
	grammar.AddRule("TsqlEndTransaction <- TsqlEndWord TsqlEndWhat?");
	grammar.AddRule("TsqlEndWord <- 'COMMIT' / 'ROLLBACK'");
	grammar.AddRule("TsqlEndWhat <- 'WORK' / TsqlNamedTransaction");
	grammar.AddRule("TsqlNamedTransaction <- TsqlTransactionWord ColId?");

	// DML: INTO and FROM are optional in T-SQL
	grammar.ReplaceRule("InsertStatement <- WithClause? 'INSERT' OrAction? 'INTO'? InsertTarget ByNameOrPosition? "
	                    "InsertColumnList? OverridingClause? InsertValues OnConflictClause? ReturningClause?",
	                    original("InsertStatement"));
	grammar.ReplaceRule("DeleteStatement <- WithClause? 'DELETE' 'FROM'? TargetOptAlias DeleteUsingClause? "
	                    "WhereClause? ReturningClause?",
	                    original("DeleteStatement"));
	grammar.ReplaceRule("MergeIntoStatement <- WithClause? 'MERGE' 'INTO'? TargetOptAlias MergeIntoUsingClause "
	                    "JoinQualifier MergeMatch+ ReturningClause?",
	                    original("MergeIntoStatement"));

	TsqlCountChains(grammar);
}

void TsqlDeclarationsDialect::ApplyGrammarChanges(GrammarChangesInput &input) {
	TsqlDialect::ApplyGrammarChanges(input);
	auto &grammar = input.parsed_grammar;
	grammar.ReplaceRule("Statement <- TsqlDeclarations", Start<FinalizeOnlyDeclarations>);
	// DuckDB's List takes a comma at the end
	grammar.AddRule("TsqlDeclarations <- TsqlDeclaration TsqlMoreDeclarations*", Start<FinalizeDeclarations>);
	grammar.AddRule("TsqlMoreDeclarations <- ',' TsqlDeclaration");
	grammar.AddRule("TsqlDeclaration <- ColId 'AS'? TsqlDeclaredType TsqlDeclaredDefault? TsqlDeclaredOutput?");
	// the type as it is written: its checks and their numbers are the door's
	grammar.AddRule("TsqlDeclaredType <- TsqlDeclaredSchema? TsqlDeclaredName TsqlDeclaredSize?");
	grammar.AddRule("TsqlDeclaredSchema <- ColLabel '.'");
	grammar.AddRule("TsqlDeclaredName <- TsqlDoublePrecision / ColLabel");
	grammar.AddRule("TsqlDoublePrecision <- 'DOUBLE' 'PRECISION'");
	grammar.AddRule("TsqlDeclaredSize <- '(' TsqlDeclaredNumber TsqlDeclaredScale? ')'");
	grammar.AddRule("TsqlDeclaredScale <- ',' TsqlDeclaredNumber");
	grammar.AddRule("TsqlDeclaredNumber <- NumberLiteral / 'MAX'");
	grammar.AddRule("TsqlDeclaredDefault <- '=' TsqlDeclaredValue");
	grammar.AddRule("TsqlDeclaredValue <- StringLiteral / TsqlDeclaredNull / TsqlSignedNumber / ColLabel");
	grammar.AddRule("TsqlDeclaredNull <- 'NULL'");
	grammar.AddRule("TsqlSignedNumber <- TsqlSign? NumberLiteral");
	grammar.AddRule("TsqlSign <- '-' / '+'");
	grammar.AddRule("TsqlDeclaredOutput <- 'OUTPUT' / 'OUT'");
}

unique_ptr<Tokenizer> TsqlDialect::CreateTokenizer(CreateTokenizerInput &input) {
	return make_uniq<TsqlTokenizer>(input.keyword_helper, quoted_identifier);
}

//===--------------------------------------------------------------------===//
// Parsing a batch
//===--------------------------------------------------------------------===//

//! A batch is one statement of several, and a SET of several options is too
static void Flatten(unique_ptr<SQLStatement> statement, vector<unique_ptr<SQLStatement>> &result) {
	if (statement->type != StatementType::MULTI_STATEMENT) {
		result.push_back(std::move(statement));
		return;
	}
	for (auto &inner : statement->Cast<MultiStatement>().statements) {
		Flatten(std::move(inner), result);
	}
}

static shared_ptr<CompiledGrammar> Compiled(ClientContext &context, const char *name) {
	auto dialect = ExtensionCallbackManager::Get(context).GetDialectExtension(name);
	if (!dialect) {
		throw InvalidInputException("tsql: the dialect %s is not registered", name);
	}
	return dialect->GetCompiledGrammar(context);
}

TsqlGrammars::TsqlGrammars(ClientContext &context)
    : batch(Compiled(context, TsqlDialect::NAME)), declarations(Compiled(context, TsqlDeclarationsDialect::NAME)) {
}

static vector<unique_ptr<SQLStatement>> Read(ParserOptions options, const shared_ptr<CompiledGrammar> &grammar,
                                             const string &text) {
	options.compiled_grammar = grammar;
	options.integer_division = true;
	Parser parser(options);
	parser.ParseQuery(text);
	vector<unique_ptr<SQLStatement>> result;
	for (auto &statement : parser.statements) {
		Flatten(std::move(statement), result);
	}
	return result;
}

vector<unique_ptr<SQLStatement>> TsqlRead(const shared_ptr<CompiledGrammar> &grammar, const string &text) {
	return Read(ParserOptions::Builtin(), grammar, text);
}

QualifiedName TsqlProcedureName(const shared_ptr<CompiledGrammar> &grammar, const string &written) {
	auto statements = TsqlRead(grammar, "EXEC " + written);
	if (statements.size() == 1 && statements[0]->type == StatementType::CALL_STATEMENT) {
		auto &function = statements[0]->Cast<CallStatement>().function->Cast<FunctionExpression>();
		if (function.GetArguments().empty()) {
			return function.GetQualifiedName();
		}
	}
	throw ParserException("not the name of a procedure: %s", written);
}

QualifiedName TsqlTableName(ClientContext &context, const string &written) {
	return TsqlProcedureName(Compiled(context, TsqlDialect::NAME), written);
}

//! The door counts transactions and tells the client of them by the dialect's own statements
static vector<unique_ptr<SQLStatement>> ReadQuack(ClientContext &context, const string &text) {
	vector<unique_ptr<SQLStatement>> result;
	for (auto &statement : TsqlParseQuack(context, TsqlQuackGrammar(), text)) {
		Flatten(std::move(statement), result);
	}
	for (auto &statement : result) {
		if (statement->type == StatementType::TRANSACTION_STATEMENT) {
			throw ParserException("transactions are begun and ended in T-SQL, not after QUACK");
		}
	}
	return result;
}

static vector<unique_ptr<SQLStatement>> ReadBatch(ClientContext &context, const string &batch) {
	if (TsqlIsQuack(batch)) {
		return ReadQuack(context, batch);
	}
	auto options = ParserOptions::Builtin();
	options.extensions = DBConfig::GetConfig(context).GetCallbackManager();
	options.context = context;
	auto &variables = ClientConfig::GetConfig(context).user_variables;
	auto option = variables.find(Identifier("tsql_set_quoted_identifier"));
	bool quotes_are_text = option != variables.end() && option->second.ToString() == "OFF";
	auto grammar = Compiled(context, quotes_are_text ? TsqlDialect::NAME_QUOTED_IDENTIFIER_OFF : TsqlDialect::NAME);
	auto result = Read(options, grammar, batch);
	TsqlSchemas schemas(context);
	for (auto &statement : result) {
		TsqlNameSchemas(*statement, schemas);
		TsqlReadMetadata(context, statement);
		schemas.After(*statement);
	}
	if (!door::TdsConnectionState::Get(context)) {
		for (auto &statement : result) {
			if (statement->type == StatementType::TRANSACTION_STATEMENT &&
			    statement->Cast<TsqlTransactionStatement>().only_if_open) {
				throw ParserException("IF @@TRANCOUNT > 0 is supported only through a door");
			}
			if (statement->type != StatementType::SET_STATEMENT ||
			    StringUtil::Contains(statement->ToString(), "'OFF'")) {
				continue;
			}
			for (auto option : {"IMPLICIT_TRANSACTIONS", "FMTONLY"}) {
				if (statement->Cast<SetStatement>().name ==
				    Identifier(string("tsql_set_") + StringUtil::Lower(option))) {
					throw ParserException("SET %s ON is supported only through a door", option);
				}
			}
		}
	}
	return result;
}

//! The door runs the text between a begin and a commit of its own, and rolls back at an error
static vector<unique_ptr<SQLStatement>> ReadAtomic(ClientContext &context, const string &text) {
	if (!door::TdsConnectionState::Get(context)) {
		throw ParserException("ATOMIC is supported only through a door");
	}
	auto statements = ReadBatch(context, text);
	if (statements.empty()) {
		return statements;
	}
	auto add = [](vector<unique_ptr<SQLStatement>> &list, TransactionType type) {
		auto statement = make_uniq<TsqlTransactionStatement>(type);
		statement->of_text = true;
		list.push_back(std::move(statement));
	};
	vector<unique_ptr<SQLStatement>> result;
	add(result, TransactionType::BEGIN_TRANSACTION);
	for (auto &statement : statements) {
		if (statement->type == StatementType::TRANSACTION_STATEMENT) {
			throw ParserException(TsqlTransactionStatement::REFUSED_IN_ATOMIC);
		}
		result.push_back(std::move(statement));
	}
	add(result, TransactionType::COMMIT);
	return result;
}

vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, const string &batch) {
	const char *word = "ATOMIC";
	return TsqlBeginsWith(batch, word) ? ReadAtomic(context, TsqlWithoutWord(batch, word)) : ReadBatch(context, batch);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
