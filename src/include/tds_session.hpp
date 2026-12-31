#pragma once

#include "tds_login.hpp"
#include "tds_memory.hpp"
#include "tds_platform_link.hpp"
#include "tds_wire.hpp"
#include "tsql_dialect.hpp"
#include "tsql_variables.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context_state.hpp"

#include <condition_variable>

namespace duckdb {
namespace tsql {
namespace door {

//! The calling thread belongs to a door: it must never wait for that door to stop
void MarkDoorThread();
bool IsDoorThread();

//! A warning in DuckDB's log. One that cannot be written is lost, and nothing else: the threads of a door write them.
//! Control characters are escaped, since a client chooses much of the text
void LogWarning(Logger &logger, const string &text) noexcept;
//! What an exception says, or nothing without the memory for it
string MessageOf(const std::exception &ex) noexcept;

//! How many strong references to the instance the door itself holds. When there are no others the database was closed
class TdsReferences {
public:
	explicit TdsReferences(DatabaseInstance &database);

public:
	shared_ptr<DatabaseInstance> Lock() const {
		return instance.lock();
	}
	void Add();
	void Remove();
	bool OnlyOurs();
	//! With the database, which stays open meanwhile. False when it is closed
	bool WithDatabase(const std::function<void(DatabaseInstance &)> &run);
	//! Counts `new_size` bytes in `charge`. Up to `granted` it is never refused, beyond that OutOfMemoryException
	void Reserve(TdsCharge &charge, idx_t new_size, idx_t granted);
	//! The same for the capacity of a buffer
	void Reserve(TdsBuffer &buffer, idx_t new_capacity, idx_t granted);
	const shared_ptr<TdsMemory> &Memory() const {
		return memory;
	}
	//! A number for a client that signed in. Never used again
	int64_t NextClient() {
		return ++last_client;
	}

private:
	//! The database's buffers, which stay open meanwhile
	void WithBuffers(const std::function<void(BufferManager &)> &run);

private:
	weak_ptr<DatabaseInstance> instance;
	shared_ptr<TdsMemory> memory;
	atomic<int64_t> last_client {0};
	mutex lock;
	idx_t count = 0;
};

//! A connection's @@SPID: DuckDB's ids only grow, and a SMALLINT is all SQL Server's clients read
uint16_t TsqlSpid(ClientContext &context);

//! What a client wrote, whatever a platform made of it: it may put a statement of its own in the place of a USE
struct TdsWritten {
	explicit TdsWritten(const SQLStatement &statement);

	StatementType type;
	bool uses_database;
	//! SET VARIABLE x = (SELECT ...): a query like any other, unlike the rest of SET
	bool computes;

	//! The platform is told that it runs, and it is not done twice
	bool Works() const {
		return type != StatementType::SET_STATEMENT || computes;
	}
};

//! DuckDB refuses trees too deep for its stack by max_expression_depth. The door's threads are made for the default
//! one, and an overflow takes the whole process: what a client SETs above it, for itself or for all, does not hold
void LimitDepth(ClientContext &context);
//! The limit counts tables and queries by our grammar, also in the text of query('...'). An error when the statement
//! before took the grammar away from the connection
void CheckGrammar(ClientContext &context);

//! Marks a DuckDB connection that something opened while it worked for a door's client, such as
//! json_execute_serialized_sql: the door's own functions are refused there as on the client's connection
class TdsInnerConnection : public ClientContextState {
public:
	static constexpr const char *NAME = "tsql_door_inner";

	//! Every new connection comes here
	static void Note(ClientContext &context);
	static bool Is(ClientContext &context);
};

//! Marks a DuckDB connection that belongs to a door, and keeps what DuckDB does not know of its transaction
class TdsConnectionState : public ClientContextState {
public:
	static constexpr const char *NAME = "tsql_door";

	TdsConnectionState(string login_p, uint16_t spid_p) : login(std::move(login_p)), spid(spid_p) {
	}

	//! The connection's state, or nullptr when it is not a door's
	static shared_ptr<TdsConnectionState> Get(ClientContext &context);

	const string login;
	//! The client's @@SPID when another connection gave it, else 0
	const uint16_t spid;
	//! Whether the client takes UTF-8, and so its text as varchar
	atomic<bool> utf8 {true};
	//! @@TRANCOUNT: BEGIN TRANSACTION nests, only the last COMMIT is one
	atomic<idx_t> transactions {0};
	//! How the client's requests name the open transaction, 0 without one
	atomic<uint64_t> descriptor {0};
	string transaction_name;
	//! DuckDB's last transaction became durable, whatever error came after that
	bool committed = false;
	//! The statements of the text read last
	vector<TdsWritten> written;
	//! Empty without a platform, and until the client signed in
	weak_ptr<TdsPlatformLink> platform;

public:
	void TransactionBegin(MetaTransaction &transaction, ClientContext &context) override {
		committed = false;
	}
	void TransactionCommit(MetaTransaction &transaction, ClientContext &context) override {
		committed = true;
	}
};

//! What a handle of the client stands for
struct TdsPrepared {
	string text;
	TdsCharge charge;
	vector<parser::TsqlVariable> variables;

	//! What of it is counted
	idx_t Size() const;
};

//! A handle's statement as one DuckDB connection prepared it
struct TdsPlan {
	weak_ptr<const TdsPrepared> prepared;
	//! None when DuckDB cannot prepare the text, such as several statements: it is parsed each time
	unique_ptr<PreparedStatement> statement;
	//! One statement that DuckDB can prepare, alone or in an ATOMIC text
	bool describes = false;
	bool begins_implicitly = false;
	//! TdsWritten::Works of what the client wrote
	bool works = true;
};

//! A DuckDB connection counted among the door's references to the database
struct TdsDuckConnection {
	TdsDuckConnection(shared_ptr<TdsReferences> references, DatabaseInstance &instance, const string &login,
	                  uint16_t spid);
	~TdsDuckConnection();

	ClientContext &Context() const {
		return *connection->context;
	}
	bool InTransaction() const {
		return state->transactions > 0;
	}
	//! A datetime has no zone, and SQL Server takes its offset for zero: not the zone of this machine. The setting is
	//! ICU's, which may load after the connection was made; the client's own one stays
	void UseUtc() const;
	//! The statements of a client's text
	vector<unique_ptr<SQLStatement>> Read(const string &text) const;
	//! With a platform every statement carries the text DuckDB parsed, by which the platform knows that it decided it.
	//! Only before it runs: all of the text with each of thousands of statements would be too much
	void KeepText(SQLStatement &statement, const string &text) const;
	//! The same for a statement the door makes of a client's one
	void KeepText(SQLStatement &statement, const SQLStatement &written) const;
	//! After an error a transaction can only be rolled back
	bool Doomed() const;
	string Database() const;
	//! USE, as the client's own statement: with a platform it decides. False when there is no such database
	bool Use(const string &database) const;
	//! Runs one statement of T-SQL to its end as the client's
	unique_ptr<QueryResult> Ask(const string &text) const;

	shared_ptr<TdsReferences> references;
	unique_ptr<Connection> connection;
	shared_ptr<TdsConnectionState> state;
	//! What the rows that wait for the client take
	shared_ptr<TdsMemory> memory;
	//! How the rows of a client's query wait for it
	shared_ptr<ResultFormat> format;
	//! Null without a platform, and until the client signed in
	shared_ptr<TdsPlatformLink> platform;
	unordered_map<int32_t, TdsPlan> plans;
	//! Plans of dropped handles are looked for once there are that many
	idx_t max_plans = 64;

	//! A new plan for the handle
	TdsPlan &AddPlan(int32_t handle, const shared_ptr<const TdsPrepared> &prepared);
};

//! What SET and USE changed: moves between the DuckDB connections of one client
struct TdsEnvironment {
	explicit TdsEnvironment(ClientContext &context);
	void Apply(ClientContext &context) const;

	ClientConfig config;
	vector<CatalogSearchEntry> paths;
};

//! A name of the client as T-SQL reads it back
string InBrackets(const string &name);

class TdsWorker;

//! What a call within the shared transaction found, and puts back when it ends
struct TdsLoan {
	const TdsWorker &worker;
	TdsEnvironment environment;
	string database;
};

//! What the MARS sessions of a client share: its login, its environment and the transaction of its library
class TdsSession {
public:
	//! `answer_piece`: what of an answer is never refused for want of memory
	TdsSession(shared_ptr<TdsReferences> references, shared_ptr<TdsMemory> memory, idx_t answer_piece);
	~TdsSession();
	TdsSession(const TdsSession &) = delete;
	TdsSession &operator=(const TdsSession &) = delete;

public:
	//! Whether the secrets let the login in. `allocator` and `run` are for the expensive part, as for CheckTsqlLogin
	bool CheckPassword(const string &login, const string &password, Allocator &allocator,
	                   const tsql_hash_runner_t &run);
	//! The connections of a client that may come in, as `login`
	void Open(shared_ptr<TdsPlatformLink> platform, const string &login, bool utf8);
	//! False when there is no such database. Empty or master: the instance's default
	bool OpenDatabase(const string &database);
	string Database();
	//! From any thread: the database of the last USE, and whether a request runs
	void Describe(string &database, bool &runs);
	TdsReferences &References() const {
		return *references;
	}
	//! The number clients see as @@SPID
	uint16_t Spid();
	//! From any thread, once the session is open: whether the platform ended it
	bool Ended() const {
		return platform && platform->Ended();
	}
	//! From any thread: disconnects a client that does not read although the platform wants its place. True when it did
	bool GiveUp();
	const shared_ptr<TdsMemory> &Memory() const {
		return memory;
	}
	//! Rolls back and drops everything. No request may run
	void Close(TdsSessionEnd end);

private:
	friend class TdsWorker;
	using stop_t = std::function<bool()>;

	unique_ptr<TdsDuckConnection> Connect(uint16_t spid) const;
	//! A connection for one MARS session, which sees the temporary objects of the others
	unique_ptr<TdsDuckConnection> ConnectBeside();
	//! New DuckDB connections: nothing of the previous user of a pooled connection stays. No other request may run
	void Renew();
	//! Drops the temporary objects of the shared connection within its transaction
	void DropTemporary();
	//! New temporary objects for all connections. DuckDB's transaction has ended, but its descriptor is still there:
	//! until it goes, no other request uses a connection of its own
	void RenewTemporary();
	void DropOwn();
	//! Another session may drop the worker's connection meanwhile
	void EndOwnTransaction(TdsWorker &worker);
	//! Keeps the connection's database for Describe
	void NoteDatabase(const TdsDuckConnection &duck);
	//! After the connection's environment was put back: a platform keeps the database of a USE itself
	void ReturnTo(const string &database, const TdsDuckConnection &duck);
	//! A call within the shared transaction has begun
	void Lend(TdsLoan &loan);
	//! Whether no other call began after it, so that it is the one to put back what it found
	bool IsLast(const TdsLoan &loan);
	//! A copy: a call that ends may change it
	TdsLoan Found(const TdsLoan &loan);
	//! It is over. One that began after it and still runs now puts back what this one found. `put_back`: its
	//! transaction is over too, so what it has set is still in the shared connection
	//! `owes`: another request has the turn and this session does not wait for it. The next one puts it back
	void TakeBack(const TdsLoan &loan, bool put_back, bool owes);
	//! At a reset, which gives the connection another environment
	void ForgetOwed();
	//! An ATOMIC text failed within the shared transaction, and another request has the turn: the next one finds the
	//! transaction doomed
	void DoomLater(uint64_t descriptor);
	//! What nobody may write any more has to be rolled back by the client. In a turn
	void Doom(const TdsDuckConnection &duck) const;
	//! The client's environment for a connection beside the shared one, without what the calls of other sessions have
	//! set there: a copy is written back, maybe after those calls are over
	void CopyEnvironment(const TdsWorker &worker, ClientContext &target);

	//! A handle for the client. All its MARS sessions share them
	int32_t Keep(shared_ptr<const TdsPrepared> prepared);
	//! Null when there is no such handle
	shared_ptr<const TdsPrepared> Find(int32_t handle);
	bool Drop(int32_t handle);
	void DropPrepared();

	void Add(TdsWorker &worker);
	void Remove(TdsWorker &worker);
	//! A request begins; an exclusive one only after all others ended. False when `stop` says so meanwhile
	bool Enter(TdsWorker &worker, bool exclusive, const stop_t &stop);
	void EndExclusive();
	void Leave(TdsWorker &worker);
	//! A request asks for a place of the platform. From Queue to Unqueue the others know of it
	void Queue(const shared_ptr<TdsRequestTicket> &ticket);
	void Unqueue(const shared_ptr<TdsRequestTicket> &ticket);
	//! It has a place: those that wait may not wait for it any more
	void TakePlace(TdsRequestTicket &ticket);
	//! Tells each ticket whether another one has a place. Under the lock
	void TellBeside();
	//! No request may begin until EndExclusive. False when others run already, but for closed MARS sessions it waits
	bool TryExclusive(TdsWorker &worker);
	//! The shared connection runs one query at a time
	//! `interrupts`: whether whoever has the turn is stopped. Asked only when somebody has it
	bool TakeTurn(TdsWorker &worker, const std::function<bool()> &interrupts, const stop_t &stop);
	void EndTurn();
	bool Wait(std::unique_lock<mutex> &guard, const stop_t &stop, const std::function<bool()> &ready);

private:
	shared_ptr<TdsReferences> references;
	//! The door's
	const shared_ptr<TdsMemory> memory;
	const idx_t answer_piece;
	string login;
	shared_ptr<TdsPlatformLink> platform;
	bool utf8 = true;
	parser::TsqlGrammars grammars;
	//! What the client asked for at its login; with a platform, where the login brought it
	string login_database;
	unique_ptr<TdsEnvironment> login_environment;
	//! Runs everything of a client without MARS, and with MARS the transaction of the client's library
	unique_ptr<TdsDuckConnection> shared;
	//! In the order of the calls. Guarded by the lock
	vector<reference<TdsLoan>> lent;
	//! What the shared connection gets back before anybody works on it again. Guarded by the lock
	unique_ptr<TdsEnvironment> owed;
	string owed_database;
	//! The descriptor of the transaction that is doomed at the next turn, or 0
	uint64_t to_doom = 0;
	//! A reset kept the transaction, and a rollback would bring dropped temporary objects back
	bool renew_after_rollback = false;

	//! Guards what follows, and the environment of `shared` while no transaction uses it
	mutex lock;
	std::condition_variable changed;
	//! One for each MARS session
	vector<reference<TdsWorker>> workers;
	vector<shared_ptr<TdsRequestTicket>> tickets;
	unordered_map<int32_t, shared_ptr<const TdsPrepared>> prepared;
	//! Never used again, so a handle dropped by one MARS session is not another one's
	int32_t last_handle = 0;
	idx_t running = 0;
	string noted_database;
	bool exclusive = false;
	//! Whose query runs on the shared connection
	optional_ptr<TdsWorker> turn;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
