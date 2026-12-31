#include "tsql_depth.hpp"

#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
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

// TableRef <- InnerTableRef JoinOrPivot*
idx_t LinksOfRepetition(PEGTransformer &, ParseResult &parse_result) {
	auto children = parse_result.Cast<ListParseResult>().GetChildren();
	reference<ParseResult> last = children[children.size() - 1].get();
	if (last.get().type == ParseResultType::OPTIONAL) {
		auto &repeated = last.get().Cast<OptionalParseResult>();
		if (!repeated.HasResult()) {
			return 0;
		}
		last = repeated.GetResult();
	}
	return last.get().Cast<RepeatParseResult>().GetChildren().size();
}

//! What holds a query, a table or a statement of its own kind
idx_t OneLink(PEGTransformer &, ParseResult &) {
	return 1;
}

GrammarChange Counted(const ParsedGrammar &grammar, const string &rule, CountLinks count) {
	auto entry = grammar.GetRule(rule);
	if (!entry || !entry->transform_process) {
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
	return GrammarChange::SetTransformProcess(rule, counted, entry->collapsible, entry->suppress_suggestions);
}

vector<GrammarChange> CountedRules(const ParsedGrammar &grammar) {
	vector<GrammarChange> changes;
	for (auto &rule : {"TableRef", "JoinedTableRefChain", "IntersectChain"}) {
		changes.push_back(Counted(grammar, rule, LinksOfRepetition));
	}
	for (auto &rule : {"ParensTableRef", "SelectParens", "CTESelectBody", "CTEDMLBody", "PivotColumnSubquery",
	                   "DescribeStatement", "PrepareStatement", "ExplainStatement", "CreateTableAs"}) {
		changes.push_back(Counted(grammar, rule, OneLink));
	}
	changes.push_back(Counted(grammar, "FromClause", LinksOfTables));
	changes.push_back(Counted(grammar, "SelectSetOpChain", LinksOfSetOperations));
	return changes;
}

class QuackExtension : public GrammarExtension {
public:
	QuackExtension() : GrammarExtension("tsql_quack", "counts the depth of tables and queries") {
	}

	vector<GrammarChange> GetChanges() const override {
		return TsqlDepthChanges();
	}
};

} // namespace

void TsqlCountChains(ParsedGrammar &grammar) {
	for (auto &change : CountedRules(grammar)) {
		change.Apply(grammar);
	}
}

vector<GrammarChange> TsqlDepthChanges() {
	return CountedRules(ParsedGrammar::CreateDefault());
}

const shared_ptr<CompiledGrammar> &TsqlQuackGrammar() {
	// compiled as DuckDB compiles its own: with the grammar of a dialect a text takes up to eight times as long
	static const auto GRAMMAR = [] {
		QuackExtension extension;
		return CompiledGrammar::Create({extension});
	}();
	return GRAMMAR;
}

} // namespace parser
} // namespace tsql
} // namespace duckdb
