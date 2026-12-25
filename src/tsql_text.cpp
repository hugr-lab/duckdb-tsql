#include "tsql_text.hpp"
#include "tsql_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

#include "codec/target_string_type.hpp"

namespace duckdb {
namespace tsql {

namespace {

constexpr int32_t MAX_VARCHAR = 8000;
constexpr int32_t MAX_NVARCHAR = 4000;

//! What is known of a text
struct TextKind {
	//! False for NULL, which has any type
	bool known = false;
	bool unicode = false;
	//! 0: max
	int32_t length = 0;
	//! Some of it is an MSSQL_VARCHAR(n), told as nvarchar(n)
	bool foreign = false;

	static TextKind Max(bool unicode) {
		TextKind result;
		result.known = true;
		result.unicode = unicode;
		return result;
	}

	void Combine(const TextKind &other, bool joined) {
		if (!other.known) {
			return;
		}
		if (!known) {
			*this = other;
			return;
		}
		const bool is_max = length == 0 || other.length == 0;
		length = is_max ? 0 : joined ? length + other.length : MaxValue(length, other.length);
		unicode = unicode || other.unicode;
		foreign = foreign || other.foreign;
	}

	//! False when a plain VARCHAR says it
	bool Finish(TsqlTextInfo &result) const {
		if (!known) {
			return false;
		}
		if (length == 0) {
			if (!unicode) {
				return false;
			}
		} else if (foreign || length > (unicode ? MAX_NVARCHAR : MAX_VARCHAR)) {
			// a varchar(max) goes where an nvarchar(n) is expected, and only there. SQL Server cuts what is over the
			// longest n; here it is not cut
			return false;
		}
		result = TsqlTextInfo();
		result.unicode = unicode;
		result.length = length;
		return true;
	}
};

TextKind KindOf(const Expression &expression);

TextKind KindOfFunction(const BoundFunctionExpression &function) {
	if (BoundCastExpression::IsCast(function)) {
		// N'x' is a cast of 'x' and no nvarchar here: from a database of another collation SQL Server pushes its
		// varchar literals that way, and says CONVERT(nvarchar(max), ...) where it means it
		auto &child = BoundCastExpression::Child(function);
		// a number or a date has another length as text, which nobody states
		const bool is_text = child.GetReturnType().id() == LogicalTypeId::VARCHAR ||
		                     child.GetReturnType().id() == LogicalTypeId::SQLNULL;
		return is_text ? KindOf(child) : TextKind::Max(false);
	}
	auto &children = function.GetChildren();
	if (!children.empty() && TsqlKeepsText(StringUtil::Lower(function.Function().GetName().GetIdentifierName()))) {
		return KindOf(*children[0]);
	}
	return TextKind::Max(false);
}

TextKind KindOf(const Expression &expression) {
	auto &type = expression.GetReturnType();
	TextKind result;
	TsqlTextInfo stated;
	mssql::codec::TargetStringType foreign;
	if (type.id() == LogicalTypeId::SQLNULL) {
		return result;
	}
	if (TryGetTsqlText(type, stated)) {
		result = TextKind::Max(stated.unicode);
		result.length = stated.length;
		return result;
	}
	if (mssql::codec::TryGetTargetStringType(type, foreign)) {
		if (mssql::codec::IsMaxLength(foreign.length) || foreign.length > MAX_NVARCHAR) {
			return TextKind::Max(foreign.unicode);
		}
		result = TextKind::Max(true);
		result.length = foreign.length;
		result.foreign = true;
		return result;
	}
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT: {
		auto &value = expression.Cast<BoundConstantExpression>().GetValue();
		if (value.IsNull()) {
			return result;
		}
		if (value.type().id() == LogicalTypeId::VARCHAR && StringValue::Get(value).size() <= MAX_VARCHAR) {
			result = TextKind::Max(false);
			result.length = MaxValue(UnsafeNumericCast<int32_t>(StringValue::Get(value).size()), 1);
			return result;
		}
		return TextKind::Max(false);
	}
	case ExpressionClass::BOUND_CASE: {
		auto &branches = expression.Cast<BoundCaseExpression>();
		for (auto &check : branches.CaseChecks()) {
			result.Combine(KindOf(*check.then_expr), false);
		}
		result.Combine(KindOf(branches.Else()), false);
		return result;
	}
	case ExpressionClass::BOUND_OPERATOR:
		if (expression.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
			for (auto &child : expression.Cast<BoundOperatorExpression>().GetChildren()) {
				result.Combine(KindOf(*child), false);
			}
			return result;
		}
		return TextKind::Max(false);
	case ExpressionClass::BOUND_FUNCTION:
		return KindOfFunction(expression.Cast<BoundFunctionExpression>());
	default:
		return TextKind::Max(false);
	}
}

unique_ptr<Expression> BindTextOf(FunctionBindExpressionInput &input) {
	auto child = std::move(input.children[0]);
	TsqlTextInfo text;
	if (child->GetReturnType().id() != LogicalTypeId::VARCHAR || !TsqlTextOf(*child, text)) {
		return child;
	}
	return BoundCastExpression::AddCastToType(input.context, std::move(child), TsqlText(text));
}

void NotReplaced(DataChunk &, ExpressionState &, Vector &) {
	throw InternalException("tsql_text is replaced when it is bound");
}

} // namespace

bool TsqlKeepsText(const string &function) {
	for (auto known : {"upper", "lower", "ltrim", "rtrim", "trim", "reverse"}) {
		if (function == known) {
			return true;
		}
	}
	return false;
}

bool TsqlTextOf(const Expression &expression, TsqlTextInfo &result) {
	TsqlTextInfo stated;
	if (TryGetTsqlText(expression.GetReturnType(), stated)) {
		return false; // it says it itself
	}
	return KindOf(expression).Finish(result);
}

bool TsqlTextOfJoined(const Expression &left, const Expression &right, TsqlTextInfo &result) {
	auto kind = KindOf(left);
	auto other = KindOf(right);
	if (!kind.known || !other.known) {
		return false;
	}
	kind.Combine(other, true);
	return kind.Finish(result);
}

void RegisterTsqlTextOf(ExtensionLoader &loader) {
	ScalarFunction function("tsql_text", {LogicalType::ANY}, LogicalType::ANY, NotReplaced);
	function.SetBindExpressionCallback(BindTextOf);
	loader.RegisterFunction(std::move(function));
}

} // namespace tsql
} // namespace duckdb
