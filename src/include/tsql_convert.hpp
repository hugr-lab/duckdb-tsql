#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! What the dialect writes for CONVERT with a style and for +, whose meaning depends on types it does not know:
//! tsql_format(x [, style]): a date, a time, a float, a uniqueidentifier or bytes as the text of that style, anything
//! else as it is
//! tsql_money_text(x, style): what the query itself casts to money
//! tsql_date_text(x, style): a text that holds a date as SQL Server reads it with that style, in ISO form
//! tsql_bytes(x, style): the bytes a hexadecimal text stands for
//! A third argument, true, makes NULL of what is otherwise an error
//! tsql_add(a, b): joins two texts or two binaries, adds anything else
void RegisterTsqlConvert(ExtensionLoader &loader);

//! What tsql_date_text makes of a text with style 0. False when it holds no date
bool TsqlDateText(const string &written, string &result);

} // namespace tsql
} // namespace duckdb
