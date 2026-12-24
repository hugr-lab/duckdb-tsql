#include "tds_worker.hpp"

#include "tsql_dialect.hpp"
#include "tsql_row_stream.hpp"

#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"

namespace duckdb {
namespace door {

namespace {

constexpr uint16_t COMMAND_SELECT = 0xC1;
constexpr uint16_t COMMAND_USE = 0xE2;
//! An empty batch, or one that failed
constexpr uint16_t COMMAND_NONE = 0xFD;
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
//! Text of the rows encoded at once: a chunk of large values would be gigabytes
constexpr idx_t PIECE_SIZE = 4ULL << 20;

struct SqlServerError {
	uint32_t number;
	uint8_t severity;
};

//! An error of SQL Server itself
class RequestError : public std::runtime_error {
public:
	RequestError(uint32_t number_p, const string &text) : std::runtime_error(text), number(number_p) {
	}

	const uint32_t number;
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
	case ExceptionType::SYNTAX:
		return {102, 15};
	case ExceptionType::CONVERSION:
		return {245, 16};
	case ExceptionType::BINDER:
		if (extra("error_subtype") == "COLUMN_NOT_FOUND") {
			return {207, 16};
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

uint64_t NextDescriptor() {
	static atomic<uint64_t> last {0};
	return ++last;
}

TdsBytes DescriptorBytes(uint64_t descriptor) {
	TdsWriter writer;
	writer.WriteUInt64(descriptor);
	return writer.bytes;
}

//! An option the dialect recorded
bool OptionIsOn(ClientContext &context, const char *name) {
	Value value;
	return context.config.GetUserVariable(string("tsql_set_") + name, value) && value.ToString() == "ON";
}

//! Whether the statement begins a transaction after SET IMPLICIT_TRANSACTIONS ON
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

//! ROLLBACK, or IF @@TRANCOUNT > 0 ROLLBACK
bool StartsWithRollback(const string &text) {
	auto start = StringUtil::Upper(text.substr(0, 64));
	StringUtil::LTrim(start);
	return StringUtil::StartsWith(start, "ROLLBACK") ||
	       (StringUtil::StartsWith(start, "IF") && StringUtil::Contains(start, "ROLLBACK"));
}

void RunTransactionStatement(TdsDuckConnection &duck, TransactionType type) {
	// a table that does not exist does not end a transaction in SQL Server either
	auto info = make_uniq<TransactionInfo>(type, TransactionInvalidationPolicy::SYNTACTIC_ERRORS_DO_NOT_INVALIDATE);
	auto result = duck.connection->Submit(make_uniq<TransactionStatement>(std::move(info)));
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
// Where a statement runs
//===--------------------------------------------------------------------===//

//! The DuckDB connection of one statement. Within the transaction of a MARS client it is shared, so there it is ours
//! only until Release
class TdsWorker::Place {
public:
	//! Without a connection when the request is over: cancelled, or its transaction is lost
	Place(TdsWorker &worker, TdsAnswer &answer, bool interrupts = false) : session(worker.session) {
		if (!worker.mars) {
			duck = session.shared.get();
			return;
		}
		if (worker.descriptor == 0) {
			duck = &worker.Own();
			return;
		}
		has_turn = session.TakeTurn(worker, interrupts, [&] { return answer.Cancelled(); });
		if (has_turn && !worker.LostTransaction()) {
			duck = session.shared.get();
		}
	}
	~Place() {
		Release();
	}
	void Release() {
		if (has_turn) {
			has_turn = false;
			session.EndTurn();
		}
	}
	bool IsShared() const {
		return has_turn;
	}

	optional_ptr<TdsDuckConnection> duck;

private:
	TdsSession &session;
	bool has_turn = false;
};

//! While it lives, a cancel reaches the connection's query
class TdsWorker::Running {
public:
	Running(TdsWorker &worker_p, Connection &connection) : worker(worker_p) {
		lock_guard<mutex> guard(worker.lock);
		worker.running = connection;
	}
	~Running() {
		End();
	}
	void End() {
		lock_guard<mutex> guard(worker.lock);
		worker.running = nullptr;
	}

private:
	TdsWorker &worker;
};

//! Ends what TryExclusive began
class TdsWorker::Exclusive {
public:
	Exclusive(TdsSession &session_p, bool held_p) : session(session_p), held(held_p) {
	}
	~Exclusive() {
		if (held) {
			session.EndExclusive();
		}
	}

private:
	TdsSession &session;
	const bool held;
};

//! A request that ended by an exception leaves nothing open either
class TdsWorker::Entered {
public:
	explicit Entered(TdsWorker &worker_p) : worker(worker_p) {
	}
	~Entered() {
		if (worker.own && worker.own->InTransaction()) {
			worker.own.reset();
		}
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
		lock_guard<mutex> guard(session.lock);
		TdsEnvironment(session.shared->Context()).Apply(own->Context());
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
	lock_guard<mutex> guard(lock);
	if (running) {
		running->Interrupt();
	}
}

void TdsWorker::Abandon() {
	abandoned = true;
	Interrupt();
}

void TdsWorker::Run(TdsRequest &request, bool utf8, TdsAnswer &answer) {
	// the client takes a reset for done whatever its answer says, so a cancel does not stop one from waiting
	auto stop = [&] {
		return request.reset ? answer.Over() : answer.Cancelled();
	};
	if (!session.Enter(*this, request.reset, stop)) {
		answer.Finish(0, 0, 0);
		return;
	}
	Done done;
	{
		Entered entered(*this);
		own_ready = false;
		descriptor = 0;
		try {
			done = Dispatch(request, utf8, answer);
		} catch (TdsDisconnect &) {
			throw;
		} catch (RequestError &ex) {
			if (!answer.Cancelled()) {
				answer.tokens.WriteError(ex.number, 16, ex.what());
			}
			done = {TDS_DONE_ERROR, COMMAND_NONE, 0};
		}
		done = EndRequest(done, answer);
	}
	// only now: the client may count on this request being over
	answer.Finish(done.status, done.command, done.rows);
}

TdsWorker::Done TdsWorker::Dispatch(TdsRequest &request, bool utf8, TdsAnswer &answer) {
	if (request.reset) {
		Exclusive exclusive(session, true);
		Reset(request.keep_transaction, answer);
	}
	bool transaction_reset = request.reset && !request.keep_transaction;
	// once: another MARS session may end the transaction at any moment
	const uint64_t current = session.shared->state->descriptor;
	if (request.descriptor && !transaction_reset && *request.descriptor != current) {
		throw RequestError(3989, "New request is not allowed to start because it should come with valid transaction "
		                         "descriptor.");
	}
	descriptor = current;
	switch (request.kind) {
	case TdsRequest::Kind::BATCH:
		return Batch(request.text, utf8, answer);
	case TdsRequest::Kind::TRANSACTION:
		try {
			return Transaction(request.transaction, answer);
		} catch (RequestError &) {
			throw;
		} catch (TdsDisconnect &) {
			throw;
		} catch (std::exception &ex) {
			ErrorData error(ex);
			throw RequestError(MapError(error, StatementType::TRANSACTION_STATEMENT).number, error.Message());
		}
	case TdsRequest::Kind::NOTHING:
		return Done();
	default:
		throw RequestError(50000, request.text);
	}
}

void TdsWorker::Reset(bool keep_transaction, TdsAnswer &answer) {
	auto &shared = *session.shared;
	if (keep_transaction && shared.InTransaction()) {
		session.login_environment->Apply(shared.Context());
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
	answer.tokens.WriteEnvironmentChange(ENVIRONMENT_RESET, TdsBytes(), TdsBytes());
}

TdsWorker::Done TdsWorker::EndRequest(Done done, TdsAnswer &answer) {
	auto fail = [&](uint32_t number, const string &text) {
		if (!answer.Cancelled()) {
			answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows);
			answer.tokens.WriteError(number, 16, text);
		}
		done = {TDS_DONE_ERROR, COMMAND_NONE, 0};
	};
	if (own_ready && own->InTransaction()) {
		RunTransactionStatement(*own, TransactionType::ROLLBACK);
		own->state->transactions = 0;
		fail(3997, "A transaction that was started in a MARS batch is still active at the end of the batch. The "
		           "transaction is rolled back.");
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

TdsWorker::Done TdsWorker::Batch(const string &text, bool utf8, TdsAnswer &answer) {
	auto type = StatementType::INVALID_STATEMENT;
	Done done;
	done.command = COMMAND_NONE;
	try {
		vector<unique_ptr<SQLStatement>> statements;
		{
			// even reading the text takes the turn, and a rollback must not wait for it
			Place place(*this, answer, StartsWithRollback(text));
			if (!place.duck) {
				return done;
			}
			statements = TsqlParse(place.duck->Context(), text);
		}
		for (idx_t i = 0; i < statements.size() && !answer.Cancelled(); i++) {
			if (i > 0) {
				answer.tokens.WriteDone(done.status | TDS_DONE_MORE, done.command, done.rows);
				answer.Flush();
			}
			type = statements[i]->type;
			done = Statement(std::move(statements[i]), utf8, answer);
			if (LostTransaction()) {
				break;
			}
		}
		return done;
	} catch (TdsDisconnect &) {
		throw;
	} catch (RequestError &) {
		throw;
	} catch (std::exception &ex) {
		if (!answer.Cancelled()) {
			ErrorData error(ex);
			auto mapped = MapError(error, type);
			answer.tokens.WriteError(mapped.number, mapped.severity, error.Message());
		}
		return {TDS_DONE_ERROR, COMMAND_NONE, 0};
	}
}

TdsWorker::Done TdsWorker::Statement(unique_ptr<SQLStatement> statement, bool utf8, TdsAnswer &answer) {
	auto type = statement->type;
	if (type == StatementType::TRANSACTION_STATEMENT) {
		return Transaction(statement->Cast<TsqlTransactionStatement>(), answer);
	}
	Place place(*this, answer);
	if (!place.duck) {
		return Done {0, COMMAND_NONE, 0};
	}
	auto &duck = *place.duck;
	if (duck.Doomed()) {
		throw RequestError(3930, "The current transaction cannot be committed and cannot support operations that write "
		                         "to the log file. Roll back the transaction.");
	}
	if (!duck.InTransaction() && BeginsImplicitly(*statement) && OptionIsOn(duck.Context(), "implicit_transactions")) {
		Begin(duck, string(), 1, answer);
	}
	bool uses = type == StatementType::SET_STATEMENT && statement->Cast<SetStatement>().name == "schema";
	auto database_before = uses ? duck.Database() : string();

	Running query(*this, *duck.connection);
	auto result = duck.connection->Submit(std::move(statement));
	// an interrupt before the query began was forgotten when it began
	if (answer.Cancelled()) {
		return Done();
	}
	result->ThrowIfError();
	auto done = Rows(place, query, std::move(result), type, utf8, answer);
	if (uses) {
		done.command = COMMAND_USE;
		auto database = duck.Database();
		if (database != database_before) {
			answer.tokens.WriteEnvironmentChange(ENVIRONMENT_DATABASE, database, database_before);
			answer.tokens.WriteInfo(5701, "Changed database context to '" + database + "'.");
		}
	}
	return done;
}

TdsWorker::Done TdsWorker::Rows(Place &place, Running &query, unique_ptr<QueryResult> result, StatementType type,
                                bool utf8, TdsAnswer &answer) {
	Done done;
	done.command = CommandOf(type);
	auto &context = place.duck->Context();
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
	if (place.IsShared()) {
		// the rows are complete: others may use the connection while the client reads them
		query.End();
		place.Release();
	}

	TdsRowStream encoder(reader.types, reader.names, utf8);
	encoder.WriteHeader(answer.tokens.bytes);
	while (!answer.Cancelled()) {
		auto chunk = reader.Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		auto size = chunk->size();
		for (idx_t from = 0; from < size && !answer.Cancelled();) {
			auto count = encoder.RowsThatFit(*chunk, from, PIECE_SIZE);
			if (count == size) {
				encoder.WriteRows(*chunk, answer.tokens.bytes);
			} else {
				DataChunk piece;
				piece.InitializeEmpty(reader.types);
				SelectionVector rows_of_piece(count);
				for (idx_t i = 0; i < count; i++) {
					rows_of_piece.set_index(i, from + i);
				}
				piece.Slice(*chunk, rows_of_piece, count);
				encoder.WriteRows(piece, answer.tokens.bytes);
			}
			from += count;
			done.rows += count;
			answer.Flush();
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

void TdsWorker::Begin(TdsDuckConnection &duck, const string &name, idx_t levels, TdsAnswer &answer) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		RunTransactionStatement(duck, TransactionType::BEGIN_TRANSACTION);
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
	state.transactions = 0;
	state.descriptor = 0;
	state.transaction_name.clear();
	if (&duck != session.shared.get()) {
		return;
	}
	descriptor = 0;
	answer.tokens.WriteEnvironmentChange(change, TdsBytes(), DescriptorBytes(ended));
	if (session.renew_after_rollback && change == ENVIRONMENT_ROLLBACK) {
		session.RenewTemporary();
	}
	session.renew_after_rollback = false;
}

void TdsWorker::Commit(TdsDuckConnection &duck, TdsAnswer &answer) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		throw RequestError(3902, "The COMMIT TRANSACTION request has no corresponding BEGIN TRANSACTION.");
	}
	if (duck.Doomed()) {
		// DuckDB would roll back and call it a success
		throw RequestError(3930, "The current transaction cannot be committed and cannot support operations that write "
		                         "to the log file. Roll back the transaction.");
	}
	if (state.transactions > 1) {
		state.transactions--;
		return;
	}
	const bool is_shared = &duck == session.shared.get();
	if (is_shared && !session.TryExclusive(*this)) {
		Rollback(duck, string(), answer);
		throw RequestError(3981, "The transaction operation cannot be performed because there are pending requests "
		                         "working on this transaction.");
	}
	Exclusive exclusive(session, is_shared);
	try {
		RunTransactionStatement(duck, TransactionType::COMMIT);
	} catch (std::exception &ex) {
		if (!duck.Context().transaction.IsAutoCommit()) {
			throw;
		}
		if (!state.committed) {
			Ended(duck, ENVIRONMENT_ROLLBACK, answer);
			throw;
		}
		// a checkpoint after it failed. A client told of an error would run the transaction again
		DUCKDB_LOG_WARNING(duck.Context(), string("tsql door: ") + ErrorData(ex).Message());
	}
	Ended(duck, ENVIRONMENT_COMMIT, answer);
}

void TdsWorker::Rollback(TdsDuckConnection &duck, const string &name, TdsAnswer &answer) {
	auto &state = *duck.state;
	if (state.transactions == 0) {
		throw RequestError(3903, "The ROLLBACK TRANSACTION request has no corresponding BEGIN TRANSACTION.");
	}
	if (!name.empty() && !StringUtil::CIEquals(name, state.transaction_name)) {
		throw RequestError(6401, "Cannot roll back " + name + ". No transaction or savepoint of that name was found.");
	}
	try {
		RunTransactionStatement(duck, TransactionType::ROLLBACK);
	} catch (std::exception &) {
		// DuckDB lets go of the transaction before it fails
		if (duck.Context().transaction.IsAutoCommit()) {
			Ended(duck, ENVIRONMENT_ROLLBACK, answer);
		}
		throw;
	}
	Ended(duck, ENVIRONMENT_ROLLBACK, answer);
}

TdsWorker::Done TdsWorker::Transaction(TsqlTransactionStatement &statement, TdsAnswer &answer) {
	Place place(*this, answer, statement.info->type == TransactionType::ROLLBACK);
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
		Begin(duck, statement.name, implicit ? 2 : 1, answer);
		return Done {0, COMMAND_BEGIN, 0};
	}
	case TransactionType::COMMIT:
		Commit(duck, answer);
		return Done {0, COMMAND_COMMIT, 0};
	default:
		Rollback(duck, statement.name, answer);
		return Done {0, COMMAND_ROLLBACK, 0};
	}
}

TdsWorker::Done TdsWorker::Transaction(const TdsTransactionRequest &request, TdsAnswer &answer) {
	using Kind = TdsTransactionRequest::Kind;
	auto kind = static_cast<Kind>(request.kind);
	if (kind != Kind::BEGIN && kind != Kind::COMMIT && kind != Kind::ROLLBACK) {
		throw RequestError(50000, kind == Kind::SAVE ? "Savepoints are not supported."
		                                             : "Distributed transactions are not supported.");
	}
	if ((kind == Kind::BEGIN || request.begins) && request.isolation == ISOLATION_SERIALIZABLE) {
		throw RequestError(50000, "The isolation level SERIALIZABLE is not supported: transactions are snapshots.");
	}
	bool has_turn = mars && session.shared->InTransaction();
	if (has_turn && !session.TakeTurn(*this, kind == Kind::ROLLBACK, [&] { return answer.Cancelled(); })) {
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
			throw RequestError(3988, "New transaction is not allowed because there are other threads running in the "
			                         "session.");
		}
		Exclusive exclusive(session, first);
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
} // namespace duckdb
