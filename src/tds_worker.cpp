#include "tds_worker.hpp"
#include "tds_worker_scope.hpp"

#include "tsql_dialect.hpp"
#include "tsql_row_stream.hpp"

#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr uint16_t COMMAND_USE = 0xE2;
constexpr uint16_t COMMAND_IF = 0xC0;
constexpr uint16_t COMMAND_ROLLBACK = 0xD2;
constexpr uint16_t COMMAND_BEGIN = 0xD4;
constexpr uint16_t COMMAND_COMMIT = 0xD5;
constexpr uint8_t ENVIRONMENT_DATABASE = 1;
constexpr uint8_t ENVIRONMENT_BEGIN = 8;
constexpr uint8_t ENVIRONMENT_COMMIT = 9;
constexpr uint8_t ENVIRONMENT_ROLLBACK = 10;
constexpr uint8_t ENVIRONMENT_RESET = 18;
constexpr uint8_t ISOLATION_SERIALIZABLE = 4;
//! The error of an answer that ends because the platform wants the place
constexpr uint32_t CUT_SHORT = 50000;
//! The platform refused a statement, and running the request again would not be safe
constexpr uint32_t REFUSED_LATE = 50000;

struct SqlServerError {
	uint32_t number;
	uint8_t severity;
};

//! Clients branch on the number
SqlServerError MapError(const ErrorData &error, StatementType statement) {
	auto &info = error.ExtraInfo();
	auto extra = [&](const char *key) {
		auto entry = info.find(key);
		return entry == info.end() ? string() : entry->second;
	};
	switch (error.Type()) {
	case ExceptionType::PARSER:
		if (StringUtil::StartsWith(error.RawMessage(), "Must declare the scalar variable")) {
			return {137, 15};
		}
		return {102, 15};
	case ExceptionType::SYNTAX:
		return {102, 15};
	case ExceptionType::CONVERSION:
		if (StringUtil::StartsWith(error.RawMessage(), "Error converting data type")) {
			return {8114, 16};
		}
		if (StringUtil::StartsWith(error.RawMessage(), "Cannot convert a char value to money")) {
			return {235, 16};
		}
		if (StringUtil::StartsWith(error.RawMessage(), "Cannot convert char value to smallmoney")) {
			return {293, 16};
		}
		return {245, 16};
	case ExceptionType::OUT_OF_RANGE:
		return {8115, 16};
	case ExceptionType::OUT_OF_MEMORY:
		return {TdsError::NO_MEMORY, 17};
	case ExceptionType::BINDER:
		if (extra("error_subtype") == "COLUMN_NOT_FOUND") {
			return {207, 16};
		}
		if (StringUtil::StartsWith(error.RawMessage(), "Cannot perform an aggregate function on an expression") ||
		    StringUtil::StartsWith(error.RawMessage(), "aggregate function calls cannot be nested")) {
			return {130, 15};
		}
		break;
	case ExceptionType::CATALOG:
		if (statement == StatementType::SET_STATEMENT) {
			return {911, 16};
		}
		if (extra("error_subtype") == "MISSING_ENTRY") {
			if (statement == StatementType::CALL_STATEMENT) {
				return {2812, 16};
			}
			return {extra("type") == "Scalar Function" ? 195U : 208U, 16};
		}
		// a table in a schema that is not there: DuckDB says it in the text only
		if (StringUtil::Contains(error.RawMessage(), "does not exist because schema")) {
			return {208, 16};
		}
		break;
	case ExceptionType::INVALID_INPUT:
		if (StringUtil::StartsWith(error.RawMessage(), "Division by zero")) {
			return {8134, 16};
		}
		break;
	case ExceptionType::CONSTRAINT:
		if (StringUtil::StartsWith(error.RawMessage(), "NOT NULL")) {
			return {515, 16};
		}
		if (StringUtil::Contains(StringUtil::Lower(error.RawMessage()), "duplicate")) {
			return {2627, 14};
		}
		return {547, 16};
	case ExceptionType::TRANSACTION:
		if (StringUtil::Contains(StringUtil::Lower(error.RawMessage()), "duplicate key")) {
			return {2627, 14};
		}
		// a client may run the whole transaction again
		if (StringUtil::Contains(StringUtil::Lower(error.RawMessage()), "conflict") ||
		    StringUtil::Contains(error.RawMessage(), "another transaction")) {
			return {3960, 16};
		}
		break;
	default:
		break;
	}
	return {50000, 16};
}

//! Rows of a SELECT as they are made; of anything else, and on request, once the statement is complete
class ResultReader {
public:
	ResultReader(unique_ptr<QueryResult> source, StatementType type, bool completes) {
		bool streams = !completes && StreamsByDefault(type, *source);
		if (!streams) {
			source->Complete();
			source->ThrowIfError();
		}
		returns = source->GetStatementProperties().return_type;
		types = source->GetTypes();
		for (auto &name : source->GetNames()) {
			names.push_back(name.GetIdentifierName());
		}
		if (streams) {
			stream = make_uniq<QueryResultStream<>>(std::move(source));
		} else {
			complete = std::move(source);
		}
	}

	StatementReturnType returns;
	vector<LogicalType> types;
	vector<string> names;

public:
	unique_ptr<DataChunk> Fetch() {
		if (complete) {
			return complete->Fetch();
		}
		auto chunk = stream->Fetch();
		if (stream->HasError()) {
			stream->GetErrorObject().Throw();
		}
		return chunk;
	}
	void Close() {
		if (stream) {
			stream->Close();
		}
	}

private:
	unique_ptr<QueryResult> complete;
	unique_ptr<QueryResultStream<>> stream;
};

//! What only tidies up the session waits for nobody
bool NeedPlace(const vector<TdsCall> &calls) {
	for (auto &call : calls) {
		if (call.system_procedure != RESET_PROCEDURE && call.system_procedure != "sp_unprepare") {
			return true;
		}
	}
	return false;
}

uint64_t NextDescriptor() {
	static atomic<uint64_t> last {0};
	return ++last;
}

TdsBytes DescriptorBytes(uint64_t descriptor) {
	TdsWriter writer;
	writer.WriteUInt64(descriptor);
	return writer.bytes;
}

//! The temporary table a statement creates, as DROP names it, or an empty string. A platform may have given it another
//! schema than main
string TemporaryTable(const SQLStatement &statement) {
	if (statement.type != StatementType::CREATE_STATEMENT) {
		return string();
	}
	auto &info = *statement.Cast<CreateStatement>().info;
	if (info.type != CatalogType::TABLE_ENTRY || !info.temporary ||
	    info.on_conflict != OnCreateConflict::ERROR_ON_CONFLICT) {
		return string();
	}
	auto &name = info.GetQualifiedName();
	auto schema = name.SchemaPath();
	if (schema.empty() || (name.Catalog().empty() && schema.size() == 1 && schema[0] == Identifier(TEMP_CATALOG))) {
		// temp.t has the catalog in the place of the schema
		schema = {Identifier(DEFAULT_SCHEMA)};
	}
	string result = TEMP_CATALOG;
	for (auto &part : schema) {
		result += "." + SQLIdentifier::ToString(part.GetIdentifierName());
	}
	return result + "." + SQLIdentifier::ToString(name.Name().GetIdentifierName());
}

} // namespace

void TdsAnswer::Reserve(BufferManager &buffers, idx_t size, bool refusable) {
	auto &bytes = tokens.bytes;
	const auto needed = bytes.size() + size;
	if (refusable) {
		ReserveCounted(bytes, memory, buffers, needed);
	} else if (needed > bytes.capacity()) {
		// small pieces that wait to be sent together must not be copied for each of them
		bytes.reserve(MaxValue<idx_t>(needed, MinValue<idx_t>(bytes.capacity() * 2, PieceSize())));
	}
}

bool TdsAnswer::Cancelled() {
	if (CancelledByClient()) {
		return true;
	}
	ticket->cut = ticket->cut || ticket->Yielded();
	return ticket->cut;
}

bool TdsAnswer::Cut() {
	return Cancelled() && !CancelledByClient();
}

void TdsAnswer::WriteError(uint32_t number, uint8_t severity, const string &text) {
	ticket->CountError(number, severity);
	tokens.WriteError(number, severity, text);
}

//! The command in DONE, as SQL Server names it: a client skips the answer of SET and counts rows only outside SELECT
uint16_t CommandOf(StatementType type) {
	switch (type) {
	case StatementType::SET_STATEMENT:
		return 0xB9;
	case StatementType::CREATE_STATEMENT:
		return 0xC6;
	case StatementType::DROP_STATEMENT:
		return 0xC7;
	case StatementType::INSERT_STATEMENT:
		return 0xC3;
	case StatementType::DELETE_STATEMENT:
		return 0xC4;
	case StatementType::UPDATE_STATEMENT:
		return 0xC5;
	case StatementType::MERGE_INTO_STATEMENT:
		return 0x117;
	default:
		return COMMAND_NONE;
	}
}

bool OptionIsOn(ClientContext &context, const char *name) {
	Value value;
	return context.config.GetUserVariable(string("tsql_set_") + name, value) && value.ToString() == "ON";
}

bool IsOfText(const SQLStatement &statement) {
	return statement.type == StatementType::TRANSACTION_STATEMENT &&
	       statement.Cast<parser::TsqlTransactionStatement>().of_text;
}

bool BeginsImplicitly(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT: {
		auto &node = *statement.Cast<SelectStatement>().node;
		if (node.type != QueryNodeType::SELECT_NODE) {
			return true;
		}
		// SELECT @@TRANCOUNT reads no table
		auto &select = node.Cast<SelectNode>();
		if (!select.from_table || select.from_table->type != TableReferenceType::EMPTY_FROM) {
			return true;
		}
		for (auto &expression : select.select_list) {
			if (expression->HasSubquery()) {
				return true;
			}
		}
		return false;
	}
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
	case StatementType::CREATE_STATEMENT:
	case StatementType::DROP_STATEMENT:
	case StatementType::ALTER_STATEMENT:
		return true;
	default:
		return false;
	}
}

namespace {

bool IsRollback(const SQLStatement &statement) {
	return statement.type == StatementType::TRANSACTION_STATEMENT &&
	       statement.Cast<TransactionStatement>().info->type == TransactionType::ROLLBACK;
}

//! ROLLBACK, or IF @@TRANCOUNT > 0 ROLLBACK
bool StartsWithRollback(const parser::TsqlGrammars &grammars, const string &text) {
	try {
		auto statements = parser::TsqlRead(grammars.batch, text);
		return !statements.empty() && IsRollback(*statements[0]);
	} catch (std::exception &) {
		// the error is for the one who runs it
		return false;
	}
}

//! `written`: the client's statement that asks for it. Without one it is the door's own
void RunTransactionStatement(TdsDuckConnection &duck, TransactionType type, optional_ptr<const SQLStatement> written) {
	// a table that does not exist does not end a transaction in SQL Server either
	auto info = make_uniq<TransactionInfo>(type, TransactionInvalidationPolicy::SYNTACTIC_ERRORS_DO_NOT_INVALIDATE);
	auto statement = make_uniq<TransactionStatement>(std::move(info));
	unique_ptr<TdsInternal> internal;
	if (written) {
		duck.KeepText(*statement, *written);
	} else {
		internal = make_uniq<TdsInternal>(duck);
	}
	auto result = duck.connection->Submit(std::move(statement));
	result->Complete();
	result->ThrowIfError();
}

} // namespace

TdsTransactionRequest TdsTransactionRequest::Parse(TdsReader &reader) {
	auto read_name = [&] {
		auto size = reader.ReadByte();
		if (size % 2 != 0) {
			throw TdsDisconnect("a transaction's name that ends inside a character");
		}
		return reader.ReadText(size / 2);
	};
	TdsTransactionRequest result;
	result.kind = reader.ReadUInt16();
	switch (static_cast<Kind>(result.kind)) {
	case Kind::BEGIN:
		result.isolation = reader.ReadByte();
		result.name = read_name();
		break;
	case Kind::COMMIT:
	case Kind::ROLLBACK:
		result.name = read_name();
		result.begins = reader.ReadByte() & 1;
		if (result.begins) {
			result.isolation = reader.ReadByte();
			result.next_name = read_name();
		}
		break;
	default:
		break;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Where a request runs
//===--------------------------------------------------------------------===//

//! Ends what TryExclusive began, unless the request as a whole is exclusive
class TdsWorker::Exclusive {
public:
	Exclusive(TdsWorker &worker_p, bool held_p) : worker(worker_p), held(held_p && !worker_p.exclusive) {
		worker.exclusive = worker.exclusive || held;
	}
	~Exclusive() {
		if (held) {
			worker.exclusive = false;
			worker.session.EndExclusive();
		}
	}

private:
	TdsWorker &worker;
	const bool held;
};

//! A request that ended by an exception leaves nothing open either
class TdsWorker::Entered {
public:
	explicit Entered(TdsWorker &worker_p) : worker(worker_p) {
	}
	~Entered() {
		worker.session.EndOwnTransaction(worker);
		worker.session.Leave(worker);
	}

private:
	TdsWorker &worker;
};

bool TdsWorker::LostTransaction() const {
	return descriptor != 0 && session.shared->state->descriptor != descriptor;
}

TdsDuckConnection &TdsWorker::Own() {
	if (!own_ready) {
		if (!own) {
			own = session.ConnectBeside();
		}
		session.CopyEnvironment(*this, own->Context());
		own_ready = true;
	}
	return *own;
}

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//

TdsWorker::TdsWorker(TdsSession &session_p, bool mars_p) : session(session_p), mars(mars_p) {
	session.Add(*this);
}

TdsWorker::~TdsWorker() {
	session.Remove(*this);
}

void TdsWorker::Interrupt() {
	shared_ptr<TdsRequestTicket> ticket;
	{
		lock_guard<mutex> guard(lock);
		if (running) {
			running->Interrupt();
		}
		ticket = queued;
	}
	if (ticket) {
		ticket->Wake();
	}
}

void TdsWorker::Cancel() {
	{
		lock_guard<mutex> guard(lock);
		if (queued) {
			queued->Cancel();
		}
	}
	Interrupt();
}

void TdsWorker::Abandon() {
	abandoned = true;
	Cancel();
}

void TdsWorker::Run(TdsRequest &request, bool utf8_p, TdsAnswer &answer) {
	utf8 = utf8_p;
	auto done = RunInSession(request, answer);
	// only now: the client may count on this request being over
	answer.Finish(done.status, done.command, done.rows, done.token);
}

TdsWorker::Done TdsWorker::RunInSession(TdsRequest &request, TdsAnswer &answer) {
	auto &ticket = *answer.ticket;
	auto &used = ticket.used;
	struct Counted {
		explicit Counted(TdsRequestTicket &ticket_p) : ticket(ticket_p) {
			ticket.Start();
		}
		~Counted() {
			ticket.End();
		}
		TdsRequestTicket &ticket;
	} counted(ticket);
	struct Place {
		~Place() {
			worker.Leave(ticket);
		}
		TdsWorker &worker;
		const shared_ptr<TdsRequestTicket> ticket;
	};
	// a linked server appends it to the call before
	bool calls_reset = false;
	for (auto &call : request.calls) {
		if (!answer.Cancelled()) {
			call.ReadName(session.grammars);
		} else {
			// nothing runs any more, but for a reset
			call.system_procedure = TdsCall::SystemProcedure(call.procedure);
		}
		calls_reset = calls_reset || call.system_procedure == RESET_PROCEDURE;
	}
	const bool resets = request.reset || calls_reset;
	// the client takes a reset for done whatever its answer says, so a cancel does not stop one from waiting
	auto stop = [&] {
		return resets ? answer.Over() : answer.Cancelled();
	};
	if (!session.Enter(*this, resets, stop)) {
		used.outcome = TdsOutcome::CANCELLED;
		return Done();
	}
	Entered entered(*this);
	Exclusive only_this(*this, calls_reset);
	own_ready = false;
	descriptor = 0;
	scope = nullptr;
	whole_text = nullptr;
	TdsPlatformUse use(session.platform, used);
	Place place {*this, answer.ticket};
	Done done;
	bool refused = false;
	try {
		try {
			done = Dispatch(request, answer);
		} catch (TdsError &ex) {
			refused = ex.number == TdsError::BUSY;
			if (!answer.Cancelled()) {
				answer.WriteError(ex.number, ex.Severity(), ex.what());
			}
			done = {TDS_DONE_ERROR, COMMAND_NONE, 0};
		}
		done = EndRequest(done, answer);
	} catch (TdsDisconnect &) {
		used.outcome = ticket.Yielded() ? TdsOutcome::YIELDED : TdsOutcome::CANCELLED;
		throw;
	}
	if (ticket.cut && answer.Cut()) {
		TellCut(answer);
		done = {TDS_DONE_ERROR, COMMAND_NONE, 0};
	}
	used.outcome = answer.CancelledByClient()  ? TdsOutcome::CANCELLED
	               : ticket.cut                ? TdsOutcome::YIELDED
	               : refused || ticket.refused ? TdsOutcome::REFUSED
	               : used.error != 0           ? TdsOutcome::FAILED
	                                           : TdsOutcome::COMPLETE;
	used.unread = std::chrono::microseconds(ticket.reading.waited);
	// they leave with the last token
	used.bytes_out += answer.tokens.bytes.size();
	return done;
}

void TdsWorker::TellCut(TdsAnswer &answer) {
	if (!answer.ticket->told) {
		answer.ticket->told = true;
		answer.WriteError(CUT_SHORT, 16,
		                  "The query was stopped: other requests wait for its place, and its answer was not read.");
	}
}

//===--------------------------------------------------------------------===//
// The platform's queue
//===--------------------------------------------------------------------===//

bool TdsWorker::Admit(TdsAnswer &answer) {
	if (!session.platform) {
		return true;
	}
	auto &ticket = answer.ticket;
	ticket->Join(*this);
	{
		lock_guard<mutex> guard(lock);
		queued = ticket;
	}
	session.Queue(ticket);
	struct InQueue {
		~InQueue() {
			ticket.LeaveQueue();
		}
		TdsRequestTicket &ticket;
	} in_queue {*ticket};
	while (true) {
		// first: what happens from here on wakes it
		ticket->Listen();
		if (answer.Cancelled()) {
			return false;
		}
		ticket->in_transaction = session.shared->InTransaction();
		std::chrono::milliseconds again(0);
		string why;
		switch (session.platform->Admit(ticket, again, why)) {
		case TdsAdmission::READY:
			session.TakePlace(*ticket);
			return true;
		case TdsAdmission::WAIT:
			ticket->EnterQueue();
			ticket->Wait(again);
			break;
		default:
			throw TdsError(TdsError::BUSY, why.empty() ? TdsError::BUSY_TEXT : why);
		}
	}
}

shared_ptr<TdsRequestTicket> TdsWorker::Queued() {
	lock_guard<mutex> guard(lock);
	return queued;
}

void TdsWorker::Leave(const shared_ptr<TdsRequestTicket> &ticket) {
	{
		lock_guard<mutex> guard(lock);
		if (!queued) {
			return;
		}
		queued.reset();
	}
	ticket->Part();
	session.Unqueue(ticket);
	session.platform->Leave(ticket);
}

TdsWorker::Done TdsWorker::Dispatch(TdsRequest &request, TdsAnswer &answer) {
	if (request.reset) {
		Exclusive only_this(*this, true);
		Reset(request.keep_transaction, answer);
		answer.tokens.WriteEnvironmentChange(ENVIRONMENT_RESET, TdsBytes(), TdsBytes());
	}
	const bool batch = request.kind == TdsRequest::Kind::BATCH;
	if (batch || (request.kind == TdsRequest::Kind::CALLS && NeedPlace(request.calls))) {
		bool admitted = false;
		try {
			admitted = Admit(answer);
		} catch (TdsError &) {
			OwedReset(request.calls, 0, answer);
			throw;
		}
		if (!admitted) {
			OwedReset(request.calls, 0, answer);
			return Done();
		}
	}
	bool transaction_reset = request.reset && !request.keep_transaction;
	// once: another MARS session may end the transaction at any moment
	const uint64_t current = session.shared->state->descriptor;
	if (request.descriptor && !transaction_reset && *request.descriptor != current) {
		throw TdsError(3989, "New request is not allowed to start because it should come with valid transaction "
		                     "descriptor.");
	}
	descriptor = current;
	switch (request.kind) {
	case TdsRequest::Kind::BATCH: {
		Done done;
		auto error = Try(answer, [&] { done = Statements(request.text, {}, {}, TdsDone::BATCH, answer); });
		return error == 0 ? done : Done {TDS_DONE_ERROR, COMMAND_NONE, 0};
	}
	case TdsRequest::Kind::CALLS:
		return Calls(request.calls, answer);
	case TdsRequest::Kind::TRANSACTION:
		try {
			return Transaction(request.transaction, answer);
		} catch (TdsError &) {
			throw;
		} catch (TdsDisconnect &) {
			throw;
		} catch (std::exception &ex) {
			ErrorData error(ex);
			auto number = MapError(error, StatementType::TRANSACTION_STATEMENT).number;
			throw TdsError(number, number == TdsError::NO_MEMORY ? TdsError::NO_MEMORY_TEXT : error.Message());
		}
	case TdsRequest::Kind::NOTHING:
		return Done();
	default:
		throw TdsError(request.error, request.text);
	}
}

void TdsWorker::Reset(bool keep_transaction, TdsAnswer &answer) {
	session.DropPrepared();
	session.ForgetOwed();
	auto &shared = *session.shared;
	if (keep_transaction && shared.InTransaction()) {
		session.login_environment->Apply(shared.Context());
		session.ReturnTo(session.login_database, shared);
		session.renew_after_rollback = true;
		if (!shared.Doomed()) {
			try {
				session.DropTemporary();
			} catch (std::exception &ex) {
				// what stays belongs to the previous user: only a rollback, which removes it, may follow
				ValidChecker::Invalidate(shared.Context().ActiveTransaction(), ErrorData(ex).Message());
			}
		}
	} else {
		if (shared.InTransaction()) {
			answer.tokens.WriteEnvironmentChange(ENVIRONMENT_ROLLBACK, TdsBytes(),
			                                     DescriptorBytes(shared.state->descriptor));
		}
		session.Renew();
	}
	own_ready = false;
	descriptor = session.shared->state->descriptor;
}

TdsWorker::Done TdsWorker::EndRequest(Done done, TdsAnswer &answer) {
	auto fail = [&](uint32_t number, const string &text) {
		if (!answer.Cancelled()) {
			answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows, done.token);
			answer.WriteError(number, 16, text);
		}
		done = {TDS_DONE_ERROR, COMMAND_NONE, 0};
	};
	if (own_ready && own->InTransaction()) {
		RunTransactionStatement(*own, TransactionType::ROLLBACK, nullptr);
		own->state->transactions = 0;
		// an error ends the batch and its transaction, as with XACT_ABORT ON. A client keeps the last error it reads
		if (!(done.status & TDS_DONE_ERROR)) {
			fail(3997, "A transaction that was started in a MARS batch is still active at the end of the batch. The "
			           "transaction is rolled back.");
		}
	}
	if (LostTransaction()) {
		fail(3998, "Uncommittable transaction is detected at the end of the batch. The transaction is rolled back.");
		answer.tokens.WriteEnvironmentChange(ENVIRONMENT_ROLLBACK, TdsBytes(), DescriptorBytes(descriptor));
	}
	if (own_ready) {
		lock_guard<mutex> guard(session.lock);
		if (!session.shared->InTransaction()) {
			TdsEnvironment(own->Context()).Apply(session.shared->Context());
		}
	}
	return done;
}

//===--------------------------------------------------------------------===//
// Batches
//===--------------------------------------------------------------------===//

uint32_t TdsWorker::Try(TdsAnswer &answer, const std::function<void()> &run) {
	SqlServerError error;
	string text;
	auto cut = [&] {
		if (!answer.ticket->cut || !answer.Cut()) {
			return false;
		}
		TellCut(answer);
		return true;
	};
	try {
		run();
		return cut() ? CUT_SHORT : 0;
	} catch (TdsDisconnect &) {
		throw;
	} catch (TdsError &ex) {
		error = {ex.number, ex.Severity()};
		text = ex.what();
	} catch (std::exception &ex) {
		ErrorData data(ex);
		error = MapError(data, statement_type);
		// DuckDB's own text names sizes and settings, which are not the client's business
		text = error.number == TdsError::NO_MEMORY ? TdsError::NO_MEMORY_TEXT : data.Message();
		if (session.platform) {
			// DuckDB shows the place in the text it parsed, which is not the client's
			text = text.substr(0, text.find("\n\nLINE "));
		}
	}
	if (!answer.Cancelled()) {
		answer.WriteError(error.number, error.severity, text);
	} else if (cut()) {
		// what interrupted the query is no error of its own
		return CUT_SHORT;
	}
	return error.number;
}

void TdsWorker::CheckDoomed(const TdsDuckConnection &duck) const {
	if (duck.Doomed()) {
		throw TdsError(3930, "The current transaction cannot be committed and cannot support operations that write to "
		                     "the log file. Roll back the transaction.");
	}
}

//! What the text of a call sets and creates ends with it
class TdsWorker::CallScope {
public:
	CallScope(TdsWorker &worker_p, TdsAnswer &answer_p, bool sets)
	    : worker(worker_p), answer(answer_p), outer(worker_p.scope) {
		if (sets) {
			Place place(worker, answer);
			if (place.duck) {
				loan = unique_ptr<TdsLoan>(
				    new TdsLoan {worker, TdsEnvironment(place.duck->Context()), worker.session.Database()});
				if (place.IsShared()) {
					worker.session.Lend(*loan);
					is_lent = true;
				}
			}
		}
		// last: a constructor that throws has no destructor to take it back
		worker.scope = this;
	}
	~CallScope() {
		worker.scope = outer;
		if (tables.empty() && !loan) {
			return;
		}
		// a cancelled call ends too
		const bool shares = worker.mars && worker.descriptor != 0;
		const bool ends = !shares || worker.session.TakeTurn(
		                                 worker, [] { return false; }, [&] { return answer.Over(); });
		if (ends) {
			End(shares);
		}
		if (is_lent) {
			try {
				worker.session.TakeBack(*loan, !shares || worker.LostTransaction(), !ends);
			} catch (std::exception &) {
				// the database is gone
			}
		}
		if (ends && shares) {
			worker.session.EndTurn();
		}
	}

	//! In the order of their creation, as DROP names them
	vector<string> tables;

private:
	void End(bool shares) {
		if (shares && worker.LostTransaction()) {
			// the tables went with it, and the environment goes back to a connection that is nobody's now
			return;
		}
		try {
			auto &duck = worker.mars && !shares ? worker.Own() : *worker.session.shared;
			for (idx_t i = tables.size(); i > 0 && !duck.Doomed(); i--) {
				TdsInternal internal(duck);
				duck.connection->Query("DROP TABLE IF EXISTS " + tables[i - 1]);
			}
			if (loan && (!shares || !is_lent || worker.session.IsLast(*loan))) {
				const auto found = worker.session.Found(*loan);
				found.environment.Apply(duck.Context());
				worker.session.ReturnTo(found.database, duck);
			}
		} catch (std::exception &) {
			// the database is gone
		}
	}

private:
	TdsWorker &worker;
	TdsAnswer &answer;
	const optional_ptr<CallScope> outer;
	unique_ptr<TdsLoan> loan;
	bool is_lent = false;
};

//! A text that runs whole or not at all: from its begin on, whatever ends it but Commit undoes it
class TdsWorker::WholeText {
public:
	WholeText(TdsWorker &worker_p, TdsAnswer &answer_p)
	    : worker(worker_p), answer(answer_p), outer(worker_p.whole_text) {
	}
	~WholeText() {
		if (!runs) {
			return;
		}
		worker.whole_text = outer;
		try {
			Undo();
		} catch (std::exception &) {
			// the database is gone
		}
		if (outer) {
			outer->failed = true;
		}
	}

	//! A call within the text failed and has told the client: calls end with an answer, not with an exception
	bool failed = false;

public:
	void Begin(const SQLStatement &written) {
		Place place(worker, answer);
		if (!place.duck || OptionIsOn(place.duck->Context(), OPTION_FORMAT_ONLY)) {
			return;
		}
		if (!place.duck->InTransaction()) {
			worker.Begin(*place.duck, string(), 1, answer, written);
			// no other session works on it: with MARS it is the worker's own
			begun = place.duck;
		}
		runs = true;
		worker.whole_text = this;
	}
	void Commit(const SQLStatement &written) {
		if (!runs) {
			return;
		}
		if (begun) {
			worker.Commit(*begun, answer, written);
		}
		runs = false;
		worker.whole_text = outer;
	}

private:
	void Undo() {
		if (begun) {
			if (begun->InTransaction()) {
				worker.Rollback(*begun, string(), answer);
			}
			return;
		}
		// it ran in a transaction that was open: DuckDB has no savepoints, so the client has to roll that back
		const bool shares = worker.mars && worker.descriptor != 0;
		if (shares && !worker.session.TakeTurn(
		                  worker, [] { return false; }, [&] { return answer.Over(); })) {
			worker.session.DoomLater(worker.descriptor);
			return;
		}
		try {
			if (!worker.LostTransaction()) {
				worker.session.Doom(worker.mars && !shares ? worker.Own() : *worker.session.shared);
			}
		} catch (std::exception &) {
			// the database is gone
		}
		if (shares) {
			worker.session.EndTurn();
		}
	}

private:
	TdsWorker &worker;
	TdsAnswer &answer;
	optional_ptr<WholeText> outer;
	//! The connection whose transaction is the text's
	optional_ptr<TdsDuckConnection> begun;
	bool runs = false;
};

void TdsWorker::FailAtomic() {
	if (whole_text) {
		whole_text->failed = true;
	}
}

TdsWorker::Done TdsWorker::Statements(const string &text, const vector<parser::TsqlVariable> &variables,
                                      const TdsValues &values, TdsDone token, TdsAnswer &answer) {
	Done done {0, COMMAND_NONE, 0, token};
	statement_type = StatementType::INVALID_STATEMENT;
	vector<unique_ptr<SQLStatement>> statements;
	vector<TdsWritten> written;
	{
		// even reading the text takes the turn, and a rollback must not wait for it
		Place place(*this, answer, [&] { return StartsWithRollback(session.grammars, text); });
		if (!place.duck) {
			return done;
		}
		statements = place.duck->Read(text);
		written = place.duck->state->written;
	}
	if (statements.size() != written.size()) {
		throw InvalidInputException("tsql: the platform made %llu statements of %llu", statements.size(),
		                            written.size());
	}
	bool sets = false;
	DeclaredVariables declared(variables);
	for (idx_t i = 0; i < statements.size(); i++) {
		declared.Check(*statements[i]);
		sets = sets || written[i].type == StatementType::SET_STATEMENT;
	}
	unique_ptr<CallScope> scope_of_text;
	if (token == TdsDone::IN_PROCEDURE) {
		scope_of_text = make_uniq<CallScope>(*this, answer, sets);
	}
	// before the scope of the text ends
	WholeText whole(*this, answer);
	bool answered = false;
	auto write_done = [&] {
		if (answered) {
			answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows, done.token);
			answer.Flush();
		}
	};
	for (idx_t i = 0; i < statements.size() && !answer.Cancelled() && !answer.ticket->refused; i++) {
		statement_type = written[i].type;
		if (IsOfText(*statements[i])) {
			session.shared->KeepText(*statements[i], text);
			if (i == 0) {
				whole.Begin(*statements[i]);
				continue;
			}
			try {
				whole.Commit(*statements[i]);
			} catch (std::exception &) {
				write_done();
				throw;
			}
			break;
		}
		write_done();
		answered = true;
		session.shared->KeepText(*statements[i], text);
		if (statements[i]->type == StatementType::CALL_STATEMENT &&
		    IsSystemCall(statements[i]->Cast<CallStatement>())) {
			done = Call(CallOf(statements[i]->Cast<CallStatement>(), values, answer), answer);
			if (token == TdsDone::IN_PROCEDURE) {
				done.token = token;
			}
		} else {
			WithText(text, [&] { done = Statement(std::move(statements[i]), written[i], values, answer); });
			done.token = token;
		}
		answer.ticket->worked = answer.ticket->worked || written[i].Works();
		if (LostTransaction()) {
			break;
		}
		if (whole_text && whole_text->failed) {
			done.status |= TDS_DONE_ERROR;
			break;
		}
	}
	return done;
}

TdsWorker::Done TdsWorker::Statement(unique_ptr<SQLStatement> statement, const TdsWritten &written,
                                     const TdsValues &values, TdsAnswer &answer) {
	const auto type = written.type;
	const bool uses = written.uses_database;
	if (statement->type == StatementType::TRANSACTION_STATEMENT) {
		if (whole_text) {
			throw ParserException(parser::TsqlTransactionStatement::REFUSED_IN_ATOMIC);
		}
		{
			Place place(*this, answer, [&] { return IsRollback(*statement); });
			if (place.duck && OptionIsOn(place.duck->Context(), OPTION_FORMAT_ONLY)) {
				return Done();
			}
		}
		return Transaction(statement->Cast<parser::TsqlTransactionStatement>(), answer);
	}
	Place place(*this, answer);
	if (!place.duck) {
		return Done {0, COMMAND_NONE, 0};
	}
	auto &duck = *place.duck;
	if (OptionIsOn(duck.Context(), OPTION_FORMAT_ONLY) && (type != StatementType::SET_STATEMENT || uses)) {
		if (uses) {
			return Done {0, CommandOf(type), 0};
		}
		vector<parser::TsqlVariable> variables;
		for (auto &value : UsedValues(statement->named_param_map, values)) {
			variables.push_back({value.first.GetIdentifierName(), value.second.GetValue().type(), {}});
		}
		DeclaredVariables(variables).Describe(*statement);
		return FormatOnly(duck, std::move(statement), answer);
	}
	auto database_before = !uses ? string() : session.platform ? session.Database() : duck.Database();
	const bool begins_implicitly = BeginsImplicitly(*statement);
	auto table = scope ? TemporaryTable(*statement) : string();
	auto done = Execute(
	    place, type, begins_implicitly, written.Works(),
	    [&](Connection &connection) {
		    auto used = UsedValues(statement->named_param_map, values);
		    const QueryParameters parameters(duck.format);
		    return used.empty() ? connection.Submit(std::move(statement), parameters)
		                        : connection.Submit(std::move(statement), used, parameters);
	    },
	    answer);
	// after a cancel nobody knows whether it was created, and one from outside may have the same name
	if (!table.empty() && !answer.Cancelled()) {
		scope->tables.push_back(std::move(table));
	}
	if (uses) {
		done.command = COMMAND_USE;
		session.NoteDatabase(duck);
		auto database = session.Database();
		if (database != database_before) {
			answer.tokens.WriteEnvironmentChange(ENVIRONMENT_DATABASE, database, database_before);
			answer.tokens.WriteInfo(5701, "Changed database context to '" + database + "'.");
		}
	}
	return done;
}

TdsWorker::Done TdsWorker::Execute(Place &place, StatementType type, bool begins_implicitly, bool works,
                                   const submit_t &submit, TdsAnswer &answer) {
	auto &duck = *place.duck;
	CheckDoomed(duck);
	if (begins_implicitly && !duck.InTransaction() && OptionIsOn(duck.Context(), "implicit_transactions")) {
		Begin(duck, string(), 1, answer);
	}
	Running query(*this, *duck.connection);
	// SET and USE wait for nobody, unless SET runs a query. A request without a place has no ticket here
	TdsPlatformRun run(session.platform, duck.Context(), works ? Queued() : nullptr);
	auto result = submit(*duck.connection);
	// an interrupt before the query began was forgotten when it began
	if (answer.Cancelled()) {
		return Done();
	}
	CheckRefused(duck, *result, *answer.ticket);
	result->ThrowIfError();
	if (type == StatementType::SET_STATEMENT) {
		// what a platform runs in its place may answer with rows
		result->Complete();
		result->ThrowIfError();
		return Done {0, CommandOf(type), 0};
	}
	return Rows(place, query, run, std::move(result), type, answer);
}

void TdsWorker::CheckRefused(const TdsDuckConnection &duck, const QueryResult &result, TdsRequestTicket &ticket) const {
	if (!ticket.refused) {
		return;
	}
	if (!result.HasError()) {
		// it ran all the same
		ticket.refused = false;
		return;
	}
	// a library runs the whole request again after BUSY
	const bool again = !ticket.worked && !duck.Doomed();
	throw TdsError(again ? TdsError::BUSY : REFUSED_LATE,
	               ticket.refusal.empty() ? TdsError::BUSY_TEXT : ticket.refusal);
}

TdsWorker::Done TdsWorker::Rows(Place &place, Running &query, TdsPlatformRun &run, unique_ptr<QueryResult> result,
                                StatementType type, TdsAnswer &answer) {
	Done done;
	done.command = CommandOf(type);
	auto &context = place.duck->Context();
	auto &buffers = BufferManager::GetBufferManager(context);
	ResultReader reader(std::move(result), type, place.IsShared());
	const uint16_t count_status = OptionIsOn(context, "nocount") ? uint16_t(0) : TDS_DONE_COUNT;
	if (reader.returns != StatementReturnType::QUERY_RESULT) {
		auto chunk = reader.Fetch();
		if (reader.returns == StatementReturnType::CHANGED_ROWS && chunk && chunk->size() > 0) {
			done.rows = UnsafeNumericCast<uint64_t>(chunk->GetValue(0, 0).GetValue<int64_t>());
			done.status = count_status;
		}
		return done;
	}
	const auto place_memory = place.duck->memory;
	if (place.IsShared()) {
		// the rows are complete: others may use the connection while the client reads them
		run.End();
		query.End();
		place.Release();
	}

	answer.ticket->HoldsRowsIn(place_memory);
	TdsRowStream encoder(reader.types, reader.names, utf8);
	encoder.WriteHeader(answer.tokens.bytes);
	// the chunk itself, or a part of it
	auto rows_of = [](DataChunk &chunk, idx_t from, idx_t count, DataChunk &part) -> DataChunk & {
		if (count == chunk.size()) {
			return chunk;
		}
		part.InitializeEmpty(chunk.GetTypes());
		SelectionVector rows(count);
		for (idx_t i = 0; i < count; i++) {
			rows.set_index(i, from + i);
		}
		part.Slice(chunk, rows, count);
		return part;
	};
	//! `known`: what all of it takes, when it is one piece
	auto write = [&](DataChunk &converted, optional_idx known) {
		TdsRowPiece rows;
		rows.count = converted.size();
		rows.bytes = known.IsValid() ? known.GetIndex() : 0;
		if (!known.IsValid()) {
			encoder.Measure(converted);
		}
		for (idx_t from = 0; from < converted.size() && !answer.Cancelled();) {
			if (!known.IsValid()) {
				rows = encoder.RowsThatFit(from, answer.PieceSize());
			}
			answer.Reserve(buffers, rows.bytes, rows.oversized);
			DataChunk part;
			encoder.WriteConverted(rows_of(converted, from, rows.count, part), answer.tokens.bytes);
			from += rows.count;
			done.rows += rows.count;
			answer.ticket->CountRows(rows.count);
			answer.Flush();
		}
	};
	while (!answer.Cancelled()) {
		auto chunk = reader.Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		if (!encoder.Converts()) {
			write(*chunk, optional_idx());
			continue;
		}
		encoder.MeasureTexts(*chunk);
		for (idx_t from = 0; from < chunk->size() && !answer.Cancelled();) {
			TdsRowPiece rows;
			rows.count = chunk->size();
			if (encoder.MakesText()) {
				rows = encoder.TextsThatFit(from, answer.PieceSize());
			}
			DataChunk part;
			DataChunk converted;
			auto convert = [&] {
				encoder.Convert(rows_of(*chunk, from, rows.count, part), converted, place_memory->counted);
			};
			if (rows.oversized) {
				WithRoom(place_memory, buffers, rows.bytes, convert);
			} else {
				convert();
			}
			auto known = encoder.EncodedTexts(rows);
			if (known.IsValid() && known.GetIndex() > answer.PieceSize()) {
				known = optional_idx();
			}
			write(converted, known);
			from += rows.count;
		}
	}
	reader.Close();
	done.command = COMMAND_SELECT;
	done.status = count_status;
	return done;
}

//===--------------------------------------------------------------------===//
// Transactions
//===--------------------------------------------------------------------===//

void TdsWorker::Begin(TdsDuckConnection &duck, const string &name, idx_t levels, TdsAnswer &answer,
                      optional_ptr<const SQLStatement> written) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		RunTransactionStatement(duck, TransactionType::BEGIN_TRANSACTION, written);
		state.transaction_name = name;
		if (&duck == session.shared.get()) {
			// a transaction of a MARS batch ends with it, so the client's library never hears of it
			descriptor = NextDescriptor();
			state.descriptor = descriptor;
			answer.tokens.WriteEnvironmentChange(ENVIRONMENT_BEGIN, DescriptorBytes(descriptor), TdsBytes());
		}
	}
	state.transactions += levels;
}

void TdsWorker::Ended(TdsDuckConnection &duck, uint8_t change, TdsAnswer &answer) {
	auto &state = *duck.state;
	uint64_t ended = state.descriptor;
	auto forget = [&] {
		state.transactions = 0;
		state.descriptor = 0;
		state.transaction_name.clear();
	};
	if (&duck != session.shared.get()) {
		forget();
		return;
	}
	descriptor = 0;
	answer.tokens.WriteEnvironmentChange(change, TdsBytes(), DescriptorBytes(ended));
	const bool renews = session.renew_after_rollback && change == ENVIRONMENT_ROLLBACK;
	if (renews) {
		try {
			// before the descriptor goes: from then on other sessions use connections of their own again
			session.RenewTemporary();
		} catch (std::exception &) {
			forget();
			throw;
		}
	}
	session.renew_after_rollback = false;
	forget();
}

void TdsWorker::Commit(TdsDuckConnection &duck, TdsAnswer &answer, optional_ptr<const SQLStatement> written) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		throw TdsError(3902, "The COMMIT TRANSACTION request has no corresponding BEGIN TRANSACTION.");
	}
	if (duck.Doomed()) {
		// DuckDB would roll back and call it a success
		throw TdsError(3930, "The current transaction cannot be committed and cannot support operations that write "
		                     "to the log file. Roll back the transaction.");
	}
	if (state.transactions > 1) {
		state.transactions--;
		return;
	}
	const bool is_shared = &duck == session.shared.get();
	if (is_shared && !session.TryExclusive(*this)) {
		Rollback(duck, string(), answer);
		throw TdsError(3981, "The transaction operation cannot be performed because there are pending requests "
		                     "working on this transaction.");
	}
	Exclusive only_this(*this, is_shared);
	try {
		RunTransactionStatement(duck, TransactionType::COMMIT, written);
	} catch (std::exception &ex) {
		if (!duck.Context().transaction.IsAutoCommit()) {
			throw;
		}
		if (!state.committed) {
			Ended(duck, ENVIRONMENT_ROLLBACK, answer);
			throw;
		}
		// a checkpoint after it failed. A client told of an error would run the transaction again
		LogWarning(Logger::Get(duck.Context()), MessageOf(ex));
	}
	Ended(duck, ENVIRONMENT_COMMIT, answer);
}

void TdsWorker::Rollback(TdsDuckConnection &duck, const string &name, TdsAnswer &answer,
                         optional_ptr<const SQLStatement> written) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		throw TdsError(3903, "The ROLLBACK TRANSACTION request has no corresponding BEGIN TRANSACTION.");
	}
	if (!name.empty() && !StringUtil::CIEquals(name, state.transaction_name)) {
		throw TdsError(6401, "Cannot roll back " + name + ". No transaction or savepoint of that name was found.");
	}
	try {
		RunTransactionStatement(duck, TransactionType::ROLLBACK, written);
	} catch (std::exception &) {
		// DuckDB lets go of the transaction before it fails
		if (duck.Context().transaction.IsAutoCommit()) {
			Ended(duck, ENVIRONMENT_ROLLBACK, answer);
		}
		throw;
	}
	Ended(duck, ENVIRONMENT_ROLLBACK, answer);
}

TdsWorker::Done TdsWorker::Transaction(parser::TsqlTransactionStatement &statement, TdsAnswer &answer) {
	Place place(*this, answer, [&] { return IsRollback(statement); });
	if (!place.duck) {
		return Done {0, COMMAND_NONE, 0};
	}
	auto &duck = *place.duck;
	if (statement.only_if_open) {
		if (!duck.InTransaction()) {
			return Done {0, COMMAND_IF, 0};
		}
		answer.tokens.WriteDone(TDS_DONE_MORE, COMMAND_IF, 0);
	}
	switch (statement.info->type) {
	case TransactionType::BEGIN_TRANSACTION: {
		bool implicit = !duck.InTransaction() && OptionIsOn(duck.Context(), "implicit_transactions");
		Begin(duck, statement.name, implicit ? 2 : 1, answer, statement);
		return Done {0, COMMAND_BEGIN, 0};
	}
	case TransactionType::COMMIT:
		Commit(duck, answer, statement);
		return Done {0, COMMAND_COMMIT, 0};
	default:
		Rollback(duck, statement.name, answer, statement);
		return Done {0, COMMAND_ROLLBACK, 0};
	}
}

TdsWorker::Done TdsWorker::Transaction(const TdsTransactionRequest &request, TdsAnswer &answer) {
	using Kind = TdsTransactionRequest::Kind;
	auto kind = static_cast<Kind>(request.kind);
	if (kind != Kind::BEGIN && kind != Kind::COMMIT && kind != Kind::ROLLBACK) {
		throw TdsError(50000, kind == Kind::SAVE ? "Savepoints are not supported."
		                                         : "Distributed transactions are not supported.");
	}
	if ((kind == Kind::BEGIN || request.begins) && request.isolation == ISOLATION_SERIALIZABLE) {
		throw TdsError(50000, "The isolation level SERIALIZABLE is not supported: transactions are snapshots.");
	}
	bool has_turn = mars && session.shared->InTransaction();
	if (has_turn && !session.TakeTurn(
	                    *this, [&] { return kind == Kind::ROLLBACK; }, [&] { return answer.Cancelled(); })) {
		return Done();
	}
	struct Turn {
		~Turn() {
			if (taken) {
				session.EndTurn();
			}
		}
		TdsSession &session;
		bool taken;
	} turn {session, has_turn};
	if (LostTransaction()) {
		return Done {0, COMMAND_NONE, 0};
	}
	auto &shared = *session.shared;
	auto begin = [&](const string &name) {
		const bool first = !shared.InTransaction();
		if (first && !session.TryExclusive(*this)) {
			throw TdsError(3988, "New transaction is not allowed because there are other threads running in the "
			                     "session.");
		}
		Exclusive only_this(*this, first);
		Begin(shared, name, 1, answer);
	};
	if (kind == Kind::BEGIN) {
		begin(request.name);
	} else if (kind == Kind::COMMIT) {
		Commit(shared, answer);
	} else {
		Rollback(shared, request.name, answer);
	}
	if (request.begins) {
		begin(request.next_name);
	}
	return Done {0, COMMAND_NONE, 0};
}

} // namespace door
} // namespace tsql
} // namespace duckdb
