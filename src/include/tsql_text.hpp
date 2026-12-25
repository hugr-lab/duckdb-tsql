#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

class Expression;
class ExtensionLoader;

namespace tsql {

struct TsqlTextInfo;

//! The type a text expression has in SQL Server, where DuckDB says only VARCHAR: from the types of the columns, casts
//! and literals it is made of. True if DuckDB's type is not enough and the expression has to be cast to it
bool TsqlTextOf(const Expression &expression, TsqlTextInfo &result);
//! That of two texts joined
bool TsqlTextOfJoined(const Expression &left, const Expression &right, TsqlTextInfo &result);

//! UPPER and the like: the text has the type of the argument. The name in lower case
bool TsqlKeepsText(const string &function);

//! tsql_text(x): what the dialect writes around CASE, COALESCE, UPPER and their like, which lose the type of a text. It
//! is x cast to that type, or x itself, and costs nothing then
void RegisterTsqlTextOf(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
