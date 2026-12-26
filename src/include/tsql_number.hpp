#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! What a cast makes a number of
enum class TsqlNumber : uint8_t { NONE, TINYINT, SMALLINT, INT, BIGINT, BIT, DECIMAL, REAL, FLOAT, SMALLMONEY, MONEY };

bool TsqlIsWhole(TsqlNumber type);
//! As SQL Server calls it: int
const char *TsqlNumberName(TsqlNumber type);

//! A text as DuckDB reads the same number that SQL Server reads there. False when SQL Server reads none
bool TsqlNumberText(const string &written, TsqlNumber type, string &result);

//! What the dialect writes under a cast to a number, whose meaning depends on types it does not know:
//! tsql_whole(x, 'int'): a decimal or a float cut to a whole one, a text or bytes read as SQL Server reads them
//! tsql_number_text(x, 'decimal'): a text with that number as DuckDB reads it, anything else as it is
//! A third argument, true, makes NULL of what is otherwise an error
void RegisterTsqlNumber(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
