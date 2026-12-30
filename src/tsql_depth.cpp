#include "tsql_depth.hpp"

#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"

namespace duckdb {
namespace tsql {
namespace parser {

namespace {

using CountLinks = idx_t (*)(PEGTransformer &, ParseResult &);

//! What transforms the rule in DuckDB, with the links of its chain counted for as long as it does
class ChainProcess : public TransformProcess {
public:
	ChainProcess(PEGTransformer &transformer_p, arena_ptr<TransformProcess> process_p, idx_t links_p)
	    : transformer(transformer_p), process(std::move(process_p)), links(links_p) {
	}
	~ChainProcess() override {
		transformer.ExitExpression(links);
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		return process->Resume(std::move(child_result));
	}

private:
	PEGTransformer &transformer;
	arena_ptr<TransformProcess> process;
	const idx_t links;
};

void CountChain(ParsedGrammar &grammar, const string &rule, CountLinks count) {
	auto entry = grammar.GetRule(rule);
	if (!entry) {
		throw InternalException("tsql: DuckDB's grammar has no rule %s", rule);
	}
	auto original = entry->transform_process;
	auto counted = [original, count](PEGTransformer &transformer,
	                                 ParseResult &parse_result) -> arena_ptr<TransformProcess> {
		auto links = count(transformer, parse_result);
		auto process = original(transformer, parse_result);
		if (links == 0) {
			return process;
		}
		transformer.EnterExpression(links);
		return transformer.MakeProcess<ChainProcess>(transformer, std::move(process), links);
	};
	grammar.SetTransformProcess(rule, counted, entry->collapsible, entry->suppress_suggestions);
}

// FromClause <- 'FROM' List(TableRef)
idx_t LinksOfTables(PEGTransformer &, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	return PEGTransformerFactory::ExtractParseResultsFromList(list.GetChild(1)).size() - 1;
}

// SelectSetOpChain <- IntersectChain SelectSetOpChainTail*
// SelectSetOpChainTail <- SetopClause IntersectChain
//! DuckDB puts UNIONs of one kind side by side: only another kind, and every EXCEPT, is a level more
idx_t LinksOfSetOperations(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &tails = parse_result.Cast<ListParseResult>().Child<OptionalParseResult>(1);
	if (!tails.HasResult()) {
		return 0;
	}
	idx_t links = 0;
	unique_ptr<SetOperationNode> last;
	for (auto &tail : tails.GetResult().Cast<RepeatParseResult>().GetChildren()) {
		auto &clause = tail.get().Cast<ListParseResult>().GetChild(0);
		auto next = transformer.Transform<unique_ptr<SetOperationNode>>(clause);
		if (!last || next->setop_type == SetOperationType::EXCEPT || next->setop_type != last->setop_type ||
		    next->setop_all != last->setop_all) {
			links++;
		}
		last = std::move(next);
	}
	return links;
}

} // namespace

void TsqlCountChains(ParsedGrammar &grammar) {
	for (auto &rule : {"TableRef", "JoinedTableRefChain", "IntersectChain"}) {
		grammar.SetExpressionDepth(rule, ExpressionDepthKind::CHAIN);
	}
	for (auto &rule : {"ParensTableRef", "SelectParens"}) {
		grammar.SetExpressionDepth(rule, ExpressionDepthKind::NESTING);
	}
	CountChain(grammar, "FromClause", LinksOfTables);
	CountChain(grammar, "SelectSetOpChain", LinksOfSetOperations);
}

void TsqlQuackDialect::ApplyGrammarChanges(GrammarChangesInput &input) {
	TsqlCountChains(input.parsed_grammar);
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
