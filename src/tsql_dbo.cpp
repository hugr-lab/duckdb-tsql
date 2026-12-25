#include "tsql_dbo.hpp"
#include "tds_session.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

static const char *const DBO = "dbo";

TsqlDbo::~TsqlDbo() {
	if (own_transaction) {
		try {
			context.transaction.Rollback(nullptr);
		} catch (...) { // NOLINT: it only read the catalog
		}
	}
}

Identifier TsqlDbo::Schema(const Identifier &database) {
	auto name = Database(database);
	auto entry = known.find(name);
	if (entry == known.end()) {
		entry = known.emplace(name, Find(name)).first;
	}
	return entry->second;
}

shared_ptr<door::TdsPlatformLink> TsqlDbo::Platform() const {
	auto door = door::TdsConnectionState::Get(context);
	return door ? door->platform.lock() : nullptr;
}

Identifier TsqlDbo::Database(const Identifier &written) const {
	auto &name = written.empty() ? used : written;
	return name.empty() && !Platform() ? DatabaseManager::TryGetDefaultDatabase(context) : name;
}

Identifier TsqlDbo::Find(const Identifier &database) {
	Identifier written(DBO);
	if (auto platform = Platform()) {
		string schema;
		return platform->DboSchema(context, database.GetIdentifierName(), schema) ? Identifier(schema) : written;
	}
	auto attached = DatabaseManager::Get(context).GetDatabase(database);
	if (!attached) {
		return written;
	}
	if (!context.transaction.HasActiveTransaction()) {
		// a text is parsed before its transaction begins
		context.transaction.BeginTransaction();
		own_transaction = true;
	}
	auto &catalog = attached->GetCatalog();
	auto exists = [&](const Identifier &schema) {
		return catalog.GetSchema(context, schema, OnEntryNotFound::RETURN_NULL) != nullptr;
	};
	if (exists(written)) {
		return written;
	}
	auto by_default = catalog.GetDefaultSchema();
	return by_default && exists(*by_default) ? *by_default : written;
}

void TsqlDbo::After(const SQLStatement &statement) {
	if (statement.type == StatementType::CREATE_STATEMENT) {
		auto &info = *statement.Cast<CreateStatement>().info;
		if (info.type == CatalogType::SCHEMA_ENTRY) {
			auto &schema = info.Cast<CreateSchemaInfo>();
			if (!schema.IsNested() && schema.SchemaName() == Identifier(DBO)) {
				known[Database(schema.SchemaCatalog())] = Identifier(DBO);
			}
		}
		return;
	}
	if (statement.type != StatementType::SET_STATEMENT || statement.Cast<SetStatement>().name != "schema" ||
	    statement.Cast<SetStatement>().set_type != SetType::SET) {
		return;
	}
	// USE x
	auto &value = *statement.Cast<SetVariableStatement>().value;
	if (value.GetExpressionClass() == ExpressionClass::CONSTANT) {
		auto path = QualifiedName::ParseComponents(value.Cast<ConstantExpression>().GetLiteral().ToValue().ToString());
		if (!path.empty()) {
			used = path[0];
		}
	}
}

void TsqlNameSchemas(ClientContext &context, vector<unique_ptr<SQLStatement>> &statements) {
	TsqlDbo dbo(context);
	for (auto &statement : statements) {
		TsqlNameSchemas(*statement, dbo);
		dbo.After(*statement);
	}
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
