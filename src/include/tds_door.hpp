#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {
namespace door {

//! tsql_serve, tsql_stop, the tsql_login secret and the settings of the door
void RegisterTsqlDoor(ExtensionLoader &loader);

} // namespace door
} // namespace tsql
} // namespace duckdb
