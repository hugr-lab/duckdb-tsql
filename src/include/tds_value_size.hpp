#pragma once

#include "duckdb.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! About what a column's values take before they are written anywhere: as a flat copy of DuckDB's, where a value that a
//! vector holds once and repeats is there for each row, or as the text a cast makes of them
class TdsValueSize {
public:
	static TdsValueSize OfCopy(const LogicalType &type);
	static TdsValueSize OfText(const LogicalType &type);

public:
	//! Of the first `count` rows
	idx_t Sum(const Vector &values, idx_t count) const;
	//! Adds each row's to `rows`
	void AddTo(vector<idx_t> &rows, const Vector &values) const;

private:
	TdsValueSize() = default;

	template <class F>
	void ForEach(const Vector &values, idx_t count, F &&add) const;
	//! What a value takes beside `fixed`
	idx_t Varying(const RecursiveUnifiedVectorFormat &values, idx_t row) const;
	idx_t Elements(const RecursiveUnifiedVectorFormat &elements, idx_t from, idx_t count) const;
	static idx_t VariantText(const RecursiveUnifiedVectorFormat &values, idx_t row);

private:
	PhysicalType type = PhysicalType::INVALID;
	//! Of every value, NULL or not
	idx_t fixed = 0;
	//! Whether there is anything beside that
	bool varies = false;
	//! For each byte of a string that is longer than `within`
	idx_t per_byte = 0;
	idx_t within = 0;
	//! How many an ARRAY has
	idx_t array_size = 0;
	bool variant_text = false;
	vector<TdsValueSize> children;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
