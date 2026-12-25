// TdsRowStream: rows encoded and read back by mssql-extension's reader, and bytes checked against MS-TDS.
#include "core_functions_extension.hpp"
#include "tsql_extension.hpp"
#include "tsql_row_stream.hpp"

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
	vector<uint8_t> header;
	vector<uint8_t> body;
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
		stream.WriteRows(*chunk, encoded.body);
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

static void CheckValue(Connection &con, const string &expression, const string &expected, const string &sql_type) {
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
	vector<uint8_t> out {1, 2, 3};
	try {
		auto chunk = result->Fetch();
		stream.WriteRows(*chunk, out);
		Check(false, expression + " has to be refused");
	} catch (std::exception &) {
		Check(out.size() == 3, expression + ": nothing of a refused row stays");
	}
}

static string Hex(const vector<uint8_t> &bytes) {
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
	CheckValue(con, "'Привет'::MSSQL_VARCHAR(12)", "Привет", "varchar(12)");
	CheckValue(con, "repeat('x', 8000)::MSSQL_VARCHAR(8000)", string(8000, 'x'), "varchar(8000)");
	CheckValue(con, "'abc'::MSSQL_VARCHAR('MAX')", "abc", "varchar(max)");
	auto nvarchar = RoundTrip(con, "SELECT 'Привет'::MSSQL_VARCHAR(12), repeat('x', 8000)::MSSQL_VARCHAR(8000)", false);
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
	// BIGVARCHAR 3, collation with the UTF-8 flag; ROW: a 2-byte length
	CheckBytes(con, "SELECT 'ab'::MSSQL_VARCHAR(3) AS a",
	           "810100000000000900"
	           "A70300"
	           "0904002600"
	           "016100",
	           "D1"
	           "0200"
	           "6162");
	CheckBytes(con, "SELECT NULL::MSSQL_VARCHAR(3) AS a",
	           "810100000000000900"
	           "A70300"
	           "0904002600"
	           "016100",
	           "D1"
	           "FFFF");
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
	} catch (std::exception &ex) {
		std::cerr << "FAILED: " << ex.what() << std::endl;
		return 1;
	}
	std::cout << (failures ? "failed: " + to_string(failures) : string("ok")) << std::endl;
	return failures ? 1 : 0;
}
