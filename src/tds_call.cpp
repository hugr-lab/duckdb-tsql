#include "tds_call.hpp"
#include "tsql_types.hpp"
#include "tsql_dialect.hpp"

#include "duckdb/common/vector/flat_vector.hpp"

#include "codec/code_page/code_page_codec.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_column_metadata.hpp"
#include "tds/tds_row_reader.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr idx_t MAX_ARGUMENTS = 2100;
//! In place of a procedure's name: its number follows
constexpr uint16_t PROCEDURE_NUMBER = 0xFFFF;
//! From here on a byte separates two calls: no parameter's name is that long
constexpr uint8_t FIRST_SEPARATOR = 0xFE;

constexpr uint8_t ARGUMENT_OUTPUT = 0x01;
constexpr uint8_t ARGUMENT_DEFAULT = 0x02;
constexpr uint8_t ARGUMENT_ENCRYPTED = 0x08;

constexpr uint8_t TYPE_NULL = 0x1F;
constexpr uint8_t TYPE_IMAGE = 0x22;
constexpr uint8_t TYPE_TEXT = 0x23;
constexpr uint8_t TYPE_NTEXT = 0x63;
constexpr uint8_t TYPE_UDT = 0xF0;
constexpr uint8_t TYPE_XML = 0xF1;
constexpr uint8_t TYPE_TABLE = 0xF3;
//! SqlClient begins an xml value with it
constexpr const char *BYTE_ORDER_MARK = "\xEF\xBB\xBF";
constexpr uint8_t TYPE_BIGVARBINARY = 0xA5;
constexpr uint8_t TYPE_BIGVARCHAR = 0xA7;
constexpr uint8_t TYPE_NVARCHAR = 0xE7;
//! The sign and a number of 38 digits
constexpr idx_t MAX_DECIMAL_SIZE = 17;
//! The longest description of a type the door accepts: a collation, a length and the type itself take 8
constexpr idx_t MAX_TYPE_SIZE = 16;

constexpr const char *PROCEDURES[] = {"",
                                      "sp_cursor",
                                      "sp_cursoropen",
                                      "sp_cursorprepare",
                                      "sp_cursorexecute",
                                      "sp_cursorprepexec",
                                      "sp_cursorunprepare",
                                      "sp_cursorfetch",
                                      "sp_cursoroption",
                                      "sp_cursorclose",
                                      "sp_executesql",
                                      "sp_prepare",
                                      "sp_execute",
                                      "sp_prepexec",
                                      "sp_prepexecrpc",
                                      "sp_unprepare"};
//! Those without a number
constexpr const char *MORE_PROCEDURES[] = {RESET_PROCEDURE, "sp_describe_first_result_set",
                                           "sp_describe_undeclared_parameters"};

[[noreturn]] void ThrowDamaged(const string &what) {
	throw TdsError(8009, "The incoming tabular data stream (TDS) remote procedure call (RPC) protocol stream is "
	                     "incorrect: " +
	                         what + ".");
}

//! text, ntext and image: as a column they name a table, as a parameter they do not
tds::ColumnMetadata ReadOldType(TdsReader &reader, uint8_t type, vector<uint8_t> &bytes, bool &is_null) {
	tds::ColumnMetadata column;
	reader.Skip(sizeof(uint32_t)); // the largest size
	if (type != TYPE_IMAGE) {
		column.collation = reader.ReadUInt32();
		column.collation_sort_id = reader.ReadByte();
	}
	column.type_id = type == TYPE_IMAGE ? TYPE_BIGVARBINARY : type == TYPE_TEXT ? TYPE_BIGVARCHAR : TYPE_NVARCHAR;
	column.max_length = NumericLimits<uint16_t>::Maximum();
	auto size = reader.ReadUInt32();
	is_null = size == NumericLimits<uint32_t>::Maximum();
	if (!is_null) {
		auto data = reader.ReadBytes(size);
		bytes.assign(data, data + size);
	}
	return column;
}

//! mssql-extension reads a type only as part of a result's description, so it gets one of a single column. The length
//! of the type follows from the first attempt that needs neither more bytes nor fewer
tds::ColumnMetadata ReadType(TdsReader &reader) {
	std::vector<uint8_t> description {1, 0, 0, 0, 0, 0, 0, 0}; // one column, no UserType, no flags
	std::vector<tds::ColumnMetadata> columns;
	for (idx_t i = 0; i < MAX_TYPE_SIZE; i++) {
		description.push_back(reader.ReadByte());
		description.push_back(0); // no name
		size_t used = 0;
		if (tds::ColumnMetadataParser::Parse(description.data(), description.size(), used, columns) &&
		    used == description.size()) {
			return columns[0];
		}
		description.pop_back();
	}
	ThrowDamaged("a parameter of an unknown type");
}

//! A client says a length twice, for the type and for the value. The decoders go by the value's, and the type gives it
//! its place in memory
bool HasLengthOfType(const tds::ColumnMetadata &column, idx_t size) {
	switch (column.type_id) {
	case tds::TDS_TYPE_INTN:
	case tds::TDS_TYPE_BITN:
	case tds::TDS_TYPE_FLOATN:
	case tds::TDS_TYPE_MONEYN:
	case tds::TDS_TYPE_DATETIMEN:
		return size == column.max_length;
	case tds::TDS_TYPE_UNIQUEIDENTIFIER:
		return size == sizeof(hugeint_t);
	case tds::TDS_TYPE_DECIMAL:
	case tds::TDS_TYPE_NUMERIC:
		// the sign, then as many bytes as the number needs: SQL Server takes fewer than the type has
		return size > 1 && size <= MinValue<idx_t>(column.max_length, MAX_DECIMAL_SIZE);
	default:
		return true;
	}
}

//! A client writes a time as a number, which may go beyond the day, or a date beyond the calendar of SQL Server. DuckDB
//! ends the whole database when it writes such a time as text
bool IsInCalendar(const Value &value) {
	switch (value.type().id()) {
	case LogicalTypeId::TIME: {
		auto time = value.GetValueUnsafe<dtime_t>();
		return time.value >= 0 && time.value < Interval::MICROS_PER_DAY;
	}
	case LogicalTypeId::DATE: {
		auto date = value.GetValueUnsafe<date_t>();
		return date >= Date::FromDate(1, 1, 1) && date <= Date::FromDate(9999, 12, 31);
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ: {
		// an offset moves the first and the last day
		auto time = value.GetValueUnsafe<timestamp_t>();
		return time >= Timestamp::FromDatetime(Date::FromDate(0, 12, 31), dtime_t(0)) &&
		       time < Timestamp::FromDatetime(Date::FromDate(10000, 1, 2), dtime_t(0));
	}
	default:
		return true;
	}
}

Value ReadValue(TdsReader &reader, const string &name, idx_t position) {
	if (reader.Remaining() == 0) {
		throw TdsDisconnect("a parameter without a type");
	}
	const auto type = *reader.Rest();
	if (type == TYPE_NULL) {
		reader.Skip(1);
		return Value(); // go-mssqldb: a NULL without a type
	}
	if (type == TYPE_TABLE) {
		throw TdsError(50000, "Table-valued parameters are not supported.");
	}
	if (type == TYPE_UDT) {
		throw TdsError(50000, "Parameters of CLR types are not supported.");
	}
	vector<uint8_t> bytes;
	bool is_null = false;
	tds::ColumnMetadata column;
	if (type == TYPE_IMAGE || type == TYPE_TEXT || type == TYPE_NTEXT) {
		reader.Skip(1);
		column = ReadOldType(reader, type, bytes, is_null);
	} else {
		column = ReadType(reader);
		// it keeps a reference to them
		const std::vector<tds::ColumnMetadata> columns {column};
		tds::RowReader row(columns);
		auto size = row.ReadValue(reader.Rest(), reader.Remaining(), 0, bytes, is_null);
		if (size == 0) {
			throw TdsDisconnect("a value that ends too early");
		}
		reader.Skip(size);
		if (!is_null && !HasLengthOfType(column, bytes.size())) {
			throw TdsError(
			    8016,
			    StringUtil::Format("The incoming tabular data stream (TDS) remote procedure call (RPC) protocol stream "
			                       "is incorrect. Parameter %llu (\"%s\"): Data type 0x%02X has an invalid data length "
			                       "or metadata length.",
			                       position, name, column.type_id));
		}
	}
	column.code_page = mssql::codec::code_page::WireCodePage(column);
	auto result_type = tds::encoding::TypeConverter::GetDuckDBType(column);
	if (is_null) {
		return Value(result_type);
	}
	Vector result(result_type, idx_t(1));
	FlatVector::SetSize(result, count_t(1));
	tds::encoding::TypeConverter::ConvertValue(bytes, false, column, result, 0, nullptr, nullptr);
	auto value = result.GetValue(0);
	if (!IsInCalendar(value)) {
		throw TdsError(8023, StringUtil::Format(
		                         "The incoming tabular data stream (TDS) remote procedure call (RPC) protocol stream "
		                         "is incorrect. Parameter %llu (\"%s\"): The supplied value is not a valid instance "
		                         "of its data type. Check the source data for invalid values.",
		                         position, name));
	}
	if (type == TYPE_XML && value.type().id() == LogicalTypeId::VARCHAR &&
	    StringUtil::StartsWith(StringValue::Get(value), BYTE_ORDER_MARK)) {
		return Value(StringValue::Get(value).substr(strlen(BYTE_ORDER_MARK)));
	}
	return value;
}

TdsArgument ReadArgument(TdsReader &reader, idx_t position) {
	TdsArgument result;
	result.name = reader.ReadText(reader.ReadByte());
	const auto written = result.name;
	if (StringUtil::StartsWith(result.name, "@")) {
		result.name = result.name.substr(1);
	}
	auto status = reader.ReadByte();
	if (status & ARGUMENT_ENCRYPTED) {
		throw TdsError(50000, "Always Encrypted is not supported.");
	}
	result.output = status & ARGUMENT_OUTPUT;
	result.is_default = status & ARGUMENT_DEFAULT;
	result.value = ReadValue(reader, written, position);
	return result;
}

//! Counts what the calls of a message take while they are read
class CallMeter {
public:
	CallMeter(TdsReader &reader_p, const std::function<void(idx_t bytes)> &reserve_p)
	    : reader(reader_p), reserve(reserve_p), reserved(reader_p.Remaining()) {
		reserve(reserved);
	}

	//! `size` bytes in a list, which grows to twice what is in it, and `more` beside it
	void Add(idx_t size, idx_t more) {
		used += size * 2 + more;
		if (used > reserved) {
			// in few steps: the pool has a lock
			reserved = used + MaxValue(reader.Remaining(), used / 4);
			reserve(reserved);
		}
	}

private:
	TdsReader &reader;
	const std::function<void(idx_t bytes)> &reserve;
	idx_t used = 0;
	idx_t reserved;
};

TdsCall ReadCall(TdsReader &reader, CallMeter &meter) {
	TdsCall result;
	auto size = reader.ReadUInt16();
	if (size == PROCEDURE_NUMBER) {
		auto number = reader.ReadUInt16();
		if (number == 0 || number >= sizeof(PROCEDURES) / sizeof(PROCEDURES[0])) {
			throw TdsError(8004,
			               "The incoming tabular data stream (TDS) remote procedure call (RPC) protocol stream is "
			               "incorrect. The RPC name is invalid.");
		}
		result.procedure = PROCEDURES[number];
	} else {
		result.procedure = reader.ReadText(size);
	}
	reader.Skip(sizeof(uint16_t)); // options: recompile, no metadata
	meter.Add(sizeof(TdsCall), result.procedure.capacity());
	while (reader.Remaining() > 0) {
		if (*reader.Rest() >= FIRST_SEPARATOR) {
			reader.Skip(1);
			break;
		}
		result.arguments.push_back(ReadArgument(reader, result.arguments.size() + 1));
		auto &argument = result.arguments.back();
		meter.Add(sizeof(TdsArgument), argument.name.capacity() + TdsTextSize(argument.value));
		if (result.arguments.size() > MAX_ARGUMENTS) {
			throw TdsError(8003, "The incoming request has too many parameters. The server supports a maximum of 2100 "
			                     "parameters.");
		}
	}
	return result;
}

} // namespace

idx_t TdsTextSize(const Value &value) {
	if (value.IsNull() || value.type().InternalType() != PhysicalType::VARCHAR) {
		return 0;
	}
	return StringValue::Get(value).capacity();
}

vector<TdsCall> TdsCall::Parse(TdsReader &reader, const std::function<void(idx_t bytes)> &reserve) {
	vector<TdsCall> result;
	try {
		CallMeter meter(reader, reserve);
		do {
			result.push_back(ReadCall(reader, meter));
		} while (reader.Remaining() > 0);
	} catch (TdsError &) {
		throw;
	} catch (OutOfMemoryException &) {
		throw;
	} catch (TdsDisconnect &) {
		// the packets said where the message ends, so a damaged one does not cost the connection
		throw TdsError(4002, "The incoming tabular data stream (TDS) protocol stream is incorrect. The stream ended "
		                     "unexpectedly.");
	} catch (std::exception &ex) {
		ThrowDamaged(ErrorData(ex).RawMessage());
	}
	return result;
}

void TdsCall::ReadName(const parser::TsqlGrammars &grammars) {
	system_procedure = SystemProcedure(procedure);
	if (!system_procedure.empty()) {
		return;
	}
	try {
		name = parser::TsqlProcedureName(grammars.batch, procedure);
		system_procedure = SystemProcedure(name.Name().GetIdentifierName());
	} catch (std::exception &) {
		// the call itself says so
	}
}

string TdsCall::SystemProcedure(const string &procedure) {
	auto name = StringUtil::Lower(procedure);
	for (auto known : PROCEDURES) {
		if (!name.empty() && name == known) {
			return name;
		}
	}
	for (auto known : MORE_PROCEDURES) {
		if (name == known) {
			return name;
		}
	}
	return string();
}

TdsValues BindTdsArguments(const vector<parser::TsqlVariable> &variables, const vector<TdsArgument> &arguments,
                           idx_t first) {
	vector<optional_ptr<const TdsArgument>> found(variables.size());
	bool too_many = false;
	// most clients send the values in the order of the declarations
	identifier_map_t<idx_t> places;
	auto place_of = [&](const string &name, idx_t expected) {
		if (expected < variables.size() && StringUtil::CIEquals(variables[expected].name, name)) {
			return expected;
		}
		if (places.empty()) {
			for (idx_t i = 0; i < variables.size(); i++) {
				places.emplace(Identifier(variables[i].name), i);
			}
		}
		auto entry = places.find(Identifier(name));
		return entry == places.end() ? variables.size() : entry->second;
	};
	for (idx_t i = first; i < arguments.size(); i++) {
		auto &argument = arguments[i];
		idx_t index = i - first;
		if (!argument.name.empty()) {
			index = place_of(argument.name, index);
		}
		if (index >= variables.size() || found[index]) {
			too_many = true;
		} else {
			found[index] = argument;
		}
	}
	TdsValues result;
	for (idx_t i = 0; i < variables.size(); i++) {
		auto &variable = variables[i];
		auto argument = found[i];
		if (argument && argument->output) {
			throw TdsError(50000, "OUTPUT parameters are not supported (@" + variable.name + ").");
		}
		const bool has_value = argument && !argument->is_default;
		if (!has_value && !variable.default_value) {
			throw TdsError(8178, "The parameterized query expects the parameter '@" + variable.name +
			                         "', which was not supplied.");
		}
		auto &value = has_value ? argument->value : *variable.default_value;
		TsqlTextInfo text;
		const bool is_text = TryGetTsqlText(variable.type, text);
		auto converted = value.DefaultTryCastAs(is_text ? LogicalType(LogicalType::VARCHAR) : variable.type);
		if (converted && is_text && !converted->IsNull()) {
			// a longer text is cut, as SQL Server does; a number is refused
			auto &written = StringValue::Get(*converted);
			auto prefix = TsqlTextPrefix(written, text);
			if (prefix < written.size() && value.type().id() != LogicalTypeId::VARCHAR) {
				converted.reset();
			} else {
				converted = Value(written.substr(0, prefix));
			}
		}
		if (converted && is_text) {
			converted = converted->DefaultCastAs(variable.type);
		}
		if (!converted) {
			throw TdsError(8114, "Error converting data type " + value.type().ToString() + " to " +
			                         variable.type.ToString() + ".");
		}
		// the type is said, or DuckDB takes a text for a literal and turns it into what it is compared with
		result.emplace(Identifier(variable.name), BoundParameterData(std::move(*converted), variable.type));
	}
	if (too_many) {
		throw TdsError(8144, "Procedure or function has too many arguments specified.");
	}
	return result;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
