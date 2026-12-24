#pragma once

#include "tds_session.hpp"

namespace duckdb {

class TsqlTransactionStatement;

namespace door {

//! Where a request writes its answer. The worker does not know how the bytes travel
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
	//! The client is gone
	virtual bool Over() = 0;
	//! The last token: the client may send its next request after it
	virtual void Finish(uint16_t status, uint16_t command, uint64_t rows) = 0;
};

//! What the client's library asks for outside of T-SQL
struct TdsTransactionRequest {
	enum class Kind : uint16_t { BEGIN = 5, COMMIT = 7, ROLLBACK = 8, SAVE = 9 };

	uint16_t kind = 0;
	uint8_t isolation = 0;
	string name;
	//! A new transaction right after a commit or a rollback
	bool begins = false;
	string next_name;

	static TdsTransactionRequest Parse(TdsReader &reader);
};

struct TdsRequest {
	enum class Kind : uint8_t { BATCH, TRANSACTION, REFUSED, NOTHING };

	Kind kind = Kind::REFUSED;
	//! The batch, or why the request is refused
	string text;
	TdsTransactionRequest transaction;
	bool reset = false;
	bool keep_transaction = false;
	//! The transaction the client believes to be in
	optional<uint64_t> descriptor;
};

//! Runs the requests of one MARS session, or of a client without MARS, one after another
class TdsWorker {
public:
	TdsWorker(TdsSession &session, bool mars);
	~TdsWorker();
	TdsWorker(const TdsWorker &) = delete;
	TdsWorker &operator=(const TdsWorker &) = delete;

public:
	void Run(TdsRequest &request, bool utf8, TdsAnswer &answer);
	//! From any thread: stops the running query of this worker and no other
	void Interrupt();
	//! From any thread: the client closed the MARS session and waits for no answer
	void Abandon();

private:
	friend class TdsSession;
	struct Done {
		uint16_t status = 0;
		uint16_t command = 0;
		uint64_t rows = 0;
	};
	class Place;
	class Running;
	class Entered;
	class Exclusive;

	Done Dispatch(TdsRequest &request, bool utf8, TdsAnswer &answer);
	void Reset(bool keep_transaction, TdsAnswer &answer);
	Done Batch(const string &text, bool utf8, TdsAnswer &answer);
	Done Statement(unique_ptr<SQLStatement> statement, bool utf8, TdsAnswer &answer);
	Done Rows(Place &place, Running &query, unique_ptr<QueryResult> result, StatementType type, bool utf8,
	          TdsAnswer &answer);
	Done Transaction(TsqlTransactionStatement &statement, TdsAnswer &answer);
	Done Transaction(const TdsTransactionRequest &request, TdsAnswer &answer);
	//! What a request must not leave behind
	Done EndRequest(Done done, TdsAnswer &answer);

	void Begin(TdsDuckConnection &duck, const string &name, idx_t levels, TdsAnswer &answer);
	void Commit(TdsDuckConnection &duck, TdsAnswer &answer);
	void Rollback(TdsDuckConnection &duck, const string &name, TdsAnswer &answer);
	//! DuckDB's transaction is gone: tells the client's library
	void Ended(TdsDuckConnection &duck, uint8_t change, TdsAnswer &answer);
	TdsDuckConnection &Own();
	//! Another MARS session ended the transaction of this request
	bool LostTransaction() const;

private:
	TdsSession &session;
	const bool mars;
	//! With MARS: runs what is outside of the transaction of the client's library
	unique_ptr<TdsDuckConnection> own;
	//! Whether `own` has the client's environment. Only within a request
	bool own_ready = false;

	//! The shared transaction this request runs in, or 0
	uint64_t descriptor = 0;

	//! In a request. Guarded by the session's lock
	bool active = false;
	atomic<bool> abandoned {false};

	//! Guards the pointer, not the connection
	mutex lock;
	optional_ptr<Connection> running;
};

} // namespace door
} // namespace duckdb
