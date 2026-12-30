#pragma once

#include "duckdb.hpp"

#include "tds_value_size.hpp"

#include "mssql_memory_hook.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! A column's type as COLMETADATA says it
struct TdsWireType {
	uint8_t token;
	//! In bytes, 0xFFFF: max
	uint16_t max_length;
	uint8_t precision;
	uint8_t scale;
};

struct TdsCollation {
	string name;
	int32_t id;

	//! The five of the wire
	string Bytes() const;
};

//! Rows that are encoded at once
struct TdsRowPiece {
	idx_t count = 0;
	//! What they take encoded, about
	idx_t bytes = 0;
	//! One of the rows is larger than a piece should be
	bool oversized = false;
};

//! DuckDB chunks to the TDS tokens of a result: COLMETADATA, then ROW. A column's codec follows from its type alone
class TdsRowStream {
public:
	//! utf8: the client acknowledged UTF8_SUPPORT; another one gets nvarchar, as from SQL Server
	TdsRowStream(const vector<LogicalType> &types, const vector<string> &names, bool utf8);
	~TdsRowStream();

public:
	TdsWireType WireType(idx_t column) const;
	//! Of every text
	static TdsCollation Collation();
	void WriteHeader(mssql::HookedBuffer &out) const;
	//! Whether a chunk has to be converted before it is measured and written
	bool Converts() const {
		return needs_cast;
	}
	//! Whether values become text on the way: how large they get is then known only by an estimate
	bool MakesText() const {
		return !texts.empty();
	}
	//! Estimates the texts of a result's chunk, for TextsThatFit
	void MeasureTexts(const DataChunk &chunk);
	//! The rows of that chunk whose texts take about `size` bytes, at least one
	TdsRowPiece TextsThatFit(idx_t from, idx_t size) const;
	//! What that many of those rows take encoded when nothing but their texts varies, and nothing otherwise
	optional_idx EncodedTexts(const TdsRowPiece &rows) const;
	//! A result's chunk with values SQL Server has types for, in `allocator`'s memory
	void Convert(DataChunk &chunk, DataChunk &converted, Allocator &allocator) const;
	//! Estimates the rows of a converted chunk, for RowsThatFit
	void Measure(DataChunk &converted);
	//! The rows of the measured chunk from this one on that take about `size` bytes, at least one
	TdsRowPiece RowsThatFit(idx_t from, idx_t size) const;
	//! All rows of a converted chunk, or none and an exception: half a row would break the stream. A buffer with room
	//! for them is not made larger on a guess
	void WriteConverted(DataChunk &converted, mssql::HookedBuffer &out) const;
	//! Both for a short answer
	void WriteRows(DataChunk &chunk, mssql::HookedBuffer &out, Allocator &allocator) const;

private:
	struct Columns;
	unique_ptr<Columns> columns;
	//! What is encoded: the result's types, or VARCHAR where SQL Server has no such type
	vector<LogicalType> wire_types;
	bool needs_cast = false;
	//! The columns whose values are cast, and what their texts take
	vector<std::pair<idx_t, TdsValueSize>> texts;
	//! Of each row of the measured chunks
	vector<idx_t> text_bytes;
	vector<idx_t> row_bytes;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
