#include "tsql_metadata.hpp"
#include "tds_session.hpp"
#include "tsql_dialect.hpp"
#include "tsql_row_stream.hpp"
#include "tsql_types.hpp"
#include "tsql_variables.hpp"

#include "codec/target_string_type.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

namespace duckdb {
namespace tsql {

//===--------------------------------------------------------------------===//
// tsql_wire_type
//===--------------------------------------------------------------------===//

namespace {

//! COLUMN_FLAGS of OLE DB, as SQL Server sets them
constexpr int32_t FLAG_MAY_DEFER = 0x2;
constexpr int32_t FLAG_WRITE_UNKNOWN = 0x4;
constexpr int32_t FLAG_FIXED_LENGTH = 0x10;
constexpr int32_t FLAG_LONG = 0x80;
constexpr int32_t FLAG_VARIABLE_SCALE = 0x40000000;
constexpr uint16_t MAX_LENGTH = 0xFFFF;

//! A column's type in the words of OLE DB
struct OleType {
	explicit OleType(int16_t type_p, int32_t flags_p = FLAG_FIXED_LENGTH | FLAG_WRITE_UNKNOWN)
	    : type(type_p), flags(flags_p) {
	}

	OleType &Number(int16_t digits) {
		precision = Value::SMALLINT(digits);
		return *this;
	}
	OleType &Number(uint8_t digits, uint8_t decimals) {
		scale = Value::SMALLINT(decimals);
		return Number(digits);
	}
	OleType &Fraction(uint8_t digits) {
		fraction = Value::INTEGER(digits);
		return *this;
	}

	int16_t type;
	int32_t flags;
	Value characters = Value(LogicalType::INTEGER);
	Value bytes = Value(LogicalType::INTEGER);
	Value precision = Value(LogicalType::SMALLINT);
	Value scale = Value(LogicalType::SMALLINT);
	Value fraction = Value(LogicalType::INTEGER);
};

OleType Sized(int16_t type, uint16_t size, int32_t character_size) {
	const bool is_max = size == MAX_LENGTH;
	OleType result(type, is_max ? FLAG_LONG | FLAG_WRITE_UNKNOWN | FLAG_MAY_DEFER : FLAG_WRITE_UNKNOWN);
	result.characters = Value::INTEGER(is_max ? 0 : size / character_size);
	result.bytes = Value::INTEGER(is_max ? 0 : size);
	return result;
}

OleType Timed(int16_t type, uint8_t scale) {
	return OleType(type, FLAG_FIXED_LENGTH | FLAG_WRITE_UNKNOWN | FLAG_VARIABLE_SCALE).Fraction(scale);
}

OleType OleTypeOf(const door::TdsWireType &type) {
	switch (type.token) {
	case 0x26:
		switch (type.max_length) {
		case 1:
			return OleType(17).Number(3);
		case 2:
			return OleType(2).Number(5);
		case 4:
			return OleType(3).Number(10);
		default:
			return OleType(20).Number(19);
		}
	case 0x68:
		return OleType(11);
	case 0x6D:
		return type.max_length == 4 ? OleType(4).Number(7) : OleType(5).Number(15);
	case 0x6A:
	case 0x6C:
		return OleType(131).Number(type.precision, type.scale);
	// char(n), nchar(n) and binary(n) as those that vary: see ReadType
	case 0xA7:
	case 0xAF:
		return Sized(129, type.max_length, 1);
	case 0xE7:
	case 0xEF:
		return Sized(130, type.max_length, 2);
	case 0xA5:
	case 0xAD:
		return Sized(128, type.max_length, 1);
	case 0x28:
		return OleType(133).Fraction(0);
	case 0x29:
		return Timed(145, type.scale);
	case 0x2A:
		return Timed(135, type.scale);
	case 0x2B:
		return Timed(146, type.scale);
	case 0x62:
		return OleType(12);
	case 0x24:
		return OleType(72);
	default:
		// not an internal error: that one makes the whole database unusable
		throw NotImplementedException("tsql: a column of the TDS type %d has no OLE DB type", int(type.token));
	}
}

//! A column's type from DuckDB's text of it. The modifiers of an extension's type stand there without their quotes, so
//! DuckDB reads no such text back
LogicalType ReadType(const string &text, ClientContext &context) {
	for (string name : {"MSSQL_VARCHAR", "MSSQL_NVARCHAR", "TSQL_VARCHAR", "TSQL_NVARCHAR", "TSQL_CHAR", "TSQL_NCHAR",
	                    "TSQL_VARBINARY", "TSQL_BINARY"}) {
		if (!StringUtil::StartsWith(text, name + "(")) {
			continue;
		}
		auto start = name.size() + 1;
		// what follows the length changes nothing here
		auto length = text.substr(start, text.find_first_of(",)", start) - start);
		TsqlTextInfo stated;
		// char(n) and binary(n) are told as varchar(n) and varbinary(n): a column is never of a fixed length
		stated.unicode = StringUtil::EndsWith(name, "NVARCHAR") || StringUtil::EndsWith(name, "NCHAR");
		if (!mssql::codec::IsMaxKeyword(length) &&
		    !TryCast::Operation<string_t, int32_t>(string_t(length), stated.length)) {
			throw InvalidInputException("tsql: %s is no type", text);
		}
		if (StringUtil::EndsWith(name, "BINARY")) {
			TsqlBinaryInfo binary;
			binary.length = stated.length;
			return TsqlBinary(binary);
		}
		if (StringUtil::StartsWith(name, "TSQL_")) {
			return TsqlText(stated);
		}
		mssql::codec::TargetStringType result;
		result.unicode = stated.unicode;
		result.length = stated.length;
		return mssql::codec::MakeTargetStringType(result);
	}
	return TransformStringToLogicalType(text, context);
}

LogicalType WireTypeResult() {
	return LogicalType::STRUCT({{"data_type", LogicalType::SMALLINT},
	                            {"characters", LogicalType::INTEGER},
	                            {"bytes", LogicalType::INTEGER},
	                            {"precision", LogicalType::SMALLINT},
	                            {"scale", LogicalType::SMALLINT},
	                            {"fraction", LogicalType::INTEGER},
	                            {"flags", LogicalType::INTEGER},
	                            {"collation", LogicalType::VARCHAR},
	                            {"collation_bytes", LogicalType::BLOB}});
}

void WireTypeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto door = door::TdsConnectionState::Get(context);
	const bool utf8 = !door || door->utf8;
	auto collation = door::TdsRowStream::Collation();
	auto texts = args.data[0].Values<string_t>();
	for (idx_t i = 0; i < args.size(); i++) {
		auto entry = texts[i];
		if (!entry.IsValid()) {
			result.Append(Value(result.GetType()));
			continue;
		}
		auto type = ReadType(entry.GetValue().GetString(), context);
		auto wire = door::TdsRowStream({type}, {string()}, utf8).WireType(0);
		auto ole = OleTypeOf(wire);
		const bool is_text = ole.type == 129 || ole.type == 130;
		result.Append(
		    Value::STRUCT(result.GetType(),
		                  {Value::SMALLINT(ole.type), ole.characters, ole.bytes, ole.precision, ole.scale, ole.fraction,
		                   Value::INTEGER(ole.flags), is_text ? Value(collation.name) : Value(LogicalType::VARCHAR),
		                   is_text ? Value::BLOB_RAW(collation.Bytes()) : Value(LogicalType::BLOB)}));
	}
}

} // namespace

void RegisterTsqlMetadata(ExtensionLoader &loader) {
	ScalarFunction function("tsql_wire_type", {LogicalType::VARCHAR}, WireTypeResult(), WireTypeFunction);
	// it depends on the connection and on the types there are
	function.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	function.SetFallible();
	loader.RegisterFunction(std::move(function));
}

//===--------------------------------------------------------------------===//
// The procedures
//===--------------------------------------------------------------------===//

namespace parser {

namespace {

constexpr idx_t MAX_PARAMETERS = 6;
//! Has no name in SQL Server's list
constexpr const char *LOCKED_NAME = "tabname";

struct MetadataProcedure {
	const char *name;
	//! In their order
	const char *parameters[MAX_PARAMETERS];
	//! How many of them, from the first one, a call may not leave out
	idx_t required;
	bool by_output;
	//! $database, $dbo - the schema shown as dbo - and the parameters stand for expressions
	const char *query;
};

//! The version of a table: another one makes SQL Server compile its query again. NULL when there are no columns
#define TABLE_VERSION                                                                                                  \
	"CASE WHEN count(*) > 0 THEN (hash(list({'name': column_name, 'type': data_type, 'optional': is_nullable} "        \
	"ORDER BY column_index)) >> 1)::BIGINT END"
//! The schemas of the database by their paths (spec 008): DuckDB's views name a nested schema by its last part only.
//! A part with a dot or a quote is quoted, as [a."b.c"] is read
#define SCHEMAS                                                                                                        \
	"parts AS ("                                                                                                       \
	"SELECT database_oid, oid, parent_schema_oid, schema_name, CASE WHEN regexp_matches(schema_name, '[.\"]') "        \
	"THEN '\"' || replace(schema_name, '\"', '\"\"') || '\"' ELSE schema_name END AS part "                            \
	"FROM duckdb_schemas() WHERE lower(database_name) = lower($database)), "                                           \
	"paths AS ("                                                                                                       \
	"SELECT database_oid, oid, schema_name, part AS path, false AS nested FROM parts WHERE parent_schema_oid IS NULL " \
	"UNION ALL "                                                                                                       \
	"SELECT parts.database_oid, parts.oid, parts.schema_name, paths.path || '.' || parts.part, true "                  \
	"FROM parts JOIN paths ON parts.parent_schema_oid = paths.oid AND parts.database_oid = paths.database_oid), "      \
	"shown_schemas AS ("                                                                                               \
	"SELECT database_oid, oid, schema_name, "                                                                          \
	"CASE WHEN nested THEN path WHEN lower(schema_name) = lower($dbo) THEN 'dbo' ELSE schema_name END AS shown, "      \
	"nested AND (length(path) > 128 OR lower(path) IN (SELECT lower(schema_name) FROM paths WHERE NOT nested)) "       \
	"AS hidden FROM paths)"
//! By the name too: a source may give its schemas no numbers of their own
#define SCHEMA_OF(ENTRY)                                                                                               \
	"LEFT JOIN shown_schemas ON shown_schemas.oid = " ENTRY ".schema_oid AND shown_schemas.database_oid = " ENTRY      \
	".database_oid AND shown_schemas.schema_name = " ENTRY ".schema_name"
#define SHOWN(ENTRY)   "coalesce(shown_schemas.shown, " ENTRY ".schema_name)"
#define NOT_HIDDEN     "shown_schemas.hidden IS NOT TRUE"
#define NAME(EXPR)     EXPR "::TSQL_NVARCHAR(128)"
#define NO_NAME        "NULL::TSQL_NVARCHAR(128)"
#define REQUIRED(EXPR) EXPR "::TSQL_NVARCHAR(128, 'not null')"

constexpr const char *TABLES = R"(
WITH RECURSIVE )" SCHEMAS R"(, named AS (
	SELECT database_name, database_oid, schema_name, schema_oid, table_name AS name, 'TABLE' AS kind,
		estimated_size AS size
	FROM duckdb_tables()
	UNION ALL
	SELECT database_name, database_oid, schema_name, schema_oid, view_name, 'VIEW', NULL FROM duckdb_views()
), versions AS (
	SELECT schema_name, schema_oid, table_name AS name, )" TABLE_VERSION R"( AS version
	FROM duckdb_columns()
	WHERE lower(database_name) = lower($database) AND lower(table_name) = lower($table_name)
	GROUP BY ALL
), found AS (
	SELECT named.*, )" SHOWN("named") R"( AS shown, versions.version
	FROM named LEFT JOIN versions USING (schema_name, schema_oid, name)
	)" SCHEMA_OF("named") R"(
	WHERE )" NOT_HIDDEN R"( AND lower(database_name) = lower($database) AND lower(name) = lower($table_name)
)
SELECT
	)" NAME("database_name") R"( AS "TABLE_CATALOG",
	)" NAME("shown") R"( AS "TABLE_SCHEMA",
	)" REQUIRED("name") R"( AS "TABLE_NAME",
	kind::TSQL_NVARCHAR(30) AS "TABLE_TYPE",
	NULL::UUID AS "TABLE_GUID",
	false AS "BOOKMARKS",
	NULL::INTEGER AS "BOOKMARK_TYPE",
	NULL::SMALLINT AS "BOOKMARK_DATATYPE",
	NULL::INTEGER AS "BOOKMARK_MAXIMUM_LENGTH",
	NULL::INTEGER AS "BOOKMARK_INFORMATION",
	version AS "TABLE_VERSION",
	CASE WHEN size IS NOT NULL THEN least(size, 2147483647) END::INTEGER AS "CARDINALITY",
	NULL::TSQL_NVARCHAR(1) AS "DESCRIPTION",
	NULL::INTEGER AS "TABLE_PROPID",
	0::INTEGER AS "TABLE_FLAGS"
FROM found
WHERE lower(shown) = lower(coalesce($table_schema, shown)) AND kind = upper(coalesce($table_type, kind))
ORDER BY kind, shown, name
)";

constexpr const char *COLUMNS = R"(
WITH RECURSIVE )" SCHEMAS R"(, found AS (
	SELECT columns.*, tsql_wire_type(data_type) AS wire, )" SHOWN("columns") R"( AS shown
	FROM duckdb_columns() AS columns )" SCHEMA_OF("columns") R"(
	WHERE )" NOT_HIDDEN R"( AND lower(database_name) = lower($database)
		AND CASE WHEN $every_table THEN NOT internal ELSE lower(table_name) = lower($table_name) END
)
SELECT
	)" NAME("database_name") R"( AS "TABLE_CATALOG",
	)" NAME("shown") R"( AS "TABLE_SCHEMA",
	)" REQUIRED("table_name") R"( AS "TABLE_NAME",
	)" NAME("column_name") R"( AS "COLUMN_NAME",
	NULL::UUID AS "COLUMN_GUID",
	NULL::INTEGER AS "COLUMN_PROPID",
	column_index::INTEGER AS "ORDINAL_POSITION",
	column_default IS NOT NULL AS "COLUMN_HASDEFAULT",
	column_default::TSQL_NVARCHAR(2000) AS "COLUMN_DEFAULT",
	(wire.flags + CASE WHEN is_nullable THEN 96 ELSE 0 END)::INTEGER AS "COLUMN_FLAGS",
	is_nullable AS "IS_NULLABLE",
	wire.data_type AS "DATA_TYPE",
	NULL::UUID AS "TYPE_GUID",
	wire.characters AS "CHARACTER_MAXIMUM_LENGTH",
	wire.bytes AS "CHARACTER_OCTET_LENGTH",
	wire.precision AS "NUMERIC_PRECISION",
	wire.scale AS "NUMERIC_SCALE",
	wire.fraction AS "DATETIME_PRECISION",
	)" NAME("CASE WHEN wire.collation IS NOT NULL THEN 'master' END") R"( AS "CHARACTER_SET_CATALOG",
	)" NAME("CASE WHEN wire.collation IS NOT NULL THEN 'dbo' END") R"( AS "CHARACTER_SET_SCHEMA",
	)" NAME("CASE WHEN wire.collation IS NOT NULL THEN 'utf8' END") R"( AS "CHARACTER_SET_NAME",
	)" NAME("CASE WHEN wire.collation IS NOT NULL THEN 'master' END") R"( AS "COLLATION_CATALOG",
	)" NAME("CASE WHEN wire.collation IS NOT NULL THEN 'dbo' END") R"( AS "COLLATION_SCHEMA",
	)" NAME("wire.collation") R"( AS "COLLATION_NAME",
	)" NO_NAME R"( AS "DOMAIN_CATALOG",
	)" NO_NAME R"( AS "DOMAIN_SCHEMA",
	)" NO_NAME R"( AS "DOMAIN_NAME",
	NULL::TSQL_NVARCHAR(1) AS "DESCRIPTION",
	CASE WHEN wire.collation IS NOT NULL THEN 1033 END::INTEGER AS "COLUMN_LCID",
	CASE WHEN wire.collation IS NOT NULL THEN 4194304 END::INTEGER AS "COLUMN_COMPFLAGS",
	NULL::INTEGER AS "COLUMN_SORTID",
	wire.collation_bytes AS "COLUMN_TDSCOLLATION",
	false AS "IS_COMPUTED",
	)" NO_NAME R"( AS "SS_XML_SCHEMACOLLECTION_CATALOGNAME",
	)" NO_NAME R"( AS "SS_XML_SCHEMACOLLECTION_SCHEMANAME",
	)" NO_NAME R"( AS "SS_XML_SCHEMACOLLECTIONNAME",
	)" NO_NAME R"( AS "SS_UDT_CATALOGNAME",
	)" NO_NAME R"( AS "SS_UDT_SCHEMANAME",
	)" NO_NAME R"( AS "SS_UDT_NAME",
	NULL::TSQL_NVARCHAR(4000) AS "SS_UDT_ASSEMBLY_TYPENAME",
	false AS "SS_IS_SPARSE",
	false AS "SS_IS_COLUMN_SET"
FROM found
WHERE lower(shown) = lower(coalesce($table_schema, shown))
	AND lower(column_name) = lower(coalesce($column_name, column_name))
ORDER BY database_name, shown, table_name, column_index
)";

constexpr const char *CATALOGS = R"(
SELECT
	)" REQUIRED("database_name") R"( AS "CATALOG_NAME",
	NULL::TSQL_NVARCHAR(1) AS "DESCRIPTION"
FROM duckdb_databases()
WHERE NOT internal
ORDER BY database_name
)";

//! The tree of SSMS: every table and view of a database
constexpr const char *TREE = R"(
WITH RECURSIVE )" SCHEMAS R"(, named AS (
	SELECT database_name, database_oid, schema_name, schema_oid, table_name AS name, 'TABLE' AS kind
	FROM duckdb_tables() WHERE NOT internal
	UNION ALL
	SELECT database_name, database_oid, schema_name, schema_oid, view_name, 'VIEW' FROM duckdb_views() WHERE NOT internal
), found AS (
	SELECT named.*, )" SHOWN("named") R"( AS shown
	FROM named )" SCHEMA_OF("named") R"(
	WHERE )" NOT_HIDDEN R"( AND lower(database_name) = lower($database)
)
SELECT
	)" NAME("database_name") R"( AS "TABLE_CATALOG",
	)" NAME("shown") R"( AS "TABLE_SCHEMA",
	)" REQUIRED("name") R"( AS "TABLE_NAME",
	kind::TSQL_NVARCHAR(30) AS "TABLE_TYPE",
	NULL::UUID AS "TABLE_GUID",
	NULL::TSQL_NVARCHAR(1) AS "DESCRIPTION",
	NULL::INTEGER AS "TABLE_PROPID",
	NULL::TIMESTAMP AS "DATE_CREATED",
	NULL::TIMESTAMP AS "DATE_MODIFIED"
FROM found
WHERE lower(shown) = lower(coalesce($table_schema, shown)) AND kind = upper(coalesce($table_type, kind))
ORDER BY kind, shown, name
)";

//! SQL Server's rows for the types tsql_wire_type has
constexpr const char *PROVIDER_TYPES = R"(
SELECT
	)" REQUIRED("name") R"( AS "TYPE_NAME",
	type::SMALLINT AS "DATA_TYPE",
	size::INTEGER AS "COLUMN_SIZE",
	prefix::TSQL_NVARCHAR(32) AS "LITERAL_PREFIX",
	CASE WHEN prefix LIKE '%''' THEN '''' END::TSQL_NVARCHAR(32) AS "LITERAL_SUFFIX",
	params::TSQL_NVARCHAR(32) AS "CREATE_PARAMS",
	name <> 'timestamp' AS "IS_NULLABLE",
	false AS "CASE_SENSITIVE",
	searchable::INTEGER AS "SEARCHABLE",
	unsigned::UTINYINT AS "UNSIGNED_ATTRIBUTE",
	exact AS "FIXED_PREC_SCALE",
	exact::UTINYINT AS "AUTO_UNIQUE_VALUE",
	)" REQUIRED("name") R"( AS "LOCAL_TYPE_NAME",
	CASE WHEN scale IS NOT NULL THEN 0 END::SMALLINT AS "MINIMUM_SCALE",
	scale::SMALLINT AS "MAXIMUM_SCALE",
	NULL::UUID AS "GUID",
	NULL::TSQL_NVARCHAR(1) AS "TYPELIB",
	NULL::TSQL_NVARCHAR(1) AS "VERSION",
	name IN ('image', 'text', 'ntext') AS "IS_LONG",
	best AS "BEST_MATCH",
	name NOT IN ('image', 'text', 'ntext', 'varbinary', 'varchar', 'nvarchar') AS "IS_FIXEDLENGTH"
FROM (VALUES
	(1, 'smallint', 2, 5, NULL, NULL, 3, 0, true, NULL, true),
	(2, 'int', 3, 10, NULL, NULL, 3, 0, true, NULL, true),
	(3, 'real', 4, 7, NULL, NULL, 3, 0, false, NULL, true),
	(4, 'float', 5, 15, NULL, NULL, 3, 0, false, NULL, true),
	(5, 'bit', 11, 1, NULL, NULL, 3, NULL, false, NULL, true),
	(6, 'sql_variant', 12, 16, NULL, NULL, 3, NULL, false, NULL, true),
	(7, 'tinyint', 17, 3, NULL, NULL, 3, 1, true, NULL, true),
	(8, 'bigint', 20, 19, NULL, NULL, 3, 0, true, NULL, true),
	(9, 'uniqueidentifier', 72, 16, '''', NULL, 3, NULL, false, NULL, true),
	(10, 'image', 128, 2147483647, '0x', NULL, 1, NULL, false, NULL, false),
	(11, 'varbinary', 128, 8000, '0x', 'max length', 3, NULL, false, NULL, true),
	(12, 'binary', 128, 8000, '0x', 'length', 3, NULL, false, NULL, false),
	(13, 'timestamp', 128, 8, '0x', NULL, 3, NULL, false, NULL, false),
	(14, 'char', 129, 8000, '''', 'length', 4, NULL, false, NULL, false),
	(15, 'varchar', 129, 8000, '''', 'max length', 4, NULL, false, NULL, true),
	(16, 'text', 129, 2147483647, '''', NULL, 2, NULL, false, NULL, false),
	(17, 'ntext', 130, 1073741823, 'N''', NULL, 2, NULL, false, NULL, false),
	(18, 'nvarchar', 130, 4000, 'N''', 'max length', 4, NULL, false, NULL, true),
	(19, 'nchar', 130, 4000, 'N''', 'length', 4, NULL, false, NULL, false),
	(20, 'decimal', 131, 38, NULL, 'precision,scale', 3, 0, true, 38, false),
	(21, 'numeric', 131, 38, NULL, 'precision,scale', 3, 0, true, 38, true),
	(22, 'date', 133, 10, '''', NULL, 4, NULL, false, NULL, true),
	(23, 'smalldatetime', 135, 16, '''', NULL, 4, NULL, false, NULL, false),
	(24, 'datetime2', 135, 27, '''', 'scale', 4, NULL, false, 7, true),
	(25, 'datetime', 135, 23, '''', NULL, 4, NULL, false, NULL, false),
	(26, 'time', 145, 16, '''', 'scale', 4, NULL, false, 7, true),
	(27, 'datetimeoffset', 146, 34, '''', 'scale', 4, NULL, false, 7, true)
) AS types(position, name, type, size, prefix, params, searchable, unsigned, exact, scale, best)
WHERE type = coalesce($data_type, type) AND best::UTINYINT = coalesce($best_match, best::UTINYINT)
ORDER BY position
)";

constexpr const char *INDEXES = R"(
SELECT
	)" NO_NAME R"( AS "TABLE_CATALOG",
	)" NO_NAME R"( AS "TABLE_SCHEMA",
	)" REQUIRED("NULL") R"( AS "TABLE_NAME",
	)" NO_NAME R"( AS "INDEX_CATALOG",
	)" NO_NAME R"( AS "INDEX_SCHEMA",
	)" NO_NAME R"( AS "INDEX_NAME",
	NULL::BOOLEAN AS "PRIMARY_KEY",
	NULL::BOOLEAN AS "UNIQUE",
	NULL::BOOLEAN AS "CLUSTERED",
	NULL::SMALLINT AS "TYPE",
	NULL::INTEGER AS "FILL_FACTOR",
	NULL::INTEGER AS "INITIAL_SIZE",
	NULL::INTEGER AS "NULLS",
	NULL::BOOLEAN AS "SORT_BOOKMARKS",
	NULL::BOOLEAN AS "AUTO_UPDATE",
	NULL::INTEGER AS "NULL_COLLATION",
	NULL::INTEGER AS "ORDINAL_POSITION",
	)" NO_NAME R"( AS "COLUMN_NAME",
	NULL::UUID AS "COLUMN_GUID",
	NULL::INTEGER AS "COLUMN_PROPID",
	NULL::SMALLINT AS "COLLATION",
	NULL::INTEGER AS "CARDINALITY",
	NULL::INTEGER AS "PAGES",
	NULL::TSQL_NVARCHAR('max') AS "FILTER_CONDITION",
	NULL::BOOLEAN AS "INTEGRATED",
	NULL::INTEGER AS "STATUS"
WHERE false
)";

constexpr const char *CHECKS = R"(
SELECT
	)" NO_NAME R"( AS "TABLE_CATALOG",
	)" NO_NAME R"( AS "TABLE_SCHEMA",
	)" REQUIRED("NULL") R"( AS "TABLE_NAME",
	)" NO_NAME R"( AS "CONSTRAINT_CATALOG",
	)" NO_NAME R"( AS "CONSTRAINT_SCHEMA",
	)" REQUIRED("NULL") R"( AS "CONSTRAINT_NAME",
	NULL::TSQL_NVARCHAR(4000) AS "CHECK_CLAUSE",
	NULL::TSQL_NVARCHAR(1) AS "DESCRIPTION"
WHERE false
)";

constexpr const char *STATISTICS = R"(
SELECT
	)" NO_NAME R"( AS "TABLE_CATALOG",
	)" NO_NAME R"( AS "TABLE_SCHEMA",
	)" REQUIRED("NULL") R"( AS "TABLE_NAME",
	)" NO_NAME R"( AS "STATISTICS_CATALOG",
	)" NO_NAME R"( AS "STATISTICS_SCHEMA",
	)" NO_NAME R"( AS "STATISTICS_NAME",
	NULL::SMALLINT AS "STATISTICS_TYPE",
	)" NO_NAME R"( AS "COLUMN_NAME",
	NULL::UUID AS "COLUMN_GUID",
	NULL::INTEGER AS "COLUMN_PROPID",
	NULL::INTEGER AS "ORDINAL_POSITION",
	NULL::SMALLINT AS "SAMPLE_PCT",
	NULL::TIMESTAMP AS "LAST_UPDATE_TIME",
	NULL::INTEGER AS "NO_OF_RANGES",
	NULL::BIGINT AS "COLUMN_CARDINALITY",
	NULL::BIGINT AS "TUPLE_CARDINALITY",
	NULL::BIGINT AS "TABLE_CARDINALITY",
	NULL::FLOAT AS "AVG_COLUMN_LENGTH"
WHERE false
)";

//! Nothing is locked, so one handle serves all
constexpr const char *LOCK = R"(
WITH RECURSIVE )" SCHEMAS R"(
SELECT 1::INTEGER AS "handle", )" TABLE_VERSION R"( AS "version"
FROM duckdb_columns() AS columns )" SCHEMA_OF("columns") R"(
WHERE )" NOT_HIDDEN R"( AND lower(database_name) = lower($database) AND lower(table_name) = lower($table_name)
	AND lower()" SHOWN("columns") R"() = lower($table_schema)
)";

constexpr const char *UNLOCK = "SELECT 1::INTEGER AS \"handle\"";

#undef TABLE_VERSION
#undef SCHEMAS
#undef SCHEMA_OF
#undef SHOWN
#undef NOT_HIDDEN
#undef NAME
#undef NO_NAME
#undef REQUIRED

constexpr MetadataProcedure PROCEDURES[] = {
    {"sp_tables_info_90_rowset_64", {"table_name", "table_schema", "table_type"}, 1, false, TABLES},
    {"sp_columns_100_rowset", {"table_name", "table_schema", "column_name"}, 1, false, COLUMNS},
    {"sp_catalogs_rowset2", {}, 0, false, CATALOGS},
    {"sp_tables_rowset2", {"table_schema", "table_type"}, 0, false, TREE},
    {"sp_columns_100_rowset2", {"table_schema", "column_name"}, 0, false, COLUMNS},
    {"sp_provider_types_100_rowset", {"data_type", "best_match"}, 0, false, PROVIDER_TYPES},
    {"sp_indexes_100_rowset", {"table_name", "index_name", "table_schema"}, 1, false, INDEXES},
    {"sp_check_constbytable_rowset",
     {"table_name", "table_schema", "constraint_name", "constraint_schema"},
     1,
     false,
     CHECKS},
    {"sp_table_statistics2_rowset",
     {"table_name", "table_schema", "table_catalog", "stat_name", "stat_schema", "stat_catalog"},
     1,
     false,
     STATISTICS},
    {"sp_getschemalock", {"handle", "version", LOCKED_NAME}, 1, true, LOCK},
    {"sp_releaseschemalock", {"handle"}, 1, true, UNLOCK}};

optional_ptr<const MetadataProcedure> FindProcedure(const QualifiedName &name) {
	if (name.Schema() == "sys") {
		for (auto &procedure : PROCEDURES) {
			if (name.Name() == procedure.name) {
				return procedure;
			}
		}
	}
	return nullptr;
}

unique_ptr<ParsedExpression> Text(const Identifier &name) {
	return ConstantExpression::FromValue(Value(name.GetIdentifierName()));
}

//! The arguments of the call by the names of the parameters, NULL for one that is missing
TsqlArguments BindParameters(const MetadataProcedure &procedure, vector<FunctionArgument> &arguments) {
	TsqlArguments result;
	vector<const char *> names;
	for (auto name : procedure.parameters) {
		if (name) {
			names.push_back(name);
			result.emplace(Identifier(name), nullptr);
		}
	}
	for (idx_t i = 0; i < arguments.size(); i++) {
		auto parameter = arguments[i].HasName() ? result.find(arguments[i].GetName())
		                 : i < names.size()     ? result.find(Identifier(names[i]))
		                                        : result.end();
		if (parameter == result.end() || parameter->second) {
			throw InvalidInputException("Procedure or function %s has too many arguments specified.", procedure.name);
		}
		parameter->second = std::move(arguments[i].GetExpressionMutable());
	}
	for (idx_t i = 0; i < names.size(); i++) {
		auto &value = result[Identifier(names[i])];
		if (value) {
			continue;
		}
		if (i < procedure.required) {
			throw InvalidInputException("Procedure or function '%s' expects parameter '@%s', which was not supplied.",
			                            procedure.name, names[i]);
		}
		value = ConstantExpression::FromValue(Value());
	}
	return result;
}

} // namespace

bool TsqlIsMetadata(const QualifiedName &procedure) {
	return FindProcedure(procedure) != nullptr;
}

bool TsqlAnswersByOutput(const QualifiedName &procedure) {
	auto found = FindProcedure(procedure);
	return found && found->by_output;
}

void TsqlReadMetadata(ClientContext &context, unique_ptr<SQLStatement> &statement, TsqlDbo &dbo) {
	if (statement->type != StatementType::CALL_STATEMENT) {
		return;
	}
	auto &function = statement->Cast<CallStatement>().function->Cast<FunctionExpression>();
	auto procedure = FindProcedure(function.GetQualifiedName());
	if (!procedure) {
		return;
	}
	// what is added below never takes the place of an argument
	auto arguments = BindParameters(*procedure, function.GetArgumentsMutable());
	auto database = function.GetQualifiedName().Catalog();
	if (procedure->query == LOCK) {
		// "db"."schema"."t" as one text
		reference<ParsedExpression> value(*arguments.at(Identifier(procedure->parameters[2])));
		if (value.get().GetExpressionClass() == ExpressionClass::CAST) {
			value = *value.get().Cast<CastExpression>().ChildMutable(); // N'...'
		}
		auto &written = value.get();
		if (written.GetExpressionClass() != ExpressionClass::CONSTANT) {
			throw InvalidInputException("%s takes the table's name as a literal", procedure->name);
		}
		auto name = TsqlTableName(context, written.Cast<ConstantExpression>().GetLiteral().ToValue().ToString());
		database = name.Catalog().empty() ? database : name.Catalog();
		arguments.emplace(Identifier("table_schema"), Text(name.Schema().empty() ? Identifier("dbo") : name.Schema()));
		arguments.emplace(Identifier("table_name"), Text(name.Name()));
	}
	if (procedure->query == COLUMNS) {
		const bool every_table = procedure->required == 0;
		arguments.emplace(Identifier("every_table"), ConstantExpression::FromValue(Value::BOOLEAN(every_table)));
		if (every_table) {
			arguments.emplace(Identifier("table_name"), ConstantExpression::FromValue(Value()));
		}
	}
	arguments.emplace(Identifier("dbo"), Text(dbo.Schema(database)));
	auto own_database = make_uniq<FunctionExpression>(
	    QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier("current_database")),
	    vector<FunctionArgument>());
	arguments.emplace(Identifier("database"), database.empty() ? std::move(own_database) : Text(database));

	Parser parser(ParserOptions::Builtin());
	parser.ParseQuery(procedure->query);
	auto result = std::move(parser.statements[0]);
	TsqlNameFunctions(*result);
	TsqlReplaceVariables(*result, arguments);
	result->query = statement->query;
	result->stmt_location = statement->stmt_location;
	statement = std::move(result);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
