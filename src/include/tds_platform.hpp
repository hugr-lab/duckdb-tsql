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

#include <cstdint>
#include <mutex>
#include <utility>

namespace duckdb {
class ClientContext;

namespace tsql {
namespace door {

struct TdsPlatformContract {
	static constexpr int32_t MAGIC = 0x54445350; // "TDSP"
	static constexpr int32_t VERSION = 2;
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

//! One client's connection. Its calls come from several threads at once, but for Close: nothing comes after it
class TdsPlatformSession {
public:
	virtual ~TdsPlatformSession() = default;

	//! For each DuckDB connection the door opens for the client, before anything runs on it
	virtual bool Bind(ClientContext &context, string &why) = 0;

	//! Around each request; those of MARS sessions overlap. After false the client is disconnected, without EndUse
	virtual bool BeginUse(string &why) = 0;
	virtual void EndUse() = 0;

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
