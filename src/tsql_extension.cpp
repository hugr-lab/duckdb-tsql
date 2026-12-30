#include "tds_door.hpp"
#include "tds_session.hpp"
#include "tds_thread.hpp"
#include "tsql_aggregate.hpp"
#include "tsql_convert.hpp"
#include "tsql_depth.hpp"
#include "tsql_dialect.hpp"
#include "tsql_embedding.hpp"
#ifndef TSQL_EMBEDDED
#include "tsql_extension.hpp"
#endif
#include "tsql_metadata.hpp"
#include "tsql_number.hpp"
#include "tsql_operators.hpp"
#include "tsql_statement.hpp"
#include "tsql_text.hpp"
#include "tsql_time.hpp"
#include "tsql_types.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/type_constructor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <openssl/crypto.h>

namespace duckdb {
namespace tsql {

namespace {

//===--------------------------------------------------------------------===//
// Functions
//===--------------------------------------------------------------------===//

//! tsql_transpile(batch): the DuckDB SQL a T-SQL batch parses into
void TsqlTranspileFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	// DuckDB's own threads have a small stack on macOS: TSQL <literal> is never read on one of them, and this may be
	door::TdsThread::Run([&] {
		UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t batch) {
			auto statements = parser::TsqlParse(context, batch.GetString());
			string text;
			for (auto &statement : statements) {
				if (!text.empty()) {
					// SET and CALL bring their own
					StringUtil::RTrim(text, ";");
					text += ";\n";
				}
				text += statement->ToString();
			}
			return StringVector::AddString(result, text);
		});
	});
}

//! tsql_global(name): the T-SQL @@ variables that have a meaning here
void TsqlGlobalFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto names = args.data[0].Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, args.size());
	for (auto entry : names) {
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto key = StringUtil::Lower(entry.GetValue().GetString());
		string value;
		if (key == "spid") {
			value = to_string(door::TsqlSpid(context));
		} else if (key == "version") {
			value = string("DuckDB ") + DuckDB::LibraryVersion();
		} else if (key == "servername" || key == "servicename") {
			value = "duckdb";
		} else if (key == "max_precision") {
			value = to_string(Decimal::MAX_WIDTH_DECIMAL);
		} else if (key == "language") {
			value = "us_english";
		} else if (key == "trancount") {
			auto door = door::TdsConnectionState::Get(context);
			value = to_string(door ? idx_t(door->transactions) : context.transaction.IsAutoCommit() ? 0 : 1);
		} else if (key == "user") {
			auto door = door::TdsConnectionState::Get(context);
			value = door ? door->login : "duckdb";
		} else {
			writer.WriteNull();
			continue;
		}
		writer.WriteValue(StringVector::AddString(result, value));
	}
}

//===--------------------------------------------------------------------===//
// Types: the T-SQL names DuckDB does not know
//===--------------------------------------------------------------------===//

//! A T-SQL type whose length or precision has no DuckDB counterpart: the modifiers are accepted and dropped
LogicalType BindIgnoringModifiers(BindLogicalTypeInput &input) {
	if (input.modifiers.size() > 2) {
		throw BinderException("T-SQL type takes at most two modifiers");
	}
	return input.base_type;
}

void RegisterTypes(ExtensionLoader &loader) {
	loader.RegisterType("datetime2", LogicalType::TIMESTAMP, BindIgnoringModifiers);
	loader.RegisterType("datetimeoffset", LogicalType::TIMESTAMP_TZ, BindIgnoringModifiers);
	loader.RegisterType("smalldatetime", LogicalType::TIMESTAMP, BindIgnoringModifiers);
	loader.RegisterType("money", LogicalType::DECIMAL(19, 4), BindIgnoringModifiers);
	loader.RegisterType("smallmoney", LogicalType::DECIMAL(10, 4), BindIgnoringModifiers);
	loader.RegisterType("uniqueidentifier", LogicalType::UUID, BindIgnoringModifiers);
	loader.RegisterType("ntext", LogicalType::VARCHAR, BindIgnoringModifiers);
	loader.RegisterType("image", LogicalType::BLOB, BindIgnoringModifiers);
	loader.RegisterType("rowversion", LogicalType::BLOB, BindIgnoringModifiers);
	loader.RegisterType("sysname", LogicalType::VARCHAR, BindIgnoringModifiers);
	loader.RegisterType("xml", LogicalType::VARCHAR, BindIgnoringModifiers);
	RegisterTsqlSqlVariant(loader);
}

string TsqlVersion() {
#ifdef EXT_VERSION_TSQL
	return EXT_VERSION_TSQL;
#else
	return "experimental";
#endif
}

void TsqlVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(TsqlVersion()), count_t(args.size()));
}

//! What DuckDB's code inside of a loadable extension allocates belongs into the heap of the DuckDB that loads it: that
//! one is counted, purged and trimmed. Once in a process, and the copy's own allocator stays: memory taken from it
//! before is given back to it
void UseAllocatorOf(const DBConfig &config) {
	static const auto OWN = Allocator::DefaultAllocatorReference();
	static const bool DONE = [&] {
		Allocator::DefaultAllocatorReference() = config.default_allocator;
		return true;
	}();
	(void)DONE;
}

void CheckNotLoaded(DatabaseInstance &db) {
	if (IsLoaded(db)) {
		throw InvalidInputException("tsql is in this database already: as an extension of its own, or built into "
		                            "another one. There can be only one of them");
	}
}

//! The configuration file of OpenSSL is a path of the machine that built it, or OPENSSL_CONF: it could load a library
//! into the process or take algorithms away. Nothing to do where another user of the same OpenSSL was first
void IgnoreOpensslConfiguration() {
	if (OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) != 1) {
		throw IOException("tsql: OpenSSL does not start");
	}
}

void Register(ExtensionLoader &loader) {
	IgnoreOpensslConfiguration();
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	UseAllocatorOf(config);
	DialectExtension::Register(config, make_shared_ptr<parser::TsqlDialect>());
	DialectExtension::Register(
	    config, make_shared_ptr<parser::TsqlDialect>(parser::TsqlDialect::NAME_QUOTED_IDENTIFIER_OFF, false));
	DialectExtension::Register(config, make_shared_ptr<parser::TsqlDeclarationsDialect>());
	DialectExtension::Register(config, make_shared_ptr<parser::TsqlQuackDialect>());

	parser::RegisterTsqlStatement(loader);

	RegisterTypes(loader);
	RegisterTsqlText(loader);
	RegisterTsqlBinary(loader);
	RegisterTsqlTextOf(loader);
	RegisterTsqlConvert(loader);
	RegisterTsqlAggregates(loader);
	RegisterTsqlOperators(loader);
	RegisterTsqlNumber(loader);
	RegisterTsqlTime(loader);
	RegisterTsqlMetadata(loader);
	door::RegisterTsqlDoor(loader);

	loader.RegisterFunction(ScalarFunction("tsql_version", {}, LogicalType::VARCHAR, TsqlVersionFunction));
	ScalarFunction transpile("tsql_transpile", {LogicalType::VARCHAR}, LogicalType::VARCHAR, TsqlTranspileFunction);
	transpile.SetStability(FunctionStability::VOLATILE);
	loader.RegisterFunction(transpile);
	ScalarFunction global("tsql_global", {LogicalType::VARCHAR}, LogicalType::VARCHAR, TsqlGlobalFunction);
	global.SetStability(FunctionStability::VOLATILE);
	loader.RegisterFunction(global);
}

} // namespace

bool IsLoaded(DatabaseInstance &db) {
	return ExtensionCallbackManager::Get(db).GetDialectExtension(parser::TsqlDialect::NAME) != nullptr;
}

void Load(ExtensionLoader &loader, shared_ptr<door::TdsPlatform> platform) {
	auto &db = loader.GetDatabaseInstance();
	CheckNotLoaded(db);
	if (platform) {
		string why;
		auto registry = door::TdsPlatformRegistry::Reach(db.GetObjectCache(), why);
		if (!registry) {
			throw InvalidInputException("tsql: %s", why);
		}
		if (!registry->Register(std::move(platform))) {
			throw InvalidInputException("tsql: another platform decides about the clients of this database");
		}
	}
	// one of its own: the embedder's may register into another schema, where the dialect would not find its functions
	ExtensionLoader own(db, loader.GetRegisteredExtensionName().GetIdentifierName());
	Register(own);
}

} // namespace tsql

#ifndef TSQL_EMBEDDED
void TsqlExtension::Load(ExtensionLoader &loader) {
	tsql::CheckNotLoaded(loader.GetDatabaseInstance());
	tsql::Register(loader);
}

std::string TsqlExtension::Name() {
	return "tsql";
}

std::string TsqlExtension::Version() const {
	return tsql::TsqlVersion();
}
#endif

} // namespace duckdb

#ifndef TSQL_EMBEDDED
extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(tsql, loader) {
	duckdb::TsqlExtension().Load(loader);
}
}
#endif
