#include "tsql_dialect.hpp"
#include "tsql_tokenizer.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/ast/distinct_clause.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Parse result helpers
//===--------------------------------------------------------------------===//

//! The alternative a choice rule matched (a rule's result wraps its body in a one-element list)
ParseResult &Unwrap(ParseResult &parse_result) {
	if (parse_result.type == ParseResultType::LIST) {
		auto &list = parse_result.Cast<ListParseResult>();
		if (list.GetChildren().size() == 1 && list.GetChild(0).type == ParseResultType::CHOICE) {
			return list.Child<ChoiceParseResult>(0).GetResult();
		}
	}
	if (parse_result.type == ParseResultType::CHOICE) {
		return parse_result.Cast<ChoiceParseResult>().GetResult();
	}
	return parse_result;
}

//! The items of an X* / X+ child, empty when it matched nothing
vector<reference<ParseResult>> RepeatItems(ParseResult &parse_result) {
	vector<reference<ParseResult>> items;
	if (parse_result.type == ParseResultType::OPTIONAL) {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			return RepeatItems(optional.GetResult());
		}
		return items;
	}
	if (parse_result.type == ParseResultType::REPEAT) {
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			items.push_back(child.get());
		}
		return items;
	}
	items.push_back(parse_result);
	return items;
}

optional_ptr<ParseResult> OptionalChild(ListParseResult &list, idx_t index) {
	auto &optional = list.Child<OptionalParseResult>(index);
	if (!optional.HasResult()) {
		return nullptr;
	}
	return &optional.GetResult();
}

//! The keyword a rule like `Kw <- 'A' / 'B'` matched
string MatchedKeyword(ParseResult &parse_result) {
	auto &inner = Unwrap(parse_result);
	if (inner.type == ParseResultType::KEYWORD) {
		return StringUtil::Upper(inner.Cast<KeywordParseResult>().keyword);
	}
	return StringUtil::Upper(inner.Name());
}

//! Every result of rule `name` under `parse_result`, in order, without descending into a match
void CollectNamed(ParseResult &parse_result, const char *name, vector<reference<ParseResult>> &out) {
	if (StringUtil::CIEquals(parse_result.Name(), name)) {
		out.push_back(parse_result);
		return;
	}
	switch (parse_result.type) {
	case ParseResultType::LIST:
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			CollectNamed(child.get(), name, out);
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			CollectNamed(child.get(), name, out);
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			CollectNamed(optional.GetResult(), name, out);
		}
		break;
	}
	case ParseResultType::CHOICE:
		CollectNamed(parse_result.Cast<ChoiceParseResult>().GetResult(), name, out);
		break;
	default:
		break;
	}
}

template <class T>
arena_ptr<TransformResultValue> FinalizePassthroughChoice(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<T>(transformer.Transform<T>(Unwrap(parse_result)));
}

template <arena_ptr<TransformResultValue> (*FINALIZE)(PEGTransformer &, ParseResult &)>
arena_ptr<TransformProcess> Start(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FINALIZE);
}

//===--------------------------------------------------------------------===//
// Batch: statements need no ';' between them
//===--------------------------------------------------------------------===//

// TsqlBatch <- Statement TsqlBatchTail*
// TsqlBatchTail <- ';'* Statement
arena_ptr<TransformResultValue> FinalizeBatch(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	vector<unique_ptr<SQLStatement>> statements;
	statements.push_back(transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(0)));
	for (auto &tail : RepeatItems(list.GetChild(1))) {
		auto &tail_list = tail.get().Cast<ListParseResult>();
		statements.push_back(transformer.Transform<unique_ptr<SQLStatement>>(tail_list.GetChild(1)));
	}
	for (auto &statement : statements) {
		TsqlRewriteStatement(*statement);
	}
	if (statements.size() == 1) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statements[0]));
	}
	auto multi = make_uniq<MultiStatement>();
	multi->statements = std::move(statements);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(multi));
}

//===--------------------------------------------------------------------===//
// SELECT [DISTINCT] [TOP (n) [PERCENT] [WITH TIES]] targets
//===--------------------------------------------------------------------===//

unique_ptr<ResultModifier> TransformTop(PEGTransformer &transformer, ParseResult &parse_result) {
	// TsqlTopClause <- 'TOP' TsqlTopValue TsqlTopPercent? TsqlTopWithTies?
	auto &list = parse_result.Cast<ListParseResult>();
	auto value = transformer.Transform<unique_ptr<ParsedExpression>>(Unwrap(list.GetChild(1)));
	if (OptionalChild(list, 3)) {
		throw ParserException("T-SQL TOP ... WITH TIES is not supported");
	}
	auto modifier = make_uniq<LimitModifier>();
	modifier->limit_type = OptionalChild(list, 2) ? LimitValueType::PERCENTAGE : LimitValueType::ROW_COUNT;
	modifier->limit = std::move(value);
	return std::move(modifier);
}

// SelectClause <- 'SELECT' DistinctClause? TsqlTopClause? TargetList?
arena_ptr<TransformResultValue> FinalizeSelectClause(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto result = make_uniq<SelectNode>();
	if (auto distinct_pr = OptionalChild(list, 1)) {
		auto distinct = transformer.Transform<DistinctClause>(*distinct_pr);
		if (distinct.is_distinct) {
			auto modifier = make_uniq<DistinctModifier>();
			for (auto &target : distinct.distinct_targets) {
				modifier->distinct_on_targets.push_back(target->Copy());
			}
			result->modifiers.push_back(std::move(modifier));
		}
	}
	auto targets_pr = OptionalChild(list, 3);
	if (!targets_pr) {
		throw ParserException("SELECT clause without selection list");
	}
	auto targets = transformer.Transform<vector<unique_ptr<ParsedExpression>>>(*targets_pr);
	for (auto &target : targets) {
		result->select_list.push_back(std::move(target));
	}
	if (auto top_pr = OptionalChild(list, 2)) {
		// placed after ORDER BY by the rewriter, once the statement's modifiers are known
		result->modifiers.push_back(TransformTop(transformer, *top_pr));
	}
	return transformer.MakeResult<unique_ptr<SelectNode>>(std::move(result));
}

//===--------------------------------------------------------------------===//
// CONVERT / TRY_CONVERT (type, expression [, style])
//===--------------------------------------------------------------------===//

// TsqlConvertExpression <- TsqlConvertName '(' Type ',' Expression TsqlConvertStyle? ')'
arena_ptr<TransformResultValue> FinalizeConvert(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto try_cast = MatchedKeyword(list.GetChild(0)) == "TRY_CONVERT";
	auto type = transformer.Transform<LogicalType>(list.GetChild(2));
	auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(4));
	unique_ptr<ParsedExpression> result = make_uniq<CastExpression>(type, std::move(expression), try_cast);
	// the style (list child 5) picks a text format for date and number conversions: parsed, not applied yet
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(std::move(result));
}

//===--------------------------------------------------------------------===//
// Types: bit is boolean, (MAX) is a length
//===--------------------------------------------------------------------===//

unique_ptr<ParsedExpression> TypeNamed(const char *name) {
	return make_uniq<TypeExpression>(Identifier(name), vector<unique_ptr<ParsedExpression>>());
}

// BitType <- 'BIT': T-SQL bit is a boolean
arena_ptr<TransformResultValue> FinalizeBitType(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(TypeNamed("BOOLEAN"));
}

// TsqlMaxType <- TsqlMaxTypeName '(' 'MAX' ')'
arena_ptr<TransformResultValue> FinalizeMaxType(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto name = MatchedKeyword(list.GetChild(0));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(TypeNamed(name == "VARBINARY" ? "BLOB" : "VARCHAR"));
}

//===--------------------------------------------------------------------===//
// EXEC[UTE] procedure [args] -> CALL procedure(args)
//===--------------------------------------------------------------------===//

// TsqlExecStatement <- TsqlExecKeyword QualifiedName TsqlExecArgs?
// TsqlExecArgs <- List(TsqlExecArg)
// TsqlExecArg <- TsqlExecNamedArg / Expression
// TsqlExecNamedArg <- ColId '=' Expression
arena_ptr<TransformResultValue> FinalizeExec(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto name = transformer.Transform<QualifiedName>(list.GetChild(1));
	vector<FunctionArgument> arguments;
	if (auto args_pr = OptionalChild(list, 2)) {
		vector<reference<ParseResult>> args;
		CollectNamed(*args_pr, "TsqlExecArg", args);
		for (auto &arg : args) {
			auto &chosen = Unwrap(arg.get());
			if (StringUtil::CIEquals(chosen.Name(), "TsqlExecNamedArg")) {
				auto &named = chosen.Cast<ListParseResult>();
				auto parameter = transformer.Transform<string>(named.GetChild(0));
				if (StringUtil::StartsWith(parameter, "@")) {
					parameter = parameter.substr(1);
				}
				auto value = transformer.Transform<unique_ptr<ParsedExpression>>(named.GetChild(2));
				arguments.emplace_back(Identifier(parameter), std::move(value));
			} else {
				arguments.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(chosen));
			}
		}
	}
	auto call = make_uniq<CallStatement>();
	auto function = make_uniq<FunctionExpression>(name, std::move(arguments));
	call->function = std::move(function);
	unique_ptr<SQLStatement> result = std::move(call);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(result));
}

} // namespace

//===--------------------------------------------------------------------===//
// The grammar
//===--------------------------------------------------------------------===//

void TsqlDialect::ApplyGrammarChanges(GrammarChangesInput &input) {
	auto &grammar = input.parsed_grammar;
	auto original = [&](const string &rule) {
		auto entry = grammar.GetRule(rule);
		if (!entry) {
			throw InternalException("tsql: DuckDB's grammar has no rule %s", rule);
		}
		return entry->transform_process;
	};

	// a batch: statements one after another, ';' optional
	grammar.AddRule("TsqlBatch <- Statement TsqlBatchTail*", Start<FinalizeBatch>);
	grammar.AddRule("TsqlBatchTail <- ';'* Statement");
	grammar.ReplaceRule("TopLevelStatement <- TsqlBatch? (';'+ / EndOfInput)", original("TopLevelStatement"));

	// SELECT TOP
	grammar.AddRule("TsqlTopClause <- 'TOP' TsqlTopValue TsqlTopPercent? TsqlTopWithTies?");
	grammar.AddRule("TsqlTopValue <- ParensExpression / LiteralExpression / Parameter");
	grammar.AddRule("TsqlTopPercent <- 'PERCENT'");
	grammar.AddRule("TsqlTopWithTies <- 'WITH' 'TIES'");
	grammar.ReplaceRule("SelectClause <- 'SELECT' DistinctClause? TsqlTopClause? TargetList?",
	                    Start<FinalizeSelectClause>);

	// CONVERT / TRY_CONVERT
	grammar.AddRule("TsqlConvertExpression <- TsqlConvertName '(' Type ',' Expression TsqlConvertStyle? ')'",
	                Start<FinalizeConvert>);
	grammar.AddRule("TsqlConvertName <- 'CONVERT' / 'TRY_CONVERT'");
	grammar.AddRule("TsqlConvertStyle <- ',' Expression");
	grammar.PrependChoice("SingleExpression", "TsqlConvertExpression");

	// types
	grammar.ReplaceRule("BitType <- 'BIT'", Start<FinalizeBitType>);
	grammar.AddRule("TsqlMaxType <- TsqlMaxTypeName '(' 'MAX' ')'", Start<FinalizeMaxType>);
	grammar.AddRule("TsqlMaxTypeName <- 'VARCHAR' / 'NVARCHAR' / 'VARBINARY'");
	grammar.PrependChoice("TypeVariations", "TsqlMaxType");

	// EXEC[UTE] procedure
	grammar.AddRule("TsqlExecStatement <- TsqlExecKeyword QualifiedName TsqlExecArgs?", Start<FinalizeExec>);
	grammar.AddRule("TsqlExecKeyword <- 'EXEC' / 'EXECUTE'");
	grammar.AddRule("TsqlExecArgs <- List(TsqlExecArg)");
	grammar.AddRule("TsqlExecArg <- TsqlExecNamedArg / Expression");
	grammar.AddRule("TsqlExecNamedArg <- ColId '=' Expression");
	grammar.PrependChoice("Statement", "TsqlExecStatement");

	// DML: INTO and FROM are optional in T-SQL
	grammar.ReplaceRule("InsertStatement <- WithClause? 'INSERT' OrAction? 'INTO'? InsertTarget ByNameOrPosition? "
	                    "InsertColumnList? OverridingClause? InsertValues OnConflictClause? ReturningClause?",
	                    original("InsertStatement"));
	grammar.ReplaceRule("DeleteStatement <- WithClause? 'DELETE' 'FROM'? TargetOptAlias DeleteUsingClause? "
	                    "WhereClause? ReturningClause?",
	                    original("DeleteStatement"));
	grammar.ReplaceRule("MergeIntoStatement <- WithClause? 'MERGE' 'INTO'? TargetOptAlias MergeIntoUsingClause "
	                    "JoinQualifier MergeMatch+ ReturningClause?",
	                    original("MergeIntoStatement"));
}

unique_ptr<Tokenizer> TsqlDialect::CreateTokenizer(CreateTokenizerInput &input) {
	return make_uniq<TsqlTokenizer>(input.keyword_helper);
}

//===--------------------------------------------------------------------===//
// Parsing a batch
//===--------------------------------------------------------------------===//

vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, const string &batch) {
	auto options = ParserOptions::Builtin();
	options.extensions = DBConfig::GetConfig(context).GetCallbackManager();
	options.context = context;
	return TsqlParse(context, options, batch);
}

vector<unique_ptr<SQLStatement>> TsqlParse(ClientContext &context, ParserOptions options, const string &batch) {
	auto dialect = ExtensionCallbackManager::Get(context).GetDialectExtension("tsql");
	if (!dialect) {
		throw InvalidInputException("tsql: the T-SQL dialect is not registered");
	}
	options.compiled_grammar = dialect->GetCompiledGrammar(context);
	options.integer_division = true;
	options.parser_override_setting = AllowParserOverride::DEFAULT_OVERRIDE;
	Parser parser(options);
	parser.ParseQuery(batch);
	vector<unique_ptr<SQLStatement>> result;
	for (auto &statement : parser.statements) {
		if (statement->type == StatementType::MULTI_STATEMENT) {
			auto &multi = statement->Cast<MultiStatement>();
			for (auto &inner : multi.statements) {
				result.push_back(std::move(inner));
			}
			continue;
		}
		result.push_back(std::move(statement));
	}
	return result;
}

} // namespace duckdb
