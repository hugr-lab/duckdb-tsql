#pragma once

#include "duckdb.hpp"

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
	void WriteHeader(vector<uint8_t> &out) const;
	//! How many rows from this one on hold about `size` bytes of text, at least one
	idx_t RowsThatFit(const DataChunk &chunk, idx_t from, idx_t size) const;
	//! All rows of the chunk, or none and an exception: half a row would break the stream
	void WriteRows(DataChunk &chunk, vector<uint8_t> &out);

private:
	struct Columns;
	unique_ptr<Columns> columns;
	//! What is encoded: the result's types, or VARCHAR where SQL Server has no such type
	vector<LogicalType> wire_types;
	bool needs_cast = false;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
