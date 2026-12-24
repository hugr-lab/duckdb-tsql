#include "tds_session.hpp"

#include "tds_login.hpp"
#include "tds_worker.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include <chrono>

namespace duckdb {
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
	auto state = TdsConnectionState::Get(context);
	if (state && state->spid != 0) {
		return state->spid;
	}
	const idx_t largest = 32767;
	auto id = context.GetConnectionId() % largest;
	return UnsafeNumericCast<uint16_t>(id == 0 ? largest : id);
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

bool TdsDuckConnection::Doomed() const {
	auto &transaction = Context().transaction;
	return InTransaction() && transaction.HasActiveTransaction() &&
	       ValidChecker::IsInvalidated(transaction.ActiveTransaction());
}

string TdsDuckConnection::Database() const {
	string name;
	auto &context = Context();
	try {
		context.RunFunctionInTransaction(
		    [&] { name = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName(); }, false);
	} catch (std::exception &) {
		// detached meanwhile: the statements that follow say so
	}
	return name;
}

TdsEnvironment::TdsEnvironment(ClientContext &context)
    : config(context.config), paths(context.client_data->catalog_search_path->GetSetPaths()) {
}

void TdsEnvironment::Apply(ClientContext &context) const {
	context.config = config;
	context.client_data->catalog_search_path->Set(paths, CatalogSetPathType::SET_DIRECTLY);
}

//===--------------------------------------------------------------------===//
// Session
//===--------------------------------------------------------------------===//

TdsSession::TdsSession(shared_ptr<TdsReferences> references_p) : references(std::move(references_p)) {
}

TdsSession::~TdsSession() = default;

unique_ptr<TdsDuckConnection> TdsSession::Connect(uint16_t spid) const {
	auto instance = references->Lock();
	if (!instance) {
		throw TdsDisconnect("the database is closed");
	}
	return make_uniq<TdsDuckConnection>(references, *instance, login, spid);
}

unique_ptr<TdsDuckConnection> TdsSession::ConnectBeside() {
	auto result = Connect(Spid());
	result->Context().client_data->temporary_objects = shared->Context().client_data->temporary_objects;
	return result;
}

bool TdsSession::SignIn(const string &login_p, const string &password) {
	login = login_p;
	shared = Connect(0);
	return CheckTsqlLogin(shared->Context(), login, password);
}

string TdsSession::Database() {
	return shared->Database();
}

uint16_t TdsSession::Spid() {
	return TsqlSpid(shared->Context());
}

bool TdsSession::OpenDatabase(const string &database) {
	login_database = database;
	if (!database.empty()) {
		auto result = shared->connection->Query("USE " + SQLIdentifier::ToString(database));
		if (result->HasError() || !StringUtil::CIEquals(Database(), database)) {
			// most clients name master when they were given no database
			if (!StringUtil::CIEquals(database, "master")) {
				return false;
			}
			login_database.clear();
		}
	}
	login_environment = make_uniq<TdsEnvironment>(shared->Context());
	return true;
}

void TdsSession::Renew() {
	{
		lock_guard<mutex> guard(lock);
		for (auto &worker : workers) {
			worker.get().own.reset();
		}
	}
	// a client keeps its @@SPID
	auto spid = Spid();
	shared.reset();
	drop_after_rollback = false;
	shared = Connect(spid);
	if (!OpenDatabase(login_database)) {
		throw TdsDisconnect("the login's database is gone");
	}
}

void TdsSession::DropTemporary() {
	auto &connection = *shared->connection;
	auto names = connection.Query("SELECT 'VIEW ', view_name FROM duckdb_views() WHERE temporary AND NOT internal "
	                              "UNION ALL SELECT 'TABLE ', table_name FROM duckdb_tables() WHERE temporary");
	names->ThrowIfError();
	while (auto chunk = names->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t i = 0; i < chunk->size(); i++) {
			auto name = SQLIdentifier::ToString(chunk->GetValue(1, i).ToString());
			connection.Query("DROP " + chunk->GetValue(0, i).ToString() + "temp.main." + name)->ThrowIfError();
		}
	}
}

void TdsSession::Close() {
	shared.reset();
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

bool TdsSession::Enter(bool exclusive_p, const stop_t &stop) {
	std::unique_lock<mutex> guard(lock);
	if (!Wait(guard, stop, [&] { return !exclusive && (!exclusive_p || running == 0); })) {
		return false;
	}
	exclusive = exclusive_p;
	running++;
	return true;
}

void TdsSession::EndExclusive() {
	lock_guard<mutex> guard(lock);
	exclusive = false;
	changed.notify_all();
}

void TdsSession::Leave() {
	lock_guard<mutex> guard(lock);
	running--;
	exclusive = false;
	changed.notify_all();
}

bool TdsSession::TryExclusive() {
	lock_guard<mutex> guard(lock);
	if (running > 1) {
		return false;
	}
	exclusive = true;
	return true;
}

bool TdsSession::TakeTurn(const stop_t &stop) {
	std::unique_lock<mutex> guard(lock);
	if (!Wait(guard, stop, [&] { return !turn_taken; })) {
		return false;
	}
	turn_taken = true;
	return true;
}

void TdsSession::EndTurn() {
	lock_guard<mutex> guard(lock);
	turn_taken = false;
	changed.notify_all();
}

} // namespace door
} // namespace duckdb
