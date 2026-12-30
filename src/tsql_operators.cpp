#include "tsql_operators.hpp"
#include "tsql_aggregate.hpp"
#include "tsql_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "utf8proc_wrapper.hpp"

#include <cmath>

namespace duckdb {
namespace tsql {

namespace {

constexpr uint8_t MAX_WIDTH = 38;
constexpr uint8_t MIN_SCALE = 6;

using arguments_t = vector<unique_ptr<Expression>>;

unique_ptr<Expression> Call(ClientContext &context, const char *name, arguments_t children, bool is_operator = false) {
	return FunctionBinder(context).BindScalarFunction(DEFAULT_SCHEMA, Identifier(name), std::move(children),
	                                                  is_operator);
}

//! A parameter without a type yet has that of the other side
void ResolveSame(ResolveScalarFunctionTypesInput &input) {
	for (idx_t i = 0; i < 2; i++) {
		auto &other = input.GetArgumentType(1 - i);
		if (input.GetArgumentType(i).id() == LogicalTypeId::UNKNOWN && other.id() != LogicalTypeId::UNKNOWN &&
		    other.id() != LogicalTypeId::SQLNULL) {
			input.GetBoundFunction().GetArguments()[i] = LogicalType::NormalizeType(other);
		}
	}
}

//! A text beside a number is read as a number of its type
void ReadTexts(ClientContext &context, arguments_t &children) {
	for (idx_t i = 0; i < 2; i++) {
		auto type = LogicalType::NormalizeType(children[1 - i]->GetReturnType());
		if (children[i]->GetReturnType().id() == LogicalTypeId::VARCHAR && type.IsNumeric()) {
			children[i] = BoundCastExpression::AddCastToType(context, std::move(children[i]), type);
		}
	}
}

void NotReplaced(DataChunk &, ExpressionState &, Vector &) {
	throw InternalException("the function is replaced when it is bound");
}

//===--------------------------------------------------------------------===//
// Division
//===--------------------------------------------------------------------===//

//! The decimal(p, s) a side of a division is
struct Precision {
	uint8_t width = 0;
	uint8_t scale = 0;
};

//! False for what is no decimal and no whole number
bool PrecisionOf(const Expression &expr, Precision &result) {
	auto &type = expr.GetReturnType();
	if (type.id() == LogicalTypeId::DECIMAL) {
		result.width = DecimalType::GetWidth(type);
		result.scale = DecimalType::GetScale(type);
		return true;
	}
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
		result.width = 3;
		return true;
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
		result.width = 5;
		return true;
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
		result.width = 10;
		return true;
	case LogicalTypeId::BIGINT:
		result.width = 19;
		return true;
	case LogicalTypeId::UBIGINT:
		result.width = 20;
		return true;
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		result.width = MAX_WIDTH;
		return true;
	default:
		return false;
	}
}

//! SQL Server's rule for a division, brought under 38 digits by giving up scale down to 6
Precision Divided(const Precision &left, const Precision &right) {
	const int32_t scale = MaxValue<int32_t>(MIN_SCALE, left.scale + right.width + 1);
	const int32_t whole = left.width - left.scale + right.scale;
	Precision result;
	if (whole + scale <= MAX_WIDTH) {
		result.width = UnsafeNumericCast<uint8_t>(whole + scale);
		result.scale = UnsafeNumericCast<uint8_t>(scale);
	} else {
		result.width = MAX_WIDTH;
		result.scale = UnsafeNumericCast<uint8_t>(MinValue(scale, MaxValue<int32_t>(MAX_WIDTH - whole, MIN_SCALE)));
	}
	return result;
}

//! left * 10^shift / right, cut towards zero. The product may have more digits than a hugeint, so it is a division by
//! hand
hugeint_t DivideDecimal(hugeint_t left, hugeint_t right, int32_t shift) {
	if (right == hugeint_t(0)) {
		throw InvalidInputException("Division by zero");
	}
	const bool negative = (left < hugeint_t(0)) != (right < hugeint_t(0));
	left = left < hugeint_t(0) ? -left : left;
	right = right < hugeint_t(0) ? -right : right;
	if (shift < 0) {
		left /= Hugeint::POWERS_OF_TEN[-shift];
		shift = 0;
	}
	if (shift <= 18 && left.upper == 0 && right.upper == 0) {
		const auto power = Hugeint::POWERS_OF_TEN[shift].lower;
		if (left.lower <= NumericLimits<uint64_t>::Maximum() / power) {
			// most numbers fit in 64 bits, where a division is many times faster
			auto quotient = Hugeint::Convert(left.lower * power / right.lower);
			return negative ? -quotient : quotient;
		}
	}
	auto result = left / right;
	auto rest = left % right;
	auto append = [&](hugeint_t digits, int32_t count) {
		if (!Hugeint::TryMultiply(result, Hugeint::POWERS_OF_TEN[count], result) ||
		    !Hugeint::TryAddInPlace(result, digits) || result >= Hugeint::POWERS_OF_TEN[MAX_WIDTH]) {
			throw OutOfRangeException("Arithmetic overflow error converting expression to data type decimal.");
		}
	};
	while (shift > 0) {
		const auto count = MinValue<int32_t>(shift, 18);
		hugeint_t product;
		if (Hugeint::TryMultiply(rest, Hugeint::POWERS_OF_TEN[count], product)) {
			append(product / right, count);
			rest = product % right;
			shift -= count;
			continue;
		}
		// one digit: ten times the rest, by doubling it, since ten times 38 digits do not fit
		hugeint_t digit(0);
		hugeint_t current(0);
		for (int32_t bit = 3; bit >= 0; bit--) {
			for (int32_t step = 0; step < ((10 >> bit) & 1) + 1; step++) {
				// first the double of what is there, then the rest once more where 10 has the bit
				const auto added = step == 0 ? current : rest;
				digit = step == 0 ? digit * hugeint_t(2) : digit;
				if (current >= right - added) {
					current = current - (right - added);
					digit += hugeint_t(1);
				} else {
					current += added;
				}
			}
		}
		append(digit, 1);
		rest = current;
		shift--;
	}
	return negative ? -result : result;
}

void DivideFunction(DataChunk &args, ExpressionState &, Vector &result) {
	const int32_t shift = DecimalType::GetScale(result.GetType()) - DecimalType::GetScale(args.data[0].GetType()) +
	                      DecimalType::GetScale(args.data[1].GetType());
	BinaryExecutor::Execute<hugeint_t, hugeint_t, hugeint_t>(
	    args.data[0], args.data[1], result, args.size(),
	    [&](hugeint_t left, hugeint_t right) { return DivideDecimal(left, right, shift); });
}

//! The third argument is a value of the result's type: nothing else says it here
unique_ptr<FunctionData> BindDivideDecimal(BindScalarFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	for (idx_t i = 0; i < 3; i++) {
		auto type = input.GetArguments()[i]->GetReturnType();
		const auto scale = type.id() == LogicalTypeId::DECIMAL ? DecimalType::GetScale(type) : uint8_t(0);
		function.GetArguments()[i] = LogicalType::DECIMAL(MAX_WIDTH, scale);
	}
	function.SetReturnType(function.GetArguments()[2]);
	return nullptr;
}

//! The third argument of tsql_divide, which the dialect writes
uint8_t WrittenDigits(ClientContext &context, const Expression &expression) {
	Value value;
	if (expression.IsFoldable() && ExpressionExecutor::TryEvaluateScalar(context, expression, value) &&
	    !value.IsNull()) {
		const auto digits = value.GetValue<int32_t>();
		if (digits >= 1) {
			// a hugeint has up to 39
			return UnsafeNumericCast<uint8_t>(MinValue<int32_t>(digits, MAX_WIDTH));
		}
	}
	throw BinderException("tsql_divide: the digits of a number must be a constant above 0");
}

unique_ptr<Expression> BindDivide(FunctionBindExpressionInput &input) {
	const uint8_t digits = input.children.size() == 3 ? WrittenDigits(input.context, *input.children[2]) : 0;
	arguments_t children;
	children.push_back(std::move(input.children[0]));
	children.push_back(std::move(input.children[1]));
	ReadTexts(input.context, children);
	auto is = [&](idx_t side, LogicalTypeId id) {
		return children[side]->GetReturnType().id() == id;
	};
	Precision sides[2];
	bool known[2];
	for (idx_t i = 0; i < 2; i++) {
		known[i] = PrecisionOf(*children[i], sides[i]);
	}
	const bool has_decimal = is(0, LogicalTypeId::DECIMAL) || is(1, LogicalTypeId::DECIMAL);
	for (idx_t i = 0; i < 2; i++) {
		if (is(i, LogicalTypeId::BOOLEAN)) {
			// a bit takes the type of the decimal beside it
			sides[i] = sides[1 - i];
			known[i] = known[1 - i];
		} else if (input.children.size() == 3 && is(1 - i, LogicalTypeId::DECIMAL) && !is(i, LogicalTypeId::DECIMAL)) {
			// a number as it is written: 100 is a numeric(3, 0), CAST(100 AS int) is not
			sides[i].width = digits;
		}
	}
	if (!has_decimal || !known[0] || !known[1]) {
		return Call(input.context, "//", std::move(children), true);
	}
	const auto divided = Divided(sides[0], sides[1]);
	for (idx_t i = 0; i < 2; i++) {
		children[i] = BoundCastExpression::AddCastToType(input.context, std::move(children[i]),
		                                                 LogicalType::DECIMAL(MAX_WIDTH, sides[i].scale));
	}
	children.push_back(make_uniq<BoundConstantExpression>(Value::DECIMAL(hugeint_t(0), MAX_WIDTH, divided.scale)));
	auto result = Call(input.context, "tsql_divide_decimal", std::move(children));
	return BoundCastExpression::AddCastToType(input.context, std::move(result),
	                                          LogicalType::DECIMAL(divided.width, divided.scale));
}

//===--------------------------------------------------------------------===//
// XOR
//===--------------------------------------------------------------------===//

unique_ptr<Expression> BindXor(FunctionBindExpressionInput &input) {
	arguments_t children;
	bool bits = true;
	ReadTexts(input.context, input.children);
	for (auto &child : input.children) {
		auto id = child->GetReturnType().id();
		bits = bits && (id == LogicalTypeId::BOOLEAN || id == LogicalTypeId::SQLNULL);
	}
	for (auto &child : input.children) {
		auto &type = child->GetReturnType();
		auto plain =
		    type.id() == LogicalTypeId::BOOLEAN ? LogicalType(LogicalType::TINYINT) : LogicalType::NormalizeType(type);
		child = BoundCastExpression::AddCastToType(input.context, std::move(child), plain);
		children.push_back(std::move(child));
	}
	auto result = Call(input.context, "xor", std::move(children));
	return bits ? BoundCastExpression::AddCastToType(input.context, std::move(result), LogicalType::BOOLEAN)
	            : std::move(result);
}

//===--------------------------------------------------------------------===//
// LIKE
//===--------------------------------------------------------------------===//

int32_t NextCodePoint(const char *data, idx_t size, idx_t &position) {
	int32_t length = 1;
	auto result = Utf8Proc::UTF8ToCodepoint(data + position, length, size - position);
	position += UnsafeNumericCast<idx_t>(MaxValue<int32_t>(length, 1));
	return result;
}

//! A pattern taken apart: the signs of it one by one
class LikePattern {
public:
	LikePattern(const string_t &pattern, const string_t *escape) {
		vector<int32_t> signs;
		Read(pattern, signs);
		int32_t escape_sign = -1;
		if (escape) {
			vector<int32_t> read;
			Read(*escape, read);
			if (read.size() != 1) {
				throw InvalidInputException("The invalid escape character \"%s\" was specified in a LIKE predicate.",
				                            escape->GetString());
			}
			escape_sign = read[0];
		}
		for (idx_t i = 0; i < signs.size(); i++) {
			Part part;
			if (signs[i] == escape_sign) {
				if (++i == signs.size()) {
					never = true;
					return;
				}
				Add(part, signs[i], signs[i]);
			} else if (signs[i] == '%') {
				part.is_run = true;
			} else if (signs[i] == '_') {
				part.negated = true; // anything but nothing
			} else if (signs[i] == '[') {
				if (!ReadSet(signs, escape_sign, i, part)) {
					never = true;
					return;
				}
			} else {
				Add(part, signs[i], signs[i]);
			}
			parts.push_back(part);
		}
	}

	bool Matches(const string_t &text, optional_ptr<ClientContext> context) const {
		if (never) {
			return false;
		}
		auto data = text.GetData();
		const auto size = text.GetSize();
		idx_t position = 0;
		idx_t part = 0;
		// where to try again: a run of % takes one sign more
		idx_t run_part = DConstants::INVALID_INDEX;
		idx_t run_position = 0;
		idx_t compared_in_vain = 0;
		while (true) {
			if (part < parts.size() && parts[part].is_run) {
				run_part = ++part;
				run_position = position;
				continue;
			}
			if (part == parts.size() && position == size) {
				return true;
			}
			if (part < parts.size() && position < size) {
				auto next = position;
				if (Matches(parts[part], NextCodePoint(data, size, next))) {
					position = next;
					part++;
					continue;
				}
			}
			if (run_part == DConstants::INVALID_INDEX || run_position >= size) {
				return false;
			}
			// a long text may take its length squared: a cancel does not wait for that
			compared_in_vain += position - run_position;
			if (compared_in_vain >= STANDARD_VECTOR_SIZE && context) {
				compared_in_vain = 0;
				context->InterruptCheck();
			}
			NextCodePoint(data, size, run_position);
			position = run_position;
			part = run_part;
		}
	}

private:
	struct Part {
		bool is_run = false;
		bool negated = false;
		//! Nearly always the only range, or none
		int32_t first = 1;
		int32_t last = 0;
		//! The others, in the list all parts share: a long pattern does not take an allocation for every sign
		idx_t more_begin = 0;
		idx_t more_end = 0;
	};
	vector<Part> parts;
	vector<pair<int32_t, int32_t>> more;
	//! An unclosed [ and an escape before nothing
	bool never = false;

	void Add(Part &part, int32_t first, int32_t last) {
		if (part.first > part.last) {
			part.first = first;
			part.last = last;
			return;
		}
		if (part.more_begin == part.more_end) {
			part.more_begin = more.size();
		}
		more.emplace_back(first, last);
		part.more_end = more.size();
	}

	bool Matches(const Part &part, int32_t sign) const {
		if (sign >= part.first && sign <= part.last) {
			return !part.negated;
		}
		for (idx_t i = part.more_begin; i < part.more_end; i++) {
			if (sign >= more[i].first && sign <= more[i].second) {
				return !part.negated;
			}
		}
		return part.negated;
	}

	static void Read(const string_t &text, vector<int32_t> &result) {
		for (idx_t position = 0; position < text.GetSize();) {
			result.push_back(NextCodePoint(text.GetData(), text.GetSize(), position));
		}
	}

	//! [abc], [a-z], [^a]; i stands at [ and is left at ]. The first ] ends it, so [] matches nothing
	bool ReadSet(const vector<int32_t> &signs, int32_t escape_sign, idx_t &i, Part &part) {
		i++;
		if (i < signs.size() && signs[i] == '^' && signs[i] != escape_sign) {
			part.negated = true;
			i++;
		}
		auto read = [&](int32_t &sign) {
			if (signs[i] == escape_sign && i + 1 < signs.size()) {
				i++;
			}
			sign = signs[i++];
		};
		while (i < signs.size() && signs[i] != ']') {
			int32_t first;
			read(first);
			auto last = first;
			if (i + 1 < signs.size() && signs[i] == '-' && signs[i] != escape_sign && signs[i + 1] != ']') {
				i++;
				read(last);
			}
			Add(part, first, last);
		}
		return i < signs.size();
	}
};

//! Most patterns are the same for every row
class LikeCache {
public:
	const LikePattern &Get(const string_t &pattern, const string_t *escape) {
		if (!compiled || pattern != string_t(text) || (escape && *escape != string_t(escape_text))) {
			compiled = make_uniq<LikePattern>(pattern, escape);
			text = pattern.GetString();
			escape_text = escape ? escape->GetString() : string();
		}
		return *compiled;
	}

private:
	unique_ptr<LikePattern> compiled;
	string text;
	string escape_text;
};

optional_ptr<ClientContext> ContextOf(ExpressionState &state) {
	if (!state.HasContext()) {
		return nullptr;
	}
	return state.GetContext();
}

void LikeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto context = ContextOf(state);
	LikeCache cache;
	BinaryExecutor::Execute<string_t, string_t, bool>(
	    args.data[0], args.data[1], result, args.size(),
	    [&](string_t text, string_t pattern) { return cache.Get(pattern, nullptr).Matches(text, context); });
}

void LikeEscapeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto context = ContextOf(state);
	LikeCache cache;
	TernaryExecutor::Execute<string_t, string_t, string_t, bool>(
	    args.data[0], args.data[1], args.data[2], result, [&](string_t text, string_t pattern, string_t escape) {
		    return cache.Get(pattern, &escape).Matches(text, context);
	    });
}

//! DuckDB's LIKE where the pattern is known by now and has no [. With an escape DuckDB's rules differ
unique_ptr<Expression> BindLike(FunctionBindExpressionInput &input) {
	auto &pattern = *input.children[1];
	if (input.children.size() != 2 || !pattern.IsFoldable()) {
		return nullptr;
	}
	auto value = ExpressionExecutor::EvaluateScalar(input.context, pattern);
	if (!value.IsNull() && StringUtil::Contains(value.ToString(), "[")) {
		return nullptr;
	}
	arguments_t children;
	for (auto &child : input.children) {
		children.push_back(std::move(child));
	}
	return Call(input.context, "~~", std::move(children), true);
}

//===--------------------------------------------------------------------===//
// SOUNDEX
//===--------------------------------------------------------------------===//

void SoundexFunction(DataChunk &args, ExpressionState &, Vector &result) {
	//                         ABCDEFGHIJKLMNOPQRSTUVWXYZ
	static const char CODES[] = "01230120022455012623010202";
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [](string_t text) {
		char code[] = {'0', '0', '0', '0'};
		idx_t length = 0;
		char previous = '0';
		for (idx_t i = 0; i < text.GetSize() && length < 4; i++) {
			const auto letter = StringUtil::CharacterToUpper(text.GetData()[i]);
			if (letter < 'A' || letter > 'Z') {
				break;
			}
			const auto digit = CODES[letter - 'A'];
			if (i == 0) {
				code[length++] = letter;
			} else if (digit != '0' && digit != previous) {
				code[length++] = digit;
			}
			previous = digit;
		}
		return string_t(code, 4); // short enough to stand in the value itself
	});
}

//===--------------------------------------------------------------------===//
// CHARINDEX and STUFF
//===--------------------------------------------------------------------===//

//! Where the text goes on after so many characters; false when it has fewer
bool Skip(const string_t &text, int64_t characters, idx_t &position) {
	const auto data = text.GetData();
	const auto size = text.GetSize();
	for (; characters > 0 && position < size; characters--) {
		position++;
		while (position < size && (data[position] & 0xC0) == 0x80) {
			position++;
		}
	}
	return characters <= 0;
}

int64_t Characters(const char *data, idx_t size) {
	int64_t result = 0;
	for (idx_t i = 0; i < size; i++) {
		result += (data[i] & 0xC0) != 0x80;
	}
	return result;
}

//! CHARINDEX(find, text, start)
void CharindexFunction(DataChunk &args, ExpressionState &, Vector &result) {
	TernaryExecutor::Execute<string_t, string_t, int64_t, int64_t>(
	    args.data[0], args.data[1], args.data[2], result, [](string_t find, string_t text, int64_t start) -> int64_t {
		    start = MaxValue<int64_t>(start, 1);
		    idx_t from = 0;
		    if (find.GetSize() == 0 || !Skip(text, start - 1, from)) {
			    return 0;
		    }
		    const auto data = text.GetData() + from;
		    const auto found = FindStrInStr(const_uchar_ptr_cast(data), text.GetSize() - from,
		                                    const_uchar_ptr_cast(find.GetData()), find.GetSize());
		    return found == DConstants::INVALID_INDEX ? 0 : start + Characters(data, found);
	    });
}

//! STUFF(text, start, length, insert). NULL where SQL Server has it: a start outside of the text, a negative length
void StuffFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto texts = args.data[0].Values<string_t>();
	auto starts = args.data[1].Values<int64_t>();
	auto lengths = args.data[2].Values<int64_t>();
	auto inserts = args.data[3].Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		auto text = texts[i];
		auto start = starts[i];
		auto length = lengths[i];
		idx_t head = 0;
		if (!text.IsValid() || !start.IsValid() || !length.IsValid() || start.GetValue() < 1 || length.GetValue() < 0 ||
		    !Skip(text.GetValue(), start.GetValue() - 1, head) || head == text.GetValue().GetSize()) {
			writer.WriteNull();
			continue;
		}
		auto value = text.GetValue();
		auto tail = head;
		Skip(value, length.GetValue(), tail);
		auto insert = inserts[i];
		const auto added = insert.IsValid() ? insert.GetValue() : string_t();
		auto &made = writer.WriteEmptyString(head + added.GetSize() + value.GetSize() - tail);
		auto target = made.GetDataWriteable();
		memcpy(target, value.GetData(), head);
		memcpy(target + head, added.GetData(), added.GetSize());
		memcpy(target + head + added.GetSize(), value.GetData() + tail, value.GetSize() - tail);
		made.Finalize();
	}
}

//===--------------------------------------------------------------------===//
// TOP n PERCENT
//===--------------------------------------------------------------------===//

//! How many of the rows TOP takes. In the order SQL Server computes it: 14.8 percent of 750 are 111, not 112
void TopPercentFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto given = args.data[1].Validity();
	for (idx_t i = 0; i < args.size(); i++) {
		if (!given.IsValid(i)) {
			throw InvalidInputException("A TOP or FETCH clause contains an invalid value.");
		}
	}
	BinaryExecutor::Execute<int64_t, double, int64_t>(
	    args.data[0], args.data[1], result, args.size(), [](int64_t rows, double percent) {
		    if (!(percent >= 0 && percent <= 100)) {
			    throw OutOfRangeException("Percent values must be between 0 and 100.");
		    }
		    return static_cast<int64_t>(std::ceil(percent * static_cast<double>(rows) / 100));
	    });
}

ScalarFunction Replaced(vector<LogicalType> arguments, function_bind_expression_t bind) {
	ScalarFunction function(std::move(arguments), LogicalType::ANY, NotReplaced);
	function.SetResolveTypesCallback(ResolveSame);
	function.SetBindExpressionCallback(bind);
	return function;
}

} // namespace

void RegisterTsqlOperators(ExtensionLoader &loader) {
	ScalarFunctionSet quotient("tsql_divide");
	quotient.AddFunction(Replaced({LogicalType::ANY, LogicalType::ANY}, BindDivide));
	quotient.AddFunction(Replaced({LogicalType::ANY, LogicalType::ANY, LogicalType::INTEGER}, BindDivide));
	loader.RegisterFunction(std::move(quotient));
	ScalarFunctionSet difference("tsql_xor");
	difference.AddFunction(Replaced({LogicalType::ANY, LogicalType::ANY}, BindXor));
	loader.RegisterFunction(std::move(difference));

	ScalarFunction divide("tsql_divide_decimal",
	                      {LogicalTypeId::DECIMAL, LogicalTypeId::DECIMAL, LogicalTypeId::DECIMAL},
	                      LogicalTypeId::DECIMAL, DivideFunction, BindDivideDecimal);
	divide.SetFallible();
	divide.SetResolveTypesCallback(TsqlResolveDecimals);
	loader.RegisterFunction(std::move(divide));

	ScalarFunctionSet like("tsql_like");
	vector<LogicalType> texts {LogicalType::VARCHAR, LogicalType::VARCHAR};
	ScalarFunction plain(texts, LogicalType::BOOLEAN, LikeFunction);
	plain.SetBindExpressionCallback(BindLike);
	plain.SetCollationHandling(FunctionCollationHandling::PUSH_COMBINABLE_COLLATIONS);
	like.AddFunction(std::move(plain));
	texts.push_back(LogicalType::VARCHAR);
	ScalarFunction escaped(texts, LogicalType::BOOLEAN, LikeEscapeFunction);
	escaped.SetFallible();
	escaped.SetCollationHandling(FunctionCollationHandling::PUSH_COMBINABLE_COLLATIONS);
	like.AddFunction(std::move(escaped));
	loader.RegisterFunction(std::move(like));

	ScalarFunction percent("tsql_top_percent", {LogicalType::BIGINT, LogicalType::DOUBLE}, LogicalType::BIGINT,
	                       TopPercentFunction);
	percent.SetFallible();
	percent.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(std::move(percent));

	TsqlTextInfo code;
	code.length = 4;
	loader.RegisterFunction(ScalarFunction("tsql_soundex", {LogicalType::VARCHAR}, TsqlText(code), SoundexFunction));

	ScalarFunction charindex("tsql_charindex", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT},
	                         LogicalType::BIGINT, CharindexFunction);
	charindex.SetCollationHandling(FunctionCollationHandling::PUSH_COMBINABLE_COLLATIONS);
	loader.RegisterFunction(std::move(charindex));
	ScalarFunction stuff("tsql_stuff",
	                     {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
	                     LogicalType::VARCHAR, StuffFunction);
	stuff.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(std::move(stuff));
}

} // namespace tsql
} // namespace duckdb
