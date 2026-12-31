#pragma once

#include "tds_worker.hpp"

namespace duckdb {
namespace tsql {
namespace door {

constexpr uint16_t COMMAND_SELECT = 0xC1;
constexpr uint16_t COMMAND_CALL = 0xE0;
//! An empty batch, or one that failed
constexpr uint16_t COMMAND_NONE = 0xFD;

//! SET FMTONLY ON: statements do not run, only their columns are sent
constexpr const char *OPTION_FORMAT_ONLY = "fmtonly";

uint16_t CommandOf(StatementType type);
//! Whether the statement begins a transaction after SET IMPLICIT_TRANSACTIONS ON
bool BeginsImplicitly(const SQLStatement &statement);
//! The begin or the commit that ATOMIC puts around a text
bool IsOfText(const SQLStatement &statement);
//! EXEC of a procedure of the door itself
bool IsSystemCall(const CallStatement &statement);
//! An option the dialect recorded
bool OptionIsOn(ClientContext &context, const char *name);
//! Runs what may fail on a place in the text, and shows the place
void WithText(const string &text, const std::function<void()> &run);
//! The variables of a text for each of its statements, which pays only for those it names
class DeclaredVariables {
public:
	//! They have to outlive this
	explicit DeclaredVariables(const vector<parser::TsqlVariable> &variables_p) : variables(variables_p) {
	}

	//! Error 137 for a variable nobody declared
	void Check(const SQLStatement &statement);
	//! NULLs of the declared types in the place of the variables: what DuckDB says of the columns must not depend on
	//! the types it would guess for the parameters. An unknown variable stays and is added to `undeclared` each time
	void Describe(SQLStatement &statement, optional_ptr<vector<string>> undeclared = nullptr);

private:
	const vector<parser::TsqlVariable> &variables;
	//! Read when they are first needed
	identifier_set_t names;
	parser::TsqlArguments nulls;
};
//! DuckDB refuses values that its statement does not use
TdsValues UsedValues(const identifier_map_t<idx_t> &parameters, const TdsValues &values);

//! The DuckDB connection of one statement. Within the transaction of a MARS client it is shared, so there it is ours
//! only until Release
class TdsWorker::Place {
public:
	//! Without a connection when the request is over: cancelled, or its transaction is lost
	Place(
	    TdsWorker &worker, TdsAnswer &answer, const std::function<bool()> &interrupts = [] { return false; })
	    : session(worker.session) {
		if (!worker.mars) {
			duck = session.shared.get();
		} else if (worker.descriptor == 0) {
			duck = &worker.Own();
		} else {
			has_turn = session.TakeTurn(worker, interrupts, [&] { return answer.Cancelled(); });
			if (has_turn && !worker.LostTransaction()) {
				duck = session.shared.get();
			}
		}
		if (duck) {
			LimitDepth(duck->Context());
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
		CheckGrammar(*connection.context);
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

} // namespace door
} // namespace tsql
} // namespace duckdb
