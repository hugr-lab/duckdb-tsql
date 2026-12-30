#include "tds_describe.hpp"

#include "tsql_row_stream.hpp"
#include "tsql_types.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr int32_t MAX_SIZE = 0xFFFF;
constexpr int32_t NAME_LENGTH = 128;
constexpr int32_t PARAMETER_LENGTH = 4000;

//! A type as sys.types and the wire know it
struct SystemType {
	int32_t id;
	string name;
	//! In bytes, -1: max
	int32_t length;
	int32_t precision = 0;
	int32_t scale = 0;
	int32_t tds_id;
	int32_t tds_length;
	bool is_text = false;
};

SystemType Integer(uint16_t size) {
	switch (size) {
	case 1:
		return {48, "tinyint", 1, 3, 0, 38, 1};
	case 2:
		return {52, "smallint", 2, 5, 0, 38, 2};
	case 4:
		return {56, "int", 4, 10, 0, 38, 4};
	default:
		return {127, "bigint", 8, 19, 0, 38, 8};
	}
}

SystemType Sized(int32_t id, const string &name, int32_t size, int32_t unit) {
	bool is_max = size == MAX_SIZE;
	auto length = is_max ? "max" : to_string(size / unit);
	return {id, name + "(" + length + ")", is_max ? -1 : size, 0, 0, id, size, id != 165 && id != 173};
}

//! `base` bytes of a date and an offset beside those of the time, `digits` before its fraction
SystemType Timed(int32_t id, const string &name, uint8_t scale, int32_t base, int32_t digits) {
	auto size = base + (scale <= 2 ? 3 : scale <= 4 ? 4 : 5);
	return {id,   name + "(" + to_string(scale) + ")", size, digits + (scale == 0 ? 0 : scale + 1), scale, id, size,
	        false};
}

SystemType DecimalOf(uint8_t precision, uint8_t scale) {
	auto size = precision <= 9 ? 5 : precision <= 19 ? 9 : precision <= 28 ? 13 : 17;
	auto name = "decimal(" + to_string(precision) + "," + to_string(scale) + ")";
	return {106, name, size, precision, scale, 106, 17, false};
}

SystemType SystemTypeOf(const TdsWireType &type) {
	switch (type.token) {
	case 0x26:
		return Integer(type.max_length);
	case 0x68:
		return {104, "bit", 1, 1, 0, 104, 1, false};
	case 0x6D:
		return type.max_length == 4 ? SystemType {59, "real", 4, 24, 0, 109, 4, false}
		                            : SystemType {62, "float", 8, 53, 0, 109, 8, false};
	case 0x6A:
	case 0x6C:
		return DecimalOf(type.precision, type.scale);
	case 0xA7:
		return Sized(167, "varchar", type.max_length, 1);
	case 0xAF:
		return Sized(175, "char", type.max_length, 1);
	case 0xEF:
		return Sized(239, "nchar", type.max_length, 2);
	case 0xAD:
		return Sized(173, "binary", type.max_length, 1);
	case 0xE7:
		return Sized(231, "nvarchar", type.max_length, 2);
	case 0xA5:
		return Sized(165, "varbinary", type.max_length, 1);
	case 0x28:
		return {40, "date", 3, 10, 0, 40, 3, false};
	case 0x29:
		return Timed(41, "time", type.scale, 0, 8);
	case 0x2A:
		return Timed(42, "datetime2", type.scale, 3, 19);
	case 0x2B:
		return Timed(43, "datetimeoffset", type.scale, 5, 26);
	case 0x62:
		return {98, "sql_variant", 8016, 0, 0, 98, 8009, false};
	case 0x24:
		return {36, "uniqueidentifier", 16, 0, 0, 36, 16, false};
	default:
		throw NotImplementedException("tsql: a column of the TDS type %d has no description", int(type.token));
	}
}

//! Appends a column to a table of one row type
class TableBuilder {
public:
	explicit TableBuilder(TdsTable &table_p) : table(table_p) {
	}

	void Add(const char *name, const LogicalType &type, Value value) {
		if (table.rows.size() == 1) {
			table.names.push_back(name);
			table.types.push_back(type);
		}
		table.rows.back().push_back(std::move(value));
	}
	void Text(const char *name, Value value) {
		Add(name, TsqlNvarchar(NAME_LENGTH), std::move(value));
	}
	void Int(const char *name, Value value) {
		Add(name, LogicalType::INTEGER, std::move(value));
	}
	void Small(const char *name, Value value) {
		Add(name, LogicalType::SMALLINT, std::move(value));
	}
	void Tiny(const char *name, Value value) {
		Add(name, LogicalType::UTINYINT, std::move(value));
	}
	void Bit(const char *name, Value value) {
		Add(name, LogicalType::BOOLEAN, std::move(value));
	}

private:
	TdsTable &table;
};

//! The columns come from a row, so a table without rows is made with one that goes away
void Fill(TdsTable &table, idx_t count, const std::function<void(TableBuilder &, optional_idx)> &add_row) {
	TableBuilder builder(table);
	for (idx_t i = 0; i < MaxValue<idx_t>(count, 1); i++) {
		table.rows.emplace_back();
		add_row(builder, count == 0 ? optional_idx() : optional_idx(i));
	}
	if (count == 0) {
		table.rows.clear();
	}
}

} // namespace

TdsTable DescribeTdsResult(const vector<LogicalType> &types, const vector<string> &names, bool utf8) {
	TdsRowStream stream(types, names, utf8);
	TdsTable result;
	Fill(result, types.size(), [&](TableBuilder &row, optional_idx index) {
		auto type = index.IsValid() ? SystemTypeOf(stream.WireType(index.GetIndex())) : Integer(4);
		auto name = index.IsValid() ? names[index.GetIndex()] : string();
		auto ordinal = index.IsValid() ? index.GetIndex() + 1 : 0;
		auto collation = TdsRowStream::Collation();
		row.Bit("is_hidden", false);
		row.Int("column_ordinal", Value::INTEGER(UnsafeNumericCast<int32_t>(ordinal)));
		row.Text("name", name.empty() ? Value() : Value(name));
		row.Bit("is_nullable", true);
		row.Int("system_type_id", type.id);
		row.Text("system_type_name", Value(type.name));
		row.Small("max_length", type.length);
		row.Tiny("precision", type.precision);
		row.Tiny("scale", type.scale);
		row.Text("collation_name", type.is_text ? Value(collation.name) : Value());
		row.Int("user_type_id", Value());
		row.Text("user_type_database", Value());
		row.Text("user_type_schema", Value());
		row.Text("user_type_name", Value());
		row.Add("assembly_qualified_type_name", TsqlNvarchar(PARAMETER_LENGTH), Value());
		row.Int("xml_collection_id", Value());
		row.Text("xml_collection_database", Value());
		row.Text("xml_collection_schema", Value());
		row.Text("xml_collection_name", Value());
		row.Bit("is_xml_document", false);
		row.Bit("is_case_sensitive", type.is_text);
		row.Bit("is_fixed_length_clr_type", false);
		row.Text("source_server", Value());
		row.Text("source_database", Value());
		row.Text("source_schema", Value());
		row.Text("source_table", Value());
		row.Text("source_column", Value());
		row.Bit("is_identity_column", false);
		row.Bit("is_part_of_unique_key", Value());
		row.Bit("is_updateable", false);
		row.Bit("is_computed_column", false);
		row.Bit("is_sparse_column_set", false);
		row.Small("ordinal_in_order_by_list", Value());
		row.Bit("order_by_is_descending", Value());
		row.Small("order_by_list_length", Value());
		row.Int("tds_type_id", type.tds_id);
		row.Int("tds_length", type.tds_length);
		row.Int("tds_collation_id", type.is_text ? Value::INTEGER(collation.id) : Value());
		row.Tiny("tds_collation_sort_id", type.is_text ? Value(0) : Value());
	});
	return result;
}

TdsTable DescribeTdsParameters(const vector<LogicalType> &types, const vector<string> &names) {
	vector<LogicalType> sent;
	for (auto &type : types) {
		TsqlTextInfo text;
		bool is_plain_text =
		    type.id() == LogicalTypeId::VARCHAR && !TsqlVarcharLength(type).IsValid() && !TryGetTsqlText(type, text);
		sent.push_back(is_plain_text ? TsqlNvarchar(PARAMETER_LENGTH) : type);
	}
	TdsRowStream stream(sent, names, false);
	TdsTable result;
	Fill(result, types.size(), [&](TableBuilder &row, optional_idx index) {
		auto type = index.IsValid() ? SystemTypeOf(stream.WireType(index.GetIndex())) : Integer(4);
		auto name = index.IsValid() ? names[index.GetIndex()] : string();
		auto ordinal = index.IsValid() ? index.GetIndex() + 1 : 0;
		row.Int("parameter_ordinal", Value::INTEGER(UnsafeNumericCast<int32_t>(ordinal)));
		row.Text("name", Value("@" + name));
		row.Int("suggested_system_type_id", type.id);
		row.Text("suggested_system_type_name", Value(type.name));
		row.Small("suggested_max_length", type.length);
		row.Tiny("suggested_precision", type.precision);
		row.Tiny("suggested_scale", type.scale);
		row.Int("suggested_user_type_id", Value());
		row.Text("suggested_user_type_database", Value());
		row.Text("suggested_user_type_schema", Value());
		row.Text("suggested_user_type_name", Value());
		row.Add("suggested_assembly_qualified_type_name", TsqlNvarchar(PARAMETER_LENGTH), Value());
		row.Int("suggested_xml_collection_id", Value());
		row.Text("suggested_xml_collection_database", Value());
		row.Text("suggested_xml_collection_schema", Value());
		row.Text("suggested_xml_collection_name", Value());
		row.Bit("suggested_is_xml_document", false);
		row.Bit("suggested_is_case_sensitive", type.is_text);
		row.Bit("suggested_is_fixed_length_clr_type", false);
		row.Bit("suggested_is_input", true);
		row.Bit("suggested_is_output", false);
		row.Text("formal_parameter_name", Value());
		row.Int("suggested_tds_type_id", type.tds_id);
		row.Int("suggested_tds_length", type.tds_length);
	});
	return result;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
