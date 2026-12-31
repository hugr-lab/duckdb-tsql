// Calls of a client's library: sp_executesql, prepared statements, the describe procedures. The tokens and their order
// are as recorded from SQL Server 2025
#include "tds_describe.hpp"
#include "tds_worker_scope.hpp"
#include "tsql_dialect.hpp"
#include "tsql_metadata.hpp"
#include "tsql_row_stream.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! As SQL Server: a text may call itself through its own parameter
constexpr idx_t MAX_CALL_DEPTH = 32;

bool IsPrepared(const string &procedure) {
	return procedure == "sp_prepare" || procedure == "sp_prepexec";
}

//! The argument of this name, or the unnamed one at this position
optional_ptr<const TdsArgument> FindArgument(const TdsCall &call, idx_t position, const string &name) {
	for (auto &argument : call.arguments) {
		if (StringUtil::CIEquals(argument.name, name)) {
			return argument;
		}
	}
	if (position < call.arguments.size() && call.arguments[position].name.empty()) {
		return call.arguments[position];
	}
	return nullptr;
}

const TdsArgument &RequireArgument(const TdsCall &call, idx_t position, const string &name) {
	auto result = FindArgument(call, position, name);
	if (!result) {
		throw TdsError(201, "Procedure or function '" + call.system_procedure + "' expects parameter '@" + name +
		                        "', which was not supplied.");
	}
	return *result;
}

string TextOf(const TdsArgument &argument, const string &name) {
	auto &value = argument.value;
	if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
		throw TdsError(214, "Procedure expects parameter '@" + name + "' of type 'ntext/nchar/nvarchar'.");
	}
	return StringValue::Get(value);
}

string RequireText(const TdsCall &call, idx_t position, const string &name) {
	return TextOf(RequireArgument(call, position, name), name);
}

//! The declarations may be missing or NULL
vector<parser::TsqlVariable> Variables(const parser::TsqlGrammars &grammars, const TdsCall &call, idx_t position) {
	auto argument = FindArgument(call, position, "params");
	if (!argument || argument->value.IsNull()) {
		return {};
	}
	return parser::ParseTsqlVariables(grammars, argument->value.ToString());
}

int32_t RequireHandle(const TdsCall &call) {
	auto &value = RequireArgument(call, 0, "handle").value;
	auto handle = value.DefaultTryCastAs(LogicalType::INTEGER);
	return handle && !handle->IsNull() ? IntegerValue::Get(*handle) : 0;
}

[[noreturn]] void ThrowNoHandle(int32_t handle) {
	throw TdsError(8179, "Could not find prepared statement with handle " + to_string(handle) + ".");
}

//! What DuckDB prepares. The rest runs from its text each time
bool CanPrepare(const vector<unique_ptr<SQLStatement>> &statements) {
	if (statements.size() != 1) {
		return false;
	}
	switch (statements[0]->type) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
		return true;
	default:
		return false;
	}
}

void WithoutAtomic(vector<unique_ptr<SQLStatement>> &statements) {
	if (!statements.empty() && statements[0] && IsOfText(*statements[0])) {
		statements.erase_at(statements.size() - 1);
		statements.erase_at(0);
	}
}

//! Transactions, SET and the door's own procedures return no rows, or nothing DuckDB could describe
bool CanDescribe(const SQLStatement &statement) {
	return statement.type != StatementType::TRANSACTION_STATEMENT && statement.type != StatementType::SET_STATEMENT &&
	       statement.type != StatementType::CREATE_STATEMENT && statement.type != StatementType::DROP_STATEMENT &&
	       !(statement.type == StatementType::CALL_STATEMENT && IsSystemCall(statement.Cast<CallStatement>()));
}

vector<string> Names(const vector<Identifier> &names) {
	vector<string> result;
	for (auto &name : names) {
		result.push_back(name.GetIdentifierName());
	}
	return result;
}

string ExecOf(const QualifiedName &procedure) {
	string text = "EXEC ";
	for (auto &qualifier : {procedure.Catalog(), procedure.Schema()}) {
		text += qualifier.empty() ? "" : InBrackets(qualifier.GetIdentifierName()) + ".";
	}
	return text + InBrackets(procedure.Name().GetIdentifierName());
}

//! Its texts are nvarchar(n) as SQL Server's: the clients bind them with that length
void WriteTable(const TdsTable &table, TdsAnswer &answer, Allocator &allocator) {
	TdsRowStream encoder(table.types, table.names, false);
	encoder.WriteHeader(answer.tokens.bytes);
	for (idx_t from = 0; from < table.rows.size(); from += STANDARD_VECTOR_SIZE) {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, table.rows.size() - from);
		DataChunk chunk;
		chunk.Initialize(allocator, table.types);
		for (idx_t column = 0; column < table.types.size(); column++) {
			for (idx_t row = 0; row < count; row++) {
				chunk.data[column].Append(table.rows[from + row][column].DefaultCastAs(table.types[column]));
			}
		}
		chunk.SetChildCardinality(count);
		encoder.WriteRows(chunk, answer.tokens.bytes, allocator);
	}
	answer.tokens.WriteDone(TDS_DONE_MORE | TDS_DONE_COUNT, COMMAND_SELECT, table.rows.size(), TdsDone::IN_PROCEDURE);
	answer.Flush();
}

} // namespace

bool IsSystemCall(const CallStatement &statement) {
	auto &function = statement.function->Cast<FunctionExpression>();
	return !TdsCall::SystemProcedure(function.GetQualifiedName().Name().GetIdentifierName()).empty();
}

void WithText(const string &text, const std::function<void()> &run) {
	try {
		run();
	} catch (TdsDisconnect &) {
		throw;
	} catch (TdsError &) {
		throw;
	} catch (std::exception &ex) {
		ErrorData error(ex);
		error.AddErrorLocation(text);
		error.Throw();
	}
}

void DeclaredVariables::Check(const SQLStatement &statement) {
	if (statement.named_param_map.empty()) {
		return;
	}
	if (names.empty()) {
		for (auto &variable : variables) {
			names.insert(Identifier(variable.name));
		}
	}
	for (auto &parameter : statement.named_param_map) {
		if (names.find(parameter.first) == names.end()) {
			throw TdsError(137, "Must declare the scalar variable \"@" + parameter.first.GetIdentifierName() + "\".");
		}
	}
}

void DeclaredVariables::Describe(SQLStatement &statement, optional_ptr<vector<string>> undeclared) {
	if (!undeclared) {
		Check(statement);
	}
	if (statement.named_param_map.empty()) {
		return;
	}
	if (nulls.empty()) {
		for (auto &variable : variables) {
			nulls.emplace(Identifier(variable.name),
			              make_uniq<CastExpression>(variable.type, ConstantExpression::FromValue(Value())));
		}
	}
	parser::TsqlReplaceVariables(statement, nulls, undeclared);
	parser::TsqlNumberParameters(statement);
}

TdsValues UsedValues(const identifier_map_t<idx_t> &parameters, const TdsValues &values) {
	TdsValues result;
	for (auto &parameter : parameters) {
		auto value = values.find(parameter.first);
		if (value != values.end()) {
			result.insert(*value);
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Calls
//===--------------------------------------------------------------------===//

TdsWorker::Done TdsWorker::Calls(const vector<TdsCall> &calls, TdsAnswer &answer) {
	Done done;
	idx_t next = 0;
	while (next < calls.size() && !answer.Cancelled() && !answer.ticket->refused && !LostTransaction()) {
		if (next > 0) {
			answer.tokens.WriteDone(done.status | TDS_DONE_MORE | TDS_DONE_CALLS, done.command, done.rows, done.token);
			answer.Flush();
		}
		done = Call(calls[next++], answer);
		answer.ticket->worked = true;
	}
	OwedReset(calls, next, answer);
	return done;
}

void TdsWorker::OwedReset(const vector<TdsCall> &calls, idx_t next, TdsAnswer &answer) {
	for (; next < calls.size(); next++) {
		// the client takes a reset for done whatever became of the call before
		if (calls[next].system_procedure == RESET_PROCEDURE) {
			Reset(false, answer);
			return;
		}
	}
}

TdsWorker::Done TdsWorker::Call(const TdsCall &call, TdsAnswer &answer) {
	struct Depth {
		explicit Depth(idx_t &depth_p) : depth(depth_p) {
			depth++;
		}
		~Depth() {
			depth--;
		}
		idx_t &depth;
	} depth(call_depth);

	optional<int32_t> handle;
	vector<Value> outputs;
	uint32_t status = 0;
	auto error = Try(answer, [&] {
		if (call_depth > MAX_CALL_DEPTH) {
			throw TdsError(217, "Maximum stored procedure nesting level exceeded (limit 32).");
		}
		status = Procedure(call, handle, outputs, answer);
	});
	error = error == 0 ? status : error;
	if (error != 0) {
		FailAtomic();
	}
	answer.tokens.WriteReturnStatus(UnsafeNumericCast<int32_t>(error));
	if (IsPrepared(call.system_procedure)) {
		answer.tokens.WriteHandle(handle);
	}
	for (idx_t i = 0; i < outputs.size(); i++) {
		auto &argument = call.arguments[i];
		if (argument.output) {
			auto size = GetTypeIdSize(outputs[i].type().InternalType());
			optional<int64_t> value;
			if (!outputs[i].IsNull()) {
				value = outputs[i].GetValue<int64_t>();
			}
			answer.tokens.WriteReturnValue(UnsafeNumericCast<uint16_t>(i),
			                               argument.name.empty() ? string() : "@" + argument.name,
			                               UnsafeNumericCast<uint8_t>(size), value);
		}
	}
	return {error == 0 ? uint16_t(0) : TDS_DONE_ERROR, COMMAND_CALL, 0, TdsDone::PROCEDURE};
}

uint32_t TdsWorker::Procedure(const TdsCall &call, optional<int32_t> &handle, vector<Value> &outputs,
                              TdsAnswer &answer) {
	auto &name = call.system_procedure;
	statement_type = StatementType::INVALID_STATEMENT;
	if (name.empty() && parser::TsqlAnswersByOutput(call.name)) {
		outputs = CallForOutput(call, answer);
	} else if (name.empty()) {
		CallByName(call, answer);
	} else if (name == RESET_PROCEDURE) {
		Reset(false, answer);
	} else if (name == "sp_executesql") {
		// its first two parameters go by position whatever their names are
		if (call.arguments.empty()) {
			RequireArgument(call, 0, "statement");
		}
		auto text = TextOf(call.arguments[0], "statement");
		vector<parser::TsqlVariable> variables;
		if (call.arguments.size() > 1 && !call.arguments[1].value.IsNull()) {
			variables = parser::ParseTsqlVariables(session.grammars, call.arguments[1].value.ToString());
		}
		ExecuteText(text, variables, BindTdsArguments(variables, call.arguments, 2), answer);
	} else if (IsPrepared(name)) {
		return PrepareCall(call, handle, answer);
	} else if (name == "sp_execute") {
		auto number = RequireHandle(call);
		auto prepared = session.Find(number);
		if (!prepared) {
			ThrowNoHandle(number);
		}
		auto values = BindTdsArguments(prepared->variables, call.arguments, 1);
		ExecutePrepared(number, prepared, &values, handle, answer);
	} else if (name == "sp_unprepare") {
		auto number = RequireHandle(call);
		if (!session.Drop(number)) {
			ThrowNoHandle(number);
		}
	} else if (name == "sp_describe_first_result_set") {
		auto text = RequireText(call, 0, "tsql");
		DescribeResult(text, Variables(session.grammars, call, 1), answer);
	} else if (name == "sp_describe_undeclared_parameters") {
		auto text = RequireText(call, 0, "tsql");
		DescribeParameters(text, Variables(session.grammars, call, 1), answer);
	} else {
		throw TdsError(50000, "Server cursors are not supported (" + name + ").");
	}
	return 0;
}

uint32_t TdsWorker::PrepareCall(const TdsCall &call, optional<int32_t> &handle, TdsAnswer &answer) {
	// a new text for an old handle
	if (!RequireArgument(call, 0, "handle").value.IsNull()) {
		session.Drop(RequireHandle(call));
	}
	auto prepared = make_shared_ptr<TdsPrepared>();
	RequireArgument(call, 1, "params");
	prepared->variables = Variables(session.grammars, call, 1);
	prepared->text = RequireText(call, 2, "stmt");
	prepared->charge = TdsCharge(session.Memory());
	session.references->Reserve(prepared->charge, prepared->Size(), 0);
	TdsValues values;
	const bool executes = call.system_procedure == "sp_prepexec";
	if (executes) {
		values = BindTdsArguments(prepared->variables, call.arguments, 3);
	}
	auto kept = session.Keep(prepared);
	auto error = Try(answer, [&] { ExecutePrepared(kept, prepared, executes ? &values : nullptr, handle, answer); });
	if (!handle) {
		session.Drop(kept);
	}
	if (error != 0 && !handle) {
		throw TdsError(8180, "Statement(s) could not be prepared.");
	}
	return error;
}

void TdsWorker::ExecuteText(const string &text, const vector<parser::TsqlVariable> &variables, const TdsValues &values,
                            TdsAnswer &answer) {
	auto done = Statements(text, variables, values, TdsDone::IN_PROCEDURE, answer);
	answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows, done.token);
	answer.Flush();
}

//! A procedure of DuckDB's own or of another extension: EXEC <name> with the arguments as variables
void TdsWorker::CallByName(const TdsCall &call, TdsAnswer &answer) {
	if (call.name.Name().empty()) {
		throw TdsError(2812, "Could not find stored procedure '" + call.procedure + "'.");
	}
	auto text = ExecOf(call.name);
	vector<parser::TsqlVariable> variables;
	TdsValues values;
	for (idx_t i = 0; i < call.arguments.size(); i++) {
		auto &argument = call.arguments[i];
		if (argument.is_default) {
			continue;
		}
		if (argument.output) {
			throw TdsError(50000, "OUTPUT parameters are not supported (@" + argument.name + ").");
		}
		parser::TsqlVariable variable;
		variable.name = "tsql_argument_" + to_string(i);
		variable.type = argument.value.type();
		text += (variables.empty() ? " " : ", ");
		text += (argument.name.empty() ? "" : InBrackets("@" + argument.name) + " = ") + "@" + variable.name;
		values.emplace(Identifier(variable.name), BoundParameterData(argument.value, variable.type));
		variables.push_back(std::move(variable));
	}
	ExecuteText(text, variables, values, answer);
}

vector<Value> TdsWorker::CallForOutput(const TdsCall &call, TdsAnswer &answer) {
	// literals: the dialect reads a table's name in one of them
	auto text = ExecOf(call.name);
	for (idx_t i = 0; i < call.arguments.size(); i++) {
		auto &argument = call.arguments[i];
		text += i == 0 ? " " : ", ";
		text += argument.name.empty() ? "" : InBrackets("@" + argument.name) + " = ";
		text += argument.value.IsNull() || argument.output || argument.is_default
		            ? "NULL"
		            : "N'" + StringUtil::Replace(argument.value.ToString(), "'", "''") + "'";
	}
	vector<Value> result;
	Place place(*this, answer);
	if (!place.duck) {
		return result;
	}
	auto &duck = *place.duck;
	CheckDoomed(duck);
	auto statements = duck.Read(text);
	statement_type = StatementType::SELECT_STATEMENT;
	duck.KeepText(*statements[0], text);
	Running query(*this, *duck.connection);
	auto rows = duck.connection->Submit(std::move(statements[0]));
	if (answer.Cancelled()) {
		return result;
	}
	rows->ThrowIfError();
	rows->Complete();
	rows->ThrowIfError();
	auto names = Names(rows->GetNames());
	auto chunk = rows->Fetch();
	if (!chunk || chunk->size() == 0) {
		return result;
	}
	for (idx_t i = 0; i < call.arguments.size(); i++) {
		auto &name = call.arguments[i].name;
		idx_t column = i;
		if (!name.empty()) {
			column = 0;
			while (column < names.size() && !StringUtil::CIEquals(names[column], name)) {
				column++;
			}
		}
		result.push_back(column < names.size() ? chunk->GetValue(column, 0) : Value(LogicalType::INTEGER));
	}
	return result;
}

//! Its functions are the built-in ones
static void NameBuiltIn(ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &name = expr.Cast<FunctionExpression>().GetQualifiedNameMutable();
		name = QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), name.Name());
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [](ParsedExpression &child) { NameBuiltIn(child); });
}

TdsCall TdsWorker::CallOf(CallStatement &statement, const TdsValues &values, TdsAnswer &answer) {
	auto &function = statement.function->Cast<FunctionExpression>();
	TdsCall result;
	result.procedure = function.GetQualifiedName().Name().GetIdentifierName();
	result.system_procedure = TdsCall::SystemProcedure(result.procedure);
	if (result.system_procedure == RESET_PROCEDURE) {
		throw TdsError(50000, "sp_reset_connection is only for the client's library.");
	}
	auto &arguments = function.GetArgumentsMutable();
	if (arguments.empty()) {
		return result;
	}
	// constants and variables: DuckDB knows their values. The dialect writes 0x01 and @@SPID as calls, and a client may
	// have a macro of that name, or one named -, with a query in it
	auto node = make_uniq<SelectNode>();
	node->from_table = make_uniq<EmptyTableRef>();
	for (auto &argument : arguments) {
		result.arguments.emplace_back();
		result.arguments.back().name = argument.GetName().GetIdentifierName();
		NameBuiltIn(*argument.GetExpressionMutable());
		node->select_list.push_back(std::move(argument.GetExpressionMutable()));
	}
	auto select = make_uniq<SelectStatement>();
	select->node = std::move(node);

	Place place(*this, answer);
	if (!place.duck) {
		return result;
	}
	CheckDoomed(*place.duck);
	auto used = UsedValues(statement.named_param_map, values);
	select->named_param_map = statement.named_param_map;
	place.duck->KeepText(*select, statement);
	Running query(*this, *place.duck->connection);
	auto row = place.duck->connection->Submit(std::move(select), used);
	row->Complete();
	row->ThrowIfError();
	auto chunk = row->Fetch();
	for (idx_t i = 0; i < result.arguments.size(); i++) {
		result.arguments[i].value = chunk->GetValue(i, 0);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Prepared statements
//===--------------------------------------------------------------------===//

TdsPlan &TdsWorker::Plan(TdsDuckConnection &duck, int32_t handle, const shared_ptr<const TdsPrepared> &prepared) {
	auto entry = duck.plans.find(handle);
	if (entry != duck.plans.end()) {
		return entry->second;
	}
	auto statements = duck.Read(prepared->text);
	DeclaredVariables declared(prepared->variables);
	for (auto &statement : statements) {
		declared.Check(*statement);
	}
	unique_ptr<PreparedStatement> plan;
	bool begins_implicitly = false;
	const bool works = duck.state->written.size() != 1 || duck.state->written[0].Works();
	if (CanPrepare(statements)) {
		statement_type = statements[0]->type;
		begins_implicitly = BeginsImplicitly(*statements[0]);
		Running query(*this, *duck.connection);
		plan = duck.connection->Prepare(std::move(statements[0]));
		if (plan->HasError()) {
			plan->GetErrorObject().Throw();
		}
	}
	auto &result = duck.AddPlan(handle, prepared);
	WithoutAtomic(statements);
	result.describes = plan || CanPrepare(statements);
	result.statement = std::move(plan);
	result.begins_implicitly = begins_implicitly;
	result.works = works;
	return result;
}

void TdsWorker::ExecutePrepared(int32_t handle, const shared_ptr<const TdsPrepared> &prepared,
                                optional_ptr<const TdsValues> values, optional<int32_t> &ready, TdsAnswer &answer) {
	{
		Place place(*this, answer);
		if (!place.duck) {
			return;
		}
		CheckDoomed(*place.duck);
		auto &plan = Plan(*place.duck, handle, prepared);
		ready = handle;
		if (!values) {
			vector<LogicalType> types;
			vector<string> names;
			if (plan.describes) {
				auto statements = place.duck->Read(prepared->text);
				WithoutAtomic(statements);
				DeclaredVariables(prepared->variables).Describe(*statements[0]);
				Columns(*place.duck, std::move(statements[0]), types, names);
			}
			if (!types.empty()) {
				TdsRowStream(types, names, utf8).WriteHeader(answer.tokens.bytes);
				answer.tokens.WriteDone(TDS_DONE_MORE | TDS_DONE_COUNT, COMMAND_SELECT, 0, TdsDone::IN_PROCEDURE);
			}
			return;
		}
		if (plan.statement && !OptionIsOn(place.duck->Context(), OPTION_FORMAT_ONLY)) {
			auto &statement = *plan.statement;
			statement_type = statement.GetStatementType();
			auto done = Execute(
			    place, statement_type, plan.begins_implicitly, plan.works,
			    [&](Connection &) {
				    auto used = UsedValues(statement.GetNamedParameterMap(), *values);
				    return statement.Submit(used, QueryParameters(place.duck->format));
			    },
			    answer);
			answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows, TdsDone::IN_PROCEDURE);
			return;
		}
	}
	ExecuteText(prepared->text, prepared->variables, *values, answer);
}

//===--------------------------------------------------------------------===//
// Descriptions
//===--------------------------------------------------------------------===//

void TdsWorker::Columns(TdsDuckConnection &duck, unique_ptr<SQLStatement> statement, vector<LogicalType> &types,
                        vector<string> &names) {
	if (!CanDescribe(*statement)) {
		return;
	}
	statement_type = statement->type;
	Running query(*this, *duck.connection);
	auto signature = duck.Context().BindStatement(std::move(statement));
	if (signature.properties.return_type == StatementReturnType::QUERY_RESULT && !signature.metadata_deferred) {
		types = signature.types;
		names = Names(signature.names);
	}
}

TdsWorker::Done TdsWorker::FormatOnly(TdsDuckConnection &duck, unique_ptr<SQLStatement> statement, TdsAnswer &answer) {
	const auto command = CommandOf(statement->type);
	vector<LogicalType> types;
	vector<string> names;
	try {
		CheckDoomed(duck);
		Columns(duck, std::move(statement), types, names);
	} catch (...) {
		// the rest of the batch does not run, and it would have turned the option off
		duck.Context().config.SetUserVariable(string("tsql_set_") + OPTION_FORMAT_ONLY, Value("OFF"));
		throw;
	}
	if (types.empty()) {
		return {0, command, 0};
	}
	TdsRowStream(types, names, utf8).WriteHeader(answer.tokens.bytes);
	return {TDS_DONE_COUNT, COMMAND_SELECT, 0};
}

void TdsWorker::DescribeResult(const string &text, const vector<parser::TsqlVariable> &variables, TdsAnswer &answer) {
	vector<LogicalType> types;
	vector<string> names;
	{
		Place place(*this, answer);
		if (!place.duck) {
			return;
		}
		CheckDoomed(*place.duck);
		auto statements = place.duck->Read(text);
		DeclaredVariables declared(variables);
		for (auto &statement : statements) {
			declared.Describe(*statement);
		}
		for (idx_t i = 0; i < statements.size() && types.empty() && !answer.Cancelled(); i++) {
			WithText(text, [&] { Columns(*place.duck, std::move(statements[i]), types, names); });
		}
	}
	WriteTable(DescribeTdsResult(types, names, utf8), answer, session.Memory()->counted);
}

void TdsWorker::DescribeParameters(const string &text, const vector<parser::TsqlVariable> &variables,
                                   TdsAnswer &answer) {
	vector<LogicalType> types;
	vector<string> names;
	{
		Place place(*this, answer);
		if (!place.duck) {
			return;
		}
		CheckDoomed(*place.duck);
		auto &context = place.duck->Context();
		auto statements = place.duck->Read(text);
		identifier_set_t seen;
		Running query(*this, *place.duck->connection);
		DeclaredVariables declared(variables);
		for (auto &statement : statements) {
			if (answer.Cancelled()) {
				return;
			}
			vector<string> undeclared;
			declared.Describe(*statement, &undeclared);
			for (auto &name : undeclared) {
				if (!seen.insert(Identifier(name)).second) {
					throw TdsError(11508, "The undeclared parameter '@" + name +
					                          "' is used more than once in the batch being analyzed.");
				}
			}
			if (!CanDescribe(*statement)) {
				continue;
			}
			statement_type = statement->type;
			StatementSignature signature;
			WithText(text, [&] { signature = context.BindStatement(std::move(statement)); });
			identifier_map_t<LogicalType> found;
			for (auto &parameter : signature.parameters) {
				found[parameter.identifier] = parameter.type;
			}
			for (auto &name : undeclared) {
				auto parameter = found.find(Identifier(name));
				auto type = parameter == found.end() ? LogicalType(LogicalTypeId::UNKNOWN) : parameter->second;
				if (type.id() == LogicalTypeId::UNKNOWN || type.id() == LogicalTypeId::SQLNULL) {
					throw TdsError(11506, "The parameter type for '@" + name + "' cannot be deduced.");
				}
				names.push_back(name);
				types.push_back(type);
			}
		}
	}
	WriteTable(DescribeTdsParameters(types, names), answer, session.Memory()->counted);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
