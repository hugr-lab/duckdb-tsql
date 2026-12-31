#include "tsql_schema.hpp"
#include "tds_session.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/set_statement.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

TsqlSchemas::~TsqlSchemas() {
	if (own_transaction) {
		try {
			context.transaction.Rollback(nullptr);
		} catch (...) { // NOLINT: it only read the catalog
		}
	}
}

shared_ptr<door::TdsPlatformLink> TsqlSchemas::Platform() const {
	auto door = door::TdsConnectionState::Get(context);
	return door ? door->platform.lock() : nullptr;
}

Identifier TsqlSchemas::Database(const Identifier &written) const {
	auto &name = written.empty() ? used : written;
	return name.empty() && !Platform() ? DatabaseManager::TryGetDefaultDatabase(context) : name;
}

optional_ptr<Catalog> TsqlSchemas::Attached(const Identifier &database) {
	auto attached = DatabaseManager::Get(context).GetDatabase(database);
	if (!attached) {
		return nullptr;
	}
	if (!context.transaction.HasActiveTransaction()) {
		// a text is parsed before its transaction begins
		context.transaction.BeginTransaction();
		own_transaction = true;
	}
	return attached->GetCatalog();
}

bool TsqlSchemas::IsSpecial(const Identifier &schema) {
	return StringUtil::Contains(schema.GetIdentifierName(), ".");
}

vector<Identifier> TsqlSchemas::Qualification(const Identifier &database, const Identifier &schema) {
	vector<Identifier> result;
	if (!database.empty()) {
		result.push_back(database);
	}
	vector<Identifier> path;
	try {
		path = QualifiedName::ParseComponents(schema.GetIdentifierName());
	} catch (const std::exception &) { // no path: a quote in the name
	}
	bool is_path = path.size() > 1;
	for (auto &part : path) {
		is_path = is_path && !part.empty();
	}
	if (is_path && !Platform()) {
		auto name = Database(database);
		auto catalog = Attached(name);
		is_path = catalog && !catalog->GetSchema(context, schema, OnEntryNotFound::RETURN_NULL) &&
		          Catalog::GetSchema(context, name, path, OnEntryNotFound::RETURN_NULL);
		if (is_path && database.empty() && DatabaseManager::Get(context).GetDatabase(path[0])) {
			// a.b.t would be read as the table of the database a
			result.push_back(name);
		}
	}
	if (!is_path) {
		path = {schema};
	}
	result.insert(result.end(), path.begin(), path.end());
	return result;
}

void TsqlSchemas::After(const SQLStatement &statement) {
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

} // namespace parser
} // namespace tsql
} // namespace duckdb
