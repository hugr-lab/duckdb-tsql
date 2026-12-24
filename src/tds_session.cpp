#include "tds_session.hpp"

#include "tds_login.hpp"
#include "tsql_dialect.hpp"
#include "tsql_row_stream.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/parser/statement/set_statement.hpp"

namespace duckdb {
namespace door {

namespace {

constexpr uint16_t COMMAND_SELECT = 0xC1;
constexpr uint16_t COMMAND_USE = 0xE2;
//! An empty batch, or one that failed
constexpr uint16_t COMMAND_NONE = 0xFD;
constexpr uint8_t ENVIRONMENT_DATABASE = 1;
//! Text of the rows encoded at once: a chunk of large values would be gigabytes
constexpr idx_t PIECE_SIZE = 4ULL << 20;

struct SqlServerError {
	uint32_t number;
	uint8_t severity;
};

bool &DoorThreadFlag() {
	thread_local bool flag = false;
	return flag;
}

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

//! Rows of a SELECT as they are made; of anything else once the statement is complete
class ResultReader {
public:
	ResultReader(unique_ptr<QueryResult> source, StatementType type) {
		bool streams = StreamsByDefault(type, *source);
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

} // namespace

void MarkDoorThread() {
	DoorThreadFlag() = true;
}

bool IsDoorThread() {
	return DoorThreadFlag();
}

//===--------------------------------------------------------------------===//
// References
//===--------------------------------------------------------------------===//

TdsReferences::TdsReferences(weak_ptr<DatabaseInstance> instance_p) : instance(std::move(instance_p)) {
}

void TdsReferences::Add() {
	lock_guard<mutex> guard(lock);
	count++;
}

void TdsReferences::Remove() {
	lock_guard<mutex> guard(lock);
	count--;
}

bool TdsReferences::OnlyOurs() {
	// under the lock every counted connection is alive, so a reference beyond them is somebody else's
	lock_guard<mutex> guard(lock);
	return UnsafeNumericCast<idx_t>(instance.use_count()) <= count;
}

uint16_t TsqlSpid(ClientContext &context) {
	const idx_t largest = 32767;
	auto id = context.GetConnectionId() % largest;
	return UnsafeNumericCast<uint16_t>(id == 0 ? largest : id);
}

shared_ptr<TdsConnectionState> TdsConnectionState::Get(ClientContext &context) {
	return context.registered_state->Get<TdsConnectionState>(NAME);
}

//===--------------------------------------------------------------------===//
// Session
//===--------------------------------------------------------------------===//

struct TdsSession::Counted {
	Counted(TdsReferences &references_p, DatabaseInstance &instance)
	    : references(references_p), connection(make_uniq<Connection>(instance)) {
		references.Add();
	}
	~Counted() {
		references.Remove();
	}

	TdsReferences &references;
	unique_ptr<Connection> connection;
};

TdsSession::TdsSession(shared_ptr<TdsReferences> references_p) : references(std::move(references_p)) {
}

TdsSession::~TdsSession() = default;

unique_ptr<TdsSession::Counted> TdsSession::Connect() {
	auto instance = references->Lock();
	if (!instance) {
		throw TdsDisconnect("the database is closed");
	}
	auto counted = make_uniq<Counted>(*references, *instance);
	auto &context = *counted->connection->context;
	context.registered_state->Insert(TdsConnectionState::NAME, make_shared_ptr<TdsConnectionState>(login));
	return counted;
}

bool TdsSession::SignIn(const string &login_p, const string &password) {
	login = login_p;
	auto created = Connect();
	lock_guard<mutex> guard(lock);
	connection = std::move(created);
	return CheckTsqlLogin(*connection->connection->context, login, password);
}

string TdsSession::Database() {
	string name;
	auto &context = *connection->connection->context;
	try {
		context.RunFunctionInTransaction(
		    [&] { name = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName(); }, false);
	} catch (std::exception &) {
		// detached meanwhile: the statements that follow say so
	}
	return name;
}

uint16_t TdsSession::Spid() {
	return TsqlSpid(*connection->connection->context);
}

bool TdsSession::InTransaction() {
	return !connection->connection->context->transaction.IsAutoCommit();
}

bool TdsSession::OpenDatabase(const string &database) {
	login_database = database;
	if (database.empty()) {
		return true;
	}
	auto query = "USE " + SQLIdentifier::ToString(database);
	auto result = connection->connection->Query(query);
	// a cancel meant for the batch that follows a reset, which confirms it
	while (result->HasError() && result->GetErrorObject().Type() == ExceptionType::INTERRUPT) {
		result = connection->connection->Query(query);
	}
	if (!result->HasError() && StringUtil::CIEquals(Database(), database)) {
		return true;
	}
	// most clients name master when they were given no database
	if (StringUtil::CIEquals(database, "master")) {
		login_database.clear();
		return true;
	}
	return false;
}

void TdsSession::Reset() {
	auto created = Connect();
	{
		lock_guard<mutex> guard(lock);
		std::swap(connection, created);
	}
	created.reset();
	nocount = false;
	if (!OpenDatabase(login_database)) {
		throw TdsDisconnect("the login's database is gone");
	}
}

void TdsSession::Close() {
	unique_ptr<Counted> closing;
	lock_guard<mutex> guard(lock);
	std::swap(connection, closing);
}

void TdsSession::Interrupt() {
	lock_guard<mutex> guard(lock);
	if (connection) {
		connection->connection->Interrupt();
	}
}

void TdsSession::Batch(const string &text, bool utf8, TdsAnswer &answer) {
	auto type = StatementType::INVALID_STATEMENT;
	try {
		auto statements = TsqlParse(*connection->connection->context, text);
		if (statements.empty()) {
			answer.Finish(0, COMMAND_NONE, 0);
			return;
		}
		for (idx_t i = 0; i < statements.size(); i++) {
			if (answer.Cancelled()) {
				answer.Finish(0, 0, 0);
				return;
			}
			type = statements[i]->type;
			Run(std::move(statements[i]), utf8, i + 1 < statements.size(), answer);
		}
	} catch (TdsDisconnect &) {
		throw;
	} catch (std::exception &ex) {
		if (!answer.Cancelled()) {
			ErrorData error(ex);
			auto mapped = MapError(error, type);
			answer.tokens.WriteError(mapped.number, mapped.severity, error.Message());
		}
		answer.Finish(TDS_DONE_ERROR, COMMAND_NONE, 0);
	}
}

void TdsSession::Run(unique_ptr<SQLStatement> statement, bool utf8, bool more, TdsAnswer &answer) {
	auto type = statement->type;
	auto command = CommandOf(type);
	string database_before;
	optional<bool> set_nocount;
	if (type == StatementType::SET_STATEMENT) {
		auto &set = statement->Cast<SetStatement>();
		if (set.name == "schema") {
			command = COMMAND_USE;
			database_before = Database();
		} else if (set.name == "tsql_set_nocount" && set.set_type == SetType::SET) {
			set_nocount = statement->Cast<SetVariableStatement>().value->ToString() == "'ON'";
		}
	}
	auto done = [&](uint16_t status, uint64_t rows) {
		if (nocount) {
			status &= UnsafeNumericCast<uint16_t>(~TDS_DONE_COUNT);
		}
		if (more) {
			answer.tokens.WriteDone(status | TDS_DONE_MORE, command, rows);
			answer.Flush();
		} else {
			answer.Finish(status, command, rows);
		}
	};

	auto result = connection->connection->Submit(std::move(statement));
	// an interrupt before the query began was forgotten when it began
	if (answer.Cancelled()) {
		result.reset();
		done(0, 0);
		return;
	}
	result->ThrowIfError();

	ResultReader reader(std::move(result), type);
	uint64_t rows = 0;
	if (reader.returns != StatementReturnType::QUERY_RESULT) {
		auto chunk = reader.Fetch();
		bool counted = reader.returns == StatementReturnType::CHANGED_ROWS && chunk && chunk->size() > 0;
		if (counted) {
			rows = UnsafeNumericCast<uint64_t>(chunk->GetValue(0, 0).GetValue<int64_t>());
		}
		if (set_nocount) {
			nocount = *set_nocount;
		}
		if (command == COMMAND_USE) {
			auto database = Database();
			if (database != database_before) {
				answer.tokens.WriteEnvironmentChange(ENVIRONMENT_DATABASE, database, database_before);
				answer.tokens.WriteInfo(5701, "Changed database context to '" + database + "'.");
			}
		}
		done(counted ? TDS_DONE_COUNT : 0, rows);
		return;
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
			rows += count;
			answer.Flush();
		}
	}
	reader.Close();
	command = COMMAND_SELECT;
	done(TDS_DONE_COUNT, rows);
}

} // namespace door
} // namespace duckdb
