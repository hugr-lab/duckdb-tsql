//===----------------------------------------------------------------------===//
// tds_platform.hpp - who a door's clients are, and what they may do
//
// The door of duckdb-tsql reads what a client presents, a password or a token, and checks neither. A platform decides
// who that is, opens a session, and decides every statement on the connections the door binds to it. The door knows it
// by this contract alone. It registers one object per database, in any load order but before tsql_serve:
//
//   string why;
//   auto registry = TdsPlatformRegistry::Reach(db.GetObjectCache(), why);
//   if (registry) { registry->Register(make_shared_ptr<MyPlatform>()); }
//
// The rules of the contract:
//
// - Passwords and tokens cross it in Open only. A platform keeps them out of `why` and of what it throws.
// - The client is told the groups of OTHER_GROUP. So a platform answers it only after it checked the password or the
//   token: who guesses a login must not learn them. A NO_ROOM from before the check must not depend on the login.
// - There is one Open for a TDS connection, whatever the number of its MARS sessions.
// - No SQL text crosses it. A platform reads statements where DuckDB parses them: a client's text is
//   the statement TSQL <literal>, and what runs carries the text that DuckDB parsed. A statement the door made of a
//   client's own (BEGIN of a batch) carries that one's text.
// - The login's database is opened by the client's USE, and SELECT DB_NAME() of the client's tells its name. A platform
// may
//   keep the database in its session, for all connections of it: the door returns to one by another USE.
// - A connection reset is no end of a session: new connections are bound to it, and USE returns to the login's
// database.
// - The door's own statements, which no client wrote, run between BeginInternal and EndInternal.
// - Nothing is thrown across it: a call answers false and says why. The reason goes to the log, never to the client.
//   Only the reason of a refused Admit and of Refuse goes to the client, and that of a refused door to who called
//   tsql_serve.
// - The queue is the platform's: order, priorities, limits and times. The door asks Admit before a batch or a call and
//   waits as long as the answer is WAIT. What a client's library asks for outside of T-SQL (BEGIN,
//   COMMIT, ROLLBACK, a reset, dropping a handle) takes no place: most of it gives something back.
// - A platform that queues by the memory a query needs lets it wait once more, when DuckDB has planned it: in the hook
//   ClientConfig::get_result_collector, on the thread that submits the statement. BeginRun and EndRun say which request
//   runs on a connection. Without a run the hook must not wait: a COMMIT, SET, USE and the door's own statements have
//   none. SET VARIABLE has one when its value is computed: anything but a constant or a parameter. The hook goes by the
//   context it is given: the door copies ClientConfig between the connections of a session.
// - A wait in a run looks at TdsTicket::Cancelled and ClientContext::IsInterrupted from time to time, for nothing wakes
//   it. When either is true it ends, and the statement with it. Beside another request (BesideAnother) it does not
//   wait, as in Admit. It holds a thread of the door and what the statement holds.
// - A platform that has no memory for a planned statement calls TdsTicket::Refuse in the hook and throws from it an
//   exception of a type that leaves the transaction alive (Exception::InvalidatesTransaction): RESOURCE_IN_USE.
// - Runs are for a queue, not for rights: statements without one run too.
// - A call returns promptly, since a request, the listening thread or tsql_serve waits for it. Only Open may wait: for
//   the keys of an issuer, or for a turn to check a password, until the deadline of the login.
// - A door follows the files of its certificate itself, unless the platform says FollowsCertificates. Such a platform
//   begins in DoorStarts: it reads the files and calls UseCertificate with what it read, for they may have changed
//   since the door read them. It ends in DoorStopped. A secret is followed by the door in any case.
// - Nothing here may keep the database or a ClientContext alive: the door notices by the references that a database was
//   closed. The platform itself may be destroyed after the database, on a thread of the door.
// - The door copies ClientConfig and the search path between the connections of one session.
// - A connection that is opened on a thread of the door, by the platform too, cannot call tsql_serve, tsql_stop,
//   tsql_connections or tsql_doors: they could wait for that very thread.
//
// Header-only. Bump the version on any change to the names and types here, or to what a platform has to do.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

namespace duckdb {
class ClientContext;

namespace tsql {
namespace door {

struct TdsPlatformContract {
	static constexpr int32_t MAGIC = 0x54445350; // "TDSP"
	static constexpr int32_t VERSION = 8;
};

enum class TdsCredentialKind : uint8_t { PASSWORD = 0, TOKEN = 1 };

//! What a client presents, and what it says of itself. Only during Open: the door wipes the credential after it
struct TdsPlatformLogin {
	TdsCredentialKind kind;
	//! With a token it may be empty, and proves nothing
	const string &login;
	//! The password, or the token as the client sent it
	const string &credential;
	//! The database it asks for, empty for the default, and the program's name
	const string &database;
	const string &application;
	const string &address;
	//! The client gets no answer after it, so Open has to return by then
	std::chrono::steady_clock::time_point deadline;
};

//! Where a client gets a token for this door
struct TdsTokenSource {
	//! https://login.microsoftonline.com/<tenant>
	string authority;
	//! api://<application>
	string resource;
};

enum class TdsSignIn : uint8_t {
	OPEN = 0,
	REFUSED = 1,
	//! Not now: the client may try again
	BUSY = 2,
	//! The sign-in is right, and the client belongs to one of `groups`, which this node does not serve. Without a group
	//! it is REFUSED
	OTHER_GROUP = 3,
	//! This node has no room for another session. Another node of its group may have
	NO_ROOM = 4
};

enum class TdsSessionEnd : uint8_t {
	//! The client left, or its connection broke
	CLIENT = 0,
	//! The platform ended the session, or refused a connection or a request of it
	PLATFORM = 1,
	//! The door stopped, or the database was closed
	STOPPED = 2,
	//! The login failed after Open, for example because there is no such database
	LOGIN = 3
};

enum class TdsRequestKind : uint8_t {
	//! A text of the client
	BATCH = 0,
	//! Procedures, sp_executesql above all
	CALL = 1,
	//! BEGIN, COMMIT or ROLLBACK of the client's library
	TRANSACTION = 2,
	//! No request: the USE of the login's database, at the login and at a reset, or a cancel that came late
	SESSION = 3
};

enum class TdsAdmission : uint8_t { READY = 0, WAIT = 1, REFUSED = 2 };

enum class TdsOutcome : uint8_t {
	COMPLETE = 0,
	//! By the client, which may just have left
	CANCELLED = 1,
	//! The platform asked for its place
	YIELDED = 2,
	//! By Admit or by TdsTicket::Refuse
	REFUSED = 3,
	//! With an error, though answers before it may be complete
	FAILED = 4
};

//! What a request was. Never its text
struct TdsUsed {
	TdsRequestKind kind = TdsRequestKind::SESSION;
	TdsOutcome outcome = TdsOutcome::COMPLETE;
	//! Of its first error, as the client saw them. 0 without one
	uint32_t error = 0;
	uint8_t error_class = 0;
	//! Rows sent
	uint64_t rows = 0;
	//! Without the headers of packets and the last token of the answer
	uint64_t bytes_in = 0;
	uint64_t bytes_out = 0;
	//! From the beginning of the request until its first rows were encoded, without the time in the queue. 0 without
	//! rows
	std::chrono::microseconds first_row {0};
	//! In the platform's queue: until Admit said READY, and what Waited told
	std::chrono::microseconds queued {0};
	//! The door waited for the client to read
	std::chrono::microseconds unread {0};
};

//! A batch or a call, from its first Admit to its Leave. The platform may keep it longer, and use it from any thread:
//! after Leave it does nothing. None of its calls blocks for long, and none comes back into the platform
class TdsTicket {
public:
	virtual ~TdsTicket() = default;

	virtual TdsRequestKind Kind() const = 0;
	//! Whether the client has a transaction open
	virtual bool InTransaction() const = 0;
	//! Whether another request of the same session has a place now. With MARS this one must not wait for that one,
	//! which waits until the client reads. The door asks Admit again when it becomes true
	virtual bool BesideAnother() const = 0;
	//! Nobody wants the answer any more: the client cancelled or left, the platform took the place back or ended the
	//! session, the door stops. Stays true
	virtual bool Cancelled() const = 0;

	//! After WAIT: the door asks Admit again, soon
	virtual void Wake() = 0;
	//! The place is wanted back. The query is interrupted, and its answer ends with an error. A client that then reads
	//! nothing for that long is disconnected
	//! (Yield is a macro of Windows)
	virtual void YieldPlace(std::chrono::milliseconds patience) = 0;
	//! The platform let a statement wait for that long. Only between BeginRun and EndRun, on their thread
	virtual void Waited(std::chrono::microseconds time) = 0;
	//! The queue has no place for the planned statement, which must fail now: what the hook throws counts only as that.
	//! It ends the request, as REFUSED of Admit does, and the client gets `why`. The error is the one after which
	//! libraries try again (40501), unless that would do something twice: after a statement of the request other than
	//! USE and a SET without a run, or when the transaction is lost. Only between BeginRun and EndRun, on their thread
	virtual void Refuse(const string &why) = 0;

	//! What the door holds in memory for the request now
	virtual idx_t BytesHeld() const = 0;
	//! How long the answer has been waiting for the client to read. 0 when it does not wait
	virtual std::chrono::milliseconds Unread() const = 0;
};

//! What a door does, and did since it started
struct TdsDoorNumbers {
	string address;
	//! False until the platform let it start, and once it stopped: nothing changes any more
	bool open = false;

	//! Now: clients that signed in, requests that run and those that wait for the platform, bytes held for all of them
	uint64_t connections = 0;
	uint64_t running = 0;
	uint64_t waiting = 0;
	uint64_t bytes_held = 0;

	//! Since the start
	uint64_t connections_total = 0;
	uint64_t failed_logins = 0;
	uint64_t complete = 0;
	uint64_t cancelled = 0;
	uint64_t yielded = 0;
	uint64_t refused = 0;
	uint64_t failed = 0;
	//! Errors 701
	uint64_t out_of_memory = 0;
	uint64_t rows = 0;
	uint64_t bytes_in = 0;
	uint64_t bytes_out = 0;

	//! What new connections are shown, and since when
	timestamp_t certificate_expires;
	timestamp_t certificate_taken;
	//! Why the last renewal was not taken: unreadable, certificate_unparsable, key_unparsable, key_mismatch,
	//! refused_by_door. Empty when nothing is wrong
	string certificate_error;
};

//! A door, to be read from any thread. It may be kept after the door stopped
class TdsDoorView {
public:
	virtual ~TdsDoorView() = default;
	virtual TdsDoorNumbers Read() const = 0;
};

//! The same door, and its certificate
class TdsDoorControl : public TdsDoorView {
public:
	//! As tsql_serve got them, file:// and https:// too; empty when the certificate comes from a secret
	virtual const string &CertificatePath() const = 0;
	virtual const string &KeyPath() const = 0;
	//! PEM texts; the certificate with its chain. New connections get the pair, open ones go on. False with a reason,
	//! and the old one stays: the pair does not fit, or the door stopped. From any thread, also inside of DoorStarts
	//! and while DoorStopped waits for that thread. Throws nothing
	virtual bool UseCertificate(const string &certificate, const string &key, string &why) = 0;
};

//! One client's connection. Its calls come from several threads at once, but for Close: nothing comes after it
class TdsPlatformSession {
public:
	virtual ~TdsPlatformSession() = default;

	//! Who signed in: for SUSER_SNAME() and tsql_connections(). Asked once, right after Open
	virtual string Name() = 0;

	//! For each DuckDB connection the door opens for the client, before anything runs on it. A session's settings are
	//! set here, each time: a reset may open a new connection, which has nothing of the one before
	virtual bool Bind(ClientContext &context, string &why) = 0;

	//! Around each request; those of MARS sessions overlap. After false the client is disconnected, without EndUse
	virtual bool BeginUse(string &why) = 0;
	virtual void EndUse(const TdsUsed &used) = 0;

	//! Whether a batch or a call may run now. It does not block. After WAIT the door asks again when the ticket is
	//! woken, and after `again` if that is not 0. After REFUSED the client gets an error with `why`, and keeps its
	//! connection and its transaction. Between BeginUse and EndUse
	virtual TdsAdmission Admit(const shared_ptr<TdsTicket> &ticket, std::chrono::milliseconds &again, string &why) {
		return TdsAdmission::READY;
	}
	//! Exactly once for each ticket that Admit saw, however it ended
	virtual void Leave(const shared_ptr<TdsTicket> &ticket) {
	}

	//! A statement of an admitted request is about to be submitted on this connection, on this thread. One connection
	//! has one run at a time, and so has one ticket. No query may run on the context in either call
	virtual void BeginRun(ClientContext &context, const shared_ptr<TdsTicket> &ticket) {
	}
	//! It is over, and its rows are read or complete. Exactly once for each BeginRun, before Leave
	virtual void EndRun(ClientContext &context) {
	}

	//! Around the door's own statements on a connection. After false nothing runs, without EndInternal
	virtual bool BeginInternal(ClientContext &context, string &why) = 0;
	virtual void EndInternal(ClientContext &context) = 0;

	//! While a text of the client is parsed: which schema `dbo` is in `database`, a name as the client wrote it, or
	//! empty for the session's default. False when the platform cannot tell: dbo stays as written. No query may run on
	//! the context meanwhile
	virtual bool DboSchema(ClientContext &context, const string &database, string &schema) {
		return false;
	}

	//! Several times a second: whether the platform ended the session. Then what runs is interrupted, the transaction
	//! rolls back and the client is disconnected
	virtual bool Ended(string &why) = 0;

	//! Exactly once, whatever ended the session, when its DuckDB connections are gone
	virtual void Close(TdsSessionEnd end) = 0;
};

class TdsPlatform {
public:
	virtual ~TdsPlatform() = default;

	//! Who the client is. OPEN comes with a session, OTHER_GROUP with the names of groups; otherwise `why` goes to the
	//! log. Several clients at once
	virtual TdsSignIn Open(const TdsPlatformLogin &login, shared_ptr<TdsPlatformSession> &session,
	                       vector<string> &groups, string &why) = 0;

	//! Whether clients may present tokens. Asked for each connection
	virtual bool TakesTokens() {
		return false;
	}
	//! For a client that has no token yet: `login` is what it says of itself. False: it has to bring one
	virtual bool TokenSource(const string &login, TdsTokenSource &source, string &why) {
		return false;
	}

	//! A door of the database is about to take clients: it has its port, and accepts nobody yet. False: it does not
	//! start, and `why` is the error of tsql_serve. tsql_serve, tsql_stop and
	//! the like may not be called meanwhile
	virtual bool DoorStarts(const shared_ptr<TdsDoorControl> &door, string &why) {
		return true;
	}
	//! The door is closed and its clients are gone, or it did not open after all. Once for each door that DoorStarts
	//! let start. It may wait for a thread that uses the door, but not use the database, which may be closing
	virtual void DoorStopped(const shared_ptr<TdsDoorControl> &door) {
	}
	//! Whether the platform follows the files of a door's certificate. Then the door does not. Asked once for each
	//! door, before its DoorStarts
	virtual bool FollowsCertificates() {
		return false;
	}
};

//! Per database, in its ObjectCache
class TdsPlatformRegistry : public ObjectCacheEntry {
public:
	int32_t contract_magic = TdsPlatformContract::MAGIC;
	int32_t contract_version = TdsPlatformContract::VERSION;

	static string ObjectType() {
		return "tds_platform";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	//! Never evicted
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

	//! The database's registry, created when absent. Null when the one there is of another version
	static shared_ptr<TdsPlatformRegistry> Reach(ObjectCache &cache, string &why) {
		auto registry = cache.GetOrCreate<TdsPlatformRegistry>(ObjectType());
		if (!registry) {
			why = "the object cache holds something else under '" + ObjectType() + "'";
			return nullptr;
		}
		if (registry->contract_magic != TdsPlatformContract::MAGIC ||
		    registry->contract_version != TdsPlatformContract::VERSION) {
			why = "the platform speaks version " + std::to_string(registry->contract_version) +
			      " of the tds_platform contract, this build version " + std::to_string(TdsPlatformContract::VERSION);
			return nullptr;
		}
		why.clear();
		return registry;
	}

	//! False when there is one already: a platform is never replaced
	bool Register(shared_ptr<TdsPlatform> candidate) {
		std::lock_guard<std::mutex> guard(lock);
		if (platform || !candidate) {
			return false;
		}
		platform = std::move(candidate);
		return true;
	}
	shared_ptr<TdsPlatform> Platform() const {
		std::lock_guard<std::mutex> guard(lock);
		return platform;
	}

private:
	mutable std::mutex lock;
	shared_ptr<TdsPlatform> platform;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
