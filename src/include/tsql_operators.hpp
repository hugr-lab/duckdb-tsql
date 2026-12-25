#pragma once

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! What the dialect writes for operators whose meaning the types decide. Where DuckDB has the operation the function is
//! replaced by it when it is bound
//!
//! tsql_divide(a, b [, digits]): a decimal by SQL Server's rule where one is a decimal and the other a whole number or
//! a decimal; digits are those of the side that is a number written in the query tsql_xor(a, b): xor, of two bits too
//! tsql_like(x, pattern [, escape]): LIKE with [abc], [a-z] and [^a], by code points
//! tsql_soundex(x)
void RegisterTsqlOperators(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
