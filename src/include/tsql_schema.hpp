#pragma once

#include "tds_platform_link.hpp"

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

//! What the schema of a T-SQL name is in DuckDB: the one that is written, dbo too (spec 006).
//! [a.b] (spec 008): the schema of that name, else b in a, else as written; under a platform always b in a.
//! Texts are read before they run, so the USE of a text is followed here
class TsqlSchemas {
public:
	explicit TsqlSchemas(ClientContext &context_p) : context(context_p) {
	}
	//! Ends the transaction that a lookup needed
	~TsqlSchemas();
	TsqlSchemas(const TsqlSchemas &) = delete;
	TsqlSchemas &operator=(const TsqlSchemas &) = delete;

public:
	//! May the schema need Qualification?
	static bool IsSpecial(const Identifier &schema);
	//! What stands before the name of a table instead of `database` and `schema`. `database`: empty for the one that is
	//! current at this place of the text
	vector<Identifier> Qualification(const Identifier &database, const Identifier &schema);
	//! A statement was read: what follows it sees what it did
	void After(const SQLStatement &statement);

private:
	//! Null outside of a door and without a platform
	shared_ptr<door::TdsPlatformLink> Platform() const;
	//! The database a name means at this place. Empty: the default one of the platform
	Identifier Database(const Identifier &written) const;
	//! The database's catalog, in a transaction. Null when there is none of that name
	optional_ptr<Catalog> Attached(const Identifier &database);

private:
	ClientContext &context;
	bool own_transaction = false;
	//! Of the last USE in the text
	Identifier used;
};

//! The functions of our own SELECTs are DuckDB's, whatever macros of the same names a database has
void TsqlNameFunctions(SQLStatement &statement);
//! Puts the paths of nested schemas into the names of a statement
void TsqlNameSchemas(SQLStatement &statement, TsqlSchemas &schemas);

} // namespace parser
} // namespace tsql
} // namespace duckdb
