#pragma once

#include "duckdb.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! A result the door makes itself
struct TdsTable {
	vector<LogicalType> types;
	vector<string> names;
	vector<vector<Value>> rows;
};

//! The answer of sp_describe_first_result_set: a row for each column as TdsRowStream would send it
TdsTable DescribeTdsResult(const vector<LogicalType> &types, const vector<string> &names, bool utf8);
//! The answer of sp_describe_undeclared_parameters, any text as nvarchar. The names have no @
TdsTable DescribeTdsParameters(const vector<LogicalType> &types, const vector<string> &names);

} // namespace door
} // namespace tsql
} // namespace duckdb
