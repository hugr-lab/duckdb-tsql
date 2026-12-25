#include "tds_wire.hpp"
#include "tsql_dbo.hpp"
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
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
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

//! The text of 'x', and of N'x', which DuckDB's grammar reads as a cast to a plain VARCHAR. False for anything else
bool ReadLiteral(const ParsedExpression &expr, string &text, bool &unicode) {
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

//! N'x' says its type and length. DuckDB has VARCHAR for it, which is a varchar(max) on the wire
void StateNational(expr_ptr &expr) {
	string text;
	bool unicode;
	if (!ReadLiteral(*expr, text, unicode) || !unicode) {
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
	if (arguments.size() != 1 || !ReadLiteral(arguments[0].GetExpression(), text, unicode)) {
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
	if (ReadLiteral(*expr, text, unicode)) {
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
	} else if (name == "min" || name == "max") {
		expr->ClearAlias();
		auto &argument = ArgumentsOf(*expr)[0].GetExpressionMutable();
		argument = Function("tsql_order", std::move(argument));
		result = Function("tsql_unorder", std::move(expr));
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
		return !StringUtil::StartsWith(expr.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName(), "@");
	case ExpressionClass::CASE:
		return true;
	case ExpressionClass::OPERATOR:
		return expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE;
	case ExpressionClass::CAST: {
		auto &type = expr.Cast<CastExpression>().TargetType().GetTypeName();
		return type == "UUID" || type == "UNIQUEIDENTIFIER";
	}
	case ExpressionClass::FUNCTION: {
		auto &name = expr.Cast<FunctionExpression>().FunctionName();
		return name == "min" || name == "max" || name == "isnull" || name == "iif";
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
		if (name == "newid" || name == "rand") {
			return true;
		}
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || MustStayOne(child); });
	return result;
}

//! The expression of a select list that a name or a number in ORDER BY stands for, or nullptr
optional_ptr<const ParsedExpression> Selected(const ParsedExpression &order, const expr_list &select_list) {
	if (order.GetExpressionClass() == ExpressionClass::CONSTANT) {
		int64_t position;
		if (!order.Cast<ConstantExpression>().GetLiteral().TryGetInt64(position) || position < 1 ||
		    position > UnsafeNumericCast<int64_t>(select_list.size())) {
			return nullptr;
		}
		for (idx_t i = 0; i < NumericCast<idx_t>(position); i++) {
			if (select_list[i]->GetExpressionClass() == ExpressionClass::STAR) {
				return nullptr;
			}
		}
		return select_list[NumericCast<idx_t>(position) - 1].get();
	}
	if (order.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return nullptr;
	}
	auto &column = order.Cast<ColumnRefExpression>();
	if (column.IsQualified()) {
		return nullptr;
	}
	optional_ptr<const ParsedExpression> unnamed;
	for (auto &expr : select_list) {
		if (expr->GetAlias() == column.GetColumnName()) {
			return expr.get();
		}
		if (!expr->HasAlias() && expr->GetExpressionClass() == ExpressionClass::COLUMN_REF &&
		    expr->Cast<ColumnRefExpression>().GetColumnName() == column.GetColumnName()) {
			unnamed = expr.get();
		}
	}
	return unnamed;
}

//! Inside a function DuckDB looks for a column of a name before an alias, so an alias is replaced by what it stands for
void OrderUuids(vector<OrderByNode> &orders, optional_ptr<const expr_list> select_list) {
	for (auto &order : orders) {
		auto selected = select_list ? Selected(*order.expression, *select_list) : nullptr;
		if (!MayBeUuid(selected ? *selected : *order.expression) || (selected && MustStayOne(*selected))) {
			continue;
		}
		if (selected) {
			order.expression = selected->Copy();
			order.expression->ClearAlias();
		}
		order.expression = Function("tsql_order", std::move(order.expression));
	}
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
		auto result = make_uniq<CaseExpression>();
		CaseCheck check;
		check.when_expr = std::move(args[0]);
		check.then_expr = std::move(args[1]);
		result->CaseChecksMutable().push_back(std::move(check));
		result->ElseMutable() = std::move(args[2]);
		return std::move(result);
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
		if (args.size() == 2) {
			return Function("instr", std::move(args[1]), std::move(args[0]));
		}
		// CHARINDEX(find, s, start): 1-based position in s, 0 when absent
		auto start = std::move(args[2]);
		auto found = Function("instr", Function("substr", std::move(args[1]), start->Copy()), std::move(args[0]));
		auto result = make_uniq<CaseExpression>();
		CaseCheck check;
		check.when_expr =
		    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, found->Copy(), Constant(Value::INTEGER(0)));
		check.then_expr = Constant(Value::INTEGER(0));
		result->CaseChecksMutable().push_back(std::move(check));
		result->ElseMutable() =
		    Operator("-", Operator("+", std::move(found), std::move(start)), Constant(Value::INTEGER(1)));
		return std::move(result);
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
		// STUFF(s, start, length, insert)
		auto head = Function("substr", args[0]->Copy(), Constant(Value::INTEGER(1)));
		head->Cast<FunctionExpression>().GetArgumentsMutable().emplace_back(
		    Operator("-", args[1]->Copy(), Constant(Value::INTEGER(1))));
		auto tail = Function("substr", std::move(args[0]), Operator("+", std::move(args[1]), std::move(args[2])));
		expr_list parts;
		parts.push_back(std::move(head));
		parts.push_back(std::move(args[3]));
		parts.push_back(std::move(tail));
		return Function("concat", std::move(parts));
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
		if (node.type == QueryNodeType::SELECT_NODE) {
			for (auto &modifier : node.modifiers) {
				if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
					OrderUuids(modifier->Cast<OrderModifier>().orders, node.Cast<SelectNode>().select_list);
				}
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
		const bool is_new = Rewrite(expr);
		// a CASE that stands for CHARINDEX and the like is no text
		if (states_literals && is_new && MayLoseType(*expr)) {
			WrapText(expr);
		}
	}

private:
	//! Off where a text longer than the one written may follow in the same column
	bool states_literals = true;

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
			OrderUuids(expr->Cast<WindowExpression>().OrderByMutable(), nullptr);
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
			auto replacement = Function("tsql_global", Constant(Value(global)));
			if (global == "spid" || global == "trancount") {
				auto type = global == "spid" ? LogicalType::SMALLINT : LogicalType::INTEGER;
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

class VariableReplacer : public StatementWalk {
public:
	VariableReplacer(const vector<TsqlArgument> &arguments_p, optional_ptr<vector<string>> undeclared_p)
	    : arguments(arguments_p), undeclared(undeclared_p) {
	}

protected:
	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() != ExpressionClass::PARAMETER) {
			return;
		}
		auto name = expr->Cast<ParameterExpression>().Identifier();
		for (auto &argument : arguments) {
			if (argument.name == name) {
				auto alias = expr->GetAlias();
				expr = argument.value->Copy();
				expr->SetAlias(alias);
				return;
			}
		}
		if (!undeclared) {
			throw ParserException("Must declare the scalar variable \"@%s\".", name.GetIdentifierName());
		}
		undeclared->push_back(name.GetIdentifierName());
	}

private:
	const vector<TsqlArgument> &arguments;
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

//! dbo.t -> main.t, or whatever schema dbo is
class SchemaNamer : public StatementWalk {
public:
	explicit SchemaNamer(TsqlDbo &dbo_p) : dbo(dbo_p) {
	}

protected:
	void Name(QualifiedName &name) override {
		if (name.Schema() == "dbo" && name.Path().size() <= 3) {
			name = QualifiedName(name.Catalog(), dbo.Schema(name.Catalog()), name.Name());
		}
	}

	void Visit(expr_ptr &expr) override {
		if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
			Name(expr->Cast<FunctionExpression>().GetQualifiedNameMutable());
		} else if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			// dbo.t.x and db.dbo.t.x
			auto &names = expr->Cast<ColumnRefExpression>().ColumnNamesMutable();
			if (names.size() >= 3 && names[0] == "dbo") {
				names[0] = dbo.Schema(Identifier());
			} else if (names.size() >= 4 && names[1] == "dbo") {
				names[1] = dbo.Schema(names[0]);
			}
		}
	}

private:
	TsqlDbo &dbo;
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

void TsqlNameSchemas(SQLStatement &statement, TsqlDbo &dbo) {
	SchemaNamer namer(dbo);
	namer.Statement(statement);
}

void TsqlReplaceVariables(SQLStatement &statement, const vector<TsqlArgument> &arguments,
                          optional_ptr<vector<string>> undeclared) {
	VariableReplacer replacer(arguments, undeclared);
	replacer.Statement(statement);
}

void TsqlNumberParameters(SQLStatement &statement) {
	ParameterCounter counter;
	counter.Statement(statement);
	statement.named_param_map = std::move(counter.parameters);
}

void TsqlRewriteStatement(SQLStatement &statement) {
	Rewriter rewriter;
	rewriter.Statement(statement);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
