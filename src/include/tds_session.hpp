#pragma once

#include "tds_wire.hpp"

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {
namespace door {

//! Where a request writes its answer. The session does not know how the bytes travel
class TdsAnswer {
public:
	virtual ~TdsAnswer() = default;

public:
	//! Tokens not sent yet
	TdsWriter tokens;

public:
	//! Sends what is ready once there is enough of it
	virtual void Flush() = 0;
	//! The client asked to stop, or is gone
	virtual bool Cancelled() = 0;
	//! The last token: the client may send its next request after it
	virtual void Finish(uint16_t status, uint16_t command, uint64_t rows) = 0;
};

//! The calling thread belongs to a door: it must never wait for that door to stop
void MarkDoorThread();
bool IsDoorThread();

//! How many strong references to the instance the door itself holds. When there are no others the database was closed
class TdsReferences {
public:
	explicit TdsReferences(weak_ptr<DatabaseInstance> instance);

public:
	shared_ptr<DatabaseInstance> Lock() const {
		return instance.lock();
	}
	void Add();
	void Remove();
	bool OnlyOurs();

private:
	weak_ptr<DatabaseInstance> instance;
	mutex lock;
	idx_t count = 0;
};

//! A connection's @@SPID: DuckDB's ids only grow, and a SMALLINT is all SQL Server's clients read
uint16_t TsqlSpid(ClientContext &context);

//! Marks a DuckDB connection that belongs to a door
class TdsConnectionState : public ClientContextState {
public:
	static constexpr const char *NAME = "tsql_door";

	explicit TdsConnectionState(string login_p) : login(std::move(login_p)) {
	}

	//! The connection's state, or nullptr when it is not a door's
	static shared_ptr<TdsConnectionState> Get(ClientContext &context);

	const string login;
};

//! The DuckDB side of a client's connection: runs its requests one after another
class TdsSession {
public:
	explicit TdsSession(shared_ptr<TdsReferences> references);
	~TdsSession();
	TdsSession(const TdsSession &) = delete;
	TdsSession &operator=(const TdsSession &) = delete;

public:
	//! Whether the secrets let the login in
	bool SignIn(const string &login, const string &password);
	//! False when there is no such database. Empty or master: the instance's default
	bool OpenDatabase(const string &database);
	string Database();
	//! The number clients see as @@SPID
	uint16_t Spid();
	bool InTransaction();

	void Batch(const string &text, bool utf8, TdsAnswer &answer);
	//! A new DuckDB connection: nothing of the previous user of a pooled connection stays
	void Reset();
	//! Rolls back and drops everything. No request may run
	void Close();
	//! From any thread
	void Interrupt();

private:
	struct Counted;
	unique_ptr<Counted> Connect();
	void Run(unique_ptr<SQLStatement> statement, bool utf8, bool more, TdsAnswer &answer);

private:
	shared_ptr<TdsReferences> references;
	//! Guards the pointer, not the connection
	mutex lock;
	unique_ptr<Counted> connection;
	string login;
	//! What the client asked for at its login
	string login_database;
	//! SET NOCOUNT ON: rows are not counted in the answers
	bool nocount = false;
};

} // namespace door
} // namespace duckdb
