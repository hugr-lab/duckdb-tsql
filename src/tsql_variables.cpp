#include "tsql_variables.hpp"
#include "tsql_types.hpp"

#include "tds_wire.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/string_type.hpp"

#include "catalog/mssql_column_info.hpp"

namespace duckdb {

namespace {

using door::TdsError;

constexpr int32_t MAX_DECIMAL_PRECISION = 38;
constexpr int32_t MAX_TIME_SCALE = 7;

//! The words of a list of declarations
class DeclarationReader {
public:
	explicit DeclarationReader(const string &text_p) : text(text_p) {
		SkipSpace();
	}

public:
	bool AtEnd() const {
		return position == text.size();
	}
	bool Accept(char c) {
		if (AtEnd() || text[position] != c) {
			return false;
		}
		position++;
		SkipSpace();
		return true;
	}
	void Expect(char c) {
		if (!Accept(c)) {
			Fail();
		}
	}
	//! A name, plain or in brackets, or a number. Empty when there is none
	string Word() {
		auto start = position;
		string result;
		if (!AtEnd() && text[position] == '[') {
			auto end = text.find(']', position);
			if (end == string::npos) {
				Fail();
			}
			result = text.substr(start + 1, end - start - 1);
			position = end + 1;
		} else {
			while (!AtEnd() && IsNameChar(text[position])) {
				position++;
			}
			result = text.substr(start, position - start);
		}
		SkipSpace();
		return result;
	}
	//! 'text' with or without N, a number, or NULL
	Value Literal() {
		if (!AtEnd() && (text[position] == 'N' || text[position] == 'n') && position + 1 < text.size() &&
		    text[position + 1] == '\'') {
			position++;
		}
		if (!AtEnd() && text[position] == '\'') {
			string result;
			for (position++;; position++) {
				if (AtEnd()) {
					Fail();
				}
				if (text[position] == '\'') {
					position++;
					if (AtEnd() || text[position] != '\'') {
						break;
					}
				}
				result += text[position];
			}
			SkipSpace();
			return Value(result);
		}
		auto start = position;
		while (!AtEnd() && (IsNameChar(text[position]) || StringUtil::Contains("+-.", string(1, text[position])))) {
			position++;
		}
		auto word = text.substr(start, position - start);
		SkipSpace();
		if (word.empty()) {
			Fail();
		}
		return StringUtil::CIEquals(word, "NULL") ? Value() : Value(word);
	}
	[[noreturn]] void Fail() const {
		auto rest = text.substr(position);
		throw TdsError(102, "Incorrect syntax near '" + (rest.empty() ? ")" : rest) + "'.");
	}

private:
	static bool IsNameChar(char c) {
		return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || c == '@' || c == '#' || c == '$' ||
		       static_cast<uint8_t>(c) >= 0x80;
	}
	void SkipSpace() {
		while (!AtEnd() && StringUtil::CharacterIsSpace(text[position])) {
			position++;
		}
	}

private:
	const string &text;
	idx_t position = 0;
};

int32_t Modifier(const vector<string> &modifiers, idx_t index, int32_t otherwise) {
	if (index >= modifiers.size()) {
		return otherwise;
	}
	int32_t result;
	if (!TryCast::Operation<string_t, int32_t>(string_t(modifiers[index]), result) || result < 0) {
		throw TdsError(102, "Incorrect syntax near '" + modifiers[index] + "'.");
	}
	return result;
}

LogicalType DecimalType(const string &name, const vector<string> &modifiers) {
	auto precision = Modifier(modifiers, 0, 18);
	auto scale = Modifier(modifiers, 1, 0);
	if (precision > MAX_DECIMAL_PRECISION) {
		throw TdsError(2717, "The size (" + to_string(precision) + ") given to the type '" + name +
		                         "' exceeds the maximum allowed (38).");
	}
	if (precision == 0) {
		throw TdsError(1001, "Length or precision specification 0 is invalid.");
	}
	if (scale > precision) {
		throw TdsError(192, "The scale must be less than or equal to the precision.");
	}
	return LogicalType::DECIMAL(UnsafeNumericCast<uint8_t>(precision), UnsafeNumericCast<uint8_t>(scale));
}

void CheckLength(const string &name, const vector<string> &modifiers) {
	if (modifiers.empty() || StringUtil::CIEquals(modifiers[0], "max")) {
		return;
	}
	const int32_t longest = StringUtil::StartsWith(name, "n") ? 4000 : 8000;
	auto length = Modifier(modifiers, 0, 1);
	if (length == 0) {
		throw TdsError(1001, "Length or precision specification 0 is invalid.");
	}
	if (length > longest) {
		throw TdsError(131, "The size (" + to_string(length) + ") given to the type '" + name +
		                        "' exceeds the maximum allowed for any data type (" + to_string(longest) + ").");
	}
}

LogicalType DeclaredType(const string &written, const vector<string> &modifiers) {
	auto name = StringUtil::Lower(written);
	if (name == "sql_variant") {
		return TsqlSqlVariant();
	}
	if (name == "decimal" || name == "dec" || name == "numeric") {
		return DecimalType(name, modifiers);
	}
	if (name == "integer") {
		name = "int";
	} else if (name == "sysname") {
		name = "nvarchar";
	} else if (name == "float" && Modifier(modifiers, 0, 53) < 25) {
		name = "real";
	}
	if (!MSSQLColumnInfo::IsKnownSQLServerType(name)) {
		throw TdsError(2715, "Column, parameter, or variable: Cannot find data type " + written + ".");
	}
	uint8_t scale = 0;
	if (StringUtil::EndsWith(name, "char") || StringUtil::EndsWith(name, "binary")) {
		CheckLength(name, modifiers);
	} else if (name == "time" || name == "datetime2" || name == "datetimeoffset") {
		auto digits = Modifier(modifiers, 0, MAX_TIME_SCALE);
		if (digits > MAX_TIME_SCALE) {
			throw TdsError(1002, "Specified scale " + to_string(digits) + " is invalid.");
		}
		scale = UnsafeNumericCast<uint8_t>(digits);
	} else if (!modifiers.empty() && name != "real" && name != "float") {
		throw TdsError(2716, "Cannot specify a column width on data type " + name + ".");
	}
	// DuckDB's own tables hold microseconds too
	return MSSQLColumnInfo::MapSQLServerTypeToDuckDB(name, 0, 0, scale, MSSQLDatetime2Read::Microseconds);
}

} // namespace

vector<TsqlVariable> ParseTsqlVariables(const string &declarations) {
	vector<TsqlVariable> result;
	DeclarationReader reader(declarations);
	if (reader.AtEnd()) {
		return result;
	}
	identifier_set_t names;
	do {
		TsqlVariable variable;
		if (!reader.Accept('@')) {
			reader.Fail();
		}
		variable.name = reader.Word();
		if (variable.name.empty()) {
			reader.Fail();
		}
		if (!names.insert(Identifier(variable.name)).second) {
			throw TdsError(134, "The variable name '@" + variable.name + "' has already been declared.");
		}
		auto type = reader.Word();
		if (StringUtil::CIEquals(type, "as")) {
			type = reader.Word();
		}
		if (reader.Accept('.')) {
			type = reader.Word(); // sys.int
		}
		if (type.empty()) {
			reader.Fail();
		}
		vector<string> modifiers;
		if (reader.Accept('(')) {
			do {
				modifiers.push_back(reader.Word());
			} while (reader.Accept(','));
			reader.Expect(')');
		}
		variable.type = DeclaredType(type, modifiers);
		if (reader.Accept('=')) {
			variable.default_value = reader.Literal();
		}
		auto direction = reader.Word();
		if (!direction.empty() && !StringUtil::CIEquals(direction, "output") &&
		    !StringUtil::CIEquals(direction, "out")) {
			throw TdsError(102, "Incorrect syntax near '" + direction + "'.");
		}
		result.push_back(std::move(variable));
	} while (reader.Accept(','));
	if (!reader.AtEnd()) {
		reader.Fail();
	}
	return result;
}

} // namespace duckdb
