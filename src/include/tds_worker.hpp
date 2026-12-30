#pragma once

#include "tds_call.hpp"
#include "tds_session.hpp"

namespace duckdb {

class CallStatement;

namespace tsql {
namespace parser {
class TsqlTransactionStatement;
} // namespace parser
namespace door {

//! Where a request writes its answer. The worker does not know how the bytes travel
class TdsAnswer {
public:
	explicit TdsAnswer(shared_ptr<TdsMemory> memory_p) : memory(std::move(memory_p)), tokens(*memory) {
	}
	virtual ~TdsAnswer() = default;

public:
	//! Counts the tokens
	const shared_ptr<TdsMemory> memory;
	//! Not sent yet
	TdsWriter tokens;
	//! The request this answers
	shared_ptr<TdsRequestTicket> ticket;

public:
	//! The client asked to stop or is gone, or the platform wants the place
	bool Cancelled();
	//! The platform wants the place, and the answer was cut short for it
	bool Cut();
	//! In one place, so that it is counted
	void WriteError(uint32_t number, uint8_t severity, const string &text);
	//! Room for that many bytes of rows. `refusable`: OutOfMemoryException when DuckDB has none
	void Reserve(BufferManager &buffers, idx_t size, bool refusable);
	//! Sends what is ready once there is enough of it
	virtual void Flush() = 0;
	//! Rows are encoded in pieces of about this size
	virtual idx_t PieceSize() const = 0;
	//! The client asked to stop, or is gone
	virtual bool CancelledByClient() = 0;
	//! The client is gone
	virtual bool Over() = 0;
	//! The last token: the client may send its next request after it
	virtual void Finish(uint16_t status, uint16_t command, uint64_t rows, TdsDone token) = 0;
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
	enum class Kind : uint8_t { BATCH, CALLS, TRANSACTION, REFUSED, NOTHING };

	Kind kind = Kind::REFUSED;
	//! The batch, or why the request is refused
	string text;
	//! The number of the refusal's error
	uint32_t error = 50000;
	vector<TdsCall> calls;
	//! Counts the text and the values of the calls
	TdsCharge charge;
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
	void Run(TdsRequest &request, bool utf8_p, TdsAnswer &answer);
	//! From any thread: stops the running query of this worker and no other
	void Interrupt();
	//! The same, and nobody waits for the answer of its request
	void Cancel();
	//! From any thread: the client closed the MARS session and waits for no answer
	void Abandon();

private:
	friend class TdsSession;
	struct Done {
		uint16_t status = 0;
		uint16_t command = 0;
		uint64_t rows = 0;
		TdsDone token = TdsDone::BATCH;
	};
	class Place;
	class Running;
	class CallScope;
	class WholeText;
	class Entered;
	class Exclusive;

	//! Everything but the last token
	Done RunInSession(TdsRequest &request, TdsAnswer &answer);
	Done Dispatch(TdsRequest &request, TdsAnswer &answer);
	//! Waits for a place in the platform's queue. False after a cancel; an exception when the platform refuses
	bool Admit(TdsAnswer &answer);
	//! The request that has a place or waits for one
	shared_ptr<TdsRequestTicket> Queued();
	//! Gives the place back
	void Leave(const shared_ptr<TdsRequestTicket> &ticket);
	//! The error of an answer that was cut short, once
	void TellCut(TdsAnswer &answer);
	//! Runs a part of the request. An exception becomes an error of the answer, and its number is the result
	uint32_t Try(TdsAnswer &answer, const std::function<void()> &run);
	void CheckDoomed(const TdsDuckConnection &duck) const;
	//! An error when the platform refused the statement that failed
	void CheckRefused(const TdsDuckConnection &duck, const QueryResult &result, TdsRequestTicket &ticket) const;
	void Reset(bool keep_transaction, TdsAnswer &answer);
	//! Every statement of the text with an answer of its own; the last one's DONE is the result
	Done Statements(const string &text, const vector<parser::TsqlVariable> &variables, const TdsValues &values,
	                TdsDone token, TdsAnswer &answer);
	Done Statement(unique_ptr<SQLStatement> statement, const TdsWritten &written, const TdsValues &values,
	               TdsAnswer &answer);
	using submit_t = std::function<unique_ptr<QueryResult>(Connection &)>;
	//! `works`: TdsWritten::Works
	Done Execute(Place &place, StatementType type, bool begins_implicitly, bool works, const submit_t &submit,
	             TdsAnswer &answer);
	Done Rows(Place &place, Running &query, TdsPlatformRun &run, unique_ptr<QueryResult> result, StatementType type,
	          TdsAnswer &answer);

	Done Calls(const vector<TdsCall> &calls, TdsAnswer &answer);
	//! A reset among the calls from `next` on, which did not run
	void OwedReset(const vector<TdsCall> &calls, idx_t next, TdsAnswer &answer);
	//! Its results, the return status and the handle; the call's own DONE is the result
	Done Call(const TdsCall &call, TdsAnswer &answer);
	//! The return status is the result
	uint32_t Procedure(const TdsCall &call, optional<int32_t> &handle, vector<Value> &outputs, TdsAnswer &answer);
	uint32_t PrepareCall(const TdsCall &call, optional<int32_t> &handle, TdsAnswer &answer);
	void CallByName(const TdsCall &call, TdsAnswer &answer);
	//! One that answers by its OUTPUT parameters: a value for each argument of the call
	vector<Value> CallForOutput(const TdsCall &call, TdsAnswer &answer);
	//! The call behind EXEC of a system procedure
	TdsCall CallOf(CallStatement &statement, const TdsValues &values, TdsAnswer &answer);
	void ExecuteText(const string &text, const vector<parser::TsqlVariable> &variables, const TdsValues &values,
	                 TdsAnswer &answer);
	//! Sets the handle once the text is prepared. Without values it only describes the result
	void ExecutePrepared(int32_t handle, const shared_ptr<const TdsPrepared> &prepared,
	                     optional_ptr<const TdsValues> values, optional<int32_t> &ready, TdsAnswer &answer);
	TdsPlan &Plan(TdsDuckConnection &duck, int32_t handle, const shared_ptr<const TdsPrepared> &prepared);
	//! The columns of a statement, none when it returns no rows
	void Columns(TdsDuckConnection &duck, unique_ptr<SQLStatement> statement, vector<LogicalType> &types,
	             vector<string> &names);
	Done FormatOnly(TdsDuckConnection &duck, unique_ptr<SQLStatement> statement, TdsAnswer &answer);
	void DescribeResult(const string &text, const vector<parser::TsqlVariable> &variables, TdsAnswer &answer);
	void DescribeParameters(const string &text, const vector<parser::TsqlVariable> &variables, TdsAnswer &answer);

	Done Transaction(parser::TsqlTransactionStatement &statement, TdsAnswer &answer);
	Done Transaction(const TdsTransactionRequest &request, TdsAnswer &answer);
	//! What a request must not leave behind
	Done EndRequest(Done done, TdsAnswer &answer);

	//! `written`: the client's statement. Without one the door or the client's library asks for it
	void Begin(TdsDuckConnection &duck, const string &name, idx_t levels, TdsAnswer &answer,
	           optional_ptr<const SQLStatement> written = nullptr);
	void Commit(TdsDuckConnection &duck, TdsAnswer &answer, optional_ptr<const SQLStatement> written = nullptr);
	void Rollback(TdsDuckConnection &duck, const string &name, TdsAnswer &answer,
	              optional_ptr<const SQLStatement> written = nullptr);
	//! DuckDB's transaction is gone: tells the client's library
	void Ended(TdsDuckConnection &duck, uint8_t change, TdsAnswer &answer);
	//! A call has failed: the ATOMIC text around it ends
	void FailAtomic();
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

	//! Of the running request
	bool utf8 = false;
	StatementType statement_type = StatementType::INVALID_STATEMENT;
	idx_t call_depth = 0;
	//! Of the innermost call
	optional_ptr<CallScope> scope;
	//! Of the innermost ATOMIC text
	optional_ptr<WholeText> whole_text;
	//! No other request runs until this one ends
	bool exclusive = false;

	//! In a request. Guarded by the session's lock
	bool active = false;
	atomic<bool> abandoned {false};

	//! Guards the pointer, not the connection
	mutex lock;
	optional_ptr<Connection> running;
	//! Asked for a place, and did not give it back
	shared_ptr<TdsRequestTicket> queued;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
