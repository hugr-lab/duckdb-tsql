#include "tsql_variables.hpp"
#include "tsql_dialect.hpp"
#include "tsql_types.hpp"

#include "tds_wire.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/string_type.hpp"

#include "catalog/mssql_column_info.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

using door::TdsError;

constexpr int32_t MAX_DECIMAL_PRECISION = 38;
constexpr int32_t MAX_TIME_SCALE = 7;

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

//! The type of a parameter of text. A client counts n of varchar(n) in bytes of its own code page, and its value comes
//! here as UTF-8: n UTF-16 units have room for either
LogicalType TextType(const string &name, const vector<string> &modifiers) {
	CheckLength(name, modifiers);
	if (!modifiers.empty() && StringUtil::CIEquals(modifiers[0], "max")) {
		return LogicalType::VARCHAR;
	}
	auto length = Modifier(modifiers, 0, 1);
	return length > 4000 ? LogicalType(LogicalType::VARCHAR) : TsqlNvarchar(length);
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
	} else if (name == "double precision") {
		name = "float";
	} else if (name == "sysname") {
		return TsqlNvarchar(128);
	} else if (name == "float" && Modifier(modifiers, 0, 53) < 25) {
		name = "real";
	}
	if (!MSSQLColumnInfo::IsKnownSQLServerType(name)) {
		throw TdsError(2715, "Column, parameter, or variable: Cannot find data type " + written + ".");
	}
	if (StringUtil::EndsWith(name, "char")) {
		return TextType(name, modifiers);
	}
	uint8_t scale = 0;
	if (StringUtil::EndsWith(name, "binary")) {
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

vector<TsqlVariable> ParseTsqlVariables(const TsqlGrammars &grammars, const string &declarations) {
	vector<TsqlVariable> result;
	vector<unique_ptr<SQLStatement>> statements;
	try {
		statements = TsqlRead(grammars.declarations, declarations);
	} catch (ParserException &ex) {
		throw TdsError(102, ErrorData(ex).Message());
	}
	if (statements.empty()) {
		return result;
	}
	if (statements.size() > 1) {
		throw TdsError(102, "Incorrect syntax: the declarations are not one list.");
	}
	identifier_set_t names;
	for (auto &declaration : statements[0]->Cast<TsqlDeclarationsStatement>().declarations) {
		if (!StringUtil::StartsWith(declaration.name, "@")) {
			throw TdsError(102, "Incorrect syntax near '" + declaration.name + "'.");
		}
		TsqlVariable variable;
		variable.name = declaration.name.substr(1);
		if (!names.insert(Identifier(variable.name)).second) {
			throw TdsError(134, "The variable name '@" + variable.name + "' has already been declared.");
		}
		variable.type = DeclaredType(declaration.type, declaration.modifiers);
		variable.default_value = std::move(declaration.default_value);
		result.push_back(std::move(variable));
	}
	return result;
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
