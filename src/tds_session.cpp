#include "tds_session.hpp"

#include "tds_login.hpp"
#include "tds_worker.hpp"
#include "tsql_statement.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include <chrono>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

bool &DoorThreadFlag() {
	thread_local bool flag = false;
	return flag;
}

} // namespace

void MarkDoorThread() {
	DoorThreadFlag() = true;
}

bool IsDoorThread() {
	return DoorThreadFlag();
}

namespace {

string Escaped(const string &text) {
	string result;
	for (idx_t i = 0; i < text.size(); i++) {
		const auto byte = static_cast<uint8_t>(text[i]);
		// U+0080 to U+009F too: terminals obey them
		const bool is_c1 = byte == 0xC2 && i + 1 < text.size() && static_cast<uint8_t>(text[i + 1]) < 0xA0;
		if (byte >= 0x20 && byte != 0x7F && byte != '\\' && !is_c1) {
			result += text[i];
		} else if (byte == '\\') {
			result += "\\\\";
		} else if (byte == '\n') {
			result += "\\n";
		} else {
			result += StringUtil::Format("\\x%02X", int(byte));
			if (is_c1) {
				i++;
				result += StringUtil::Format("\\x%02X", int(static_cast<uint8_t>(text[i])));
			}
		}
	}
	return result;
}

} // namespace

void LogWarning(Logger &logger, const string &text) noexcept {
	try {
		if (logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_WARNING)) {
			logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_WARNING, "tsql door: " + Escaped(text));
		}
	} catch (...) { // NOLINT: there is nobody to tell
	}
}

string MessageOf(const std::exception &ex) noexcept {
	try {
		return ErrorData(ex).Message();
	} catch (...) { // NOLINT: see above
		return string();
	}
}

//===--------------------------------------------------------------------===//
// References
//===--------------------------------------------------------------------===//

TdsReferences::TdsReferences(DatabaseInstance &database)
    : instance(database.shared_from_this()), memory(make_shared_ptr<TdsMemory>(DBConfig::GetConfig(database))) {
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

bool TdsReferences::WithDatabase(const std::function<void(DatabaseInstance &)> &run) {
	struct Counted {
		explicit Counted(TdsReferences &references_p) : references(references_p) {
			// held first and counted after, and the other way round at the end: more counted than held would look like
			// a database that only the door uses
			database = references.Lock();
			references.Add();
		}
		~Counted() {
			references.Remove();
		}

		TdsReferences &references;
		shared_ptr<DatabaseInstance> database;
	} counted(*this);
	if (!counted.database) {
		return false;
	}
	run(*counted.database);
	return true;
}

void TdsReferences::WithBuffers(const std::function<void(BufferManager &)> &run) {
	if (!WithDatabase([&](DatabaseInstance &database) { run(BufferManager::GetBufferManager(database)); })) {
		throw TdsDisconnect("the database is closed");
	}
}

void TdsReferences::Reserve(TdsCharge &charge, idx_t new_size, idx_t granted) {
	if (new_size <= granted) {
		charge.Set(new_size);
		return;
	}
	WithBuffers([&](BufferManager &buffers) { charge.Reserve(buffers, new_size); });
}

void TdsReferences::Reserve(TdsBuffer &buffer, idx_t new_capacity, idx_t granted) {
	if (new_capacity <= granted) {
		buffer.Grow(new_capacity);
		return;
	}
	WithBuffers([&](BufferManager &buffers) { buffer.Reserve(buffers, new_capacity); });
}

uint16_t TsqlSpid(ClientContext &context) {
	auto state = TdsConnectionState::Get(context);
	if (state && state->spid != 0) {
		return state->spid;
	}
	const idx_t largest = 32767;
	auto id = context.GetConnectionId() % largest;
	return UnsafeNumericCast<uint16_t>(id == 0 ? largest : id);
}

static bool IsComputed(const SQLStatement &statement) {
	if (statement.type != StatementType::SET_STATEMENT) {
		return false;
	}
	auto &set = statement.Cast<SetStatement>();
	if (set.set_type != SetType::SET || set.scope != SetScope::VARIABLE) {
		return false;
	}
	auto &value = set.Cast<SetVariableStatement>().value;
	return value->GetExpressionClass() != ExpressionClass::CONSTANT &&
	       value->GetExpressionClass() != ExpressionClass::PARAMETER;
}

TdsWritten::TdsWritten(const SQLStatement &statement)
    : type(statement.type),
      uses_database(type == StatementType::SET_STATEMENT && statement.Cast<SetStatement>().name == "schema"),
      computes(IsComputed(statement)) {
}

void LimitDepth(ClientContext &context) {
	const auto limit = ParserOptions::Builtin().max_expression_depth;
	const auto depth = Settings::Get<MaxExpressionDepthSetting>(context);
	auto &settings = context.config.user_settings;
	// always the connection's own one: another client may raise the global one while this one is at work
	if (depth > limit || !settings.IsSet(MaxExpressionDepthSetting::SettingIndex)) {
		settings.SetUserSetting(MaxExpressionDepthSetting::SettingIndex, Value::UBIGINT(MinValue<idx_t>(depth, limit)));
	}
}

void CheckGrammar(ClientContext &context) {
	if (!parser::TsqlGrammarIsInUse(context)) {
		throw InvalidInputException("the grammar of a door's connection cannot be changed");
	}
}

void TdsInnerConnection::Note(ClientContext &context) {
	if (IsDoorThread()) {
		LimitDepth(context);
		context.registered_state->Insert(NAME, make_shared_ptr<TdsInnerConnection>());
	}
}

bool TdsInnerConnection::Is(ClientContext &context) {
	return context.registered_state->Get<TdsInnerConnection>(NAME) != nullptr;
}

string InBrackets(const string &name) {
	return "[" + StringUtil::Replace(name, "]", "]]") + "]";
}

shared_ptr<TdsConnectionState> TdsConnectionState::Get(ClientContext &context) {
	return context.registered_state->Get<TdsConnectionState>(NAME);
}

//===--------------------------------------------------------------------===//
// DuckDB connections
//===--------------------------------------------------------------------===//

TdsDuckConnection::TdsDuckConnection(shared_ptr<TdsReferences> references_p, DatabaseInstance &instance,
                                     const string &login, uint16_t spid)
    : references(std::move(references_p)), connection(make_uniq<Connection>(instance)),
      state(make_shared_ptr<TdsConnectionState>(login, spid)) {
	connection->context->registered_state->Insert(TdsConnectionState::NAME, state);
	references->Add();
}

TdsDuckConnection::~TdsDuckConnection() {
	references->Remove();
}

TdsPlan &TdsDuckConnection::AddPlan(int32_t handle, const shared_ptr<const TdsPrepared> &prepared) {
	if (plans.size() >= max_plans) {
		for (auto entry = plans.begin(); entry != plans.end();) {
			entry = entry->second.prepared.expired() ? plans.erase(entry) : std::next(entry);
		}
		max_plans = MaxValue<idx_t>(64, plans.size() * 2);
	}
	auto &result = plans[handle];
	result.prepared = prepared;
	return result;
}

void TdsDuckConnection::UseUtc() const {
	ExtensionOption option;
	auto &context = Context();
	auto &settings = context.config.user_settings;
	if (DBConfig::GetConfig(context).TryGetExtensionOption("TimeZone", option) && option.setting_index.IsValid() &&
	    !settings.IsSet(option.setting_index.GetIndex())) {
		settings.SetUserSetting(option.setting_index.GetIndex(), Value("UTC"));
	}
}

vector<unique_ptr<SQLStatement>> TdsDuckConnection::Read(const string &text) const {
	UseUtc();
	auto statements = connection->ExtractStatements(parser::TsqlStatementOf(text));
	if (statements.size() == 1 && statements[0]->type == StatementType::MULTI_STATEMENT) {
		// without a text of their own: all of it with each of thousands would be too much
		return std::move(statements[0]->Cast<MultiStatement>().statements);
	}
	if (!platform) {
		for (auto &statement : statements) {
			statement->query = text;
			statement->stmt_location = QueryLocation(0, text.size());
		}
	}
	return statements;
}

void TdsDuckConnection::KeepText(SQLStatement &statement, const string &text) const {
	if (platform && statement.query.empty()) {
		statement.query = parser::TsqlStatementOf(text);
		statement.stmt_location = QueryLocation(0, statement.query.size());
	}
}

void TdsDuckConnection::KeepText(SQLStatement &statement, const SQLStatement &written) const {
	if (platform) {
		statement.query = written.query;
		statement.stmt_location = written.stmt_location;
	}
}

bool TdsDuckConnection::Doomed() const {
	auto &transaction = Context().transaction;
	return InTransaction() && transaction.HasActiveTransaction() &&
	       ValidChecker::IsInvalidated(transaction.ActiveTransaction());
}

string TdsDuckConnection::Database() const {
	string name;
	auto &context = Context();
	try {
		if (platform) {
			// only the platform knows what the client calls it
			auto chunk = Ask("SELECT DB_NAME()")->Fetch();
			return !chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull() ? name
			                                                                      : chunk->GetValue(0, 0).ToString();
		}
		context.RunFunctionInTransaction(
		    [&] { name = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName(); }, false);
	} catch (std::exception &) {
		// detached meanwhile: the statements that follow say so
	}
	return name;
}

unique_ptr<QueryResult> TdsDuckConnection::Ask(const string &text) const {
	auto statements = Read(text);
	auto result = connection->Submit(std::move(statements[0]));
	result->Complete();
	result->ThrowIfError();
	return result;
}

bool TdsDuckConnection::Use(const string &database) const {
	try {
		Ask("USE " + InBrackets(database));
	} catch (std::exception &) {
		return false;
	}
	// a schema's name is taken as well
	return StringUtil::CIEquals(Database(), database);
}

TdsEnvironment::TdsEnvironment(ClientContext &context)
    : config(context.config), paths(context.client_data->catalog_search_path->GetSetPaths()) {
	// USE of a schema in the default database stores no name for it, and Apply needs one
	for (auto &path : paths) {
		if (path.GetCatalog().empty()) {
			path.SetCatalog(DatabaseManager::TryGetDefaultDatabase(context));
		}
	}
}

void TdsEnvironment::Apply(ClientContext &context) const {
	context.config = config;
	context.client_data->catalog_search_path->Set(paths, CatalogSetPathType::SET_DIRECTLY);
}

//===--------------------------------------------------------------------===//
// Session
//===--------------------------------------------------------------------===//

//! Their memory is counted in DuckDB's. This stops a client that never drops its handles before it has taken all of it
static constexpr idx_t MAX_PREPARED = 100000;

TdsSession::TdsSession(shared_ptr<TdsReferences> references_p, shared_ptr<TdsMemory> memory_p, idx_t answer_piece_p)
    : references(std::move(references_p)), memory(std::move(memory_p)), answer_piece(answer_piece_p) {
}

TdsSession::~TdsSession() = default;

unique_ptr<TdsDuckConnection> TdsSession::Connect(uint16_t spid) const {
	auto instance = references->Lock();
	if (!instance) {
		throw TdsDisconnect("the database is closed");
	}
	auto result = make_uniq<TdsDuckConnection>(references, *instance, login, spid);
	result->memory = make_shared_ptr<TdsMemory>(memory);
	result->format =
	    make_shared_ptr<TdsChunkFormat>(result->memory, BufferManager::GetBufferManager(*instance), answer_piece);
	result->state->utf8 = utf8;
	if (platform) {
		platform->Bind(result->Context());
		result->platform = platform;
		result->state->platform = platform;
	}
	return result;
}

unique_ptr<TdsDuckConnection> TdsSession::ConnectBeside() {
	auto result = Connect(Spid());
	result->Context().client_data->temporary_objects = shared->Context().client_data->temporary_objects;
	return result;
}

bool TdsSession::CheckPassword(const string &login_p, const string &password, Allocator &allocator,
                               const tsql_hash_runner_t &run) {
	login = login_p;
	// not the client's: it is not in yet
	auto duck = Connect(0);
	return CheckTsqlLogin(duck->Context(), login, password, allocator, run);
}

void TdsSession::Open(shared_ptr<TdsPlatformLink> platform_p, const string &login_p, bool utf8_p) {
	platform = std::move(platform_p);
	login = login_p;
	utf8 = utf8_p;
	shared = Connect(0);
	grammars = parser::TsqlGrammars(shared->Context());
}

string TdsSession::Database() {
	lock_guard<mutex> guard(lock);
	return noted_database;
}

uint16_t TdsSession::Spid() {
	return TsqlSpid(shared->Context());
}

bool TdsSession::OpenDatabase(const string &database) {
	const TdsUsed none;
	TdsPlatformUse use(platform, none);
	login_database = database;
	if (!database.empty() && !shared->Use(database)) {
		// most clients name master when they were given no database
		if (!StringUtil::CIEquals(database, "master")) {
			return false;
		}
		login_database.clear();
	}
	login_environment = make_uniq<TdsEnvironment>(shared->Context());
	NoteDatabase(*shared);
	if (platform && login_database.empty()) {
		// its session outlives a reset, and so would the last USE
		login_database = Database();
	}
	return true;
}

void TdsSession::NoteDatabase(const TdsDuckConnection &duck) {
	auto database = duck.Database();
	lock_guard<mutex> guard(lock);
	if (!database.empty()) {
		noted_database = std::move(database);
	}
}

void TdsSession::ReturnTo(const string &database, const TdsDuckConnection &duck) {
	if (platform && !StringUtil::CIEquals(Database(), database) && !duck.Use(database)) {
		// names without a database would be looked for in another one from now on
		platform->Refuse("the way back to the database \"" + database + "\"", "see the statement before");
	}
	NoteDatabase(duck);
}

void TdsSession::Lend(TdsLoan &loan) {
	lock_guard<mutex> guard(lock);
	if (owed) {
		// it had the turn already when the call before it left
		loan.environment = *owed;
		loan.database = owed_database;
	}
	lent.push_back(loan);
}

bool TdsSession::IsLast(const TdsLoan &loan) {
	lock_guard<mutex> guard(lock);
	return !lent.empty() && &lent.back().get() == &loan;
}

TdsLoan TdsSession::Found(const TdsLoan &loan) {
	lock_guard<mutex> guard(lock);
	return loan;
}

void TdsSession::ForgetOwed() {
	lock_guard<mutex> guard(lock);
	owed.reset();
}

void TdsSession::DoomLater(uint64_t descriptor) {
	lock_guard<mutex> guard(lock);
	to_doom = descriptor;
}

void TdsSession::Doom(const TdsDuckConnection &duck) const {
	if (duck.InTransaction() && !duck.Doomed()) {
		ValidChecker::Invalidate(duck.Context().ActiveTransaction(), "an ATOMIC text failed");
	}
}

void TdsSession::TakeBack(const TdsLoan &loan, bool put_back, bool owes) {
	lock_guard<mutex> guard(lock);
	for (idx_t i = 0; i < lent.size(); i++) {
		if (&lent[i].get() != &loan) {
			continue;
		}
		if (i + 1 < lent.size()) {
			auto &next = lent[i + 1].get();
			next.environment = loan.environment;
			next.database = loan.database;
			put_back = false;
			owes = false;
		}
		lent.erase_at(i);
		break;
	}
	if (!put_back) {
		if (owes) {
			owed = make_uniq<TdsEnvironment>(loan.environment);
			owed_database = loan.database;
		}
		return;
	}
	// under the lock, a platform's USE too: no other session may begin to work on the connection meanwhile
	loan.environment.Apply(shared->Context());
	if (platform && !StringUtil::CIEquals(noted_database, loan.database) && !shared->Use(loan.database)) {
		platform->Refuse("the way back to the database \"" + loan.database + "\"", "see the statement before");
	}
	auto current = shared->Database();
	if (!current.empty()) {
		noted_database = std::move(current);
	}
}

void TdsSession::CopyEnvironment(const TdsWorker &worker, ClientContext &target) {
	lock_guard<mutex> guard(lock);
	for (auto &loan : lent) {
		if (&loan.get().worker == &worker) {
			// a call that ended the transaction itself keeps what it has set until it is over
			TdsEnvironment(shared->Context()).Apply(target);
			return;
		}
	}
	if (lent.empty()) {
		TdsEnvironment(shared->Context()).Apply(target);
	} else {
		// the later ones found what the first had set
		lent[0].get().environment.Apply(target);
	}
}

void TdsSession::Describe(string &database, bool &runs) {
	lock_guard<mutex> guard(lock);
	database = noted_database;
	runs = running > 0;
}

void TdsSession::Renew() {
	DropOwn();
	// a client keeps its @@SPID
	auto spid = Spid();
	shared.reset();
	renew_after_rollback = false;
	shared = Connect(spid);
	if (!OpenDatabase(login_database)) {
		throw TdsDisconnect("the login's database is gone");
	}
}

void TdsSession::DropOwn() {
	lock_guard<mutex> guard(lock);
	for (auto &worker : workers) {
		worker.get().own.reset();
	}
}

void TdsSession::EndOwnTransaction(TdsWorker &worker) {
	lock_guard<mutex> guard(lock);
	if (worker.own && worker.own->InTransaction()) {
		worker.own.reset();
	}
}

void TdsSession::RenewTemporary() {
	DropOwn();
	shared->Context().client_data->temporary_objects = Connect(Spid())->Context().client_data->temporary_objects;
}

void TdsSession::DropTemporary() {
	// a table goes only after those that refer to it, so there may be several rounds of them
	static constexpr const char *KINDS[] = {
	    "SELECT 'VIEW ', schema_name, view_name FROM duckdb_views() WHERE temporary AND NOT internal",
	    "SELECT CASE function_type WHEN 'macro' THEN 'MACRO ' ELSE 'MACRO TABLE ' END, schema_name, function_name "
	    "FROM duckdb_functions() WHERE database_name = 'temp' AND NOT internal GROUP BY ALL",
	    "SELECT 'TABLE ', schema_name, table_name FROM duckdb_tables() WHERE temporary AND table_name NOT IN "
	    "(SELECT referenced_table FROM duckdb_constraints() WHERE database_name = 'temp' "
	    "AND referenced_table IS NOT NULL AND referenced_table <> table_name)",
	    "SELECT 'SEQUENCE ', schema_name, sequence_name FROM duckdb_sequences() WHERE temporary",
	    "SELECT 'TYPE ', schema_name, type_name FROM duckdb_types() WHERE database_name = 'temp' AND NOT internal"};
	auto &connection = *shared->connection;
	TdsInternal internal(*shared);
	for (auto &kind : KINDS) {
		while (true) {
			auto names = connection.Query(kind);
			names->ThrowIfError();
			auto chunk = names->Fetch();
			if (!chunk || chunk->size() == 0) {
				break;
			}
			for (idx_t i = 0; i < chunk->size(); i++) {
				// a platform may keep them in a schema of its own
				auto name = SQLIdentifier::ToString(chunk->GetValue(1, i).ToString()) + "." +
				            SQLIdentifier::ToString(chunk->GetValue(2, i).ToString());
				connection.Query("DROP " + chunk->GetValue(0, i).ToString() + "temp." + name)->ThrowIfError();
			}
		}
	}
}

void TdsSession::Close(TdsSessionEnd end) {
	shared.reset();
	if (platform) {
		platform->Close(end);
	}
}

//===--------------------------------------------------------------------===//
// Requests beside one another
//===--------------------------------------------------------------------===//

bool TdsSession::Wait(std::unique_lock<mutex> &guard, const stop_t &stop, const std::function<bool()> &ready) {
	while (!ready()) {
		// `stop` changes under another lock, so it is looked at again and again
		changed.wait_for(guard, std::chrono::milliseconds(20));
		if (stop()) {
			return ready();
		}
	}
	return true;
}

idx_t TdsPrepared::Size() const {
	auto result = sizeof(TdsPrepared) + text.capacity() + variables.capacity() * sizeof(parser::TsqlVariable);
	for (auto &variable : variables) {
		result += variable.name.capacity();
		if (variable.default_value) {
			result += TdsTextSize(*variable.default_value);
		}
	}
	return result;
}

int32_t TdsSession::Keep(shared_ptr<const TdsPrepared> statement) {
	lock_guard<mutex> guard(lock);
	if (prepared.size() >= MAX_PREPARED) {
		throw TdsError(701, "There are too many prepared statements on this connection.");
	}
	prepared[++last_handle] = std::move(statement);
	return last_handle;
}

shared_ptr<const TdsPrepared> TdsSession::Find(int32_t handle) {
	lock_guard<mutex> guard(lock);
	auto entry = prepared.find(handle);
	return entry == prepared.end() ? nullptr : entry->second;
}

void TdsSession::DropPrepared() {
	lock_guard<mutex> guard(lock);
	prepared.clear();
}

bool TdsSession::Drop(int32_t handle) {
	lock_guard<mutex> guard(lock);
	return prepared.erase(handle) > 0;
}

void TdsSession::Add(TdsWorker &worker) {
	lock_guard<mutex> guard(lock);
	workers.push_back(worker);
}

void TdsSession::Remove(TdsWorker &worker) {
	lock_guard<mutex> guard(lock);
	for (idx_t i = 0; i < workers.size(); i++) {
		if (&workers[i].get() == &worker) {
			workers.erase_at(i);
			return;
		}
	}
}

bool TdsSession::Enter(TdsWorker &worker, bool exclusive_p, const stop_t &stop) {
	std::unique_lock<mutex> guard(lock);
	if (!Wait(guard, stop, [&] { return !exclusive && (!exclusive_p || running == 0); })) {
		return false;
	}
	exclusive = exclusive_p;
	running++;
	worker.active = true;
	return true;
}

void TdsSession::Queue(const shared_ptr<TdsRequestTicket> &ticket) {
	lock_guard<mutex> guard(lock);
	tickets.push_back(ticket);
	TellBeside();
}

void TdsSession::Unqueue(const shared_ptr<TdsRequestTicket> &ticket) {
	lock_guard<mutex> guard(lock);
	ticket->placed = false;
	ticket->beside = false;
	for (idx_t i = 0; i < tickets.size(); i++) {
		if (tickets[i] == ticket) {
			tickets.erase_at(i);
			break;
		}
	}
	TellBeside();
}

void TdsSession::TakePlace(TdsRequestTicket &ticket) {
	lock_guard<mutex> guard(lock);
	ticket.placed = true;
	TellBeside();
}

void TdsSession::TellBeside() {
	idx_t placed = 0;
	for (auto &ticket : tickets) {
		placed += ticket->placed;
	}
	for (auto &ticket : tickets) {
		const bool beside = placed > (ticket->placed ? 1 : 0);
		if (beside && !ticket->beside.exchange(true) && !ticket->placed) {
			ticket->Wake();
		} else if (!beside) {
			ticket->beside = false;
		}
	}
}

bool TdsSession::GiveUp() {
	lock_guard<mutex> guard(lock);
	for (auto &ticket : tickets) {
		if (ticket->Overdue()) {
			platform->End("the client does not read, and the platform wants the place of its request");
			return true;
		}
	}
	return false;
}

void TdsSession::EndExclusive() {
	lock_guard<mutex> guard(lock);
	exclusive = false;
	changed.notify_all();
}

void TdsSession::Leave(TdsWorker &worker) {
	lock_guard<mutex> guard(lock);
	running--;
	worker.active = false;
	changed.notify_all();
}

bool TdsSession::TryExclusive(TdsWorker &worker) {
	std::unique_lock<mutex> guard(lock);
	exclusive = true;
	while (true) {
		bool leaving = false;
		for (auto &entry : workers) {
			auto &other = entry.get();
			if (!other.active || &other == &worker) {
				continue;
			}
			if (!other.abandoned) {
				exclusive = false;
				changed.notify_all();
				return false;
			}
			other.Interrupt();
			leaving = true;
		}
		if (!leaving) {
			// a closed session that tried the same may have ended it
			exclusive = true;
			return true;
		}
		changed.wait_for(guard, std::chrono::milliseconds(20));
	}
}

bool TdsSession::TakeTurn(TdsWorker &worker, const std::function<bool()> &interrupts, const stop_t &stop) {
	std::unique_lock<mutex> guard(lock);
	optional<bool> interrupting;
	auto stop_or_interrupt = [&] {
		if (turn && !interrupting) {
			// it may read a text
			guard.unlock();
			interrupting = interrupts();
			guard.lock();
		}
		if (turn && *interrupting) {
			turn->Interrupt();
		}
		return stop();
	};
	if (!Wait(guard, stop_or_interrupt, [&] { return !turn; })) {
		return false;
	}
	turn = worker;
	const auto doomed = to_doom;
	to_doom = 0;
	if (doomed != 0 && doomed == shared->state->descriptor) {
		Doom(*shared);
	}
	if (owed) {
		const auto environment = std::move(owed);
		const auto database = owed_database;
		guard.unlock();
		try {
			environment->Apply(shared->Context());
			ReturnTo(database, *shared);
		} catch (std::exception &) {
			// the database is gone: what the turn is for says so
		}
	}
	return true;
}

void TdsSession::EndTurn() {
	lock_guard<mutex> guard(lock);
	turn = nullptr;
	changed.notify_all();
}

} // namespace door
} // namespace tsql
} // namespace duckdb
