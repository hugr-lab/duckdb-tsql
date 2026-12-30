// TdsRowStream: rows encoded and read back by mssql-extension's reader, and bytes checked against MS-TDS.
#include "core_functions_extension.hpp"
#include "tsql_extension.hpp"
#include "tsql_row_stream.hpp"
#include "tds_value_size.hpp"

#include "codec/target_string_type.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_column_metadata.hpp"
#include "tds/tds_row_reader.hpp"

#include <iostream>

using namespace duckdb;
using namespace duckdb::tsql;
using namespace duckdb::tsql::door;

static int failures = 0;

static void Check(bool ok, const string &what) {
	if (!ok) {
		failures++;
		std::cerr << "FAILED: " << what << std::endl;
	}
}

struct Encoded {
	vector<LogicalType> types;
	vector<vector<Value>> rows;
	std::vector<tds::ColumnMetadata> columns;
	mssql::HookedBuffer header;
	mssql::HookedBuffer body;
};

//! Runs the query, encodes its result and reads it back; throws where the encoder refuses
static Encoded RoundTrip(Connection &con, const string &sql, bool utf8 = true) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException(result->GetError());
	}
	vector<string> names;
	for (auto &name : result->GetNames()) {
		names.push_back(name.GetIdentifierName());
	}
	Encoded encoded;
	encoded.types = result->GetTypes();
	TdsRowStream stream(encoded.types, names, utf8);
	stream.WriteHeader(encoded.header);
	while (auto chunk = result->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		stream.WriteRows(*chunk, encoded.body, Allocator::DefaultAllocator());
	}
	size_t used = 0;
	Check(encoded.header[0] == 0x81, "COLMETADATA token: " + sql);
	Check(
	    tds::ColumnMetadataParser::Parse(encoded.header.data() + 1, encoded.header.size() - 1, used, encoded.columns) &&
	        used == encoded.header.size() - 1,
	    "COLMETADATA is read to its end: " + sql);
	tds::RowReader reader(encoded.columns);
	size_t at = 0;
	while (at < encoded.body.size()) {
		Check(encoded.body[at++] == 0xD1, "ROW token: " + sql);
		vector<Value> row;
		for (idx_t i = 0; i < encoded.columns.size(); i++) {
			std::vector<uint8_t> raw;
			bool is_null = false;
			auto size = reader.ReadValue(encoded.body.data() + at, encoded.body.size() - at, i, raw, is_null);
			if (size == 0) {
				throw InvalidInputException("a value is cut short");
			}
			at += size;
			auto type = tds::encoding::TypeConverter::GetDuckDBType(encoded.columns[i]);
			Vector vec(type, idx_t(1));
			FlatVector::SetSize(vec, count_t(1));
			tds::encoding::TypeConverter::ConvertValue(raw, is_null, encoded.columns[i], vec, 0, nullptr, nullptr);
			row.push_back(vec.GetValue(0));
		}
		encoded.rows.push_back(std::move(row));
	}
	return encoded;
}

//! The declared type with its length, which GetSqlTypeName leaves out for text and binary
static string SqlType(const tds::ColumnMetadata &column) {
	auto name = column.GetSqlTypeName();
	if (name != "varchar" && name != "nvarchar" && name != "varbinary") {
		return name;
	}
	return name + "(" + (column.max_length == 0xFFFF ? string("max") : to_string(column.max_length)) + ")";
}

//! What a linked server is told of a column has to be what it gets later
static void CheckMetadata(Connection &con, const string &expression, const string &sql_type) {
	auto result = con.Query(
	    "SELECT CASE w.data_type WHEN 11 THEN 'bit' WHEN 17 THEN 'tinyint' WHEN 2 THEN 'smallint' WHEN 3 THEN 'int' "
	    "WHEN 20 THEN 'bigint' WHEN 131 THEN format('decimal({}, {})', w.precision, w.scale) WHEN 4 THEN 'real' "
	    "WHEN 5 THEN 'float' WHEN 133 THEN 'date' WHEN 145 THEN format('time({})', w.fraction) "
	    "WHEN 135 THEN format('datetime2({})', w.fraction) WHEN 146 THEN format('datetimeoffset({})', w.fraction) "
	    "WHEN 72 THEN 'uniqueidentifier' WHEN 12 THEN 'sql_variant' ELSE "
	    "CASE w.data_type WHEN 128 THEN 'varbinary' WHEN 129 THEN 'varchar' WHEN 130 THEN 'nvarchar' END || "
	    "'(' || if(w.bytes = 0, 'max', w.bytes::VARCHAR) || ')' END FROM (SELECT tsql_wire_type(typeof(" +
	    expression + ")) AS w)");
	auto told = result->HasError() ? result->GetError() : result->Fetch()->GetValue(0, 0).ToString();
	Check(told == sql_type, expression + ": sent as " + sql_type + ", the metadata says " + told);
}

static void CheckValue(Connection &con, const string &expression, const string &expected, const string &sql_type) {
	CheckMetadata(con, expression, sql_type);
	for (bool utf8 : {true, false}) {
		auto what = expression + (utf8 ? "" : " (no UTF-8)");
		try {
			auto encoded = RoundTrip(con, "SELECT " + expression + " AS v UNION ALL SELECT NULL", utf8);
			if (encoded.rows.size() != 2) {
				Check(false, what + ": " + to_string(encoded.rows.size()) + " rows");
				continue;
			}
			auto got = encoded.rows[0][0].ToString();
			Check(got == expected, what + ": expected " + expected + ", got " + got);
			Check(encoded.rows[1][0].IsNull(), what + ": NULL after it");
			auto type = SqlType(encoded.columns[0]);
			Check(!utf8 || type == sql_type, what + ": expected type " + sql_type + ", got " + type);
			Check(encoded.columns[0].name == "v", what + ": the column's name");
		} catch (std::exception &ex) {
			Check(false, what + ": " + ex.what());
		}
	}
}

static void CheckRefused(Connection &con, const string &expression) {
	auto result = con.Query("SELECT " + expression);
	if (result->HasError()) {
		Check(false, expression + ": " + result->GetError());
		return;
	}
	TdsRowStream stream(result->GetTypes(), {"v"}, true);
	mssql::HookedBuffer out {1, 2, 3};
	try {
		auto chunk = result->Fetch();
		stream.WriteRows(*chunk, out, Allocator::DefaultAllocator());
		Check(false, expression + " has to be refused");
	} catch (std::exception &) {
		Check(out.size() == 3, expression + ": nothing of a refused row stays");
	}
}

static string Hex(const mssql::HookedBuffer &bytes) {
	static constexpr const char *DIGITS = "0123456789ABCDEF";
	string result;
	for (auto byte : bytes) {
		result += DIGITS[byte >> 4];
		result += DIGITS[byte & 15];
	}
	return result;
}

static void CheckBytes(Connection &con, const string &sql, const string &header, const string &body) {
	auto encoded = RoundTrip(con, sql);
	Check(Hex(encoded.header) == header, sql + ": header " + Hex(encoded.header));
	Check(Hex(encoded.body) == body, sql + ": body " + Hex(encoded.body));
}

static void TestValues(Connection &con) {
	CheckValue(con, "1", "1", "int");
	CheckValue(con, "true", "true", "bit");
	CheckValue(con, "(-128)::TINYINT", "-128", "smallint");
	CheckValue(con, "255::UTINYINT", "255", "tinyint");
	CheckValue(con, "(-5)::SMALLINT", "-5", "smallint");
	CheckValue(con, "65535::USMALLINT", "65535", "int");
	CheckValue(con, "4294967295::UINTEGER", "4294967295", "bigint");
	CheckValue(con, "(-9223372036854775808)::BIGINT", "-9223372036854775808", "bigint");
	CheckValue(con, "18446744073709551615::UBIGINT", "18446744073709551615", "decimal(20, 0)");
	CheckValue(con, "(-99999999999999999999999999999999999999)::HUGEINT", "-99999999999999999999999999999999999999",
	           "decimal(38, 0)");
	CheckValue(con, "(-0.05)::DECIMAL(4,2)", "-0.05", "decimal(4, 2)");
	CheckValue(con, "1234567890123456789012345678.0123456789::DECIMAL(38,10)",
	           "1234567890123456789012345678.0123456789", "decimal(38, 10)");
	CheckValue(con, "1.5::FLOAT", "1.5", "real");
	CheckValue(con, "0.1::DOUBLE", "0.1", "float");
	CheckValue(con, "DATE '0001-01-01'", "0001-01-01", "date");
	CheckValue(con, "DATE '9999-12-31'", "9999-12-31", "date");
	CheckValue(con, "TIME '13:14:15.123456'", "13:14:15.123456", "time(6)");
	CheckValue(con, "TIMESTAMP '2026-12-24 13:14:15.123456'", "2026-12-24 13:14:15.123456", "datetime2(6)");
	CheckValue(con, "'2026-12-24 13:14:15'::TIMESTAMP_S", "2026-12-24 13:14:15", "datetime2(0)");
	CheckValue(con, "'2026-12-24 13:14:15.123'::TIMESTAMP_MS", "2026-12-24 13:14:15.123", "datetime2(3)");
	CheckValue(con, "'6f9619ff-8b86-d011-b42d-00c04fc964ff'::UUID", "6f9619ff-8b86-d011-b42d-00c04fc964ff",
	           "uniqueidentifier");
	CheckValue(con, "'\\x00\\xFFab'::BLOB", "\\x00\\xFFab", "varbinary(max)");
	CheckValue(con, "''", "", "varchar(max)");
	CheckValue(con, "'Привет, 你好 🦆'", "Привет, 你好 🦆", "varchar(max)");
	CheckValue(con, "repeat('ж', 20000)", StringUtil::Repeat("ж", 20000), "varchar(max)");
	CheckValue(con, "'Привет'::TSQL_NVARCHAR(6)", "Привет", "nvarchar(12)");
	CheckValue(con, "repeat('ж', 20000)::TSQL_NVARCHAR('max')", StringUtil::Repeat("ж", 20000), "nvarchar(max)");
	CheckValue(con, "'a'::TSQL_NVARCHAR(4000, 'not null')", "a", "nvarchar(8000)");
	CheckValue(con, "42::TSQL_NVARCHAR(5)", "42", "nvarchar(10)");
	CheckValue(con, "'Привет'::TSQL_VARCHAR(12)", "Привет", "varchar(12)");
	CheckValue(con, "'Привет'::TSQL_VARCHAR(5)", "Пр", "varchar(5)");
	CheckValue(con, "repeat('ж', 5000)::TSQL_VARCHAR(8000)", StringUtil::Repeat("ж", 4000), "varchar(8000)");
	CheckValue(con, "repeat('ж', 20000)::TSQL_VARCHAR('max')", StringUtil::Repeat("ж", 20000), "varchar(max)");
	CheckValue(con, "repeat('🦆', 3000)::TSQL_NVARCHAR(4000)", StringUtil::Repeat("🦆", 2000), "nvarchar(8000)");
	auto nvarchar = RoundTrip(con, "SELECT 'Привет'::TSQL_VARCHAR(12), repeat('x', 8000)::TSQL_VARCHAR(8000)", false);
	Check(SqlType(nvarchar.columns[0]) == "nvarchar(24)", "a client without UTF-8 gets nvarchar, 2 bytes a unit");
	Check(SqlType(nvarchar.columns[1]) == "nvarchar(max)", "nvarchar has room for 4000 units, then it is max");
	// no such type in SQL Server: text
	CheckValue(con, "INTERVAL 3 DAY", "3 days", "varchar(max)");
	CheckValue(con, "[1, NULL, 3]", "[1, NULL, 3]", "varchar(max)");
	CheckValue(con, "{'a': 1, 'b': [2]}", "{'a': 1, 'b': [2]}", "varchar(max)");
	CheckValue(con, "'b'::ENUM ('a', 'b')", "b", "varchar(max)");
	CheckValue(con, "[1.5, 2.5]::FLOAT[2]", "[1.5, 2.5]", "varchar(max)");
	CheckValue(con, "42::VARIANT", "42", "varchar(max)");
	for (auto value : {"5::INTEGER", "255::UTINYINT", "1.50::DECIMAL(5,2)", "0.1::DOUBLE", "true", "DATE '2026-01-02'",
	                   "TIMESTAMP '2026-01-02 03:04:05.123456'", "'Привет 🦆'", "repeat('x', 8000)"}) {
		auto expected = con.Query(string("SELECT ") + value)->Fetch()->GetValue(0, 0).ToString();
		CheckValue(con, string(value) + "::sql_variant", expected, "sql_variant");
	}
}

static void TestStream(Connection &con) {
	auto untyped = RoundTrip(con, "SELECT NULL AS n");
	Check(untyped.columns[0].GetSqlTypeName() == "int" && untyped.rows[0][0].IsNull(), "an untyped NULL is an int");
	Check(RoundTrip(con, "SELECT 1 AS a WHERE false").body.empty(), "no rows, no bytes");

	// several chunks, NULLs, a column that needs a cast beside ones that do not
	auto many = RoundTrip(con, "SELECT range AS i, CASE WHEN range % 3 = 0 THEN NULL ELSE 'стр ' || range END AS s, "
	                           "[range] AS l, (range / 4)::DECIMAL(10,2) AS d FROM range(10000)");
	Check(many.rows.size() == 10000, "10000 rows");
	idx_t right = 0;
	for (idx_t i = 0; i < many.rows.size(); i++) {
		auto &row = many.rows[i];
		auto text = i % 3 == 0 ? row[1].IsNull() : row[1].ToString() == "стр " + to_string(i);
		right += text && row[0].GetValue<int64_t>() == int64_t(i) && row[2].ToString() == "[" + to_string(i) + "]" &&
		         row[3].GetValue<double>() == double(i) / 4;
	}
	Check(right == 10000, "all of the 10000 rows are right, not " + to_string(right));

	// names: 128 UTF-16 units, and never half of a surrogate pair
	Check(RoundTrip(con, "SELECT 1 AS \"" + string(200, 'n') + "\"").columns[0].name == string(128, 'n'), "long name");
	Check(RoundTrip(con, "SELECT 1 AS \"" + string(127, 'n') + "🦆\"").columns[0].name == string(127, 'n'),
	      "a pair across the limit");
	Check(RoundTrip(con, "SELECT 1 AS \"имя 🦆\"").columns[0].name == "имя 🦆", "a name outside ASCII");

	CheckRefused(con, "DATE '10000-01-01'");
	CheckRefused(con, "'infinity'::TIMESTAMP");
	CheckRefused(con, "170141183460469231731687303715884105727::HUGEINT");
	CheckRefused(con, "[1, 2]::VARIANT::sql_variant");
	CheckRefused(con, "repeat('x', 8001)::sql_variant");
}

static void TestBytes(Connection &con) {
	// SSVARIANT: the longest value in 4 bytes; ROW: the length, the value's type, no properties, the value
	CheckBytes(con, "SELECT 5::INTEGER::sql_variant AS a",
	           "810100000000000900"
	           "62491F0000"
	           "016100",
	           "D1"
	           "06000000"
	           "3800"
	           "05000000");
	// COLMETADATA: count, UserType, Flags (nullable, updatable unknown), INTN 4, "a"; ROW: length 4, the value
	CheckBytes(con, "SELECT 1 AS a",
	           "810100000000000900"
	           "2604"
	           "016100",
	           "D1"
	           "0401000000");
	// NVARCHAR 2, Flags without nullable, beside a varchar; NULL can still be sent
	CheckBytes(con, "SELECT NULL::TSQL_NVARCHAR(1, 'not null') AS a, 'b'::TSQL_VARCHAR(1) AS b",
	           "810200"
	           "000000000800E702000904002600016100"
	           "000000000900A701000904002600016200",
	           "D1"
	           "FFFF"
	           "010062");
	// BIGVARCHAR 3, collation with the UTF-8 flag; ROW: a 2-byte length
	CheckBytes(con, "SELECT 'ab'::TSQL_VARCHAR(3) AS a",
	           "810100000000000900"
	           "A70300"
	           "0904002600"
	           "016100",
	           "D1"
	           "0200"
	           "6162");
	CheckBytes(con, "SELECT NULL::TSQL_VARCHAR(3) AS a",
	           "810100000000000900"
	           "A70300"
	           "0904002600"
	           "016100",
	           "D1"
	           "FFFF");
}

//! The estimate, which the door makes room by before the rows are encoded
static void TestEstimate(Connection &con) {
	const idx_t mb = 1 << 20;
	for (const string sql :
	     {"SELECT i::INTEGER AS a, i AS b, i % 2 = 0 AS c, i::DOUBLE AS d, i::DECIMAL(38, 4) AS e, uuid() AS f, "
	      "DATE '2026-12-27' AS g, TIME '10:11:12.123456' AS h, now()::TIMESTAMP AS i, now() AS j FROM range(2000) "
	      "t(i)",
	      "SELECT repeat('é', i::INTEGER) AS a, repeat('x', 3) AS b, NULL::VARCHAR AS c FROM range(2000) t(i)",
	      "SELECT repeat('x', 100)::BLOB AS a, 'ab'::TSQL_VARCHAR(3) AS b, 1 AS c FROM range(2000) t(i)",
	      "SELECT i::INTEGER::sql_variant AS a, repeat('x', 4000)::sql_variant AS b FROM range(2000) t(i)"}) {
		for (const bool utf8 : {true, false}) {
			auto result = con.Query(sql);
			Check(!result->HasError(), sql);
			vector<string> names(result->GetTypes().size(), "v");
			TdsRowStream stream(result->GetTypes(), names, utf8);
			auto chunk = make_uniq<DataChunk>();
			auto rows = result->Fetch();
			stream.Convert(*rows, *chunk, Allocator::DefaultAllocator());
			stream.Measure(*chunk);
			auto all = stream.RowsThatFit(0, NumericLimits<idx_t>::Maximum());
			Check(all.count == chunk->size() && !all.oversized, "every row is measured: " + sql);
			auto piece = stream.RowsThatFit(1, mb);
			Check(piece.count == all.count - 1 || (piece.bytes >= mb && piece.count < all.count - 1),
			      "a piece ends at its size: " + sql);
			mssql::HookedBuffer out;
			out.reserve(all.bytes);
			const auto capacity = out.capacity();
			stream.WriteConverted(*chunk, out);
			Check(out.size() <= all.bytes && out.capacity() == capacity,
			      "the rows take " + to_string(out.size()) + " bytes, not over " + to_string(all.bytes) + ": " + sql);
		}
	}
}

//! What values take as DuckDB's flat copy, and as text
static void TestValueSize(Connection &con) {
	for (const string value : {"i",
	                           "i::VARCHAR",
	                           "repeat('x', 500)",
	                           "CASE WHEN i % 2 = 0 THEN repeat('x', 500) ELSE i::VARCHAR END",
	                           "CASE WHEN i % 3 = 0 THEN 'long enough to be no part of its vector' END",
	                           "NULL::VARCHAR",
	                           "[repeat('\\', 50)]",
	                           "[repeat(chr(39), 50)]",
	                           "[i, i + 1]",
	                           "range(i % 50)",
	                           "[repeat('x', 100), NULL, i::VARCHAR]",
	                           "NULL::VARCHAR[]",
	                           "[i, NULL]::INTEGER[2]",
	                           "['ab', repeat('y', 40)]::VARCHAR[2]",
	                           "{'a': i, 'it''s': repeat('x', 30)}",
	                           "{'a': NULL::INTEGER, 'b': {'c': [i::VARCHAR]}}",
	                           "MAP {i: 'text', i + 1: 'other'}",
	                           "INTERVAL '-178956970 years -8 months -2147483648 days -2562047788:00:54.775807'",
	                           "'b'::ENUM ('a', 'b', 'ccc')",
	                           "[uuid()]",
	                           "[true, false]",
	                           "[(-128)::TINYINT]",
	                           "[(-32768)::SMALLINT]",
	                           "[(-2147483648)::INTEGER]",
	                           "['-9223372036854775808'::BIGINT]",
	                           "['-170141183460469231731687303715884105728'::HUGEINT]",
	                           "['340282366920938463463374607431768211455'::UHUGEINT]",
	                           "['-1.7976931348623157e308'::DOUBLE]",
	                           "['-1.17549435e-38'::FLOAT]",
	                           "['-0.9999'::DECIMAL(4, 4)]",
	                           "[('-0.' || repeat('9', 38))::DECIMAL(38, 38)]",
	                           "['-99999999.9999999999'::DECIMAL(18, 10)]",
	                           "[now()::TIMESTAMP]",
	                           "[-1.5e-300::DOUBLE]",
	                           "[repeat('x', 40)::BLOB, '\\x00'::BLOB]",
	                           "[i::HUGEINT * -1]",
	                           "bitstring('0101', 40)",
	                           "union_value(num := i)",
	                           "i::VARIANT",
	                           "repeat('x', 300)::VARIANT",
	                           "{'name': i, 'other': [1, 2.5, NULL]}::VARIANT",
	                           "['x', repeat('y', 60)]::VARIANT",
	                           "NULL::VARIANT",
	                           "'10:11:12.123456+01:30'::TIMETZ",
	                           "'POINT (1.123456789012345 -2.123456789012345)'::GEOMETRY"}) {
		auto result = con.Query("SELECT " + value + " AS v FROM range(2000) t(i)");
		if (result->HasError()) {
			Check(false, value + ": " + result->GetError());
			continue;
		}
		const auto type = result->GetTypes()[0];
		auto chunk = result->Fetch();
		const auto count = chunk->size();
		for (const bool utf8 : {true, false}) {
			TdsRowStream stream({type}, {"v"}, utf8);
			if (!stream.MakesText()) {
				continue;
			}
			stream.MeasureTexts(*chunk);
			const auto rows = stream.TextsThatFit(0, NumericLimits<idx_t>::Maximum());
			mssql::HookedBuffer out;
			stream.WriteRows(*chunk, out, Allocator::DefaultAllocator());
			const auto known = stream.EncodedTexts(rows);
			Check(rows.count == count && known.IsValid() && out.size() <= known.GetIndex(),
			      value + ": the rows take " + to_string(out.size()) + " bytes, not over their estimate");
		}
		vector<idx_t> texts(count, 0);
		TdsValueSize::OfText(type).AddTo(texts, chunk->data[0]);
		for (idx_t i = 0; i < count; i++) {
			const auto text = chunk->GetValue(0, i).ToString().size();
			if (text > texts[i]) {
				Check(false, value + ": a text of " + to_string(text) + " bytes, not over " + to_string(texts[i]));
				break;
			}
		}
	}
	// a value that a vector holds once is there for each row of its copy
	const string text = "repeat('x', 1000)";
	const idx_t string_size = sizeof(string_t) + 1000;
	for (auto &expected : vector<std::pair<string, idx_t>> {
	         {text, string_size},
	         {"[" + text + ", 'y']", sizeof(list_entry_t) + string_size + sizeof(string_t)},
	         {"[" + text + ", 'y']::VARCHAR[2]", string_size + sizeof(string_t)},
	         {"{'a': " + text + ", 'b': 1::INTEGER}", string_size + sizeof(int32_t)},
	         {"[{'a': [" + text + "]}]", 2 * sizeof(list_entry_t) + string_size}}) {
		auto prepared = con.Query("SELECT " + expected.first + " AS v");
		auto once = prepared->Fetch();
		Vector constant(once->data[0].GetType(), idx_t(1));
		constant.Reference(once->GetValue(0, 0), count_t(STANDARD_VECTOR_SIZE));
		SelectionVector same(STANDARD_VECTOR_SIZE);
		for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
			same.set_index(i, 0);
		}
		Vector dictionary(once->data[0], same, STANDARD_VECTOR_SIZE);
		for (auto &values : {std::ref(constant), std::ref(dictionary)}) {
			auto size = TdsValueSize::OfCopy(constant.GetType()).Sum(values.get(), STANDARD_VECTOR_SIZE);
			Check(size == expected.second * STANDARD_VECTOR_SIZE, expected.first + ": each copy takes " +
			                                                          to_string(expected.second) + ", not " +
			                                                          to_string(size / STANDARD_VECTOR_SIZE));
		}
	}
}

//! The types as mssql-extension registers them, in an extension that loads after tsql
class MssqlTypesExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
		const LogicalType text(LogicalTypeId::VARCHAR);
		loader.RegisterType("MSSQL_VARCHAR", text.WithAlias("MSSQL_VARCHAR"), Bind<false>);
		loader.RegisterType("MSSQL_NVARCHAR", text.WithAlias("MSSQL_NVARCHAR"), Bind<true>);
	}
	std::string Name() override {
		return "mssql_types";
	}

private:
	template <bool UNICODE>
	static LogicalType Bind(BindLogicalTypeInput &input) {
		mssql::codec::TargetStringType text;
		text.unicode = UNICODE;
		auto &length = input.modifiers[0].GetValue();
		text.length = length.type().IsIntegral() ? length.GetValue<int32_t>() : mssql::codec::MAX_LENGTH;
		if (input.modifiers.size() > 1) {
			text.collation = input.modifiers[1].GetValue().ToString();
		}
		return mssql::codec::MakeTargetStringType(text);
	}
};

static void CheckText(Connection &con, const string &sql, const string &expected) {
	auto result = con.Query(sql);
	auto got = result->HasError() ? result->GetError() : result->Fetch()->GetValue(0, 0).ToString();
	Check(got == expected, sql + ": expected " + expected + ", got " + got);
}

//! The columns of an attached SQL Server: known by name, sent as a varchar of UTF-8 with room for them
static void TestMssqlTypes(Connection &con) {
	const string cyrillic = "'Привет'::MSSQL_VARCHAR(6, 'Cyrillic_General_CI_AS')";
	CheckValue(con, cyrillic, "Привет", "varchar(18)");
	CheckValue(con, "'Привет'::MSSQL_VARCHAR(12, 'Latin1_General_100_BIN2_UTF8')", "Привет", "varchar(36)");
	CheckValue(con, "repeat('€', 2666)::MSSQL_VARCHAR(2666)", StringUtil::Repeat("€", 2666), "varchar(7998)");
	CheckValue(con, "repeat('€', 2667)::MSSQL_NVARCHAR(2667)", StringUtil::Repeat("€", 2667), "varchar(max)");
	CheckValue(con, "'你好 🦆'::MSSQL_NVARCHAR(5)", "你好 🦆", "varchar(15)");
	CheckValue(con, "repeat('x', 8000)::MSSQL_VARCHAR(8000)", string(8000, 'x'), "varchar(max)");
	CheckValue(con, "'abc'::MSSQL_VARCHAR('MAX')", "abc", "varchar(max)");
	auto plain = RoundTrip(con, "SELECT " + cyrillic, false);
	Check(SqlType(plain.columns[0]) == "nvarchar(36)", "a client without UTF-8 gets nvarchar");

	// the types cut nothing: what does not fit is refused, and never sent
	for (const bool utf8 : {true, false}) {
		try {
			RoundTrip(con, "SELECT 'abcdefg'::MSSQL_VARCHAR(2) AS v", utf8);
			Check(false, "a text longer than its column is refused");
		} catch (std::exception &ex) {
			Check(string(ex.what()).find("longer than its type MSSQL_VARCHAR(2)") != string::npos, ex.what());
		}
	}
	CheckText(con, "SELECT 'abcdefg'::TSQL_VARCHAR(7)::MSSQL_VARCHAR(2)", "abcdefg");

	// into our types a cast cuts, and a function of such a column says its length
	CheckText(con, "SELECT " + cyrillic + "::TSQL_VARCHAR(4)", "Пр");
	CheckText(con, "SELECT " + cyrillic + "::TSQL_NVARCHAR(4)", "Прив");
	CheckText(con, "SELECT 'Привет'::MSSQL_NVARCHAR(6)::TSQL_VARCHAR(4)", "Пр");
	CheckText(con, "SELECT 'Привет'::MSSQL_NVARCHAR(6)::TSQL_VARBINARY(2)", "\\xD0\\x9F");
	CheckText(con, "SELECT typeof(tsql_text(upper(v))) FROM (SELECT " + cyrillic + " AS v FROM range(1))",
	          "TSQL_VARCHAR(18)");
	CheckText(con, "SELECT typeof(tsql_length(" + cyrillic + "))", "INTEGER");

	// the common type: the longer of two alike, otherwise the text it is
	CheckText(con, "SELECT typeof(['a'::MSSQL_VARCHAR(2), 'b'::MSSQL_VARCHAR(5)][1])", "MSSQL_VARCHAR(5)");
	CheckText(con, "SELECT typeof(['a'::MSSQL_NVARCHAR('MAX'), 'b'::MSSQL_NVARCHAR(5)][1])", "MSSQL_NVARCHAR(MAX)");
	CheckText(con, "SELECT typeof([NULL, 'b'::MSSQL_NVARCHAR(5)][1])", "MSSQL_NVARCHAR(5)");
	for (const string other : {cyrillic, string("'b'::MSSQL_NVARCHAR(5)"), string("'b'::VARCHAR"),
	                           string("'a longer literal'"), string("'b'::TSQL_VARCHAR(5)")}) {
		CheckText(con, "SELECT typeof(['a'::MSSQL_VARCHAR(2), " + other + "][1])", "VARCHAR");
		CheckText(con, "SELECT typeof([" + other + ", 'a'::MSSQL_VARCHAR(2)][1])", "VARCHAR");
	}
}

int main() {
	try {
		DuckDB db(nullptr);
		db.LoadStaticExtension<CoreFunctionsExtension>();
		db.LoadStaticExtension<TsqlExtension>();
		Connection con(db);
		con.Query("SET memory_limit = '4GB'");
		TestValues(con);
		TestStream(con);
		TestBytes(con);
		TestEstimate(con);
		TestValueSize(con);
		db.LoadStaticExtension<MssqlTypesExtension>();
		TestMssqlTypes(con);
	} catch (std::exception &ex) {
		std::cerr << "FAILED: " << ex.what() << std::endl;
		return 1;
	}
	std::cout << (failures ? "failed: " + to_string(failures) : string("ok")) << std::endl;
	return failures ? 1 : 0;
}
