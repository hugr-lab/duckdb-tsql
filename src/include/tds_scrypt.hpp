#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/string.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! What one scrypt works with (RFC 7914). `n` is a power of two
struct TdsScryptCost {
	idx_t n;
	idx_t r;
	idx_t p;

	//! What it allocates, in one piece
	idx_t Memory() const;
};

//! scrypt in memory of `allocator`: OpenSSL's own takes it from malloc, where DuckDB does not see it
string TdsScrypt(const string &password, const string &salt, const TdsScryptCost &cost, idx_t size,
                 Allocator &allocator);

} // namespace door
} // namespace tsql
} // namespace duckdb
