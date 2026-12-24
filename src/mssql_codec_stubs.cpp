#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_table_options.hpp"
#include "connection/mssql_settings.hpp"
#include "mssql_reserved_bytes.hpp"
#include "query/mssql_simple_query.hpp"
#include "query/mssql_sql_params.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_socket.hpp"
// Three codec files of mssql-extension mention its catalog and its connection, which are not compiled in (spec 002).
// The door never gets there; the binaries that link the whole archive still need the names.

namespace duckdb {

[[noreturn]] static void Unused() {
	throw InternalException("tsql compiles mssql-extension's codecs only");
}
void MSSQLCatalog::ValidateTableOptions(const MSSQLTableOptions &) {
	Unused();
}
void MSSQLCatalog::ValidateStringTargets(const vector<LogicalType> &) {
	Unused();
}
string MSSQLCatalog::ResolveVarcharCollation(ClientContext &, bool, bool) {
	Unused();
}
string MSSQLCatalog::WireVarcharCollation(const string &) const {
	Unused();
}
bool MSSQLSettingBool(ClientContext &, const char *) {
	Unused();
}
string MSSQLTableOptions::CreateTableSuffix() const {
	Unused();
}
string MSSQLTableOptions::PostCreateStatement(const string &, const string &) const {
	Unused();
}
SimpleQueryResult MSSQLSimpleQuery::Execute(tds::TdsConnection &, const tds::Request &, int) {
	Unused();
}
namespace tds {
bool TdsConnection::TransitionState(ConnectionState, ConnectionState, const char *) {
	Unused();
}
void TdsConnection::Close() {
	Unused();
}
bool TdsSocket::ReceiveMessage(std::vector<uint8_t> &, int) {
	Unused();
}
bool TdsSocket::Send(const uint8_t *, size_t) {
	Unused();
}
} // namespace tds
namespace mssql {
void ReservedBytes::Hold(uint64_t) {
	Unused();
}
ReservedBytes::~ReservedBytes() {
}
tds::Request BuildExecuteSqlRequest(const std::string &, const std::string &,
                                    const std::vector<std::pair<std::string, std::string>> &) {
	Unused();
}
} // namespace mssql
} // namespace duckdb
