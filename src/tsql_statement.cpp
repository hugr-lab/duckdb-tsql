#include "tsql_statement.hpp"
#include "tds_session.hpp"
#include "tsql_depth.hpp"
#include "tsql_dialect.hpp"
#include "tsql_variables.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/planner/extension_callback.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

constexpr const char *GRAMMAR_NAME = "tsql";

//! Where the text of a literal begins in the source: after ', N' or $tag$. A '' inside moves the places after it by one
idx_t TextOffset(PEGTransformer &transformer, const ParseResult &literal) {
	auto source = transformer.token_iterator.Source();
	auto offset = literal.GetOffset();
	if (!source || !offset.IsValid()) {
		return 0;
	}
	auto start = offset.GetIndex();
	if (start < source->size() && (*source)[start] == '$') {
		auto end = source->find('$', start + 1);
		return end == string::npos ? 0 : end + 1;
	}
	auto quote = source->find('\'', start);
	return quote == string::npos ? 0 : quote + 1;
}

// TsqlArgument <- TypeFuncName NamedParameterAssignment Expression
TsqlArguments Arguments(PEGTransformer &transformer, ParseResult &parse_result) {
	TsqlArguments result;
	auto &list = PEGTransformerFactory::ExtractResultFromParens(parse_result);
	for (auto &item : PEGTransformerFactory::ExtractParseResultsFromList(list)) {
		auto &parts = item.get().Cast<ListParseResult>();
		auto name = transformer.Transform<Identifier>(parts.GetChild(0));
		if (!result.emplace(name, transformer.Transform<unique_ptr<ParsedExpression>>(parts.GetChild(2))).second) {
			throw ParserException("The variable name '@%s' has already been declared", name.GetIdentifierName());
		}
	}
	return result;
}

//! What the dialect says of a place in the text has to hold for the query around it, so as many spaces stand before
//! the text as in the query. A door's client knows nothing of that query: there the places are those in its text
vector<unique_ptr<SQLStatement>> ParseText(ClientContext &context, const string &text, idx_t offset) {
	if (!door::TdsConnectionState::Get(context)) {
		return TsqlParse(context, string(offset, ' ') + text);
	}
	try {
		return TsqlParse(context, text);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		error.AddErrorLocation(text);
		error.Throw();
	}
}

// TsqlStatement <- 'TSQL' StringLiteral Parens(List(TsqlArgument))?
arena_ptr<TransformResultValue> FinalizeStatement(PEGTransformer &transformer, ParseResult &parse_result) {
	if (!transformer.options.context) {
		throw ParserException("TSQL is read only on a connection");
	}
	auto &context = *transformer.options.context;
	auto &list = parse_result.Cast<ListParseResult>();
	auto &literal = list.GetChild(1);
	auto literal_type = literal.Cast<StringLiteralParseResult>().string_type;
	if (literal_type != SpecialStringCharacter::STANDARD && literal_type != SpecialStringCharacter::NATIONAL_STRING) {
		throw ParserException("TSQL takes a plain string: '...', N'...' or $tag$...$tag$");
	}
	auto text = transformer.Transform<string>(literal);
	auto &arguments_pr = list.Child<OptionalParseResult>(2);

	auto statements = ParseText(context, text, TextOffset(transformer, literal));
	if (auto door = door::TdsConnectionState::Get(context)) {
		// before a platform's rule around this one puts others in their place
		door->written.clear();
		for (auto &statement : statements) {
			door->written.emplace_back(*statement);
		}
	}
	if (arguments_pr.HasResult()) {
		auto arguments = Arguments(transformer, arguments_pr.GetResult());
		for (auto &statement : statements) {
			TsqlReplaceVariables(*statement, arguments);
		}
	}
	for (auto &statement : statements) {
		TsqlNumberParameters(*statement);
		// the statement around this one, an EXPLAIN or a PREPARE, takes its parameters from the transformer
		for (auto &parameter : statement->named_param_map) {
			auto &known = transformer.named_parameter_map;
			known.emplace(parameter.first, known.size() + 1);
		}
	}
	if (statements.size() == 1) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statements[0]));
	}
	auto multi = make_uniq<MultiStatement>();
	multi->statements = std::move(statements);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(unique_ptr<SQLStatement>(std::move(multi)));
}

arena_ptr<TransformProcess> StartStatement(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeStatement);
}

class TsqlGrammar : public GrammarExtension {
public:
	TsqlGrammar() : GrammarExtension(GRAMMAR_NAME, "TSQL <literal>: a batch of T-SQL") {
	}

	vector<GrammarChange> GetChanges() const override {
		// for the texts that DuckDB reads itself, such as that of query('...')
		auto changes = TsqlDepthChanges();
		changes.push_back(GrammarChange::AddRule("TsqlArgument <- TypeFuncName NamedParameterAssignment Expression"));
		changes.push_back(GrammarChange::AddRule("TsqlStatement <- 'TSQL' StringLiteral Parens(List(TsqlArgument))?",
		                                         StartStatement));
		changes.push_back(GrammarChange::PrependChoice("Statement", "TsqlStatement"));
		changes.push_back(GrammarChange::PrependChoice("ExplainableStatements", "TsqlStatement"));
		return changes;
	}
};

//! DuckDB lists the grammars in use for each connection. Those of others stay
void ActivateGrammar(ClientContext &context) {
	auto &config = ClientConfig::GetConfig(context);
	auto names = config.active_grammar_extensions;
	for (auto &name : names) {
		if (StringUtil::CIEquals(name, GRAMMAR_NAME)) {
			return;
		}
	}
	names.push_back(GRAMMAR_NAME);
	// compiled once for each list of names: DuckDB keeps them
	config.cached_grammar = CompiledGrammar::Create(context, names);
	config.active_grammar_extensions = std::move(names);
}

class GrammarCallback : public ExtensionCallback {
public:
	void OnConnectionOpened(ClientContext &context) override {
		ActivateGrammar(context);
		door::TdsInnerConnection::Note(context);
	}
};

} // namespace

bool TsqlGrammarIsInUse(ClientContext &context) {
	auto &config = ClientConfig::GetConfig(context);
	return !config.current_dialect &&
	       std::any_of(config.active_grammar_extensions.begin(), config.active_grammar_extensions.end(),
	                   [](const string &name) { return StringUtil::CIEquals(name, GRAMMAR_NAME); });
}

string TsqlStatementOf(const string &text) {
	const string word = "$tsql";
	// what may not stand between $tsql and $. The end of the text may be the beginning of the tag: its $ ends one too
	unordered_set<string> taken;
	for (auto at = text.find(word); at != string::npos; at = text.find(word, at)) {
		at += word.size();
		auto end = at;
		while (end < text.size() && StringUtil::CharacterIsDigit(text[end])) {
			end++;
		}
		if (end == text.size() || text[end] == '$') {
			taken.insert(text.substr(at, end - at));
		}
	}
	string number;
	for (idx_t i = 0; taken.count(number); i++) {
		number = to_string(i);
	}
	const auto tag = word + number + "$";
	return "TSQL " + tag + text + tag;
}

void RegisterTsqlStatement(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	GrammarExtension::Register(db, make_shared_ptr<TsqlGrammar>());
	ExtensionCallback::Register(DBConfig::GetConfig(db), make_shared_ptr<GrammarCallback>());
	for (auto &context : ConnectionManager::Get(db).GetConnectionList()) {
		ActivateGrammar(*context);
	}
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
