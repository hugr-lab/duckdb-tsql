#pragma once

#include "tds_platform_link.hpp"

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

//! What the schema of a T-SQL name is in DuckDB.
//! dbo (spec 006): what a platform says, else the database's own dbo, else its default schema, else dbo as written.
//! [a.b] (spec 008): the schema of that name, else b in a, else as written; under a platform always b in a.
//! Texts are read before they run, so the USE and CREATE SCHEMA of a text are followed here
class TsqlDbo {
public:
	explicit TsqlDbo(ClientContext &context_p) : context(context_p) {
	}
	//! Ends the transaction that a lookup needed
	~TsqlDbo();
	TsqlDbo(const TsqlDbo &) = delete;
	TsqlDbo &operator=(const TsqlDbo &) = delete;

public:
	//! `database`: empty for the one that is current at this place of the text
	Identifier Schema(const Identifier &database);
	//! May the schema need Qualification?
	static bool IsSpecial(const Identifier &schema);
	//! What stands before the name of a table instead of `database` and `schema`
	vector<Identifier> Qualification(const Identifier &database, const Identifier &schema);
	//! A statement was read: what follows it sees what it did
	void After(const SQLStatement &statement);

private:
	//! Null outside of a door and without a platform
	shared_ptr<door::TdsPlatformLink> Platform() const;
	//! The database a name means at this place. Empty: the default one of the platform
	Identifier Database(const Identifier &written) const;
	Identifier Find(const Identifier &database);
	//! The database's catalog, in a transaction. Null when there is none of that name
	optional_ptr<Catalog> Attached(const Identifier &database);

private:
	ClientContext &context;
	bool own_transaction = false;
	//! Of the last USE in the text
	Identifier used;
	identifier_map_t<Identifier> known;
};

//! The functions of our own SELECTs are DuckDB's, whatever macros of the same names a database has
void TsqlNameFunctions(SQLStatement &statement);
//! Puts the schema that dbo is into the names of a statement
void TsqlNameSchemas(SQLStatement &statement, TsqlDbo &dbo);

} // namespace parser
} // namespace tsql
} // namespace duckdb
