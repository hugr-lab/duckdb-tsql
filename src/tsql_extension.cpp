#include "tsql_extension.hpp"
#include "tds_door.hpp"
#include "tds_session.hpp"
#include "tsql_dialect.hpp"
#include "tsql_types.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/type_constructor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// TSQL <batch>
//===--------------------------------------------------------------------===//

//! The offset of the batch after a leading `TSQL` word, or no value when the query does not start with it
optional_idx TsqlPrefix(const string &query) {
	idx_t i = 0;
	while (i < query.size() && StringUtil::CharacterIsSpace(query[i])) {
		i++;
	}
	if (i + 4 > query.size() || !StringUtil::CIEquals(query.substr(i, 4), "tsql")) {
		return optional_idx();
	}
	i += 4;
	if (i < query.size() && !StringUtil::CharacterIsSpace(query[i])) {
		return optional_idx();
	}
	return i;
}

ParserOverrideResult TsqlParserOverride(ParserExtensionInfo *, const string &query, ParserOptions &options) {
	auto batch_start = TsqlPrefix(query);
	if (!batch_start.IsValid() || !options.context) {
		return ParserOverrideResult();
	}
	try {
		return ParserOverrideResult(TsqlParse(*options.context, options, query.substr(batch_start.GetIndex())));
	} catch (std::exception &ex) {
		return ParserOverrideResult(ex);
	}
}

//===--------------------------------------------------------------------===//
// Functions
//===--------------------------------------------------------------------===//

//! tsql_transpile(batch): the DuckDB SQL a T-SQL batch parses into
void TsqlTranspileFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t batch) {
		auto statements = TsqlParse(context, batch.GetString());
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
	loader.RegisterType("sql_variant", LogicalType::VARCHAR, BindIgnoringModifiers);
}

void TsqlVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(TsqlExtension().Version()), count_t(args.size()));
}

void LoadInternal(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	DialectExtension::Register(config, make_shared_ptr<TsqlDialect>());

	ParserExtension parser_extension;
	parser_extension.parser_override = TsqlParserOverride;
	ParserExtension::Register(config, parser_extension);

	RegisterTypes(loader);
	RegisterTsqlVarchar(loader);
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

void TsqlExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string TsqlExtension::Name() {
	return "tsql";
}

std::string TsqlExtension::Version() const {
#ifdef EXT_VERSION_TSQL
	return EXT_VERSION_TSQL;
#else
	return "experimental";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(tsql, loader) {
	duckdb::LoadInternal(loader);
}
}
