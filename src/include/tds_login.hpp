#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {
namespace door {

//! CREATE SECRET (TYPE tsql_login, USER, PASSWORD | VERIFIER, CLAIMS): who may sign in to a door
void RegisterTsqlLoginSecret(ExtensionLoader &loader);

//! A salted scrypt hash that a password can be checked against: $scrypt$ln=14,r=8,p=5$<salt>$<hash>
string MakeTsqlVerifier(const string &password);

//! What a check of a password takes while it runs
idx_t TsqlLoginMemory();

//! CLAIMS of a secret
using TdsClaims = vector<std::pair<string, vector<string>>>;

//! Whether a tsql_login secret lets this login in. An unknown login costs the same work as a known one
bool CheckTsqlLogin(ClientContext &context, const string &user, const string &password,
                    optional_ptr<TdsClaims> claims = nullptr);

} // namespace door
} // namespace tsql
} // namespace duckdb
