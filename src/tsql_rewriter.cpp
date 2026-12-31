#include "tds_wire.hpp"
#include "tsql_schema.hpp"
#include "tsql_dialect.hpp"
#include "tsql_row_stream.hpp"
#include "tsql_text.hpp"
#include "tsql_types.hpp"
#include "tsql_variables.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/collate_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

using expr_ptr = unique_ptr<ParsedExpression>;
using expr_list = vector<expr_ptr>;

expr_ptr Function(const char *name, expr_list arguments) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
}

expr_ptr Function(const char *name, expr_ptr a) {
	expr_list arguments;
	arguments.push_back(std::move(a));
	return Function(name, std::move(arguments));
}

expr_ptr Function(const char *name, expr_ptr a, expr_ptr b) {
	expr_list arguments;
	arguments.push_back(std::move(a));
	arguments.push_back(std::move(b));
	return Function(name, std::move(arguments));
}

expr_ptr Operator(const char *op, expr_ptr a, expr_ptr b) {
	expr_list arguments;
	arguments.push_back(std::move(a));
	arguments.push_back(std::move(b));
	return make_uniq<FunctionExpression>(Identifier(op), std::move(arguments), nullptr, nullptr, false, true);
}

expr_ptr Constant(const Value &value) {
	return ConstantExpression::FromValue(value);
}

//===--------------------------------------------------------------------===//
// Date parts
//===--------------------------------------------------------------------===//

//! The canonical name of a T-SQL datepart (an identifier like dd, mm, yyyy, or its full name)
string DatePart(const ParsedExpression &expr, const string &function) {
	string part;
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column = expr.Cast<ColumnRefExpression>();
		if (!column.IsQualified()) {
			part = StringUtil::Lower(column.GetColumnName().GetIdentifierName());
		}
	}
	static const unordered_map<string, string> PARTS {{"year", "year"},
	                                                  {"yy", "year"},
	                                                  {"yyyy", "year"},
	                                                  {"quarter", "quarter"},
	                                                  {"qq", "quarter"},
	                                                  {"q", "quarter"},
	                                                  {"month", "month"},
	                                                  {"mm", "month"},
	                                                  {"m", "month"},
	                                                  {"dayofyear", "dayofyear"},
	                                                  {"dy", "dayofyear"},
	                                                  {"y", "dayofyear"},
	                                                  {"day", "day"},
	                                                  {"dd", "day"},
	                                                  {"d", "day"},
	                                                  {"week", "week"},
	                                                  {"wk", "week"},
	                                                  {"ww", "week"},
	                                                  {"weekday", "weekday"},
	                                                  {"dw", "weekday"},
	                                                  {"w", "weekday"},
	                                                  {"hour", "hour"},
	                                                  {"hh", "hour"},
	                                                  {"minute", "minute"},
	                                                  {"mi", "minute"},
	                                                  {"n", "minute"},
	                                                  {"second", "second"},
	                                                  {"ss", "second"},
	                                                  {"s", "second"},
	                                                  {"millisecond", "millisecond"},
	                                                  {"ms", "millisecond"},
	                                                  {"microsecond", "microsecond"},
	                                                  {"mcs", "microsecond"},
	                                                  {"nanosecond", "nanosecond"},
	                                                  {"ns", "nanosecond"},
	                                                  {"iso_week", "isoweek"},
	                                                  {"isowk", "isoweek"},
	                                                  {"isoww", "isoweek"},
	                                                  {"tzoffset", "tzoffset"},
	                                                  {"tz", "tzoffset"}};
	auto entry = PARTS.find(part);
	if (entry == PARTS.end()) {
		throw ParserException("%s: unknown datepart '%s'", function, expr.ToString());
	}
	return entry->second;
}

//! DATEADD(part, n, d) -> d + to_<unit>(n)
expr_ptr DateAdd(expr_list &args) {
	auto part = DatePart(*args[0], "DATEADD");
	auto number = std::move(args[1]);
	auto date = std::move(args[2]);
	const char *unit;
	if (part == "year") {
		unit = "to_years";
	} else if (part == "quarter") {
		unit = "to_months";
		number = Operator("*", std::move(number), Constant(Value::INTEGER(3)));
	} else if (part == "month") {
		unit = "to_months";
	} else if (part == "week") {
		unit = "to_days";
		number = Operator("*", std::move(number), Constant(Value::INTEGER(7)));
	} else if (part == "day" || part == "dayofyear" || part == "weekday") {
		unit = "to_days";
	} else if (part == "hour") {
		unit = "to_hours";
	} else if (part == "minute") {
		unit = "to_minutes";
	} else if (part == "second") {
		unit = "to_seconds";
	} else if (part == "millisecond") {
		unit = "to_milliseconds";
	} else if (part == "microsecond") {
		unit = "to_microseconds";
	} else if (part == "nanosecond") {
		unit = "to_microseconds";
		number = Operator("//", std::move(number), Constant(Value::INTEGER(1000)));
	} else {
		throw ParserException("DATEADD: datepart '%s' is not supported", part);
	}
	return Operator("+", std::move(date), Function(unit, std::move(number)));
}

//! DATEPART(part, d) / DATENAME(part, d)
expr_ptr DatePartOf(expr_list &args, bool name) {
	auto part = DatePart(*args[0], name ? "DATENAME" : "DATEPART");
	auto date = std::move(args[1]);
	if (name && part == "month") {
		return Function("monthname", std::move(date));
	}
	if (name && part == "weekday") {
		return Function("dayname", std::move(date));
	}
	expr_ptr result;
	if (part == "weekday") {
		// T-SQL counts from Sunday = 1 (DATEFIRST 7, the us_english default)
		result = Operator("+", Function("dayofweek", std::move(date)), Constant(Value::INTEGER(1)));
	} else if (part == "isoweek") {
		result = Function("week", std::move(date));
	} else if (part == "tzoffset") {
		result = Operator("//", Function("timezone_hour", std::move(date)), Constant(Value::INTEGER(1)));
	} else {
		result = Function("date_part", Constant(Value(part)), std::move(date));
	}
	if (name) {
		return make_uniq<CastExpression>(LogicalType::VARCHAR, std::move(result));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Functions
//===--------------------------------------------------------------------===//

void CheckArity(const string &name, const expr_list &args, idx_t min, idx_t max) {
	if (args.size() < min || args.size() > max) {
		throw ParserException("%s takes %d to %d arguments, got %d", StringUtil::Upper(name), min, max, args.size());
	}
}

bool IsNumber(const ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::CONSTANT &&
	       expr.Cast<ConstantExpression>().GetLiteral().ToValue().type().IsNumeric();
}

//! a + b joins texts and adds numbers, which only their types tell. Two numbers stay as they are
expr_ptr MapAddition(FunctionExpression &function) {
	auto &arguments = function.GetArgumentsMutable();
	if (!function.IsOperator() || function.FunctionName() != "+" || arguments.size() != 2) {
		return nullptr;
	}
	if (IsNumber(arguments[0].GetExpression()) && IsNumber(arguments[1].GetExpression())) {
		return nullptr;
	}
	return Function("tsql_add", std::move(arguments[0].GetExpressionMutable()),
	                std::move(arguments[1].GetExpressionMutable()));
}

//! How many digits a whole number written in the query has, 0 for anything else
idx_t WrittenDigits(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return 0;
	}
	auto value = expr.Cast<ConstantExpression>().GetLiteral().ToValue();
	if (value.IsNull() || !value.type().IsIntegral()) {
		return 0;
	}
	auto text = value.ToString();
	return text.size() - (text[0] == '-' ? 1 : 0);
}

//! a / b, a ^ b, and LIKE unless its pattern is a text without a [. nullptr for anything else
expr_ptr MapOperator(FunctionExpression &function) {
	auto &arguments = function.GetArgumentsMutable();
	auto &name = function.FunctionName();
	if (arguments.size() < 2 || !function.GetQualifiedName().Schema().empty()) {
		return nullptr;
	}
	expr_list parts;
	auto take = [&]() {
		for (auto &argument : arguments) {
			parts.push_back(std::move(argument.GetExpressionMutable()));
		}
	};
	if (function.IsOperator() && name == "^") {
		take();
		return Function("tsql_xor", std::move(parts));
	}
	if (function.IsOperator() && name == "//") {
		const auto left = WrittenDigits(arguments[0].GetExpression());
		const auto right = WrittenDigits(arguments[1].GetExpression());
		if (left && right) {
			return nullptr;
		}
		take();
		if (left || right) {
			parts.push_back(Constant(Value::INTEGER(UnsafeNumericCast<int32_t>(left + right))));
		}
		return Function("tsql_divide", std::move(parts));
	}
	const bool negated = name == "!~~";
	if (name != "~~" && !negated && name != "like_escape") {
		return nullptr;
	}
	string pattern;
	bool unicode;
	// a linked server writes the collation beside the pattern
	reference<const ParsedExpression> written = arguments[1].GetExpression();
	if (written.get().GetExpressionClass() == ExpressionClass::COLLATE) {
		written = written.get().Cast<CollateExpression>().Child();
	}
	if (TsqlReadLiteral(written.get(), pattern, unicode) && !StringUtil::Contains(pattern, "[")) {
		// DuckDB refuses a pattern that ends with its escape, where T-SQL finds nothing
		string escape;
		if (arguments.size() == 2 || (TsqlReadLiteral(arguments[2].GetExpression(), escape, unicode) &&
		                              escape.size() == 1 && !StringUtil::EndsWith(pattern, escape))) {
			return nullptr;
		}
	}
	take();
	auto result = Function("tsql_like", std::move(parts));
	if (negated) {
		result = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(result));
	}
	return result;
}

//! N'x' says its type and length. DuckDB has VARCHAR for it, which is a varchar(max) on the wire
void StateNational(expr_ptr &expr) {
	string text;
	bool unicode;
	if (!TsqlReadLiteral(*expr, text, unicode) || !unicode) {
		return;
	}
	TsqlTextInfo type;
	type.unicode = true;
	type.length = 4000;
	if (TsqlTextPrefix(text, type) < text.size()) {
		type.length = 0;
	} else {
		// a byte of UTF-8 is at most one unit, so this has room
		type.length = MaxValue(MinValue(UnsafeNumericCast<int32_t>(text.size()), 4000), 1);
	}
	auto alias = expr->GetAlias();
	expr = make_uniq<CastExpression>(TsqlText(type), Constant(Value(text)));
	expr->SetAlias(alias);
}

void StateType(expr_ptr &expr, const LogicalType &type) {
	auto alias = expr->GetAlias();
	expr->ClearAlias();
	expr = make_uniq<CastExpression>(type, std::move(expr));
	expr->SetAlias(alias);
}

//! 0x01, which the tokenizer writes as from_hex('01')
void StateBinary(expr_ptr &expr) {
	if (expr->GetExpressionClass() != ExpressionClass::FUNCTION ||
	    expr->Cast<FunctionExpression>().FunctionName() != "from_hex") {
		return;
	}
	string text;
	bool unicode;
	auto &arguments = expr->Cast<FunctionExpression>().GetArguments();
	if (arguments.size() != 1 || !TsqlReadLiteral(arguments[0].GetExpression(), text, unicode)) {
		return;
	}
	TsqlBinaryInfo info;
	auto size = (text.size() + 1) / 2;
	info.length = size > 8000 ? 0 : MaxValue(UnsafeNumericCast<int32_t>(size), 1);
	StateType(expr, TsqlBinary(info));
}

//! 'x', N'x' and 0x01 in a select list
void StateLiteral(expr_ptr &expr) {
	StateNational(expr);
	StateBinary(expr);
	string text;
	bool unicode;
	if (TsqlReadLiteral(*expr, text, unicode)) {
		TsqlTextInfo info;
		info.length = text.size() > 8000 ? 0 : MaxValue(UnsafeNumericCast<int32_t>(text.size()), 1);
		StateType(expr, TsqlText(info));
	}
}

//! CASE and COALESCE of a text lose its type, and a function gives a plain VARCHAR
void WrapText(expr_ptr &expr) {
	auto alias = expr->GetAlias();
	expr->ClearAlias();
	expr = Function("tsql_text", std::move(expr));
	expr->SetAlias(alias);
}

//! CASE, COALESCE and the functions that give a text of their argument's type. False when a number written among the
//! results makes a number of all
bool MayLoseType(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::CASE: {
		auto &branches = expr.Cast<CaseExpression>();
		for (auto &check : branches.CaseChecks()) {
			if (IsNumber(*check.then_expr)) {
				return false;
			}
		}
		return !IsNumber(branches.Else());
	}
	case ExpressionClass::OPERATOR:
		if (expr.GetExpressionType() != ExpressionType::OPERATOR_COALESCE) {
			return false;
		}
		for (auto &child : expr.Cast<OperatorExpression>().GetChildren()) {
			if (IsNumber(*child)) {
				return false;
			}
		}
		return true;
	case ExpressionClass::FUNCTION: {
		auto &name = expr.Cast<FunctionExpression>().GetQualifiedName();
		return name.Schema().empty() && TsqlKeepsText(StringUtil::Lower(name.Name().GetIdentifierName()));
	}
	default:
		return false;
	}
}

//===--------------------------------------------------------------------===//
// Aggregates and the order of uniqueidentifier
//===--------------------------------------------------------------------===//

vector<FunctionArgument> &ArgumentsOf(ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::WINDOW ? expr.Cast<WindowExpression>().GetArgumentsMutable()
	                                                            : expr.Cast<FunctionExpression>().GetArgumentsMutable();
}

//! The same call of another aggregate: the same group, the same window
expr_ptr Beside(const ParsedExpression &expr, const char *name, bool distinct) {
	auto result = expr.Copy();
	if (result->GetExpressionClass() == ExpressionClass::WINDOW) {
		auto &window = result->Cast<WindowExpression>();
		window.SetQualifiedName(QualifiedName(Identifier(name)));
		window.DistinctMutable() = distinct && window.Distinct();
	} else {
		auto &function = result->Cast<FunctionExpression>();
		function.GetQualifiedNameMutable() = QualifiedName(Identifier(name));
		function.DistinctMutable() = distinct && function.Distinct();
	}
	return result;
}

//! T-SQL's aggregates by DuckDB's, with T-SQL's type around them (tsql_aggregate.hpp). False for anything else
bool MapAggregate(expr_ptr &expr) {
	QualifiedName qualified;
	if (expr->GetExpressionClass() == ExpressionClass::WINDOW) {
		qualified = expr->Cast<WindowExpression>().GetQualifiedName();
	} else if (expr->GetExpressionClass() == ExpressionClass::FUNCTION &&
	           !expr->Cast<FunctionExpression>().IsOperator()) {
		qualified = expr->Cast<FunctionExpression>().GetQualifiedName();
	} else {
		return false;
	}
	if (!qualified.Schema().empty() || !qualified.Catalog().empty()) {
		return false;
	}
	const auto name = StringUtil::Lower(qualified.Name().GetIdentifierName());
	const auto count = ArgumentsOf(*expr).size();
	auto alias = expr->GetAlias();
	expr_ptr result;
	if (name == "count" || name == "count_star") {
		expr->ClearAlias();
		result = Function("tsql_count", std::move(expr));
	} else if (name == "count_big") {
		result = Beside(*expr, count == 0 ? "count_star" : "count", true);
	} else if (count != 1) {
		return false;
	} else if (name == "sum" || name == "avg") {
		expr->ClearAlias();
		expr_list parts;
		parts.push_back(Beside(*expr, "sum", true));
		if (name == "avg") {
			parts.push_back(Beside(*expr, "count", true));
		}
		parts.push_back(Beside(*expr, "min", false));
		result = Function(name == "sum" ? "tsql_sum" : "tsql_avg", std::move(parts));
	} else if (name == "stdev" || name == "stdevp" || name == "var" || name == "varp") {
		result = Beside(*expr,
		                name == "stdev"    ? "stddev_samp"
		                : name == "stdevp" ? "stddev_pop"
		                : name == "var"    ? "var_samp"
		                                   : "var_pop",
		                true);
	} else if (name == "checksum_agg") {
		result = Beside(*expr, "bit_xor", true);
		auto &argument = ArgumentsOf(*result)[0].GetExpressionMutable();
		argument = make_uniq<CastExpression>(LogicalType::INTEGER, std::move(argument));
	} else {
		return false;
	}
	result->SetAlias(alias);
	expr = std::move(result);
	return true;
}

//! Whether an expression of ORDER BY may be a uniqueidentifier: its order is another one than DuckDB's
bool MayBeUuid(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return true;
	case ExpressionClass::CASE:
		return true;
	case ExpressionClass::OPERATOR:
		return expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE;
	case ExpressionClass::CAST: {
		auto &type = expr.Cast<CastExpression>().TargetType().GetTypeName();
		return type == "UUID" || type == "UNIQUEIDENTIFIER";
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto &name = function.FunctionName();
		return name == "min" || name == "max" ||
		       (name == "tsql_text" && function.GetArguments().size() == 1 &&
		        MayBeUuid(function.GetArguments()[0].GetExpression()));
	}
	default:
		return false;
	}
}

//! A copy of it would have another value, or its price again
bool MustStayOne(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		return true;
	}
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &name = expr.Cast<FunctionExpression>().FunctionName();
		if (name == "gen_random_uuid" || name == "random") {
			return true;
		}
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || MustStayOne(child); });
	return result;
}

//! The expressions of a select list by the names and the numbers of ORDER BY. The list outlives it and does not change
class SelectNames {
public:
	explicit SelectNames(const expr_list &select_list_p) : select_list(select_list_p) {
	}

	//! The place in the list of what a key of ORDER BY stands for
	optional_idx Find(const ParsedExpression &order) {
		if (order.GetExpressionClass() == ExpressionClass::CONSTANT) {
			int64_t position;
			if (!order.Cast<ConstantExpression>().GetLiteral().TryGetInt64(position) || position < 1) {
				return optional_idx();
			}
			Read();
			// behind a star nobody knows the place
			return NumericCast<idx_t>(position) <= first_star ? NumericCast<idx_t>(position) - 1 : optional_idx();
		}
		if (order.GetExpressionClass() != ExpressionClass::COLUMN_REF ||
		    order.Cast<ColumnRefExpression>().IsQualified()) {
			return optional_idx();
		}
		Read();
		auto entry = names.find(order.Cast<ColumnRefExpression>().GetColumnName());
		return entry == names.end() ? optional_idx() : entry->second;
	}

	//! What a key stands for: an expression of the list, or itself
	const ParsedExpression &ValueOf(const OrderByNode &key) {
		auto place = Find(*key.expression);
		return place.IsValid() ? *select_list[place.GetIndex()] : *key.expression;
	}

	//! A key that is there already orders nothing, and would be another copy of its expression
	void DropRepeated(vector<OrderByNode> &orders) {
		if (orders.size() < 2) {
			return;
		}
		unordered_set<idx_t> places;
		parsed_expression_set_t others;
		vector<OrderByNode> result;
		for (auto &order : orders) {
			auto place = Find(*order.expression);
			if (place.IsValid() ? places.insert(place.GetIndex()).second : others.insert(*order.expression).second) {
				result.push_back(std::move(order));
			}
		}
		orders = std::move(result);
	}

private:
	const expr_list &select_list;
	bool is_read = false;
	idx_t first_star = 0;
	identifier_map_t<idx_t> names;

	void Read() {
		if (is_read) {
			return;
		}
		is_read = true;
		first_star = select_list.size();
		for (idx_t i = select_list.size(); i > 0; i--) {
			auto &expr = *select_list[i - 1];
			if (expr.GetExpressionClass() == ExpressionClass::STAR) {
				first_star = i - 1;
			}
			if (expr.HasAlias()) {
				names[expr.GetAlias()] = i - 1;
			}
		}
		// an alias comes before the name of a column: the first alias, but the last column
		identifier_map_t<idx_t> columns;
		for (idx_t i = 0; i < select_list.size(); i++) {
			auto &expr = *select_list[i];
			if (!expr.HasAlias() && expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
				columns[expr.Cast<ColumnRefExpression>().GetColumnName()] = i;
			}
		}
		names.insert(columns.begin(), columns.end());
	}
};

//===--------------------------------------------------------------------===//
// T-SQL's types around a query that any source understands
//===--------------------------------------------------------------------===//

//! Written by the dialect and known to nobody else: a source that DuckDB offers a query to refuses it as a whole
bool IsOurs(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		return StringUtil::StartsWith(expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName(), "tsql_");
	}
	if (expr.GetExpressionClass() == ExpressionClass::CAST) {
		auto type = StringUtil::Upper(expr.Cast<CastExpression>().TargetType().GetTypeName().GetIdentifierName());
		return StringUtil::StartsWith(type, "TSQL_") || StringUtil::StartsWith(type, "MSSQL_");
	}
	return false;
}

bool HoldsStar(const ParsedExpression &expr) {
	bool result = expr.GetExpressionClass() == ExpressionClass::STAR;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || HoldsStar(child); });
	return result;
}

idx_t SizeOf(const ParsedExpression &expr) {
	idx_t result = 1;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) { result += SizeOf(child); });
	return result;
}

//! The expressions of GROUP BY
class Groups {
public:
	explicit Groups(const SelectNode &node) {
		for (auto &group : node.groups.group_expressions) {
			sizes.insert(SizeOf(*group));
			groups.insert(*group);
		}
	}

	//! The size spares a look at every expression on the way down to the one that is a group
	bool Has(const ParsedExpression &expr, idx_t size) const {
		return sizes.count(size) && groups.count(expr);
	}
	bool Has(const ParsedExpression &expr) const {
		return !groups.empty() && Has(expr, SizeOf(expr));
	}

private:
	unordered_set<idx_t> sizes;
	parsed_expression_set_t groups;
};

//! Divides a SELECT into one that computes and one around it that gives the types
class TypesOutside {
public:
	TypesOutside(SelectNode &node_p, SelectNames &names_p, const Groups &groups_p)
	    : node(node_p), names(names_p), groups(groups_p) {
	}

	//! SELECT UPPER(s), SUM(i) FROM t GROUP BY s -> SELECT tsql_text(upper(c1)), tsql_sum(c2, c3) FROM (SELECT s AS c1,
	//! sum(i) AS c2, min(i) AS c3 FROM t GROUP BY s). ORDER BY goes with TOP inside, and without it outside. False if
	//! there is nothing to divide
	bool Divide() {
		if (!node.from_table || node.from_table->type == TableReferenceType::EMPTY_FROM || node.qualify ||
		    node.sample) {
			return false;
		}
		optional_ptr<OrderModifier> order;
		bool has_limit = false;
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				order = modifier->Cast<OrderModifier>();
			} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				return false;
			} else {
				has_limit = true;
			}
		}
		bool holds_ours = false;
		for (auto &expr : node.select_list) {
			if (HoldsStar(*expr)) {
				return false;
			}
			holds_ours = holds_ours || Learn(*expr).holds_ours;
		}
		bool divides = false;
		if (order && !has_limit) {
			for (auto &key : order->orders) {
				divides = divides || MayBeUuid(names.ValueOf(key));
			}
		}
		if (!divides && !holds_ours) {
			return false;
		}
		expr_list outer;
		for (auto &expr : node.select_list) {
			outer.push_back(expr->Copy());
			const bool is_ours = Learn(*outer.back()).holds_ours;
			Outside(outer.back(), false);
			divides = divides || (is_ours && !IsInner(*outer.back()));
		}
		if (order && has_limit) {
			for (auto &key : order->orders) {
				auto place = names.Find(*key.expression);
				if (place.IsValid() && !IsInner(*outer[place.GetIndex()]) &&
				    MustStayOne(*node.select_list[place.GetIndex()])) {
					return false; // TOP orders by a value that would be made outside of it
				}
			}
		}
		if (!divides) {
			return false;
		}
		if (order && has_limit) {
			OrderInside(order->orders, outer);
			if (order->orders.empty()) {
				for (idx_t i = 0; i < node.modifiers.size(); i++) {
					if (node.modifiers[i]->type == ResultModifierType::ORDER_MODIFIER) {
						node.modifiers.erase_at(i);
						break;
					}
				}
			}
		} else if (order) {
			OrderOutside(order->orders, outer);
		}
		Build(std::move(outer), has_limit);
		return true;
	}

private:
	struct Facts {
		bool holds_ours;
		idx_t size;
	};

	SelectNode &node;
	SelectNames &names;
	const Groups &groups;
	//! The select list of the query inside
	expr_list inner;
	//! Those of it that may stand for another one like them
	parsed_expression_map_t<idx_t> places;
	//! Of every expression below the ones that were looked at, so that nothing is walked again on each level
	unordered_map<const ParsedExpression *, Facts> facts;

	static bool IsInner(const ParsedExpression &expr) {
		return expr.GetExpressionClass() == ExpressionClass::COLUMN_REF;
	}

	Facts Learn(const ParsedExpression &expr) {
		Facts result {IsOurs(expr), 1};
		ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
			auto below = Learn(child);
			result.holds_ours = result.holds_ours || below.holds_ours;
			result.size += below.size;
		});
		facts[&expr] = result;
		return result;
	}

	void Inside(expr_ptr &expr) {
		expr->ClearAlias();
		// NEWID() twice is two values
		const bool may_be_same = expr->GetExpressionClass() == ExpressionClass::COLUMN_REF ||
		                         (expr->GetExpressionClass() == ExpressionClass::FUNCTION && !MustStayOne(*expr));
		idx_t index = inner.size();
		if (may_be_same) {
			index = places.emplace(*expr, index).first->second;
		}
		auto column = make_uniq<ColumnRefExpression>(InnerName(index));
		if (index == inner.size()) {
			inner.push_back(std::move(expr));
		}
		expr = std::move(column);
	}

	static Identifier InnerName(idx_t index) {
		return Identifier("tsql_" + to_string(index + 1));
	}

	//! The expression over the columns of the query inside. A function of ours looks at the types of what it is given,
	//! so below one everything is taken apart that DuckDB would call just VARCHAR
	void Outside(expr_ptr &expr, bool takes_apart) {
		switch (expr->GetExpressionClass()) {
		case ExpressionClass::CONSTANT:
		case ExpressionClass::PARAMETER:
			return;
		case ExpressionClass::CAST:
		case ExpressionClass::CASE:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::BETWEEN:
		case ExpressionClass::COLLATE:
			break;
		case ExpressionClass::OPERATOR:
			if (expr->GetExpressionType() == ExpressionType::GROUPING_FUNCTION) {
				Inside(expr);
				return;
			}
			break;
		case ExpressionClass::FUNCTION: {
			// any other may be an aggregate
			auto &function = expr->Cast<FunctionExpression>();
			auto name = StringUtil::Lower(function.FunctionName().GetIdentifierName());
			if (!IsOurs(*expr) && !function.IsOperator() && !TsqlKeepsText(name) && name != "from_hex") {
				Inside(expr);
				return;
			}
			break;
		}
		default:
			Inside(expr);
			return;
		}
		const auto known = facts.at(expr.get());
		if ((!takes_apart && !known.holds_ours) || groups.Has(*expr, known.size)) {
			Inside(expr);
			return;
		}
		takes_apart = takes_apart || IsOurs(*expr);
		ParsedExpressionIterator::EnumerateChildren(*expr, [&](expr_ptr &child) { Outside(child, takes_apart); });
	}

	//! A name here may be an alias, which now stands outside
	void OrderInside(vector<OrderByNode> &orders, const expr_list &outer) {
		vector<OrderByNode> result;
		for (auto &order : orders) {
			auto place = names.Find(*order.expression);
			if (place.IsValid()) {
				auto &selected = *node.select_list[place.GetIndex()];
				if (selected.GetExpressionClass() == ExpressionClass::CONSTANT) {
					continue; // it orders nothing, and a number would be a position
				}
				order.expression = MustStayOne(selected) ? outer[place.GetIndex()]->Copy() : selected.Copy();
				order.expression->ClearAlias();
			}
			result.push_back(std::move(order));
		}
		orders = std::move(result);
	}

	void OrderOutside(vector<OrderByNode> &orders, const expr_list &outer) {
		for (auto &order : orders) {
			auto place = names.Find(*order.expression);
			const bool may_be_uuid = MayBeUuid(names.ValueOf(order));
			if (place.IsValid() && !may_be_uuid) {
				continue; // the name and the position are the same outside
			}
			if (place.IsValid()) {
				order.expression = outer[place.GetIndex()]->Copy();
			} else {
				Learn(*order.expression);
				Outside(order.expression, false);
			}
			if (may_be_uuid) {
				order.expression = Function("tsql_order", std::move(order.expression));
			}
		}
	}

	void Build(expr_list outer, bool limits_inside) {
		if (inner.empty()) {
			inner.push_back(Constant(Value::INTEGER(1)));
		}
		for (idx_t i = 0; i < inner.size(); i++) {
			inner[i]->SetAlias(InnerName(i));
		}
		for (idx_t i = 0; i < outer.size(); i++) {
			// the column keeps the name DuckDB would give it
			outer[i]->SetAlias(node.select_list[i]->GetName());
		}
		auto query = make_uniq<SelectNode>();
		query->select_list = std::move(inner);
		query->from_table = std::move(node.from_table);
		query->where_clause = std::move(node.where_clause);
		query->groups = std::move(node.groups);
		query->having = std::move(node.having);
		query->aggregate_handling = node.aggregate_handling;
		if (limits_inside) {
			query->modifiers = std::move(node.modifiers);
			node.modifiers.clear();
		}
		node.groups = GroupByNode();
		node.aggregate_handling = AggregateHandling::STANDARD_HANDLING;
		node.select_list = std::move(outer);
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(query);
		node.from_table = make_uniq<SubqueryRef>(std::move(statement), Identifier("tsql_q"));
	}
};

//! May be written twice: a query that nests such calls does not grow with every level
bool IsShort(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
		return true;
	default:
		return false;
	}
}

//! A whole number written as such, not below the least one
bool TryGetNumber(const ParsedExpression &expr, int64_t least, int64_t &number) {
	return expr.GetExpressionClass() == ExpressionClass::CONSTANT &&
	       expr.Cast<ConstantExpression>().GetLiteral().TryGetInt64(number) && number >= least &&
	       number <= NumericLimits<int32_t>::Maximum();
}

expr_ptr When(expr_ptr condition, expr_ptr value, expr_ptr otherwise) {
	auto result = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(condition);
	check.then_expr = std::move(value);
	result->CaseChecksMutable().push_back(std::move(check));
	result->ElseMutable() = std::move(otherwise);
	return std::move(result);
}

// CHARINDEX and STUFF are made of DuckDB's functions, which a source of the rows knows too, where that is short and
// right; otherwise of our own, with every argument once

//! CHARINDEX(find, text[, start]): the position in the whole text, 0 when absent
expr_ptr Charindex(expr_list args) {
	// an empty text is found nowhere in T-SQL, and at once in DuckDB
	const auto find = args[0]->GetExpressionClass() == ExpressionClass::CONSTANT
	                      ? args[0]->Cast<ConstantExpression>().GetLiteral().ToValue()
	                      : Value();
	const bool finds_nothing = !find.IsNull() && find.ToString().empty();
	if (args.size() == 2) {
		if (!finds_nothing) {
			return Function("instr", std::move(args[1]), std::move(args[0]));
		}
		args.push_back(Constant(Value::INTEGER(1)));
	}
	int64_t first;
	if (finds_nothing || !IsShort(*args[0]) || !IsShort(*args[1]) || !TryGetNumber(*args[2], 1, first)) {
		return Function("tsql_charindex", std::move(args));
	}
	auto start = std::move(args[2]);
	auto found = Function("instr", Function("substr", std::move(args[1]), start->Copy()), std::move(args[0]));
	auto absent =
	    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, found->Copy(), Constant(Value::INTEGER(0)));
	auto position = Operator("-", Operator("+", std::move(found), std::move(start)), Constant(Value::INTEGER(1)));
	return When(std::move(absent), Constant(Value::INTEGER(0)), std::move(position));
}

//! STUFF(text, start, length, insert): NULL when it starts behind the text, and a NULL to insert is an empty text
expr_ptr Stuff(expr_list args) {
	int64_t start;
	int64_t length;
	if (!IsShort(*args[0]) || !TryGetNumber(*args[1], 1, start) || !TryGetNumber(*args[2], 0, length) ||
	    start + length > NumericLimits<int32_t>::Maximum()) {
		return Function("tsql_stuff", std::move(args));
	}
	auto &text = args[0];
	auto within = make_uniq<ComparisonExpression>(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                                              Function("length", text->Copy()), std::move(args[1]));
	expr_list head;
	head.push_back(text->Copy());
	head.push_back(Constant(Value::INTEGER(1)));
	head.push_back(Constant(Value::INTEGER(UnsafeNumericCast<int32_t>(start - 1))));
	auto tail =
	    Function("substr", std::move(text), Constant(Value::INTEGER(UnsafeNumericCast<int32_t>(start + length))));
	expr_list parts;
	parts.push_back(Function("substr", std::move(head)));
	parts.push_back(std::move(args[3]));
	parts.push_back(std::move(tail));
	return When(std::move(within), Function("concat", std::move(parts)), Constant(Value()));
}

//! The DuckDB expression for a T-SQL builtin function, or nullptr when the call stays as it is
expr_ptr MapFunction(FunctionExpression &function) {
	auto &qualified = function.GetQualifiedName();
	if (!qualified.Schema().empty() || !qualified.Catalog().empty() || function.IsOperator()) {
		return nullptr;
	}
	auto name = StringUtil::Lower(function.FunctionName().GetIdentifierName());
	for (auto &argument : function.GetArguments()) {
		if (argument.HasName()) {
			// T-SQL builtins take no named arguments: a call with them is not one of ours
			return nullptr;
		}
	}
	expr_list args;
	for (auto &argument : function.GetArgumentsMutable()) {
		args.push_back(std::move(argument.GetExpressionMutable()));
	}
	auto restore = [&]() {
		auto &arguments = function.GetArgumentsMutable();
		for (idx_t i = 0; i < args.size(); i++) {
			arguments[i].GetExpressionMutable() = std::move(args[i]);
		}
		return nullptr;
	};
	if (name == "isnull") {
		CheckArity(name, args, 2, 2);
		return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(args[0]), std::move(args[1]));
	}
	if (name == "iif") {
		CheckArity(name, args, 3, 3);
		return When(std::move(args[0]), std::move(args[1]), std::move(args[2]));
	}
	if (name == "soundex") {
		CheckArity(name, args, 1, 1);
		return Function("tsql_soundex", std::move(args[0]));
	}
	if (name == "len") {
		CheckArity(name, args, 1, 1);
		// LEN does not count trailing spaces
		return Function("length", Function("rtrim", std::move(args[0])));
	}
	if (name == "datalength") {
		CheckArity(name, args, 1, 1);
		return Function("tsql_length", std::move(args[0]));
	}
	if (name == "getdate" || name == "sysdatetime") {
		CheckArity(name, args, 0, 0);
		return Function("current_localtimestamp", expr_list());
	}
	if (name == "getutcdate" || name == "sysutcdatetime") {
		CheckArity(name, args, 0, 0);
		return Function("timezone", Constant(Value("UTC")), Function("now", expr_list()));
	}
	if (name == "sysdatetimeoffset") {
		CheckArity(name, args, 0, 0);
		return Function("now", expr_list());
	}
	if (name == "newid") {
		CheckArity(name, args, 0, 0);
		return Function("gen_random_uuid", expr_list());
	}
	if (name == "charindex") {
		CheckArity(name, args, 2, 3);
		return Charindex(std::move(args));
	}
	if (name == "replicate") {
		CheckArity(name, args, 2, 2);
		return Function("repeat", std::move(args[0]), std::move(args[1]));
	}
	if (name == "space") {
		CheckArity(name, args, 1, 1);
		TsqlTextInfo type;
		type.length = 8000;
		return make_uniq<CastExpression>(TsqlText(type), Function("repeat", Constant(Value(" ")), std::move(args[0])));
	}
	if (name == "stuff") {
		CheckArity(name, args, 4, 4);
		return Stuff(std::move(args));
	}
	if (name == "square") {
		CheckArity(name, args, 1, 1);
		return Function("power", std::move(args[0]), Constant(Value::INTEGER(2)));
	}
	if (name == "log") {
		CheckArity(name, args, 1, 2);
		if (args.size() == 1) {
			// T-SQL LOG is the natural logarithm; DuckDB's log is base 10
			return Function("ln", std::move(args[0]));
		}
		return Function("log", std::move(args[1]), std::move(args[0]));
	}
	if (name == "atn2") {
		CheckArity(name, args, 2, 2);
		return Function("atan2", std::move(args[0]), std::move(args[1]));
	}
	if (name == "dateadd") {
		CheckArity(name, args, 3, 3);
		return DateAdd(args);
	}
	if (name == "datediff" || name == "datediff_big") {
		CheckArity(name, args, 3, 3);
		auto part = DatePart(*args[0], "DATEDIFF");
		expr_list diff;
		diff.push_back(Constant(Value(part == "weekday" || part == "dayofyear" ? "day" : part)));
		diff.push_back(std::move(args[1]));
		diff.push_back(std::move(args[2]));
		return Function("date_diff", std::move(diff));
	}
	if (name == "datepart") {
		CheckArity(name, args, 2, 2);
		return DatePartOf(args, false);
	}
	if (name == "datename") {
		CheckArity(name, args, 2, 2);
		return DatePartOf(args, true);
	}
	if (name == "eomonth") {
		CheckArity(name, args, 1, 2);
		auto date = std::move(args[0]);
		if (args.size() == 2) {
			date = Operator("+", std::move(date), Function("to_months", std::move(args[1])));
		}
		return Function("last_day", std::move(date));
	}
	if (name == "datefromparts") {
		CheckArity(name, args, 3, 3);
		return Function("make_date", std::move(args));
	}
	if (name == "isnumeric") {
		CheckArity(name, args, 1, 1);
		auto result = make_uniq<CaseExpression>();
		CaseCheck check;
		check.when_expr =
		    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL,
		                                  make_uniq<CastExpression>(LogicalType::DOUBLE, std::move(args[0]), true));
		check.then_expr = Constant(Value::INTEGER(1));
		result->CaseChecksMutable().push_back(std::move(check));
		result->ElseMutable() = Constant(Value::INTEGER(0));
		return std::move(result);
	}
	if (name == "collationname") {
		CheckArity(name, args, 1, 1);
		// a linked server asks for the name of the collation in our columns, and there is only one
		auto collation = door::TdsRowStream::Collation();
		auto result = make_uniq<CaseExpression>();
		CaseCheck check;
		check.when_expr = Operator("=", std::move(args[0]), Constant(Value::BLOB_RAW(collation.Bytes())));
		check.then_expr = Constant(Value(collation.name));
		result->CaseChecksMutable().push_back(std::move(check));
		result->ElseMutable() = Constant(Value());
		return std::move(result);
	}
	if (name == "db_name" && args.empty()) {
		return Function("current_database", expr_list());
	}
	if (name == "schema_name" && args.empty()) {
		return Function("current_schema", expr_list());
	}
	if ((name == "suser_sname" || name == "suser_name" || name == "user_name" || name == "system_user") &&
	    args.empty()) {
		return Function("tsql_global", Constant(Value("user")));
	}
	return restore();
}

//===--------------------------------------------------------------------===//
// Collations: SQL Server collation names onto DuckDB's
//===--------------------------------------------------------------------===//

//! nocase / noaccent / binary for a SQL Server collation name; the name unchanged when it is not one
string MapCollation(const string &collation, bool &binary) {
	binary = false;
	auto upper = StringUtil::Upper(collation);
	bool sql_server = StringUtil::Contains(upper, "_CI_") || StringUtil::Contains(upper, "_CS_") ||
	                  StringUtil::EndsWith(upper, "_BIN") || StringUtil::EndsWith(upper, "_BIN2") ||
	                  StringUtil::Contains(upper, "_BIN2_") || StringUtil::Contains(upper, "_BIN_");
	if (!sql_server) {
		return collation;
	}
	if (StringUtil::Contains(upper, "_BIN")) {
		binary = true;
		return string();
	}
	bool case_insensitive = StringUtil::Contains(upper, "_CI");
	bool accent_insensitive = StringUtil::Contains(upper, "_AI");
	if (case_insensitive && accent_insensitive) {
		return "nocase.noaccent";
	}
	if (case_insensitive) {
		return "nocase";
	}
	if (accent_insensitive) {
		return "noaccent";
	}
	binary = true;
	return string();
}

//===--------------------------------------------------------------------===//
// The walk
//===--------------------------------------------------------------------===//

//! TOP is a LIMIT written before the select list: it applies after ORDER BY
void PlaceTopAfterOrder(QueryNode &node) {
	auto &modifiers = node.modifiers;
	for (idx_t i = 0; i < modifiers.size(); i++) {
		if (modifiers[i]->type != ResultModifierType::LIMIT_MODIFIER) {
			continue;
		}
		idx_t last_order = i;
		for (idx_t j = i + 1; j < modifiers.size(); j++) {
			if (modifiers[j]->type == ResultModifierType::ORDER_MODIFIER) {
				last_order = j;
			}
		}
		if (last_order == i) {
			continue;
		}
		auto limit = std::move(modifiers[i]);
		modifiers.erase(modifiers.begin() + NumericCast<int64_t>(i));
		modifiers.insert(modifiers.begin() + NumericCast<int64_t>(last_order), std::move(limit));
		return;
	}
}

//! NULL is the lowest value in T-SQL and the last one in DuckDB
void OrderNulls(vector<OrderByNode> &orders) {
	for (auto &order : orders) {
		if (order.type == OrderType::ORDER_DEFAULT) {
			order.type = OrderType::ASCENDING;
		}
		if (order.null_order == OrderByNullType::ORDER_DEFAULT) {
			order.null_order =
			    order.type == OrderType::DESCENDING ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST;
		}
	}
}

//! Visits every expression of a statement, the inner ones first
class StatementWalk {
public:
	virtual ~StatementWalk() = default;

	void Statement(SQLStatement &statement) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
			Node(*statement.Cast<SelectStatement>().node);
			break;
		case StatementType::INSERT_STATEMENT:
			Node(*statement.Cast<InsertStatement>().node);
			break;
		case StatementType::UPDATE_STATEMENT:
			Node(*statement.Cast<UpdateStatement>().node);
			break;
		case StatementType::DELETE_STATEMENT:
			Node(*statement.Cast<DeleteStatement>().node);
			break;
		case StatementType::MERGE_INTO_STATEMENT:
			Node(*statement.Cast<MergeIntoStatement>().node);
			break;
		case StatementType::CALL_STATEMENT:
			Expression(statement.Cast<CallStatement>().function);
			break;
		case StatementType::CREATE_STATEMENT:
			Create(*statement.Cast<CreateStatement>().info);
			break;
		case StatementType::COPY_STATEMENT: {
			auto &copy = *statement.Cast<CopyStatement>().info;
			Name(copy.GetQualifiedNameMutable());
			if (copy.select_statement) {
				Node(*copy.select_statement);
			}
			break;
		}
		case StatementType::EXPLAIN_STATEMENT:
			Statement(*statement.Cast<ExplainStatement>().stmt);
			break;
		case StatementType::ALTER_STATEMENT:
			Name(statement.Cast<AlterStatement>().info->GetQualifiedNameMutable());
			break;
		case StatementType::DROP_STATEMENT: {
			auto &drop = *statement.Cast<DropStatement>().info;
			if (drop.type != CatalogType::SCHEMA_ENTRY) {
				Name(drop.GetQualifiedNameMutable());
			}
			break;
		}
		default:
			break;
		}
	}

protected:
	//! May replace the expression
	virtual void Visit(expr_ptr &expr) = 0;
	//! Before its children are visited
	virtual void Before(ParsedExpression &expr) {
	}
	//! Before the node's expressions
	virtual void Enter(QueryNode &node) {
	}
	virtual void Enter(CreateTableInfo &table) {
	}
	//! Of a table, a view and the like, wherever one stands but for functions
	virtual void Name(QualifiedName &name) {
	}

private:
	void Create(CreateInfo &info) {
		if (info.type != CatalogType::SCHEMA_ENTRY) {
			Name(info.GetQualifiedNameMutable());
		}
		if (info.type == CatalogType::VIEW_ENTRY) {
			Node(*info.Cast<CreateViewInfo>().query->node);
		} else if (info.type == CatalogType::TABLE_ENTRY) {
			auto &table = info.Cast<CreateTableInfo>();
			Enter(table);
			for (auto &constraint : table.constraints) {
				if (constraint->type == ConstraintType::FOREIGN_KEY) {
					auto &key = constraint->Cast<ForeignKeyConstraint>();
					Name(key.referenced_table);
					key.info.schema = key.referenced_table.Schema();
				}
			}
			if (table.query) {
				Node(*table.query->node);
			}
		}
	}

	void Node(QueryNode &node) {
		NodeTree(node);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(node, [&](expr_ptr &child) { Expression(child); });
	}

	//! node-level fixes for this node and every query node nested in it through table refs and CTEs
	void NodeTree(QueryNode &node) {
		Enter(node);
		for (auto &cte : node.cte_map.map) {
			if (cte.second->query_node) {
				NodeTree(*cte.second->query_node);
			}
		}
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			if (select.from_table) {
				RefTree(*select.from_table);
			}
			break;
		}
		case QueryNodeType::SET_OPERATION_NODE:
			for (auto &child : node.Cast<SetOperationNode>().children) {
				NodeTree(*child);
			}
			break;
		case QueryNodeType::RECURSIVE_CTE_NODE: {
			auto &cte = node.Cast<RecursiveCTENode>();
			NodeTree(*cte.left);
			NodeTree(*cte.right);
			break;
		}
		case QueryNodeType::INSERT_QUERY_NODE: {
			auto &insert = node.Cast<InsertQueryNode>();
			Name(insert.qualified_name);
			if (insert.select_statement) {
				NodeTree(*insert.select_statement->node);
			}
			break;
		}
		case QueryNodeType::UPDATE_QUERY_NODE: {
			auto &update = node.Cast<UpdateQueryNode>();
			RefTree(*update.table);
			if (update.from_table) {
				RefTree(*update.from_table);
			}
			break;
		}
		case QueryNodeType::DELETE_QUERY_NODE:
			RefTree(*node.Cast<DeleteQueryNode>().table);
			for (auto &using_clause : node.Cast<DeleteQueryNode>().using_clauses) {
				RefTree(*using_clause);
			}
			break;
		case QueryNodeType::MERGE_QUERY_NODE: {
			auto &merge = node.Cast<MergeQueryNode>();
			RefTree(*merge.target);
			if (merge.source) {
				RefTree(*merge.source);
			}
			break;
		}
		default:
			break;
		}
	}

	void RefTree(TableRef &ref) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE:
			Name(ref.Cast<BaseTableRef>().GetQualifiedNameMutable());
			break;
		case TableReferenceType::JOIN: {
			auto &join = ref.Cast<JoinRef>();
			RefTree(*join.left);
			RefTree(*join.right);
			break;
		}
		case TableReferenceType::SUBQUERY:
			NodeTree(*ref.Cast<SubqueryRef>().subquery->node);
			break;
		case TableReferenceType::PIVOT:
			RefTree(*ref.Cast<PivotRef>().source);
			break;
		default:
			break;
		}
	}

	void Expression(expr_ptr &expr) {
		if (!expr) {
			return;
		}
		Before(*expr);
		ParsedExpressionIterator::EnumerateChildren(*expr, [&](expr_ptr &child) { Expression(child); });
		if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Node(*expr->Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
		Visit(expr);
	}
};

//! What tsql_global answers for a name in lower case; INVALID for one it does not know
LogicalType TsqlGlobalType(const string &name) {
	if (name == "spid") {
		return LogicalType::SMALLINT;
	}
	if (name == "trancount") {
		return LogicalType::INTEGER;
	}
	if (name == "max_precision") {
		return LogicalType::UTINYINT;
	}
	const bool is_text =
	    name == "version" || name == "servername" || name == "servicename" || name == "language" || name == "user";
	return is_text ? LogicalType::VARCHAR : LogicalType::INVALID;
}

//! The name after the @ of a variable, or an empty string
string VariableName(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF || expr.Cast<ColumnRefExpression>().IsQualified()) {
		return string();
	}
	auto &name = expr.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName();
	return StringUtil::StartsWith(name, "@") && !StringUtil::StartsWith(name, "@@") ? name.substr(1) : string();
}

class Rewriter : public StatementWalk {
protected:
	void Enter(CreateTableInfo &table) override {
		auto &name = table.GetTableName().GetIdentifierName();
		if (StringUtil::StartsWith(name, "##")) {
			throw ParserException("global temporary tables (%s) are not supported", name);
		}
		// otherwise it would be an ordinary table, there for everyone
		table.temporary = table.temporary || StringUtil::StartsWith(name, "#");
		// a column of a table keeps a text of any length
		states_literals = !table.query;
	}

	void Enter(QueryNode &node) override {
		PlaceTopAfterOrder(node);
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				OrderNulls(modifier->Cast<OrderModifier>().orders);
			}
		}
		if (node.type == QueryNodeType::RECURSIVE_CTE_NODE) {
			// the first part gives the type, and the longer texts of the next rows would be cut to it
			states_literals = false;
		}
		if (node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		for (auto &expr : node.Cast<SelectNode>().select_list) {
			if (states_literals) {
				StateLiteral(expr);
			}
			// T-SQL assigns, DuckDB would compare
			if (expr->GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
			    !VariableName(expr->Cast<ComparisonExpression>().Left()).empty()) {
				throw ParserException("SELECT @variable = ... is not supported");
			}
		}
	}

	void Before(ParsedExpression &expr) override {
		if (IsSum(expr)) {
			EnterSum(expr);
		}
		if (expr.GetExpressionClass() == ExpressionClass::CAST) {
			auto &type = expr.Cast<CastExpression>().TargetType().GetTypeName();
			if (type == "TSQL_VARBINARY" || type == "TSQL_BINARY") {
				// the bytes of N'x' are UTF-16
				StateNational(expr.Cast<CastExpression>().ChildMutable());
			}
		} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
		           expr.Cast<FunctionExpression>().FunctionName() == "+") {
			for (auto &argument : expr.Cast<FunctionExpression>().GetArgumentsMutable()) {
				StateBinary(argument.GetExpressionMutable());
			}
		}
	}

	void Visit(expr_ptr &expr) override {
		if (IsSum(*expr)) {
			sums.pop_back();
		}
		const bool is_new = Rewrite(expr);
		// a CASE that stands for CHARINDEX and the like is no text
		if (states_literals && is_new && MayLoseType(*expr)) {
			WrapText(expr);
		}
	}

private:
	//! Off where a text longer than the one written may follow in the same column
	bool states_literals = true;
	//! The SUM and AVG around an expression: whether each is a window's
	vector<bool> sums;

	//! These are written with their argument two and three times (MapAggregate)
	static bool IsSum(const ParsedExpression &expr) {
		optional_ptr<const QualifiedName> name;
		if (expr.GetExpressionClass() == ExpressionClass::WINDOW) {
			name = expr.Cast<WindowExpression>().GetQualifiedName();
		} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
			name = expr.Cast<FunctionExpression>().GetQualifiedName();
		} else {
			return false;
		}
		return name->Schema().empty() && (name->Name() == "sum" || name->Name() == "avg");
	}

	//! One in another would double the query with every level, and is an error in SQL Server, in a subquery as well.
	//! Only a window's may be over one of a group
	void EnterSum(const ParsedExpression &expr) {
		const bool is_window = expr.GetExpressionClass() == ExpressionClass::WINDOW;
		if (!sums.empty() && (is_window || !sums.back())) {
			throw BinderException(
			    "Cannot perform an aggregate function on an expression containing an aggregate or a subquery.");
		}
		sums.push_back(is_window);
	}

	//! False for what is made of another function and never a text
	bool Rewrite(expr_ptr &expr) {
		switch (expr->GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF:
			Variable(expr);
			break;
		case ExpressionClass::FUNCTION: {
			auto name = StringUtil::Lower(expr->Cast<FunctionExpression>().FunctionName().GetIdentifierName());
			if (MapAggregate(expr)) {
				return false;
			}
			auto mapped = MapAddition(expr->Cast<FunctionExpression>());
			mapped = mapped ? std::move(mapped) : MapOperator(expr->Cast<FunctionExpression>());
			mapped = mapped ? std::move(mapped) : MapFunction(expr->Cast<FunctionExpression>());
			if (mapped) {
				mapped->SetAlias(expr->GetAlias());
				expr = std::move(mapped);
				return name == "isnull" || name == "iif";
			}
			break;
		}
		case ExpressionClass::WINDOW:
			OrderNulls(expr->Cast<WindowExpression>().OrderByMutable());
			MapAggregate(expr);
			break;
		case ExpressionClass::COLLATE: {
			auto &collate = expr->Cast<CollateExpression>();
			bool binary;
			auto mapped = MapCollation(collate.Collation(), binary);
			if (binary) {
				auto child = std::move(collate.ChildMutable());
				child->SetAlias(expr->GetAlias());
				expr = std::move(child);
			} else if (mapped != collate.Collation()) {
				auto replacement = make_uniq<CollateExpression>(mapped, std::move(collate.ChildMutable()));
				replacement->SetAlias(expr->GetAlias());
				expr = std::move(replacement);
			}
			break;
		}
		default:
			break;
		}
		return true;
	}

	//! @name -> parameter $name, @@name -> tsql_global('name')
	void Variable(expr_ptr &expr) {
		auto &column = expr->Cast<ColumnRefExpression>();
		if (column.IsQualified()) {
			return;
		}
		auto &name = column.GetColumnName().GetIdentifierName();
		if (StringUtil::StartsWith(name, "@@")) {
			auto global = StringUtil::Lower(name.substr(2));
			auto type = TsqlGlobalType(global);
			if (type.id() == LogicalTypeId::INVALID) {
				throw ParserException("Must declare the scalar variable \"%s\".", name);
			}
			auto replacement = Function("tsql_global", Constant(Value(global)));
			if (type.id() != LogicalTypeId::VARCHAR) {
				replacement = make_uniq<CastExpression>(type, std::move(replacement));
			}
			replacement->SetAlias(expr->GetAlias());
			expr = std::move(replacement);
			return;
		}
		if (StringUtil::CIEquals(name, "system_user")) {
			auto replacement = Function("tsql_global", Constant(Value("user")));
			replacement->SetAlias(expr->GetAlias());
			expr = std::move(replacement);
			return;
		}
		auto variable = VariableName(*expr);
		if (!variable.empty()) {
			auto parameter = make_uniq<ParameterExpression>();
			parameter->IdentifierMutable() = Identifier(variable);
			parameter->SetAlias(expr->GetAlias());
			expr = std::move(parameter);
		}
	}
};

//! Leaves the names of ours only where a type is seen or a value depends on it: a condition compares values
class Shaper : public StatementWalk {
protected:
	void Visit(expr_ptr &) override {
	}

	void Before(ParsedExpression &expr) override {
		// a subquery of an expression may name columns of the query around it
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			kept.insert(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
	}

	void Enter(QueryNode &node) override {
		if (node.type == QueryNodeType::RECURSIVE_CTE_NODE) {
			kept.insert(*node.Cast<RecursiveCTENode>().left);
			kept.insert(*node.Cast<RecursiveCTENode>().right);
		} else if (node.type == QueryNodeType::SET_OPERATION_NODE && kept.count(node)) {
			for (auto &child : node.Cast<SetOperationNode>().children) {
				kept.insert(*child);
			}
		}
		if (node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		auto &select = node.Cast<SelectNode>();
		const Groups groups(select);
		if (select.from_table) {
			Joins(*select.from_table, groups);
		}
		Condition(select.where_clause, groups);
		Condition(select.having, groups);
		SelectNames names(select.select_list);
		for (auto &modifier : select.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				names.DropRepeated(modifier->Cast<OrderModifier>().orders);
			}
		}
		if (kept.count(node) || !TypesOutside(select, names, groups).Divide()) {
			Order(select, names, groups);
		}
	}

private:
	reference_set_t<QueryNode> kept;

	void Joins(TableRef &ref, const Groups &groups) {
		if (ref.type == TableReferenceType::JOIN) {
			auto &join = ref.Cast<JoinRef>();
			Joins(*join.left, groups);
			Joins(*join.right, groups);
			Condition(join.condition, groups);
		}
	}

	void Condition(expr_ptr &expr, const Groups &groups) {
		if (!expr) {
			return;
		}
		switch (expr->GetExpressionClass()) {
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::BETWEEN:
			break;
		case ExpressionClass::OPERATOR: {
			auto type = expr->GetExpressionType();
			if (type != ExpressionType::OPERATOR_NOT && type != ExpressionType::OPERATOR_IS_NULL &&
			    type != ExpressionType::OPERATOR_IS_NOT_NULL && type != ExpressionType::COMPARE_IN &&
			    type != ExpressionType::COMPARE_NOT_IN) {
				return;
			}
			break;
		}
		case ExpressionClass::SUBQUERY: {
			auto &subquery = expr->Cast<SubqueryExpression>();
			Condition(subquery.GetChildMutable(), groups);
			auto &query = *subquery.SubqueryMutable()->node;
			if (query.type == QueryNodeType::SELECT_NODE) {
				auto &select = query.Cast<SelectNode>();
				const Groups its_groups(select);
				for (auto &item : select.select_list) {
					Condition(item, its_groups);
				}
			}
			return;
		}
		case ExpressionClass::FUNCTION: {
			auto &function = expr->Cast<FunctionExpression>();
			auto &name = function.FunctionName();
			// x itself, but for its type. A client may write the call too, without an argument
			if ((name == "tsql_text" || name == "tsql_sum" || name == "tsql_count") &&
			    !function.GetArguments().empty() && !groups.Has(*expr)) {
				auto alias = expr->GetAlias();
				auto argument = std::move(function.GetArgumentsMutable()[0].GetExpressionMutable());
				expr = std::move(argument);
				expr->SetAlias(alias);
			}
			return;
		}
		default:
			return;
		}
		ParsedExpressionIterator::EnumerateChildren(*expr, [&](expr_ptr &child) { Condition(child, groups); });
	}

	//! TOP orders by DuckDB's average, before it is cut
	void Average(expr_ptr &expr) {
		if (expr->GetExpressionClass() != ExpressionClass::FUNCTION ||
		    expr->Cast<FunctionExpression>().FunctionName() != "tsql_avg") {
			return;
		}
		auto &arguments = expr->Cast<FunctionExpression>().GetArguments();
		// a client may write the call too, with anything in it
		if (!arguments.empty() && arguments[0].GetExpression().GetExpressionClass() == ExpressionClass::FUNCTION) {
			expr = Beside(arguments[0].GetExpression(), "avg", true);
		}
	}

	//! With TOP the order is DuckDB's, and nothing stands in the way of the source. Without it a linked server may ask
	//! for the rows of a merge join, and trusts that a uniqueidentifier comes in its own order
	void Order(SelectNode &node, SelectNames &names, const Groups &groups) {
		optional_ptr<OrderModifier> order;
		bool has_limit = false;
		bool is_distinct = false;
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				order = modifier->Cast<OrderModifier>();
			} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				is_distinct = true;
			} else {
				has_limit = true;
			}
		}
		if (!order) {
			return;
		}
		for (auto &key : order->orders) {
			if (has_limit) {
				// DISTINCT wants the key as it is in the select list
				if (!is_distinct) {
					Condition(key.expression, groups);
					Average(key.expression);
				}
				continue;
			}
			auto &value = names.ValueOf(key);
			const bool is_selected = &value != key.expression.get();
			if (!MayBeUuid(value) || (is_selected && MustStayOne(value))) {
				continue;
			}
			// inside a function DuckDB takes a column of a name before an alias
			if (is_selected) {
				key.expression = value.Copy();
				key.expression->ClearAlias();
			}
			key.expression = Function("tsql_order", std::move(key.expression));
		}
	}
};

//! DISTINCT takes a key of ORDER BY only as it stands in the select list, whatever it is called there: t.x is x too
class DistinctItems {
public:
	explicit DistinctItems(const expr_list &select_list) {
		for (idx_t i = 0; i < select_list.size(); i++) {
			auto &item = *select_list[i];
			items.emplace(item, i);
			if (item.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
				auto &column = item.Cast<ColumnRefExpression>();
				columns.emplace(column.GetColumnName(), i);
				if (!column.IsQualified()) {
					unqualified.emplace(column.GetColumnName(), i);
				}
			}
		}
	}

	optional_idx Find(const ParsedExpression &key) const {
		optional_idx result;
		auto same = items.find(key);
		if (same != items.end()) {
			result = same->second;
		}
		if (key.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto &column = key.Cast<ColumnRefExpression>();
			auto &by_name = column.IsQualified() ? unqualified : columns;
			auto named = by_name.find(column.GetColumnName());
			if (named != by_name.end() && (!result.IsValid() || named->second < result.GetIndex())) {
				result = named->second;
			}
		}
		return result;
	}

private:
	//! The first of each
	parsed_expression_map_t<idx_t> items;
	identifier_map_t<idx_t> columns;
	identifier_map_t<idx_t> unqualified;
};

//! TOP n PERCENT rounds up, DuckDB's LIMIT n% down: the rows are numbered and counted instead
class PercentTaker : public StatementWalk {
protected:
	void Visit(expr_ptr &) override {
	}

	void Enter(QueryNode &node) override {
		if (node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		auto &modifiers = node.modifiers;
		for (idx_t i = 0; i < modifiers.size(); i++) {
			if (modifiers[i]->type != ResultModifierType::LIMIT_MODIFIER) {
				continue;
			}
			auto &limit = modifiers[i]->Cast<LimitModifier>();
			if (limit.limit_type == LimitValueType::PERCENTAGE && !limit.offset) {
				auto percent = std::move(limit.limit);
				modifiers.erase_at(i);
				Take(node.Cast<SelectNode>(), std::move(percent));
			}
			return;
		}
	}

private:
	//! SELECT TOP 10 PERCENT a FROM t ORDER BY b -> SELECT a FROM t QUALIFY row_number() OVER (ORDER BY b) <=
	//! tsql_top_percent(count(*) OVER (), 10) ORDER BY b
	static void Take(SelectNode &node, expr_ptr percent) {
		optional_ptr<OrderModifier> order;
		bool is_distinct = false;
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				order = modifier->Cast<OrderModifier>();
			} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				is_distinct = true;
			}
		}
		// QUALIFY comes before DISTINCT, and a window orders neither by another one nor by a random value
		bool goes_around = is_distinct || node.qualify;
		if (order) {
			SelectNames names(node.select_list);
			names.DropRepeated(order->orders);
			for (auto &key : order->orders) {
				if (!names.Find(*key.expression).IsValid() &&
				    key.expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
					// in a window it would be a value, which orders nothing
					throw ParserException("TOP ... PERCENT with * cannot be ordered by the position of a column: write "
					                      "its name");
				}
				auto &value = names.ValueOf(key);
				goes_around = goes_around || HoldsWindow(value) || MustStayOne(value);
			}
		}
		if (goes_around) {
			order = GoAround(node, order, is_distinct);
		}
		auto number = Window("row_number");
		if (order) {
			SelectNames names(node.select_list);
			for (auto &key : order->orders) {
				auto expr = names.ValueOf(key).Copy();
				expr->ClearAlias();
				number->OrderByMutable().emplace_back(key.type, key.null_order, std::move(expr));
			}
		}
		auto rows = Function("tsql_top_percent", Window("count_star"), std::move(percent));
		node.qualify = make_uniq<ComparisonExpression>(ExpressionType::COMPARE_LESSTHANOREQUALTO, std::move(number),
		                                               std::move(rows));
	}

	static unique_ptr<WindowExpression> Window(const char *name) {
		auto result = make_uniq<WindowExpression>("", "", name);
		// the frame of a window that names none
		result->WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
		result->WindowEndMutable() = WindowBoundary::CURRENT_ROW_RANGE;
		return result;
	}

	static bool HoldsWindow(const ParsedExpression &expr) {
		bool result = expr.GetExpressionClass() == ExpressionClass::WINDOW;
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { result = result || HoldsWindow(child); });
		return result;
	}

	//! Makes the node a query around what it was, ordered by columns of that. Returns the new order
	static optional_ptr<OrderModifier> GoAround(SelectNode &node, optional_ptr<OrderModifier> order, bool is_distinct) {
		bool has_star = false;
		for (auto &expr : node.select_list) {
			has_star = has_star || HoldsStar(*expr);
		}
		auto inner = make_uniq<SelectNode>();
		auto keys = make_uniq<OrderModifier>();
		expr_list hidden;
		if (order) {
			SelectNames names(node.select_list);
			unique_ptr<DistinctItems> items;
			if (is_distinct) {
				items = make_uniq<DistinctItems>(node.select_list);
			}
			for (auto &key : order->orders) {
				auto place = names.Find(*key.expression);
				if (!place.IsValid() && items) {
					place = items->Find(*key.expression);
				}
				expr_ptr column;
				if (place.IsValid()) {
					auto &item = *node.select_list[place.GetIndex()];
					column = make_uniq<ColumnRefExpression>(has_star ? item.GetName() : ColumnName(place.GetIndex()));
				}
				if (!column && is_distinct) {
					if (!has_star || key.expression->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
						throw ParserException("ORDER BY items must appear in the select list if SELECT DISTINCT is "
						                      "specified");
					}
					column =
					    make_uniq<ColumnRefExpression>(key.expression->Cast<ColumnRefExpression>().GetColumnName());
				}
				if (!column) {
					Identifier name("tsql_key_" + to_string(hidden.size() + 1));
					hidden.push_back(key.expression->Copy());
					hidden.back()->SetAlias(name);
					column = make_uniq<ColumnRefExpression>(name);
				}
				keys->orders.emplace_back(key.type, key.null_order, std::move(column));
			}
		}
		expr_list outer;
		if (has_star) {
			auto star = make_uniq<StarExpression>();
			for (auto &key : hidden) {
				star->ExcludeListMutable().insert(QualifiedColumnName(key->GetAlias()));
			}
			outer.push_back(std::move(star));
		} else {
			for (idx_t i = 0; i < node.select_list.size(); i++) {
				auto column = make_uniq<ColumnRefExpression>(ColumnName(i));
				column->SetAlias(node.select_list[i]->GetName());
				outer.push_back(std::move(column));
				node.select_list[i]->SetAlias(ColumnName(i));
			}
		}
		inner->select_list = std::move(node.select_list);
		for (auto &key : hidden) {
			inner->select_list.push_back(std::move(key));
		}
		inner->from_table = std::move(node.from_table);
		inner->where_clause = std::move(node.where_clause);
		inner->groups = std::move(node.groups);
		inner->having = std::move(node.having);
		inner->qualify = std::move(node.qualify);
		inner->sample = std::move(node.sample);
		inner->aggregate_handling = node.aggregate_handling;
		for (auto &modifier : node.modifiers) {
			if (modifier->type != ResultModifierType::ORDER_MODIFIER) {
				inner->modifiers.push_back(std::move(modifier));
			}
		}
		node.modifiers.clear();
		node.groups = GroupByNode();
		node.aggregate_handling = AggregateHandling::STANDARD_HANDLING;
		node.select_list = std::move(outer);
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(inner);
		node.from_table = make_uniq<SubqueryRef>(std::move(statement), Identifier("tsql_q"));
		if (keys->orders.empty()) {
			return nullptr;
		}
		optional_ptr<OrderModifier> result = *keys;
		node.modifiers.push_back(std::move(keys));
		return result;
	}

	static Identifier ColumnName(idx_t index) {
		return Identifier("tsql_" + to_string(index + 1));
	}
};

class VariableReplacer : public StatementWalk {
public:
	VariableReplacer(const TsqlArguments &arguments_p, optional_ptr<vector<string>> undeclared_p)
	    : arguments(arguments_p), undeclared(undeclared_p) {
	}

protected:
	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() != ExpressionClass::PARAMETER) {
			return;
		}
		auto name = expr->Cast<ParameterExpression>().Identifier();
		auto argument = arguments.find(name);
		if (argument != arguments.end()) {
			auto alias = expr->GetAlias();
			expr = argument->second->Copy();
			expr->SetAlias(alias);
			return;
		}
		if (!undeclared) {
			throw ParserException("Must declare the scalar variable \"@%s\".", name.GetIdentifierName());
		}
		undeclared->push_back(name.GetIdentifierName());
	}

private:
	const TsqlArguments &arguments;
	optional_ptr<vector<string>> undeclared;
};

class ParameterCounter : public StatementWalk {
public:
	identifier_map_t<idx_t> parameters;

protected:
	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() == ExpressionClass::PARAMETER) {
			parameters.emplace(expr->Cast<ParameterExpression>().Identifier(), parameters.size() + 1);
		}
	}
};

//! [a.b].t -> a.b.t
class SchemaNamer : public StatementWalk {
public:
	explicit SchemaNamer(TsqlSchemas &schemas_p) : schemas(schemas_p) {
	}

protected:
	void Name(QualifiedName &name) override {
		if (name.Path().size() <= 3 && TsqlSchemas::IsSpecial(name.Schema())) {
			name = QualifiedName(schemas.Qualification(name.Catalog(), name.Schema()), name.Name());
		}
	}

	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
			Name(expr->Cast<FunctionExpression>().GetQualifiedNameMutable());
		} else if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			// [a.b].t.x and db.[a.b].t.x
			auto &names = expr->Cast<ColumnRefExpression>().ColumnNamesMutable();
			if (names.size() >= 3 && TsqlSchemas::IsSpecial(names[0])) {
				Replace(names, 1, schemas.Qualification(Identifier(), names[0]));
			} else if (names.size() >= 4 && TsqlSchemas::IsSpecial(names[1])) {
				Replace(names, 2, schemas.Qualification(names[0], names[1]));
			}
		}
	}

private:
	static void Replace(vector<Identifier> &names, idx_t count, const vector<Identifier> &qualification) {
		names.erase(names.begin(), names.begin() + NumericCast<int64_t>(count));
		names.insert(names.begin(), qualification.begin(), qualification.end());
	}

private:
	TsqlSchemas &schemas;
};

class FunctionNamer : public StatementWalk {
protected:
	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() == ExpressionClass::FUNCTION && !expr->Cast<FunctionExpression>().IsOperator()) {
			auto &name = expr->Cast<FunctionExpression>().GetQualifiedNameMutable();
			name = QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), name.Name());
		}
	}
};

} // namespace

void TsqlNameFunctions(SQLStatement &statement) {
	FunctionNamer namer;
	namer.Statement(statement);
}

void TsqlNameSchemas(SQLStatement &statement, TsqlSchemas &schemas) {
	SchemaNamer namer(schemas);
	namer.Statement(statement);
}

void TsqlReplaceVariables(SQLStatement &statement, const TsqlArguments &arguments,
                          optional_ptr<vector<string>> undeclared) {
	VariableReplacer replacer(arguments, undeclared);
	replacer.Statement(statement);
}

void TsqlNumberParameters(SQLStatement &statement) {
	ParameterCounter counter;
	counter.Statement(statement);
	statement.named_param_map = std::move(counter.parameters);
}

bool TsqlReadLiteral(const ParsedExpression &expr, string &text, bool &unicode) {
	reference<const ParsedExpression> literal(expr);
	unicode = false;
	if (expr.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expr.Cast<CastExpression>();
		auto &type = cast.TargetType();
		if (type.GetTypeName() != "VARCHAR" || !type.GetChildren().empty() || cast.IsTryCast()) {
			return false;
		}
		literal = cast.Child();
		unicode = true;
	}
	if (literal.get().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto &value = literal.get().Cast<ConstantExpression>().GetLiteral();
	if (value.kind != LiteralKind::STRING) {
		return false;
	}
	text = value.text;
	return true;
}

void TsqlRewriteStatement(SQLStatement &statement) {
	Rewriter rewriter;
	rewriter.Statement(statement);
	Shaper shaper;
	shaper.Statement(statement);
	PercentTaker taker;
	taker.Statement(statement);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
