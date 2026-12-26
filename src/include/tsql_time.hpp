#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! smalldatetime, for tsql_time_scale
constexpr int32_t TSQL_MINUTES = -1;

//! What the dialect writes for casts to times:
//! tsql_time_scale(x, n): a time or a timestamp rounded to n digits of the second, around the cast to datetime2(n)
//! tsql_datetime(x): under a cast to datetime, a number as days since 1900-01-01 and a time as one of that day.
//! Anything else as it is. A second argument, true, makes NULL of a number out of range tsql_time(x): under a cast to
//! time, the time of a datetimeoffset in UTC, as it is sent. Anything else as it is
void RegisterTsqlTime(ExtensionLoader &loader);

} // namespace tsql
} // namespace duckdb
