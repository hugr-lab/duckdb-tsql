#pragma once

namespace duckdb {

class ExtensionLoader;
class ResolveScalarFunctionTypesInput;

namespace tsql {

//! What the dialect writes around DuckDB's own aggregates: they compute, these give the result T-SQL's type. The type
//! of the argument comes from min(x) beside them, which the optimizer drops as nothing reads it
//!
//! tsql_count(count(x)): an int
//! tsql_sum(sum(x), min(x)): int, bigint, or what DuckDB has for any other type
//! tsql_avg(sum(x), count(x), min(x)): the same, cut towards zero, and decimal(38, max(s, 6))
//! tsql_order(x): a uniqueidentifier as a value that DuckDB sorts as SQL Server does. Anything else is x itself once
//! bound
void RegisterTsqlAggregates(ExtensionLoader &loader);

//! The decimals among a function's arguments take 38 digits and the scale of what is given
void TsqlResolveDecimals(ResolveScalarFunctionTypesInput &input);

} // namespace tsql
} // namespace duckdb
