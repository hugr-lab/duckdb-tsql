//===----------------------------------------------------------------------===//
// tsql_embedding.hpp - for an extension that has tsql built in (spec 012, tsql_sources.cmake)
//===----------------------------------------------------------------------===//

#pragma once

#include "tds_platform.hpp"

namespace duckdb {

class DatabaseInstance;
class ExtensionLoader;

namespace tsql {

//! Whether the database has tsql, as an extension of its own or inside of another one. An embedder asks before it
//! registers anything: two of them do not fit into one database
bool IsLoaded(DatabaseInstance &db);

//! Registers tsql, and the platform that decides about the door's clients: null leaves them to tsql_login. Its
//! functions go into the schema main, whatever the embedder's own do. Throws before it registers anything
void Load(ExtensionLoader &loader, shared_ptr<door::TdsPlatform> platform);

} // namespace tsql
} // namespace duckdb
