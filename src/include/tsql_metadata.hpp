#pragma once

#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {

class ExtensionLoader;

namespace tsql {

//! tsql_wire_type(data_type): what the OLE DB metadata says of a column of that DuckDB type, from what the door sends
void RegisterTsqlMetadata(ExtensionLoader &loader);

namespace parser {

//! EXEC [db].[sys].sp_columns_100_rowset ... -> a SELECT over DuckDB's own views, for the procedures a linked server
//! asks its metadata with (spec 006). Any other statement stays
void TsqlReadMetadata(ClientContext &context, unique_ptr<SQLStatement> &statement);

//! Is it one of the procedures that TsqlReadMetadata reads?
bool TsqlIsMetadata(const QualifiedName &procedure);

//! The procedure sends no rows: the first row of its SELECT holds the values of its OUTPUT parameters
bool TsqlAnswersByOutput(const QualifiedName &procedure);

} // namespace parser
} // namespace tsql
} // namespace duckdb
