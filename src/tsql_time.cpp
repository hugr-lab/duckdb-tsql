#include "tsql_time.hpp"

#include "duckdb.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"

#include <cmath>

namespace duckdb {
namespace tsql {

namespace {

//! 1900-01-01, and the days a datetime has around it: 1753-01-01 to 9999-12-31
constexpr int64_t FIRST_DAY = -25567;
constexpr double FIRST_DATETIME = -53690;
constexpr double END_OF_DATETIME = 2958464;
//! A datetime counts in 1/300 of a second
constexpr double TICKS_PER_DAY = 86400.0 * 300;

int64_t FloorTo(int64_t value, int64_t unit) {
	const auto rest = value % unit;
	return value - (rest < 0 ? rest + unit : rest);
}

//! Microseconds of what a type with `scale` digits keeps, or whole minutes
int64_t Round(int64_t value, int32_t scale) {
	if (scale == TSQL_MINUTES) {
		// from 30 seconds on it is the next minute
		return FloorTo(value + Interval::MICROS_PER_MINUTE / 2, Interval::MICROS_PER_MINUTE);
	}
	int64_t unit = Interval::MICROS_PER_SEC;
	for (int32_t i = 0; i < scale && unit > 1; i++) {
		unit /= 10;
	}
	return unit == 1 ? value : FloorTo(value + unit / 2, unit);
}

int64_t Cut(int64_t value, int32_t scale) {
	int64_t unit = scale == TSQL_MINUTES ? Interval::MICROS_PER_MINUTE : Interval::MICROS_PER_SEC;
	for (int32_t i = 0; i < scale && unit > 1; i++) {
		unit /= 10;
	}
	return FloorTo(value, unit);
}

//! No time passes midnight and no date the year 9999: there SQL Server cuts
void ScaleTime(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<dtime_t, int32_t, dtime_t>(
	    args.data[0], args.data[1], result, args.size(), [](dtime_t value, int32_t scale) {
		    const auto rounded = Round(value.value, scale);
		    return dtime_t(rounded >= Interval::MICROS_PER_DAY ? Cut(value.value, scale) : rounded);
	    });
}

void ScaleTimestamp(DataChunk &args, ExpressionState &, Vector &result) {
	static const int64_t END = Timestamp::FromDatetime(Date::FromDate(10000, 1, 1), dtime_t(0)).value;
	BinaryExecutor::Execute<timestamp_t, int32_t, timestamp_t>(
	    args.data[0], args.data[1], result, args.size(), [](timestamp_t value, int32_t scale) {
		    if (!value.IsFinite()) {
			    return value;
		    }
		    const auto rounded = Round(value.value, scale);
		    return timestamp_t(value.value < END && rounded >= END ? Cut(value.value, scale) : rounded);
	    });
}

void DaysAsDatetime(DataChunk &args, ExpressionState &, Vector &result) {
	const bool can_try = args.ColumnCount() > 1;
	auto values = args.data[0].Values<double>();
	auto writer = FlatVector::Writer<timestamp_t>(result, args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		const auto days = entry.GetValue();
		if (days >= FIRST_DATETIME && days < END_OF_DATETIME) {
			const auto ticks = std::round(days * TICKS_PER_DAY);
			const auto millis = static_cast<int64_t>(std::round(ticks * 10 / 3));
			writer.WriteValue(timestamp_t(FIRST_DAY * Interval::MICROS_PER_DAY + millis * Interval::MICROS_PER_MSEC));
		} else if (can_try) {
			writer.WriteNull();
		} else {
			throw OutOfRangeException("Arithmetic overflow error converting expression to data type datetime.");
		}
	}
}

void TimeAsDatetime(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<dtime_t, timestamp_t>(args.data[0], result, args.size(), [](dtime_t value) {
		return timestamp_t(FIRST_DAY * Interval::MICROS_PER_DAY + value.value);
	});
}

void TimeOfInstant(DataChunk &args, ExpressionState &, Vector &result) {
	auto values = args.data[0].Values<timestamp_t>();
	auto writer = FlatVector::Writer<dtime_t>(result, args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		auto entry = values[i];
		if (entry.IsValid() && entry.GetValue().IsFinite()) {
			const auto micros = entry.GetValue().value;
			writer.WriteValue(dtime_t(micros - FloorTo(micros, Interval::MICROS_PER_DAY)));
		} else {
			writer.WriteNull();
		}
	}
}

//! A number is read as a double, which holds a tick of any day
void ResolveDatetime(ResolveScalarFunctionTypesInput &input) {
	auto &function = input.GetBoundFunction();
	auto &type = input.GetArgumentType(0);
	if (type.IsNumeric() || type.id() == LogicalTypeId::BOOLEAN) {
		function.GetArguments()[0] = LogicalType::DOUBLE;
		function.SetFunctionCallback(DaysAsDatetime);
	} else if (type.id() == LogicalTypeId::TIME) {
		function.SetFunctionCallback(TimeAsDatetime);
	}
}

unique_ptr<Expression> BindDatetime(FunctionBindExpressionInput &input) {
	const auto id = input.children[0]->GetReturnType().id();
	return id == LogicalTypeId::DOUBLE || id == LogicalTypeId::TIME ? nullptr : std::move(input.children[0]);
}

unique_ptr<Expression> BindTime(FunctionBindExpressionInput &input) {
	const auto id = input.children[0]->GetReturnType().id();
	return id == LogicalTypeId::TIMESTAMP_TZ ? nullptr : std::move(input.children[0]);
}

} // namespace

void RegisterTsqlTime(ExtensionLoader &loader) {
	ScalarFunctionSet scale("tsql_time_scale");
	scale.AddFunction(ScalarFunction({LogicalType::TIME, LogicalType::INTEGER}, LogicalType::TIME, ScaleTime));
	for (auto &type : {LogicalType(LogicalType::TIMESTAMP), LogicalType(LogicalType::TIMESTAMP_TZ)}) {
		scale.AddFunction(ScalarFunction({type, LogicalType::INTEGER}, type, ScaleTimestamp));
	}
	loader.RegisterFunction(std::move(scale));

	ScalarFunctionSet datetime("tsql_datetime");
	for (auto &arguments : vector<vector<LogicalType>> {{LogicalType::ANY}, {LogicalType::ANY, LogicalType::BOOLEAN}}) {
		ScalarFunction overload(arguments, LogicalType::TIMESTAMP, DaysAsDatetime);
		overload.SetResolveTypesCallback(ResolveDatetime);
		overload.SetBindExpressionCallback(BindDatetime);
		overload.SetFallible();
		datetime.AddFunction(std::move(overload));
	}
	loader.RegisterFunction(std::move(datetime));

	ScalarFunction time("tsql_time", {LogicalType::ANY}, LogicalType::TIME, TimeOfInstant);
	time.SetBindExpressionCallback(BindTime);
	loader.RegisterFunction(std::move(time));
}

} // namespace tsql
} // namespace duckdb
