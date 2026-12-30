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
//! The lengths and the end of a value of a (max) type
constexpr idx_t AROUND_TEXT = 20;
//! What DuckDB's comparison is, by name and in its five wire bytes
constexpr const char *UTF8_COLLATION = "Latin1_General_100_BIN2_UTF8";
constexpr std::array<uint8_t, 5> UTF8_COLLATION_BYTES = {{0x09, 0x04, 0x00, 0x26, 0x00}};

//! char(n), nchar(n) and binary(n) beside the types of a changing length, which the codecs write
constexpr uint8_t TOKEN_CHAR = 0xAF;
constexpr uint8_t TOKEN_NCHAR = 0xEF;
constexpr uint8_t TOKEN_BINARY = 0xAD;

LogicalType SentType(const LogicalType &type) {
	TsqlBinaryInfo binary;
	if (TryGetTsqlBinary(type, binary)) {
		return LogicalType::BLOB;
	}
	TsqlTextInfo stated;
	if (TryGetTsqlText(type, stated) || TryGetMssqlText(type, stated)) {
		if (!stated.unicode && stated.length == 0) {
			return LogicalType::VARCHAR;
		}
		mssql::codec::TargetStringType result;
		result.unicode = stated.unicode;
		result.length = stated.length;
		return mssql::codec::MakeTargetStringType(result);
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

TdsRowPiece PieceOf(const vector<idx_t> &row_bytes, idx_t from, idx_t size) {
	TdsRowPiece piece;
	for (idx_t row = from; row < row_bytes.size() && piece.bytes < size; row++) {
		piece.oversized = piece.oversized || row_bytes[row] > size;
		piece.bytes += row_bytes[row];
		piece.count++;
	}
	return piece;
}

//! Whether a column that is sent as another type is cast, rather than read as it is
bool Casts(const LogicalType &type) {
	TsqlTextInfo text;
	TsqlBinaryInfo binary;
	return !TryGetTsqlText(type, text) && !TryGetMssqlText(type, text) && !TryGetTsqlBinary(type, binary);
}

void WriteName(const string &name, mssql::HookedBuffer &out) {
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

//! A value longer than its column says is no answer a client can read. A cast to one of mssql-extension's types cuts
//! nothing
void CheckRoom(const Vector &values, idx_t count, idx_t room, const string &name) {
	VectorIterator<string_t> rows(values);
	for (idx_t i = 0; i < count; i++) {
		auto entry = rows[i];
		if (entry.IsValid() && entry.GetValue().GetSize() > room) {
			throw InvalidInputException("Column '%s' holds a text longer than its type %s", name,
			                            values.GetType().ToString());
		}
	}
}

} // namespace

struct TdsRowStream::Columns {
	vector<mssql::BCPColumnMetadata> metadata;
	//! What the client is told. A row is written the same way
	vector<uint8_t> tokens;
	//! The columns whose values have no fixed width, and where they are in a chunk
	vector<mssql::BCPColumnMetadata> varying;
	vector<int32_t> varying_from;
	//! Whether texts go as varchar and not as nvarchar
	bool utf8 = false;
	//! What the others take in a row
	idx_t fixed_bytes = 0;
};

TdsRowStream::TdsRowStream(const vector<LogicalType> &types, const vector<string> &names, bool utf8)
    : columns(make_uniq<Columns>()) {
	if (types.size() > NumericLimits<uint16_t>::Maximum() - 1) {
		throw InvalidInputException("A TDS result has at most 65534 columns, not %llu", types.size());
	}
	for (idx_t i = 0; i < types.size(); i++) {
		wire_types.push_back(SentType(types[i]));
		if (wire_types.back() != types[i]) {
			needs_cast = true;
			if (wire_types.back().InternalType() == PhysicalType::VARCHAR && Casts(types[i])) {
				texts.emplace_back(i, TdsValueSize::OfText(types[i]));
			}
		}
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
	columns->utf8 = utf8;
	vector<mssql::BCPColumnMetadata> fixed;
	for (idx_t i = 0; i < types.size(); i++) {
		auto &column = columns->metadata[i];
		if (column.IsSqlVariant() || column.IsPLPType() || column.IsVariableLengthUSHORT()) {
			columns->varying.push_back(column);
			columns->varying_from.push_back(UnsafeNumericCast<int32_t>(i));
		} else {
			fixed.push_back(column);
		}
	}
	columns->fixed_bytes = tds::encoding::BCPRowEncoder::CapacityFor(0, 0, 1, fixed);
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

void TdsRowStream::WriteHeader(mssql::HookedBuffer &out) const {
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

void TdsRowStream::MeasureTexts(const DataChunk &chunk) {
	text_bytes.assign(chunk.size(), 0);
	for (auto &text : texts) {
		text.second.AddTo(text_bytes, chunk.data[text.first]);
	}
}

void TdsRowStream::Measure(DataChunk &converted) {
	tds::encoding::BCPRowEncoder::EstimateRowBytes(converted, columns->varying, &columns->varying_from, row_bytes);
	for (auto &bytes : row_bytes) {
		bytes += columns->fixed_bytes;
	}
}

TdsRowPiece TdsRowStream::TextsThatFit(idx_t from, idx_t size) const {
	return PieceOf(text_bytes, from, size);
}

optional_idx TdsRowStream::EncodedTexts(const TdsRowPiece &rows) const {
	if (texts.empty() || columns->varying.size() != texts.size()) {
		return optional_idx();
	}
	// each byte is one of UTF-16's units at most
	const idx_t of_byte = columns->utf8 ? 1 : 2;
	return rows.bytes * of_byte + rows.count * (columns->fixed_bytes + texts.size() * AROUND_TEXT);
}

TdsRowPiece TdsRowStream::RowsThatFit(idx_t from, idx_t size) const {
	return PieceOf(row_bytes, from, size);
}

void TdsRowStream::Convert(DataChunk &chunk, DataChunk &converted, Allocator &allocator) const {
	if (!needs_cast) {
		converted.InitializeEmpty(wire_types);
		converted.Reference(chunk);
		return;
	}
	converted.Initialize(allocator, wire_types, chunk.size());
	for (idx_t i = 0; i < wire_types.size(); i++) {
		TsqlTextInfo text;
		if (chunk.data[i].GetType() == wire_types[i]) {
			converted.data[i].Reference(chunk.data[i]);
		} else if (Casts(chunk.data[i].GetType())) {
			VectorOperations::DefaultCast(chunk.data[i], converted.data[i], chunk.size());
		} else {
			if (TryGetMssqlText(chunk.data[i].GetType(), text) && text.length > 0) {
				CheckRoom(chunk.data[i], chunk.size(), NumericCast<idx_t>(text.length), columns->metadata[i].name);
			}
			converted.data[i].Reinterpret(chunk.data[i]);
		}
	}
	converted.SetChildCardinality(chunk.size());
}

void TdsRowStream::WriteConverted(DataChunk &converted, mssql::HookedBuffer &out) const {
	if (converted.size() == 0) {
		return;
	}
	for (idx_t i = 0; i < wire_types.size(); i++) {
		if (wire_types[i].id() == LogicalTypeId::DOUBLE) {
			CheckFinite<double>(converted.data[i], converted.size(), columns->metadata[i].name);
		} else if (wire_types[i].id() == LogicalTypeId::FLOAT) {
			CheckFinite<float>(converted.data[i], converted.size(), columns->metadata[i].name);
		}
	}
	const auto size_before = out.size();
	try {
		tds::encoding::BCPRowEncoder::EncodeChunk(out, converted, columns->metadata, nullptr, out.capacity());
	} catch (...) {
		out.resize(size_before);
		throw;
	}
}

void TdsRowStream::WriteRows(DataChunk &chunk, mssql::HookedBuffer &out, Allocator &allocator) const {
	if (chunk.size() == 0) {
		return;
	}
	DataChunk converted;
	Convert(chunk, converted, allocator);
	WriteConverted(converted, out);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
