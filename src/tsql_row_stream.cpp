#include "tsql_row_stream.hpp"
#include "tsql_types.hpp"

#include "duckdb/common/vector_operations/vector_operations.hpp"

#include "codec/target_string_type.hpp"
#include "copy/bcp_writer.hpp"
#include "copy/target_resolver.hpp"
#include "tds/encoding/bcp_row_encoder.hpp"
#include "tds/encoding/utf16.hpp"

#include <array>
#include <cmath>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr uint8_t TOKEN_COLMETADATA = 0x81;
//! SQL Server's longest identifier, in UTF-16 units: ODBC drops the connection at a longer column name
constexpr idx_t MAX_NAME_UNITS = 128;
//! What DuckDB's comparison is, by name and in its five wire bytes
constexpr const char *UTF8_COLLATION = "Latin1_General_100_BIN2_UTF8";
constexpr std::array<uint8_t, 5> UTF8_COLLATION_BYTES = {{0x09, 0x04, 0x00, 0x26, 0x00}};

//! char(n), nchar(n) and binary(n) beside the types of a changing length, which the codecs write
constexpr uint8_t TOKEN_CHAR = 0xAF;
constexpr uint8_t TOKEN_NCHAR = 0xEF;
constexpr uint8_t TOKEN_NVARCHAR = 0xE7;
constexpr uint8_t TOKEN_BINARY = 0xAD;

LogicalType SentType(const LogicalType &type) {
	TsqlBinaryInfo binary;
	if (TryGetTsqlBinary(type, binary)) {
		return LogicalType::BLOB;
	}
	TsqlTextInfo stated;
	if (TryGetTsqlText(type, stated)) {
		if (!stated.unicode && stated.length == 0) {
			return LogicalType::VARCHAR;
		}
		mssql::codec::TargetStringType result;
		result.unicode = stated.unicode;
		result.length = stated.length;
		return mssql::codec::MakeTargetStringType(result);
	}
	mssql::codec::TargetStringType text;
	if (mssql::codec::TryGetTargetStringType(type, text) && !text.unicode &&
	    (mssql::codec::IsMaxLength(text.length) || text.length > mssql::codec::MAX_NVARCHAR_LENGTH)) {
		// One of a code page goes as nvarchar(max) and another as varchar(n), which a linked server cannot be told: the
		// type's text is the same. As max both are right
		return LogicalType::VARCHAR;
	}
	switch (type.id()) {
	case LogicalTypeId::SQLNULL:
		return LogicalType::INTEGER;
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::VARCHAR:
		return type;
	case LogicalTypeId::VARIANT:
		return IsTsqlSqlVariant(type) ? type : LogicalType::VARCHAR;
	default:
		return LogicalType::VARCHAR;
	}
}

void WriteName(const string &name, vector<uint8_t> &out) {
	auto text = tds::encoding::Utf16LEEncode(name);
	idx_t units = MinValue<idx_t>(text.size() / 2, MAX_NAME_UNITS);
	if (units < text.size() / 2 && (text[units * 2 - 1] & 0xFC) == 0xD8) {
		units--; // not half of a surrogate pair
	}
	out.push_back(UnsafeNumericCast<uint8_t>(units));
	out.insert(out.end(), text.begin(), text.begin() + UnsafeNumericCast<int64_t>(units * 2));
}

//! SQL Server has no such numbers: a linked server's query would end with an error that says neither the column nor why
template <class T>
void CheckFinite(const Vector &values, idx_t count, const string &name) {
	VectorIterator<T> rows(values);
	for (idx_t i = 0; i < count; i++) {
		auto entry = rows[i];
		if (entry.IsValid() && !std::isfinite(entry.GetValue())) {
			throw InvalidInputException("Column '%s' holds %s, which SQL Server has no value for", name,
			                            std::isnan(entry.GetValue()) ? "NaN" : "infinity");
		}
	}
}

} // namespace

struct TdsRowStream::Columns {
	vector<mssql::BCPColumnMetadata> metadata;
	//! What the client is told. A row is written the same way
	vector<uint8_t> tokens;
};

TdsRowStream::TdsRowStream(const vector<LogicalType> &types, const vector<string> &names, bool utf8)
    : columns(make_uniq<Columns>()) {
	if (types.size() > NumericLimits<uint16_t>::Maximum() - 1) {
		throw InvalidInputException("A TDS result has at most 65534 columns, not %llu", types.size());
	}
	for (idx_t i = 0; i < types.size(); i++) {
		wire_types.push_back(SentType(types[i]));
		needs_cast = needs_cast || wire_types.back() != types[i];
		TsqlTextInfo text;
		TryGetTsqlText(types[i], text);
		const bool as_utf8 = utf8 && !text.unicode;
		auto described = mssql::TargetResolver::GenerateColumnMetadata({wire_types.back()}, {names[i]},
		                                                               as_utf8 ? UTF8_COLLATION : "", as_utf8, "");
		described[0].collation = UTF8_COLLATION_BYTES; // the resolver names a case-insensitive one
		described[0].nullable = !text.not_null;
		auto token = described[0].tds_type_token;
		if (text.fixed && (text.unicode || as_utf8)) {
			token = text.unicode ? TOKEN_NCHAR : TOKEN_CHAR;
		}
		TsqlBinaryInfo binary;
		if (TryGetTsqlBinary(types[i], binary) && binary.length > 0) {
			described[0].max_length = UnsafeNumericCast<uint16_t>(binary.length);
			token = binary.fixed ? TOKEN_BINARY : token;
		}
		columns->tokens.push_back(token);
		columns->metadata.push_back(std::move(described[0]));
	}
}

TdsRowStream::~TdsRowStream() {
}

TdsWireType TdsRowStream::WireType(idx_t column) const {
	auto &metadata = columns->metadata[column];
	return {columns->tokens[column], metadata.max_length, metadata.precision, metadata.scale};
}

string TdsCollation::Bytes() const {
	return string(const_char_ptr_cast(UTF8_COLLATION_BYTES.data()), UTF8_COLLATION_BYTES.size());
}

TdsCollation TdsRowStream::Collation() {
	int32_t id = 0;
	for (idx_t i = 0; i < sizeof(id); i++) {
		id |= int32_t(UTF8_COLLATION_BYTES[i]) << (8 * i);
	}
	return {UTF8_COLLATION, id};
}

void TdsRowStream::WriteHeader(vector<uint8_t> &out) const {
	auto &metadata = columns->metadata;
	out.push_back(TOKEN_COLMETADATA);
	out.push_back(UnsafeNumericCast<uint8_t>(metadata.size() & 0xFF));
	out.push_back(UnsafeNumericCast<uint8_t>(metadata.size() >> 8));
	for (idx_t i = 0; i < metadata.size(); i++) {
		auto &column = metadata[i];
		out.insert(out.end(), 4, 0); // UserType
		auto flags = column.GetFlags();
		out.push_back(UnsafeNumericCast<uint8_t>(flags & 0xFF));
		out.push_back(UnsafeNumericCast<uint8_t>(flags >> 8));
		const auto type_at = out.size();
		mssql::BCPWriter::WriteTypeInfo(out, column);
		out[type_at] = columns->tokens[i];
		WriteName(column.name, out);
	}
}

TdsRowPiece TdsRowStream::RowsThatFit(const DataChunk &chunk, idx_t from, idx_t size) const {
	struct Text {
		VectorIterator<string_t> values;
		//! UTF-16 takes two bytes for a letter
		idx_t factor;
	};
	vector<unique_ptr<Text>> texts;
	// as the encoder estimates a row: it takes that much memory whatever the values are
	idx_t width = 1;
	for (idx_t i = 0; i < chunk.data.size(); i++) {
		auto &column = columns->metadata[i];
		if (column.IsSqlVariant()) {
			width += 4 + 2 + 7 + 16;
		} else if (column.IsPLPType()) {
			width += 8 + 4 + 64 + 4;
		} else if (column.IsVariableLengthUSHORT()) {
			width += 2 + MinValue<idx_t>(column.max_length, 64);
		} else {
			width += 1 + column.max_length;
		}
		if (chunk.data[i].GetType().InternalType() == PhysicalType::VARCHAR) {
			const auto token = columns->tokens[i];
			const idx_t factor = token == TOKEN_NVARCHAR || token == TOKEN_NCHAR ? 2 : 1;
			texts.push_back(unique_ptr<Text>(new Text {VectorIterator<string_t>(chunk.data[i]), factor}));
		}
	}
	TdsRowPiece piece;
	for (idx_t row = from; row < chunk.size() && piece.bytes < size; row++) {
		auto bytes = width;
		for (auto &text : texts) {
			auto entry = text->values[row];
			bytes += entry.IsValid() ? entry.GetValue().GetSize() * text->factor : 0;
		}
		piece.oversized = piece.oversized || bytes > size;
		piece.bytes += bytes;
		piece.count++;
	}
	return piece;
}

void TdsRowStream::WriteRows(DataChunk &chunk, vector<uint8_t> &out, Allocator &allocator) {
	if (chunk.size() == 0) {
		return;
	}
	DataChunk converted;
	if (needs_cast) {
		converted.Initialize(allocator, wire_types, chunk.size());
		for (idx_t i = 0; i < wire_types.size(); i++) {
			TsqlTextInfo text;
			TsqlBinaryInfo binary;
			if (chunk.data[i].GetType() == wire_types[i]) {
				converted.data[i].Reference(chunk.data[i]);
			} else if (TryGetTsqlText(chunk.data[i].GetType(), text) ||
			           TryGetTsqlBinary(chunk.data[i].GetType(), binary)) {
				converted.data[i].Reinterpret(chunk.data[i]);
			} else {
				VectorOperations::DefaultCast(chunk.data[i], converted.data[i], chunk.size());
			}
		}
		converted.SetChildCardinality(chunk.size());
	}
	for (idx_t i = 0; i < wire_types.size(); i++) {
		if (wire_types[i].id() == LogicalTypeId::DOUBLE) {
			CheckFinite<double>(chunk.data[i], chunk.size(), columns->metadata[i].name);
		} else if (wire_types[i].id() == LogicalTypeId::FLOAT) {
			CheckFinite<float>(chunk.data[i], chunk.size(), columns->metadata[i].name);
		}
	}
	const auto size_before = out.size();
	try {
		tds::encoding::BCPRowEncoder::EncodeChunk(out, needs_cast ? converted : chunk, columns->metadata);
	} catch (...) {
		out.resize(size_before);
		throw;
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
