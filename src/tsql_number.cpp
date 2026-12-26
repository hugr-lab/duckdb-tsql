#include "tsql_number.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"

namespace duckdb {
namespace tsql {

namespace {

constexpr const char *NAMES[] = {"",        "tinyint", "smallint", "int",        "bigint", "bit",
                                 "decimal", "real",    "float",    "smallmoney", "money"};
//! A number with fewer digits and no exponent fits in a real
constexpr idx_t REAL_DIGITS = 38;

enum class Reading : uint8_t { NO_NUMBER, TOO_LARGE, AS_WRITTEN, REWRITTEN };

//! Goes over a text without the blanks around it. Only the blank itself counts as one
class NumberReader {
public:
	NumberReader(const char *data, idx_t size) : position(data), end(data + size) {
		SkipBlanks();
		while (end > position && end[-1] == ' ') {
			end--;
		}
	}

	bool AtEnd() const {
		return position == end;
	}
	void SkipBlanks() {
		while (position < end && *position == ' ') {
			position++;
		}
	}
	bool Take(char sign) {
		if (position == end || *position != sign) {
			return false;
		}
		position++;
		return true;
	}
	bool TakeSign(bool &negative) {
		negative = Take('-');
		return negative || Take('+');
	}
	bool TakeDigit(uint8_t &digit) {
		if (position == end || !StringUtil::CharacterIsDigit(*position)) {
			return false;
		}
		digit = static_cast<uint8_t>(*position++ - '0');
		return true;
	}
	idx_t SkipDigits() {
		auto begin = position;
		while (position < end && StringUtil::CharacterIsDigit(*position)) {
			position++;
		}
		return static_cast<idx_t>(position - begin);
	}
	bool Is(const char *word) const {
		return StringUtil::CIEquals(string(position, end), word);
	}
	string Rest() const {
		return string(position, end);
	}

private:
	const char *position;
	const char *end;
};

//! Blanks, a sign, digits. Nothing at all is 0, a sign alone too
Reading ReadWhole(const string_t &text, int64_t &result) {
	NumberReader reader(text.GetData(), text.GetSize());
	bool negative;
	if (reader.TakeSign(negative)) {
		reader.SkipBlanks();
	}
	const uint64_t limit = static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()) + (negative ? 1 : 0);
	uint64_t value = 0;
	bool fits = true;
	uint8_t digit;
	while (reader.TakeDigit(digit)) {
		fits = fits && value <= (limit - digit) / 10;
		value = fits ? value * 10 + digit : 0;
	}
	if (!reader.AtEnd()) {
		return Reading::NO_NUMBER;
	}
	if (!fits) {
		return Reading::TOO_LARGE;
	}
	result = static_cast<int64_t>(negative ? 0 - value : value);
	return Reading::REWRITTEN;
}

//! true, false, or a whole number of any size
Reading ReadBit(NumberReader reader, string &result) {
	bool negative;
	if (reader.Is("true") || reader.Is("false")) {
		result = StringUtil::Lower(reader.Rest());
		return Reading::REWRITTEN;
	}
	if (reader.TakeSign(negative)) {
		reader.SkipBlanks();
	}
	bool is_set = false;
	uint8_t digit;
	while (reader.TakeDigit(digit)) {
		is_set = is_set || digit != 0;
	}
	result = is_set ? "true" : "false";
	return reader.AtEnd() ? Reading::REWRITTEN : Reading::NO_NUMBER;
}

Reading ReadDecimal(NumberReader reader, string &result) {
	bool negative;
	const bool has_sign = reader.TakeSign(negative);
	auto unsigned_text = reader;
	reader.SkipBlanks();
	auto digits_text = reader;
	idx_t digits = reader.SkipDigits();
	if (reader.Take('.')) {
		digits += reader.SkipDigits();
	}
	if (digits == 0 || !reader.AtEnd()) {
		return Reading::NO_NUMBER;
	}
	uint8_t digit;
	if (!has_sign || unsigned_text.TakeDigit(digit) || unsigned_text.Take('.')) {
		return Reading::AS_WRITTEN;
	}
	// a blank after the sign
	result = (negative ? "-" : "") + digits_text.Rest();
	return Reading::REWRITTEN;
}

//! With an exponent, whose letter may be a d
Reading ReadFloat(NumberReader reader, TsqlNumber type, string &result) {
	if (reader.AtEnd()) {
		result = "0";
		return Reading::REWRITTEN;
	}
	const auto whole = reader;
	bool negative;
	reader.TakeSign(negative);
	idx_t digits = reader.SkipDigits();
	if (reader.Take('.')) {
		digits += reader.SkipDigits();
	}
	if (digits == 0) {
		return Reading::NO_NUMBER;
	}
	if (reader.AtEnd() && digits <= REAL_DIGITS) {
		return Reading::AS_WRITTEN;
	}
	if (!reader.AtEnd()) {
		const bool has_exponent = reader.Take('e') || reader.Take('E') || reader.Take('d') || reader.Take('D');
		reader.TakeSign(negative);
		if (!has_exponent || reader.SkipDigits() == 0 || !reader.AtEnd()) {
			return Reading::NO_NUMBER;
		}
	}
	result = whole.Rest();
	for (auto &letter : result) {
		letter = letter == 'd' || letter == 'D' ? 'e' : letter;
	}
	// DuckDB makes infinity of what is too large
	double value;
	if (!TryCast::Operation<string_t, double>(string_t(result), value, true) || !Value::DoubleIsFinite(value) ||
	    (type == TsqlNumber::REAL && !Value::FloatIsFinite(static_cast<float>(value)))) {
		return Reading::TOO_LARGE;
	}
	return Reading::REWRITTEN;
}

//! A sign and a $ in any order, and commas anywhere before the point, which say nothing
Reading ReadMoney(NumberReader reader, string &result) {
	bool negative = false;
	bool has_sign = false;
	bool has_currency = false;
	while (true) {
		reader.SkipBlanks();
		if (!has_sign && reader.TakeSign(negative)) {
			has_sign = true;
		} else if (!has_currency && reader.Take('$')) {
			has_currency = true;
		} else {
			break;
		}
	}
	result = negative ? "-0" : "0";
	uint8_t digit;
	while (true) {
		if (reader.TakeDigit(digit)) {
			result += static_cast<char>('0' + digit);
		} else if (!reader.Take(',')) {
			break;
		}
	}
	if (reader.Take('.')) {
		result += '.';
		while (reader.TakeDigit(digit)) {
			result += static_cast<char>('0' + digit);
		}
	}
	return reader.AtEnd() ? Reading::REWRITTEN : Reading::NO_NUMBER;
}

Reading ReadNumber(const string_t &text, TsqlNumber type, string &result) {
	NumberReader reader(text.GetData(), text.GetSize());
	switch (type) {
	case TsqlNumber::BIT:
		return ReadBit(reader, result);
	case TsqlNumber::DECIMAL:
		return ReadDecimal(reader, result);
	case TsqlNumber::REAL:
	case TsqlNumber::FLOAT:
		return ReadFloat(reader, type, result);
	case TsqlNumber::SMALLMONEY:
	case TsqlNumber::MONEY:
		return ReadMoney(reader, result);
	default:
		throw InternalException("tsql_number_text is not for whole numbers");
	}
}

//! SQL Server's words, by which the door finds its number of the error
[[noreturn]] void NotRead(const string_t &text, TsqlNumber type, Reading reading) {
	const string name = type == TsqlNumber::DECIMAL ? "numeric" : TsqlNumberName(type);
	if (reading == Reading::TOO_LARGE) {
		throw OutOfRangeException("Arithmetic overflow error converting expression to data type %s.", name);
	}
	switch (type) {
	case TsqlNumber::MONEY:
		throw ConversionException("Cannot convert a char value to money. The char value has incorrect syntax.");
	case TsqlNumber::SMALLMONEY:
		throw ConversionException("Cannot convert char value to smallmoney. The char value has incorrect syntax.");
	case TsqlNumber::BIGINT:
	case TsqlNumber::DECIMAL:
	case TsqlNumber::REAL:
	case TsqlNumber::FLOAT:
		throw ConversionException("Error converting data type varchar to %s.", name);
	default:
		throw ConversionException("Conversion failed when converting the varchar value '%s' to data type %s.",
		                          text.GetString(), name);
	}
}

//===--------------------------------------------------------------------===//
// The functions
//===--------------------------------------------------------------------===//

struct NumberData : public FunctionData {
	explicit NumberData(TsqlNumber type_p) : type(type_p) {
	}

	TsqlNumber type;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<NumberData>(type);
	}
	bool Equals(const FunctionData &other) const override {
		return type == other.Cast<NumberData>().type;
	}
};

TsqlNumber TypeOf(ExpressionState &state) {
	return state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<NumberData>().type;
}

unique_ptr<FunctionData> BindNumber(BindScalarFunctionInput &input) {
	auto &written = *input.GetArguments()[1];
	if (!written.IsFoldable()) {
		throw BinderException("%s: the type has to be a constant", input.GetBoundFunction().GetName());
	}
	auto name = ExpressionExecutor::EvaluateScalar(input.GetClientContext(), written).ToString();
	const bool wants_whole = input.GetBoundFunction().GetReturnType().id() == LogicalTypeId::BIGINT;
	for (idx_t i = 1; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
		const auto type = static_cast<TsqlNumber>(i);
		if (name == NAMES[i] && TsqlIsWhole(type) == wants_whole) {
			return make_uniq<NumberData>(type);
		}
	}
	throw BinderException("%s has no type \"%s\"", input.GetBoundFunction().GetName(), name);
}

//! The last bytes, as many as the type has, the high one first
int64_t BytesAsWhole(const string_t &bytes, TsqlNumber type) {
	const idx_t width = type == TsqlNumber::TINYINT    ? 1
	                    : type == TsqlNumber::SMALLINT ? 2
	                    : type == TsqlNumber::INT      ? 4
	                                                   : 8;
	const auto size = bytes.GetSize();
	uint64_t value = 0;
	for (idx_t i = size > width ? size - width : 0; i < size; i++) {
		value = (value << 8) | static_cast<uint8_t>(bytes.GetData()[i]);
	}
	switch (type) {
	case TsqlNumber::SMALLINT:
		return static_cast<int16_t>(value);
	case TsqlNumber::INT:
		return static_cast<int32_t>(value);
	default:
		return static_cast<int64_t>(value);
	}
}

void WholeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto type = TypeOf(state);
	const bool is_bytes = args.data[0].GetType().id() == LogicalTypeId::BLOB;
	const bool can_try = args.ColumnCount() > 2;
	auto values = args.data[0].Values<string_t>();
	auto writer = FlatVector::Writer<int64_t>(result, args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		auto value = values[i];
		if (!value.IsValid()) {
			writer.WriteNull();
			continue;
		}
		const string_t text = value.GetValue();
		if (is_bytes) {
			writer.WriteValue(BytesAsWhole(text, type));
			continue;
		}
		int64_t number = 0;
		auto reading = ReadWhole(text, number);
		if (reading == Reading::REWRITTEN) {
			writer.WriteValue(number);
		} else if (can_try) {
			writer.WriteNull();
		} else {
			NotRead(text, type, reading);
		}
	}
}

void NumberTextFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto type = TypeOf(state);
	const bool can_try = args.ColumnCount() > 2;
	auto values = args.data[0].Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, args.size());
	StringVector::AddHeapReference(result, args.data[0]);
	string number;
	for (idx_t i = 0; i < args.size(); i++) {
		auto value = values[i];
		if (!value.IsValid()) {
			writer.WriteNull();
			continue;
		}
		const string_t text = value.GetValue();
		auto reading = ReadNumber(text, type, number);
		if (reading == Reading::AS_WRITTEN) {
			writer.WriteStringRef(text);
		} else if (reading == Reading::REWRITTEN) {
			writer.WriteValue(string_t(number));
		} else if (can_try) {
			writer.WriteNull();
		} else {
			NotRead(text, type, reading);
		}
	}
}

//! An ENUM is a text for SQL Server
bool TakeText(FunctionBindExpressionInput &input) {
	auto &child = input.children[0];
	const auto id = child->GetReturnType().id();
	if (id == LogicalTypeId::ENUM) {
		child = BoundCastExpression::AddCastToType(input.context, std::move(child), LogicalType::VARCHAR);
		return true;
	}
	return id == LogicalTypeId::VARCHAR || id == LogicalTypeId::STRING_LITERAL;
}

unique_ptr<Expression> BindWhole(FunctionBindExpressionInput &input) {
	if (TakeText(input)) {
		return nullptr;
	}
	auto &child = input.children[0];
	switch (child->GetReturnType().id()) {
	case LogicalTypeId::BLOB:
		return nullptr;
	case LogicalTypeId::DECIMAL:
		if (DecimalType::GetScale(child->GetReturnType()) == 0) {
			return std::move(child);
		}
		break;
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		break;
	default:
		return std::move(child);
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(child));
	return FunctionBinder(input.context).BindScalarFunction(DEFAULT_SCHEMA, "trunc", std::move(children));
}

unique_ptr<Expression> BindNumberText(FunctionBindExpressionInput &input) {
	return TakeText(input) ? nullptr : std::move(input.children[0]);
}

} // namespace

bool TsqlIsWhole(TsqlNumber type) {
	return type >= TsqlNumber::TINYINT && type <= TsqlNumber::BIGINT;
}

const char *TsqlNumberName(TsqlNumber type) {
	return NAMES[static_cast<uint8_t>(type)];
}

bool TsqlNumberText(const string &written, TsqlNumber type, string &result) {
	const string_t text(written);
	Reading reading;
	if (TsqlIsWhole(type)) {
		int64_t number = 0;
		reading = ReadWhole(text, number);
		result = to_string(number);
	} else {
		reading = ReadNumber(text, type, result);
	}
	if (reading == Reading::AS_WRITTEN) {
		result = written;
	}
	return reading == Reading::AS_WRITTEN || reading == Reading::REWRITTEN;
}

void RegisterTsqlNumber(ExtensionLoader &loader) {
	auto add = [&](const char *name, const LogicalType &result, const scalar_function_t &function,
	               function_bind_expression_t bind) {
		ScalarFunctionSet set(name);
		for (auto &arguments :
		     vector<vector<LogicalType>> {{LogicalType::ANY, LogicalType::VARCHAR},
		                                  {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::BOOLEAN}}) {
			ScalarFunction overload(arguments, result, function, BindNumber);
			overload.SetBindExpressionCallback(bind);
			overload.SetFallible();
			set.AddFunction(std::move(overload));
		}
		loader.RegisterFunction(std::move(set));
	};
	add("tsql_whole", LogicalType::BIGINT, WholeFunction, BindWhole);
	add("tsql_number_text", LogicalType::VARCHAR, NumberTextFunction, BindNumberText);
}

} // namespace tsql
} // namespace duckdb
