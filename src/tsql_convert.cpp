#include "tsql_convert.hpp"
#include "tsql_text.hpp"
#include "tsql_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"

namespace duckdb {
namespace tsql {

namespace {

//! CAST, and CONVERT without a style
constexpr int32_t NO_STYLE = NumericLimits<int32_t>::Minimum();

const char *const MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
constexpr int32_t MAX_VARCHAR = 8000;

bool IsText(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR || type.id() == LogicalTypeId::STRING_LITERAL;
}

bool IsUntyped(const LogicalType &type) {
	return type.id() == LogicalTypeId::UNKNOWN;
}

//! A parameter without a type yet is a text where a style is applied, as in SQL Server
void ResolveStyled(ResolveScalarFunctionTypesInput &input) {
	if (IsUntyped(input.GetArgumentType(0))) {
		input.GetBoundFunction().GetArguments()[0] = LogicalType::VARCHAR;
	}
}

//! Beside something with a type it has that type, but not the length of a text: its value may be a longer one
void ResolveAdd(ResolveScalarFunctionTypesInput &input) {
	for (idx_t i = 0; i < 2; i++) {
		auto &other = input.GetArgumentType(1 - i);
		if (IsUntyped(input.GetArgumentType(i)) && !IsUntyped(other) && other.id() != LogicalTypeId::SQLNULL) {
			input.GetBoundFunction().GetArguments()[i] =
			    IsText(other) ? LogicalType(LogicalType::VARCHAR) : LogicalType::NormalizeType(other);
		}
	}
}

//! What the text of a number may not do is lose its end: such a text says so by its type
void ResolveFormat(ResolveScalarFunctionTypesInput &input) {
	ResolveStyled(input);
	switch (input.GetArgumentType(0).id()) {
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::UUID:
		input.GetBoundFunction().SetReturnType(TsqlWholeText());
		break;
	default:
		break;
	}
}

bool IsBinary(const LogicalType &type) {
	return type.id() == LogicalTypeId::BLOB;
}

//===--------------------------------------------------------------------===//
// tsql_format: dates, times, bytes, floats and uniqueidentifier as text
//===--------------------------------------------------------------------===//

//! A value of a date or time type, in parts
struct Moment {
	bool has_date = false;
	bool has_time = false;
	//! In UTC, as the door sends it
	bool has_zone = false;
	int32_t year = 0;
	int32_t month = 0;
	int32_t day = 0;
	int32_t hour = 0;
	int32_t minute = 0;
	int32_t second = 0;
	//! In 100 ns, and how many digits of it the type has
	int32_t fraction = 0;
	int32_t digits = 0;

	void SetDate(date_t date) {
		has_date = true;
		Date::Convert(date, year, month, day);
	}
	void SetTime(dtime_t time, int32_t digits_p) {
		has_time = true;
		digits = digits_p;
		int32_t micros;
		Time::Convert(time, hour, minute, second, micros);
		fraction = micros * 10;
	}
};

bool ReadMoment(date_t value, const LogicalType &, Moment &result) {
	if (!value.IsFinite()) {
		return false;
	}
	result.SetDate(value);
	return true;
}

bool ReadMoment(dtime_t value, const LogicalType &, Moment &result) {
	result.SetTime(value, 6);
	return true;
}

//! The other timestamps have the same representation, in their own unit
bool ReadMoment(timestamp_t value, const LogicalType &type, Moment &result) {
	if (!value.IsFinite()) {
		return false;
	}
	auto micros = value;
	int32_t digits = 6;
	int32_t hundreds = 0;
	switch (type.id()) {
	case LogicalTypeId::TIMESTAMP_SEC:
		micros = Timestamp::FromEpochSeconds(value.value);
		digits = 0;
		break;
	case LogicalTypeId::TIMESTAMP_MS:
		micros = Timestamp::FromEpochMs(value.value);
		digits = 3;
		break;
	case LogicalTypeId::TIMESTAMP_NS: {
		auto nanos = value.value % 1000;
		nanos += nanos < 0 ? 1000 : 0;
		micros = timestamp_t((value.value - nanos) / 1000);
		hundreds = UnsafeNumericCast<int32_t>(nanos / 100);
		digits = 7;
		break;
	}
	case LogicalTypeId::TIMESTAMP_TZ:
		result.has_zone = true;
		digits = 7;
		break;
	default:
		break;
	}
	date_t date;
	dtime_t time;
	Timestamp::Convert(micros, date, time);
	result.SetDate(date);
	result.SetTime(time, digits);
	result.fraction += hundreds;
	return true;
}

string Fraction(const Moment &moment) {
	if (moment.digits == 0) {
		return string();
	}
	return "." + StringUtil::Format("%07d", moment.fraction).substr(0, UnsafeNumericCast<idx_t>(moment.digits));
}

string Clock(const Moment &moment) {
	return StringUtil::Format("%02d:%02d:%02d", moment.hour, moment.minute, moment.second);
}

//! 3:04 of 15:04, with a space before it where a date stands
string HalfDay(const Moment &moment, bool padded) {
	auto hour = moment.hour % 12 == 0 ? 12 : moment.hour % 12;
	return StringUtil::Format(padded ? "%2d:%02d" : "%d:%02d", hour, moment.minute);
}

//! The date in the order of the style, or nothing when the style has none
string DateIn(const Moment &moment, int32_t style) {
	const bool century = style >= 100;
	auto year = century ? StringUtil::Format("%04d", moment.year) : StringUtil::Format("%02d", moment.year % 100);
	auto month = StringUtil::Format("%02d", moment.month);
	auto day = StringUtil::Format("%02d", moment.day);
	string name = MONTHS[moment.month - 1];
	switch (century ? style - 100 : style) {
	case 1:
		return month + "/" + day + "/" + year;
	case 2:
		return year + "." + month + "." + day;
	case 3:
		return day + "/" + month + "/" + year;
	case 4:
		return day + "." + month + "." + year;
	case 5:
		return day + "-" + month + "-" + year;
	case 6:
		return day + " " + name + " " + year;
	case 7:
		return name + " " + day + ", " + year;
	case 10:
		return month + "-" + day + "-" + year;
	case 11:
		return year + "/" + month + "/" + day;
	case 12:
		return year + month + day;
	default:
		return string();
	}
}

[[noreturn]] void NoStyle(int32_t style, const LogicalType &from, const char *to) {
	throw ConversionException("The style %d is not supported for conversions from %s to %s.", style, from.ToString(),
	                          to);
}

//! False when the type has nothing the style shows. Throws for a style there is not
bool FormatMoment(const Moment &moment, int32_t style, const LogicalType &type, string &result) {
	string date;
	string time;
	string between = " ";
	string zone = moment.has_zone ? " +00:00" : "";
	const char *noon = moment.hour < 12 ? "AM" : "PM";
	switch (style) {
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 10:
	case 11:
	case 12:
	case 101:
	case 102:
	case 103:
	case 104:
	case 105:
	case 106:
	case 107:
	case 110:
	case 111:
	case 112:
	case 23:
		if (!moment.has_date) {
			return false;
		}
		result = style == 23 ? StringUtil::Format("%04d-%02d-%02d", moment.year, moment.month, moment.day)
		                     : DateIn(moment, style);
		return true;
	case 8:
	case 24:
	case 108:
	case 14:
	case 114:
		if (!moment.has_time) {
			return false;
		}
		result = Clock(moment) + (style == 14 || style == 114 ? Fraction(moment) : "") + zone;
		return true;
	case 0:
	case 100:
	case 9:
	case 109:
		date =
		    StringUtil::Format("%s %2d %04d", moment.has_date ? MONTHS[moment.month - 1] : "", moment.day, moment.year);
		time = HalfDay(moment, moment.has_date);
		if (style == 9 || style == 109) {
			time += StringUtil::Format(":%02d", moment.second) + Fraction(moment);
		}
		time += noon;
		break;
	case 13:
	case 113:
		date = moment.has_date ? DateIn(moment, 106) : "";
		time = Clock(moment) + Fraction(moment);
		break;
	case 22:
		date = moment.has_date ? DateIn(moment, 1) : "";
		time = HalfDay(moment, true) + StringUtil::Format(":%02d %s", moment.second, noon);
		break;
	case 20:
	case 120:
	case 21:
	case 25:
	case 121:
	case 126:
	case 127:
	case NO_STYLE:
		date = StringUtil::Format("%04d-%02d-%02d", moment.year, moment.month, moment.day);
		time = Clock(moment);
		if (style != 20 && style != 120 && (style < 126 || moment.fraction != 0)) {
			time += Fraction(moment);
		}
		if (style >= 126) {
			between = "T";
			zone = !moment.has_zone ? "" : style == 126 ? "+00:00" : "Z";
		}
		break;
	default:
		NoStyle(style, type, "a character string");
	}
	result = moment.has_date ? date : "";
	if (moment.has_time) {
		result += (moment.has_date ? between : "") + time + zone;
	}
	return true;
}

//! 2024-02-29 10:20:30.500000, what a date and a time are without a style. Most of them, and without a detour
bool WriteIso(const Moment &moment, string &result) {
	if (moment.has_date && (moment.year < 0 || moment.year > 9999)) {
		return false;
	}
	char buffer[40];
	idx_t size = 0;
	auto write = [&](int32_t number, idx_t digits, char after) {
		for (idx_t i = digits; i > 0; i--) {
			buffer[size + i - 1] = static_cast<char>('0' + number % 10);
			number /= 10;
		}
		size += digits;
		if (after) {
			buffer[size++] = after;
		}
	};
	if (moment.has_date) {
		write(moment.year, 4, '-');
		write(moment.month, 2, '-');
		write(moment.day, 2, moment.has_time ? ' ' : '\0');
	}
	if (moment.has_time) {
		write(moment.hour, 2, ':');
		write(moment.minute, 2, ':');
		write(moment.second, 2, moment.digits > 0 ? '.' : '\0');
		if (moment.digits > 0) {
			write(moment.fraction, 7, '\0');
			size -= 7 - UnsafeNumericCast<idx_t>(moment.digits);
		}
	}
	result.assign(buffer, size);
	if (moment.has_time && moment.has_zone) {
		result += " +00:00";
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Numbers
//===--------------------------------------------------------------------===//

//! A double by its decimal digits. SQL Server takes 17 of them and rounds those again, half away from zero
class DecimalDigits {
public:
	DecimalDigits(double value, idx_t count) {
		value = std::fabs(value);
		if (value >= 1 && value < 1e15 && value == std::floor(value)) {
			// a whole number is many times faster
			digits = to_string(static_cast<int64_t>(value));
			exponent = UnsafeNumericCast<int32_t>(digits.size()) - 1;
			digits.resize(17, '0');
		} else {
			// d.dddddddddddddddde+xx
			auto text = StringUtil::Format("%.16e", value);
			exponent = std::stoi(text.substr(text.find('e') + 1));
			digits = text[0] + text.substr(2, 16);
		}
		const bool up = count < digits.size() && digits[count] >= '5';
		digits.resize(count);
		if (!up) {
			return;
		}
		idx_t i = count;
		while (i > 0 && digits[i - 1] == '9') {
			digits[--i] = '0';
		}
		if (i > 0) {
			digits[i - 1]++;
		} else {
			digits = "1" + digits.substr(0, count - 1);
			exponent++;
		}
	}

	//! 1.234500e+006
	string Scientific() const {
		auto result = digits.substr(0, 1);
		if (digits.size() > 1) {
			result += "." + digits.substr(1);
		}
		return result + StringUtil::Format("e%s%03d", exponent < 0 ? "-" : "+", std::abs(exponent));
	}

	//! As short as it gets, and with an exponent where the digits do not reach
	string General() {
		const auto count = UnsafeNumericCast<int32_t>(digits.size());
		while (digits.size() > 1 && digits.back() == '0') {
			digits.pop_back();
		}
		if (exponent < -4 || exponent >= count) {
			return Scientific();
		}
		if (exponent < 0) {
			return "0." + string(UnsafeNumericCast<idx_t>(-exponent - 1), '0') + digits;
		}
		const auto whole = UnsafeNumericCast<idx_t>(exponent + 1);
		if (digits.size() <= whole) {
			return digits + string(whole - digits.size(), '0');
		}
		return digits.substr(0, whole) + "." + digits.substr(whole);
	}

private:
	string digits;
	int32_t exponent;
};

constexpr idx_t FLOAT_DIGITS = 6;

string FormatFloat(double value, int32_t style, bool is_real) {
	if (!Value::DoubleIsFinite(value)) {
		return Value::DOUBLE(value).ToString(); // SQL Server has none
	}
	const string sign = std::signbit(value) ? "-" : "";
	switch (style) {
	case 1:
		return sign + DecimalDigits(value, 8).Scientific();
	case 2:
		return sign + DecimalDigits(value, 16).Scientific();
	case 3:
		return sign + DecimalDigits(value, 17).Scientific();
	case 126:
		return sign + DecimalDigits(value, is_real ? 8 : 16).Scientific();
	default:
		break;
	}
	const auto whole = std::fabs(value);
	if (whole < 1e6 && whole == std::floor(whole)) {
		return sign + to_string(static_cast<int64_t>(whole));
	}
	return sign + DecimalDigits(value, FLOAT_DIGITS).General();
}

//! `value` in ten thousandths, with 2 decimals, or 4 where the style is 2 or 126. The other styles have commas
string FormatMoney(hugeint_t value, int32_t style) {
	const bool negative = value < hugeint_t(0);
	auto rest = (negative ? -value : value).lower; // 19 digits
	idx_t decimals = 4;
	if (style != 2 && style != 126) {
		rest = (rest + 50) / 100;
		decimals = 2;
	}
	auto digits = to_string(rest);
	if (digits.size() <= decimals) {
		digits = string(decimals + 1 - digits.size(), '0') + digits;
	}
	auto whole = digits.substr(0, digits.size() - decimals);
	if (style != 0 && decimals == 2) {
		for (auto i = UnsafeNumericCast<int64_t>(whole.size()) - 3; i > 0; i -= 3) {
			whole.insert(UnsafeNumericCast<idx_t>(i), ",");
		}
	}
	return (negative ? "-" : "") + whole + "." + digits.substr(digits.size() - decimals);
}

//! Calls `convert(value, style, result)` for every row. It returns false for a value the style has no text for, which
//! is NULL when the third argument is true
template <class T, class CONVERT>
void ConvertRows(DataChunk &args, Vector &result, CONVERT &&convert) {
	auto values = args.data[0].Values<T>();
	Vector none(Value::INTEGER(NO_STYLE), count_t(args.size()));
	auto styles = (args.ColumnCount() > 1 ? args.data[1] : none).Values<int32_t>();
	const bool can_try = args.ColumnCount() > 2;
	auto writer = FlatVector::Writer<string_t>(result, args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		auto value = values[i];
		auto style = styles[i];
		if (!value.IsValid() || !style.IsValid()) {
			writer.WriteNull();
			continue;
		}
		string text;
		bool success;
		try {
			success = convert(value.GetValue(), style.GetValue(), text);
			if (!success && !can_try) {
				throw ConversionException("Error converting data type %s with the style %d.",
				                          args.data[0].GetType().ToString(), style.GetValue());
			}
		} catch (ConversionException &) {
			if (!can_try) {
				throw;
			}
			success = false;
		}
		if (success) {
			writer.WriteValue(string_t(text));
		} else {
			writer.WriteNull();
		}
	}
}

template <class T>
void FormatRows(DataChunk &args, Vector &result) {
	auto &type = args.data[0].GetType();
	ConvertRows<T>(args, result, [&](T value, int32_t style, string &text) {
		Moment moment;
		if (ReadMoment(value, type, moment)) {
			return (style == NO_STYLE && WriteIso(moment, text)) || FormatMoment(moment, style, type, text);
		}
		text = Value::CreateValue<T>(value).ToString(); // infinity, which no style has
		return style == NO_STYLE;
	});
}

void FormatFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto &type = args.data[0].GetType();
	switch (type.id()) {
	case LogicalTypeId::DATE:
		FormatRows<date_t>(args, result);
		break;
	case LogicalTypeId::TIME:
		FormatRows<dtime_t>(args, result);
		break;
	case LogicalTypeId::FLOAT:
		ConvertRows<float>(args, result, [&](float value, int32_t style, string &text) {
			text = FormatFloat(value, style, true);
			return true;
		});
		break;
	case LogicalTypeId::DOUBLE:
		ConvertRows<double>(args, result, [&](double value, int32_t style, string &text) {
			text = FormatFloat(value, style, false);
			return true;
		});
		break;
	case LogicalTypeId::UUID:
		ConvertRows<hugeint_t>(args, result, [&](hugeint_t value, int32_t, string &text) {
			text = StringUtil::Upper(UUID::ToString(value));
			return true;
		});
		break;
	case LogicalTypeId::BLOB:
		ConvertRows<string_t>(args, result, [&](string_t value, int32_t style, string &text) {
			if (style < 0 || style > 2) {
				NoStyle(style, type, "a character string");
			}
			if (style == 0) {
				text = value.GetString();
				return Value::StringIsValid(text);
			}
			text = style == 1 ? "0x" : "";
			for (idx_t i = 0; i < value.GetSize(); i++) {
				text += StringUtil::Format("%02X", static_cast<uint8_t>(value.GetData()[i]));
			}
			return true;
		});
		break;
	default:
		FormatRows<timestamp_t>(args, result);
		break;
	}
}

void MoneyTextFunction(DataChunk &args, ExpressionState &, Vector &result) {
	ConvertRows<hugeint_t>(args, result, [&](hugeint_t value, int32_t style, string &text) {
		text = FormatMoney(value, style);
		return true;
	});
}

//! Anything else is the same text in DuckDB, a date and bytes without a style too
unique_ptr<Expression> BindFormat(FunctionBindExpressionInput &input) {
	switch (input.children[0]->GetReturnType().id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::BLOB:
		return input.children.size() > 1 ? nullptr : std::move(input.children[0]);
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::UUID:
		return nullptr;
	default:
		return std::move(input.children[0]);
	}
}

//===--------------------------------------------------------------------===//
// tsql_date_text: a text that holds a date
//===--------------------------------------------------------------------===//

//! What three numbers of a date are, by the style
enum class DateOrder : uint8_t {
	MONTH_FIRST,
	DAY_FIRST,
	YEAR_FIRST,
	ANY, // the year first when it has four digits, else the month
	NOT_NUMBERS
};

DateOrder OrderOf(int32_t style) {
	switch (style) {
	case 0:
		return DateOrder::ANY;
	case 1:
	case 101:
	case 10:
	case 110:
	case 22:
		return DateOrder::MONTH_FIRST;
	case 3:
	case 103:
	case 4:
	case 104:
	case 5:
	case 105:
		return DateOrder::DAY_FIRST;
	case 2:
	case 102:
	case 11:
	case 111:
	case 20:
	case 120:
	case 21:
	case 121:
	case 23:
	case 25:
	case 126:
	case 127:
		return DateOrder::YEAR_FIRST;
	case 6:
	case 106:
	case 7:
	case 107:
	case 8:
	case 108:
	case 9:
	case 109:
	case 100:
	case 12:
	case 112:
	case 13:
	case 113:
	case 14:
	case 114:
	case 24:
		return DateOrder::NOT_NUMBERS;
	default:
		NoStyle(style, LogicalType::VARCHAR, "a date");
	}
}

//! Goes through a text
struct TextReader {
	explicit TextReader(const string &text_p) : text(text_p) {
	}

	bool Ended() const {
		return position >= text.size();
	}
	char Peek() const {
		return Ended() ? '\0' : text[position];
	}
	bool Take(char expected) {
		if (Peek() != expected) {
			return false;
		}
		position++;
		return true;
	}
	void SkipSpaces() {
		while (StringUtil::CharacterIsSpace(Peek())) {
			position++;
		}
	}
	string Digits() {
		auto start = position;
		while (StringUtil::CharacterIsDigit(Peek())) {
			position++;
		}
		return text.substr(start, position - start);
	}
	string Letters() {
		auto start = position;
		while (StringUtil::CharacterIsAlpha(Peek())) {
			position++;
		}
		return text.substr(start, position - start);
	}
	string Rest() const {
		return text.substr(MinValue<idx_t>(position, text.size()));
	}

	const string &text;
	idx_t position = 0;
};

//! 1 to 12, or 0 for another word
int32_t MonthNamed(const string &word) {
	static const char *const NAMES[] = {"january", "february", "march",     "april",   "may",      "june",
	                                    "july",    "august",   "september", "october", "november", "december"};
	auto lower = StringUtil::Lower(word);
	for (int32_t i = 0; i < 12; i++) {
		if (lower == NAMES[i] || lower == string(NAMES[i]).substr(0, 3)) {
			return i + 1;
		}
	}
	return 0;
}

//! 26 is 2026 and 50 is 1950, as SQL Server's "two digit year cutoff" has it
string FullYear(const string &year) {
	return year.size() == 2 ? (year < "50" ? "20" : "19") + year : year;
}

//! hh:mm[:ss[.fraction]] [AM|PM] [zone] in ISO form, "" for nothing
bool ReadClock(TextReader &reader, string &result) {
	reader.SkipSpaces();
	if (reader.Ended()) {
		result.clear();
		return true;
	}
	auto hour = reader.Digits();
	if (hour.empty() || hour.size() > 2 || !reader.Take(':')) {
		return false;
	}
	auto minute = reader.Digits();
	string second = "00";
	string fraction;
	if (minute.size() != 2) {
		return false;
	}
	if (reader.Take(':')) {
		second = reader.Digits();
		if (second.size() != 2) {
			return false;
		}
		// 03:04:05:123 are milliseconds
		const bool milliseconds = reader.Peek() == ':';
		if (reader.Take(':') || reader.Take('.')) {
			fraction = reader.Digits();
			if (fraction.empty() || fraction.size() > (milliseconds ? 3 : 9)) {
				return false;
			}
			if (milliseconds) {
				fraction = string(3 - fraction.size(), '0') + fraction;
			}
		}
	}
	reader.SkipSpaces();
	auto number = std::stoi(hour);
	if (number > 23) {
		return false; // DuckDB reads 24:00 as the next day
	}
	auto before = reader.position;
	auto word = StringUtil::Upper(reader.Letters());
	if (word == "AM" || word == "PM") {
		if (number < 1 || number > 12) {
			return false;
		}
		number = number % 12 + (word == "PM" ? 12 : 0);
		reader.SkipSpaces();
	} else {
		reader.position = before;
	}
	// the zone is for DuckDB's cast to judge
	result = StringUtil::Format(" %02d:", number) + minute + ":" + second + (fraction.empty() ? "" : "." + fraction) +
	         reader.Rest();
	return true;
}

//! The date at the start of a text as yyyy-mm-dd. False when it is none in the order of the style
bool ReadDate(TextReader &reader, int32_t style, string &result) {
	auto order = OrderOf(style);
	auto first = reader.Digits();
	if (first.size() == 8 || first.size() == 6) {
		// yyyymmdd and yymmdd, whatever the style
		const auto year = first.size() - 4;
		result = FullYear(first.substr(0, year)) + "-" + first.substr(year, 2) + "-" + first.substr(year + 2);
		return true;
	}
	if (first.size() == 4 && reader.Rest().empty()) {
		result = first + "-01-01";
		return true;
	}
	vector<string> parts;
	int32_t month = 0;
	idx_t month_at = 0;
	if (!first.empty()) {
		parts.push_back(first);
	}
	while (parts.size() < 3) {
		// separators, one of them at most
		if (!parts.empty()) {
			reader.SkipSpaces();
			if (!reader.Take('/') && !reader.Take('-')) {
				if (!reader.Take('.')) {
					reader.Take(',');
				}
			}
			reader.SkipSpaces();
		}
		auto digits = reader.Digits();
		if (digits.empty()) {
			auto named = MonthNamed(reader.Letters());
			if (named == 0 || month != 0) {
				return false;
			}
			month = named;
			month_at = parts.size();
			digits = StringUtil::Format("%02d", month);
		}
		parts.push_back(digits);
	}
	idx_t year_at;
	idx_t day_at;
	if (month != 0) {
		// a name tells the month, and four digits the year
		vector<idx_t> others;
		for (idx_t i = 0; i < 3; i++) {
			if (i != month_at) {
				others.push_back(i);
			}
		}
		const bool year_first = parts[others[0]].size() == 4;
		year_at = others[year_first ? 0 : 1];
		day_at = others[year_first ? 1 : 0];
	} else {
		const bool year_first = parts[0].size() == 4;
		const bool iso = year_first && reader.Peek() == 'T'; // any style takes yyyy-mm-ddThh:mm:ss
		if (iso) {
			order = DateOrder::YEAR_FIRST;
		} else if (order == DateOrder::NOT_NUMBERS) {
			return false;
		}
		const bool any_year = iso || order == DateOrder::ANY;
		if (order == DateOrder::ANY) {
			order = year_first ? DateOrder::YEAR_FIRST : DateOrder::MONTH_FIRST;
		}
		year_at = order == DateOrder::YEAR_FIRST ? 0 : 2;
		month_at = order == DateOrder::MONTH_FIRST ? 0 : 1;
		day_at = order == DateOrder::YEAR_FIRST ? 2 : order == DateOrder::MONTH_FIRST ? 1 : 0;
		const bool short_year = style < 20 || style == 22;
		if (!any_year && parts[year_at].size() != (short_year ? 2 : 4)) {
			return false;
		}
	}
	auto &year = parts[year_at];
	auto &month_text = parts[month_at];
	auto &day = parts[day_at];
	if ((year.size() != 4 && year.size() != 2) || month_text.size() > 2 || day.size() > 2) {
		return false;
	}
	result = FullYear(year) + "-" + StringUtil::Format("%02d-%02d", std::stoi(month_text), std::stoi(day));
	return true;
}

//! What SQL Server makes of a text without a date
constexpr const char *FIRST_DAY = "1900-01-01";

//! yyyy-mm-dd, with hh:mm:ss after it: most texts are, and DuckDB reads them the same way
bool IsIsoDate(const string &text) {
	const string pattern = "0000-00-00 00:00:00";
	if (text.size() != 10 && text.size() != pattern.size()) {
		return false;
	}
	for (idx_t i = 0; i < text.size(); i++) {
		const bool matches = pattern[i] == '0' ? StringUtil::CharacterIsDigit(text[i]) : text[i] == pattern[i];
		if (!matches && !(i == 10 && text[i] == 'T')) {
			return false;
		}
	}
	return text.size() == 10 || text[11] < '2' || (text[11] == '2' && text[12] < '4');
}

bool DateText(const string &written, int32_t style, string &result) {
	OrderOf(style); // a style there is not is an error, whatever the text
	auto text = written;
	if (style == 0 && IsIsoDate(text)) {
		result = std::move(text);
		return true;
	}
	StringUtil::Trim(text);
	if (text.empty()) {
		result = FIRST_DAY;
		return true;
	}
	auto colon = text.find(':');
	if (colon != string::npos && colon <= 2) {
		// a time alone
		TextReader clock(text);
		if (!ReadClock(clock, result)) {
			return false;
		}
		// of this date where the type has one; a cast to a time takes the time
		result = FIRST_DAY + result;
		return true;
	}
	TextReader reader(text);
	string date;
	if (!ReadDate(reader, style, date)) {
		return false;
	}
	reader.Take('T');
	string clock;
	if (!ReadClock(reader, clock)) {
		return false;
	}
	result = date + clock;
	return true;
}

void DateTextFunction(DataChunk &args, ExpressionState &, Vector &result) {
	ConvertRows<string_t>(args, result, [&](string_t value, int32_t style, string &text) {
		if (!DateText(value.GetString(), style, text)) {
			throw ConversionException("Conversion failed when converting date and/or time from character string.");
		}
		return true;
	});
}

//===--------------------------------------------------------------------===//
// tsql_bytes: a text of hexadecimal digits
//===--------------------------------------------------------------------===//

int32_t HexDigit(char digit) {
	if (digit >= '0' && digit <= '9') {
		return digit - '0';
	}
	auto lower = StringUtil::CharacterToLower(digit);
	return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
}

void BytesFunction(DataChunk &args, ExpressionState &, Vector &result) {
	ConvertRows<string_t>(args, result, [&](string_t value, int32_t style, string &bytes) {
		if (style < 0 || style > 2) {
			NoStyle(style, LogicalType::VARCHAR, "varbinary");
		}
		auto text = value.GetString();
		if (style == 0) {
			bytes = text;
			return true;
		}
		if (style == 1) {
			if (!StringUtil::StartsWith(text, "0x") && !StringUtil::StartsWith(text, "0X")) {
				return false;
			}
			text = text.substr(2);
		}
		if (text.size() % 2 != 0) {
			return false;
		}
		for (idx_t i = 0; i < text.size(); i += 2) {
			auto high = HexDigit(text[i]);
			auto low = HexDigit(text[i + 1]);
			if (high < 0 || low < 0) {
				return false;
			}
			bytes += static_cast<char>(high * 16 + low);
		}
		return true;
	});
}

//! A date or bytes already
unique_ptr<Expression> BindFromText(FunctionBindExpressionInput &input) {
	if (IsText(input.children[0]->GetReturnType())) {
		return nullptr;
	}
	return std::move(input.children[0]);
}

//===--------------------------------------------------------------------===//
// tsql_add
//===--------------------------------------------------------------------===//

//! Two binaries of stated lengths
bool JoinedBinary(const LogicalType &left, const LogicalType &right, TsqlBinaryInfo &result) {
	TsqlBinaryInfo other;
	if (!TryGetTsqlBinary(left, result) || !TryGetTsqlBinary(right, other)) {
		return false;
	}
	const bool is_max = result.length == 0 || other.length == 0;
	result.fixed = false;
	result.length = is_max ? 0 : result.length + other.length;
	return !is_max && result.length <= MAX_VARCHAR;
}

unique_ptr<Expression> BindAdd(FunctionBindExpressionInput &input) {
	auto left = std::move(input.children[0]);
	auto right = std::move(input.children[1]);
	auto left_type = left->GetReturnType();
	auto right_type = right->GetReturnType();
	const bool left_null = left_type.id() == LogicalTypeId::SQLNULL;
	const bool right_null = right_type.id() == LogicalTypeId::SQLNULL;
	auto are = [&](bool (*matches)(const LogicalType &)) {
		return (matches(left_type) || left_null) && (matches(right_type) || right_null) && !(left_null && right_null);
	};
	const bool joins = are(IsText) || are(IsBinary);
	LogicalType joined;
	TsqlTextInfo text;
	TsqlBinaryInfo binary;
	if (joins) {
		if (JoinedBinary(left_type, right_type, binary)) {
			joined = TsqlBinary(binary);
		} else if (are(IsText) && TsqlTextOfJoined(*left, *right, text)) {
			joined = TsqlText(text);
		}
	} else if (IsText(left_type) && right_type.IsNumeric()) {
		left =
		    BoundCastExpression::AddCastToType(input.context, std::move(left), LogicalType::NormalizeType(right_type));
	} else if (IsText(right_type) && left_type.IsNumeric()) {
		right =
		    BoundCastExpression::AddCastToType(input.context, std::move(right), LogicalType::NormalizeType(left_type));
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(left));
	children.push_back(std::move(right));
	FunctionBinder binder(input.context);
	auto result = binder.BindScalarFunction(DEFAULT_SCHEMA, joins ? "||" : "+", std::move(children), true);
	return joined.id() == LogicalTypeId::INVALID
	           ? std::move(result)
	           : BoundCastExpression::AddCastToType(input.context, std::move(result), joined);
}

void NotReplaced(DataChunk &, ExpressionState &, Vector &) {
	throw InternalException("tsql_add is replaced when it is bound");
}

} // namespace

void RegisterTsqlConvert(ExtensionLoader &loader) {
	auto add = [&](const char *name, const LogicalType &result, const scalar_function_t &function,
	               function_bind_expression_t bind) {
		ScalarFunctionSet set(name);
		for (auto &arguments :
		     vector<vector<LogicalType>> {{LogicalType::ANY, LogicalType::INTEGER},
		                                  {LogicalType::ANY, LogicalType::INTEGER, LogicalType::BOOLEAN}}) {
			ScalarFunction overload(arguments, result, function);
			overload.SetResolveTypesCallback(ResolveStyled);
			overload.SetBindExpressionCallback(bind);
			overload.SetFallible();
			set.AddFunction(std::move(overload));
		}
		loader.RegisterFunction(std::move(set));
	};
	ScalarFunctionSet format("tsql_format");
	ScalarFunctionSet money("tsql_money_text");
	vector<LogicalType> arguments;
	for (auto type : {LogicalTypeId::ANY, LogicalTypeId::INTEGER, LogicalTypeId::BOOLEAN}) {
		arguments.push_back(LogicalType(type));
		ScalarFunction any(arguments, LogicalType::VARCHAR, FormatFunction);
		any.SetResolveTypesCallback(ResolveFormat);
		any.SetBindExpressionCallback(BindFormat);
		any.SetFallible();
		format.AddFunction(std::move(any));
		if (arguments.size() > 1) {
			auto of_money = arguments;
			of_money[0] = LogicalType::DECIMAL(19, 4);
			money.AddFunction(ScalarFunction(std::move(of_money), TsqlWholeText(), MoneyTextFunction));
		}
	}
	loader.RegisterFunction(std::move(format));
	loader.RegisterFunction(std::move(money));
	add("tsql_date_text", LogicalType::VARCHAR, DateTextFunction, BindFromText);
	add("tsql_bytes", LogicalType::BLOB, BytesFunction, BindFromText);

	ScalarFunction plus("tsql_add", {LogicalType::ANY, LogicalType::ANY}, LogicalType::ANY, NotReplaced);
	plus.SetResolveTypesCallback(ResolveAdd);
	plus.SetBindExpressionCallback(BindAdd);
	loader.RegisterFunction(std::move(plus));
}

bool TsqlDateText(const string &written, string &result) {
	return DateText(written, 0, result);
}

} // namespace tsql
} // namespace duckdb
