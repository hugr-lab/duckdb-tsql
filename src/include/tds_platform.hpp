//===----------------------------------------------------------------------===//
// tds_platform.hpp - who a door's clients are, and what they may do
//
// The door of duckdb-tsql checks a client's password. Everything after that is the platform's: duckdb-acl opens a
// session for the login and decides every statement on the connections the door binds to it. A platform registers one
// object per database, in any load order but before tsql_serve:
//
//   string why;
//   auto registry = TdsPlatformRegistry::Reach(db.GetObjectCache(), why);
//   if (registry) { registry->Register(make_shared_ptr<MyPlatform>()); }
//
// The rules of the contract:
//
// - No password, token or SQL text crosses it. A platform reads statements where DuckDB parses them: a client's text is
//   the statement TSQL <literal>, and what runs carries the text that DuckDB parsed. A statement the door made of a
//   client's own (BEGIN of a batch) carries that one's text.
// - The login's database is opened by the client's USE, and SELECT DB_NAME() of the client's tells its name. A platform
// may
//   keep the database in its session, for all connections of it: the door returns to one by another USE.
// - A connection reset is no end of a session: new connections are bound to it, and USE returns to the login's
// database.
// - The door's own statements, which no client wrote, run between BeginInternal and EndInternal.
// - Nothing is thrown across it: a call answers false and says why. The reason goes to the log, never to the client.
//   Only the reason of a refused Admit goes to the client.
// - The queue is the platform's: order, priorities, limits and times. The door asks Admit before a batch or a call and
//   waits as long as the answer is WAIT. What a client's library asks for outside of T-SQL (BEGIN,
//   COMMIT, ROLLBACK, a reset, dropping a handle) takes no place: most of it gives something back.
// - A call returns promptly: a login, a request or the listening thread waits for it.
// - Nothing here may keep the database or a ClientContext alive: the door notices by the references that a database was
//   closed. The platform itself may be destroyed after the database, on a thread of the door.
// - The door copies ClientConfig and the search path between the connections of one session.
//
// Header-only. Bump the version on any change to what stands here.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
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
	static constexpr int32_t VERSION = 3;
};

//! A client whose password the door has checked
struct TdsPlatformLogin {
	//! USER of its tsql_login secret, and the CLAIMS there
	string login;
	vector<std::pair<string, vector<string>>> claims;
	//! What the client says of itself: the database it asks for, empty for the default, and the program's name
	string database;
	string application;
	string address;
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
	//! By Admit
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
	//! From the beginning of the request until its first rows were encoded. 0 without rows
	std::chrono::microseconds first_row {0};
	//! In the platform's queue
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
	//! Whether another request of the same session has a place. With MARS this one must not wait for that one, which
	//! waits until the client reads. The door asks Admit again when it becomes true
	virtual bool BesideAnother() const = 0;

	//! After WAIT: the door asks Admit again, soon
	virtual void Wake() = 0;
	//! The place is wanted back. The query is interrupted, and its answer ends with an error. A client that then reads
	//! nothing for that long is disconnected
	//! (Yield is a macro of Windows)
	virtual void YieldPlace(std::chrono::milliseconds patience) = 0;

	//! What the door holds in memory for the request now
	virtual idx_t BytesHeld() const = 0;
	//! How long the answer has been waiting for the client to read. 0 when it does not wait
	virtual std::chrono::milliseconds Unread() const = 0;
};

//! What a door does, and did since it started
struct TdsDoorNumbers {
	string address;
	//! False once it stopped: nothing changes any more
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
};

//! A door, to be read from any thread. It may be kept after the door stopped
class TdsDoorView {
public:
	virtual ~TdsDoorView() = default;
	virtual TdsDoorNumbers Read() const = 0;
};

//! One client's connection. Its calls come from several threads at once, but for Close: nothing comes after it
class TdsPlatformSession {
public:
	virtual ~TdsPlatformSession() = default;

	//! For each DuckDB connection the door opens for the client, before anything runs on it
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

	//! The session of a client that signs in, or null to refuse it
	virtual shared_ptr<TdsPlatformSession> Open(const TdsPlatformLogin &login, string &why) = 0;

	//! A door of the database is about to take clients
	virtual void DoorStarts(const shared_ptr<const TdsDoorView> &door) {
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
