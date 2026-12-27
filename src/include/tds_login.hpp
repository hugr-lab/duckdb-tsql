#pragma once

#include "duckdb.hpp"

#include <functional>

namespace duckdb {

class ExtensionLoader;

namespace tsql {
namespace door {

//! CREATE SECRET (TYPE tsql_login, USER, PASSWORD | VERIFIER): who may sign in to a door
void RegisterTsqlLoginSecret(ExtensionLoader &loader);

//! A salted scrypt hash that a password can be checked against: $scrypt$ln=14,r=8,p=5$<salt>$<hash>.
//! The hash takes 16 MB of `allocator` while it is made
string MakeTsqlVerifier(const string &password, Allocator &allocator);

//! Has DuckDB read its secrets, which it otherwise does at the first login: by then it may have no access to files.
//! For a statement that runs, whose transaction it uses
void LoadTsqlLogins(ClientContext &context);

//! Does the work it is given and returns after it, perhaps on another thread
using tsql_hash_runner_t = std::function<void(const std::function<void()> &work)>;

//! Whether a tsql_login secret lets this login in. An unknown login costs the same work as a known one. `run` does the
//! hash, which takes nearly all of the time, 16 MB of `allocator` and nothing else of DuckDB
bool CheckTsqlLogin(ClientContext &context, const string &user, const string &password, Allocator &allocator,
                    const tsql_hash_runner_t &run);

} // namespace door
} // namespace tsql
} // namespace duckdb
