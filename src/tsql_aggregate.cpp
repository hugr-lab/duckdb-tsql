#include "tsql_aggregate.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {
namespace tsql {

namespace {

constexpr const char *ORDER_NAME = "TSQL_UNIQUEIDENTIFIER_ORDER";
constexpr uint8_t DECIMAL_WIDTH = 38;
constexpr uint8_t AVG_SCALE = 6;

//===--------------------------------------------------------------------===//
// Results with a range
//===--------------------------------------------------------------------===//

template <class T>
const char *TypeName();
template <>
const char *TypeName<int32_t>() {
	return "int";
}
template <>
const char *TypeName<int64_t>() {
	return "bigint";
}
template <>
const char *TypeName<hugeint_t>() {
	return "decimal";
}

template <class T>
[[noreturn]] void Overflow() {
	// OUT_OF_RANGE is error 8115 at the door
	throw OutOfRangeException("Arithmetic overflow error converting expression to data type %s.", TypeName<T>());
}

template <class SOURCE, class TARGET>
TARGET Narrow(SOURCE value) {
	TARGET result;
	if (!TryCast::Operation<SOURCE, TARGET>(value, result)) {
		Overflow<TARGET>();
	}
	return result;
}

template <class SOURCE, class TARGET>
void NarrowFunction(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<SOURCE, TARGET>(args.data[0], result, args.size(), Narrow<SOURCE, TARGET>);
}

//! A sum divided by a count, cut towards zero
template <class TARGET>
void AverageFunction(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<hugeint_t, int64_t, TARGET>(
	    args.data[0], args.data[1], result, args.size(),
	    [](hugeint_t sum, int64_t count) { return Narrow<hugeint_t, TARGET>(sum / hugeint_t(count)); });
}

//! The third argument is 10 to the power of the digits the result has more than the sum
void DecimalAverageFunction(DataChunk &args, ExpressionState &, Vector &result) {
	TernaryExecutor::Execute<hugeint_t, int64_t, hugeint_t, hugeint_t>(
	    args.data[0], args.data[1], args.data[2], result, [](hugeint_t sum, int64_t count, hugeint_t power) {
		    // the remainder is less than the count, so only the whole part can be too large
		    const hugeint_t rows(count);
		    const auto whole = sum / rows;
		    const auto rest = (sum % rows) * power / rows;
		    hugeint_t value;
		    if (!Hugeint::TryMultiply(whole, power, value) || !Hugeint::TryAddInPlace(value, rest) ||
		        value >= Hugeint::POWERS_OF_TEN[DECIMAL_WIDTH] || value <= -Hugeint::POWERS_OF_TEN[DECIMAL_WIDTH]) {
			    Overflow<hugeint_t>();
		    }
		    return value;
	    });
}

unique_ptr<FunctionData> BindDecimalAverage(BindScalarFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	auto type = input.GetArguments()[0]->GetReturnType();
	// a sum of decimals is a decimal(38, s)
	const auto scale = type.id() == LogicalTypeId::DECIMAL ? DecimalType::GetScale(type) : uint8_t(0);
	function.GetArguments()[0] = LogicalType::DECIMAL(DECIMAL_WIDTH, scale);
	function.SetReturnType(LogicalType::DECIMAL(DECIMAL_WIDTH, MaxValue(scale, AVG_SCALE)));
	return nullptr;
}

enum class Whole : uint8_t { NONE, INT, BIGINT };

//! What SUM and AVG of a type are, NONE for a type that is no whole number of T-SQL's
Whole WholeOf(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
		return Whole::INT;
	case LogicalTypeId::BIGINT:
		return Whole::BIGINT;
	default:
		return Whole::NONE;
	}
}

unique_ptr<Expression> Call(ClientContext &context, const char *name, vector<unique_ptr<Expression>> children) {
	return FunctionBinder(context).BindScalarFunction(DEFAULT_SCHEMA, Identifier(name), std::move(children));
}

unique_ptr<Expression> BindSum(FunctionBindExpressionInput &input) {
	const auto whole = WholeOf(input.children[1]->GetReturnType());
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(input.children[0]));
	if (whole == Whole::NONE) {
		return std::move(children[0]);
	}
	return Call(input.context, whole == Whole::INT ? "tsql_to_int" : "tsql_to_bigint", std::move(children));
}

unique_ptr<Expression> BindAverage(FunctionBindExpressionInput &input) {
	auto &type = input.children[2]->GetReturnType();
	const auto whole = WholeOf(type);
	const bool is_decimal = type.id() == LogicalTypeId::DECIMAL;
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(input.children[0]));
	children.push_back(std::move(input.children[1]));
	if (is_decimal) {
		const auto scale = DecimalType::GetScale(children[0]->GetReturnType());
		const auto digits = scale < AVG_SCALE ? AVG_SCALE - scale : 0;
		children.push_back(make_uniq<BoundConstantExpression>(Value::HUGEINT(Hugeint::POWERS_OF_TEN[digits])));
		return Call(input.context, "tsql_average_decimal", std::move(children));
	}
	if (whole != Whole::NONE) {
		return Call(input.context, whole == Whole::INT ? "tsql_average_int" : "tsql_average_bigint",
		            std::move(children));
	}
	if (children[0]->GetReturnType().IsNumeric()) {
		children[0] = BoundCastExpression::AddCastToType(input.context, std::move(children[0]), LogicalType::DOUBLE);
	}
	return FunctionBinder(input.context).BindScalarFunction(DEFAULT_SCHEMA, "/", std::move(children), true);
}

//===--------------------------------------------------------------------===//
// The order of uniqueidentifier
//===--------------------------------------------------------------------===//

//! SQL Server compares the last group first, and the first three groups from their last byte
constexpr uint8_t SORTED_BYTES[16] = {10, 11, 12, 13, 14, 15, 8, 9, 7, 6, 5, 4, 3, 2, 1, 0};

hugeint_t OrderOf(hugeint_t value) {
	data_t bytes[16];
	data_t sorted[16];
	BaseUUID::ToBlob(value, bytes);
	for (idx_t i = 0; i < 16; i++) {
		sorted[i] = bytes[SORTED_BYTES[i]];
	}
	return BaseUUID::FromBlob(sorted);
}

hugeint_t FromOrder(hugeint_t value) {
	data_t sorted[16];
	data_t bytes[16];
	BaseUUID::ToBlob(value, sorted);
	for (idx_t i = 0; i < 16; i++) {
		bytes[SORTED_BYTES[i]] = sorted[i];
	}
	return BaseUUID::FromBlob(bytes);
}

template <hugeint_t (*CONVERT)(hugeint_t)>
void UuidFunction(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<hugeint_t, hugeint_t>(args.data[0], result, args.size(), CONVERT);
}

LogicalType OrderType() {
	return LogicalType(LogicalTypeId::UUID).WithAlias(ORDER_NAME);
}

unique_ptr<Expression> BindOrder(FunctionBindExpressionInput &input) {
	auto &type = input.children[0]->GetReturnType();
	if (type.id() != LogicalTypeId::UUID || type.HasAlias()) {
		return std::move(input.children[0]);
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(input.children[0]));
	return Call(input.context, "tsql_uuid_order", std::move(children));
}

unique_ptr<Expression> BindUnorder(FunctionBindExpressionInput &input) {
	auto &type = input.children[0]->GetReturnType();
	if (type.id() != LogicalTypeId::UUID || !type.HasAlias() || type.GetAlias() != ORDER_NAME) {
		return std::move(input.children[0]);
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(input.children[0]));
	return Call(input.context, "tsql_uuid_unorder", std::move(children));
}

void NotReplaced(DataChunk &, ExpressionState &, Vector &) {
	throw InternalException("the function is replaced when it is bound");
}

void Replaced(ExtensionLoader &loader, const char *name, idx_t arguments, function_bind_expression_t bind) {
	ScalarFunction function(Identifier(name), vector<LogicalType>(arguments, LogicalType::ANY), LogicalType::ANY,
	                        NotReplaced);
	function.SetBindExpressionCallback(bind);
	loader.RegisterFunction(std::move(function));
}

void Failing(ExtensionLoader &loader, ScalarFunction function) {
	function.SetFallible();
	loader.RegisterFunction(std::move(function));
}

} // namespace

void RegisterTsqlAggregates(ExtensionLoader &loader) {
	Failing(loader, ScalarFunction("tsql_count", {LogicalType::BIGINT}, LogicalType::INTEGER,
	                               NarrowFunction<int64_t, int32_t>));
	Failing(loader, ScalarFunction("tsql_to_int", {LogicalType::HUGEINT}, LogicalType::INTEGER,
	                               NarrowFunction<hugeint_t, int32_t>));
	Failing(loader, ScalarFunction("tsql_to_bigint", {LogicalType::HUGEINT}, LogicalType::BIGINT,
	                               NarrowFunction<hugeint_t, int64_t>));
	Failing(loader, ScalarFunction("tsql_average_int", {LogicalType::HUGEINT, LogicalType::BIGINT},
	                               LogicalType::INTEGER, AverageFunction<int32_t>));
	Failing(loader, ScalarFunction("tsql_average_bigint", {LogicalType::HUGEINT, LogicalType::BIGINT},
	                               LogicalType::BIGINT, AverageFunction<int64_t>));
	Failing(loader,
	        ScalarFunction("tsql_average_decimal", {LogicalTypeId::DECIMAL, LogicalType::BIGINT, LogicalType::HUGEINT},
	                       LogicalTypeId::DECIMAL, DecimalAverageFunction, BindDecimalAverage));
	Replaced(loader, "tsql_sum", 2, BindSum);
	Replaced(loader, "tsql_avg", 3, BindAverage);
	Replaced(loader, "tsql_order", 1, BindOrder);
	Replaced(loader, "tsql_unorder", 1, BindUnorder);
	loader.RegisterFunction(ScalarFunction("tsql_uuid_order", {LogicalType::UUID}, OrderType(), UuidFunction<OrderOf>));
	loader.RegisterFunction(
	    ScalarFunction("tsql_uuid_unorder", {OrderType()}, LogicalType::UUID, UuidFunction<FromOrder>));
}

} // namespace tsql
} // namespace duckdb
