#include "tds_door.hpp"

#include "tds_certificate.hpp"
#include "tds_connection.hpp"
#include "tds_login.hpp"
#include "tds_thread.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <list>
#include <thread>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

const char *const MAX_CONNECTIONS_SETTING = "tsql_max_connections";
const char *const LOGIN_TIMEOUT_SETTING = "tsql_login_timeout";
const char *const LOGIN_GRACE_SETTING = "tsql_login_grace";
const char *const MAX_LOGINS_SETTING = "tsql_max_logins";
const char *const ADDRESS_LOGINS_SETTING = "tsql_max_logins_per_address";
const char *const TOKEN_TIMEOUT_SETTING = "tsql_token_timeout";
const char *const TOKEN_WAITS_SETTING = "tsql_max_token_waits";
const char *const ANSWER_PIECE_SETTING = "tsql_answer_piece_size";
const char *const SEND_BUFFER_SETTING = "tsql_send_buffer_size";
const char *const CERTIFICATE_REFRESH_SETTING = "tsql_certificate_refresh";
const char *const MAX_REQUEST_SETTING = "tsql_max_request_size";
//! How soon it looks again whether there is a place for a client to sign in
constexpr idx_t BUSY_MILLISECONDS = 5;
//! How often a door looks whether it should stop
constexpr idx_t ACCEPT_MILLISECONDS = 200;

//===--------------------------------------------------------------------===//
// Door
//===--------------------------------------------------------------------===//

//! One listening address. Its threads own it, so it outlives the database when that closes on one of them
class TdsDoor : public enable_shared_from_this<TdsDoor> {
public:
	TdsDoor(shared_ptr<TdsReferences> references, shared_ptr<TdsCertificate> certificate,
	        shared_ptr<TdsPlatform> platform, const string &host, uint16_t port, idx_t max_connections_p,
	        idx_t max_logins_p, idx_t max_logins_per_address_p, idx_t login_timeout, idx_t login_grace_p,
	        idx_t token_timeout, idx_t max_token_waits, const TdsSizes &sizes, idx_t cores)
	    : services(std::move(references), std::move(certificate), cores), listener(make_uniq<TdsListener>(host, port)),
	      port(listener->Port()), max_connections(max_connections_p), max_logins(max_logins_p),
	      max_logins_per_address(max_logins_per_address_p), login_grace(std::chrono::seconds(login_grace_p)) {
		services.login_timeout = login_timeout;
		services.token_timeout = token_timeout;
		services.max_without_token = max_token_waits > 0 ? max_token_waits : MaxValue<idx_t>(max_connections / 2, 1);
		services.sizes = sizes;
		services.platform = std::move(platform);
	}

	//! Set before Start. The paths are empty with a secret
	void Describe(const string &address, const string &certificate_path, const string &key_path) {
		services.meters->address = address;
		services.meters->certificate_path = certificate_path;
		services.meters->key_path = key_path;
	}
	//! Set before Start: where the certificate came from, to look there again
	void Follow(TdsCertificateFollower::source_t source, const TdsPemPair &served, std::chrono::seconds interval) {
		// the door joins the thread, so it outlives what this holds
		auto report = [this](TdsPairFault fault) {
			services.Log(services.meters->address,
			             string("the renewed certificate is not taken, the old one stays: ") + TdsFaultWord(fault));
		};
		follower = make_uniq<TdsCertificateFollower>(services.certificate, std::move(source), std::move(report), served,
		                                             interval);
	}
	const TdsDoorMeters &Meters() const {
		return *services.meters;
	}

public:
	uint16_t Port() const {
		return port;
	}

	//! An exception when the platform does not want it
	void Start() {
		if (services.platform) {
			try {
				AskDoorStarts(*services.platform, services.meters);
			} catch (std::exception &) {
				End();
				throw;
			}
			platform_knows = true;
		}
		services.meters->open = true;
		auto self = shared_from_this();
		try {
			if (follower) {
				follower->Start();
			}
			std::thread([self] {
				MarkDoorThread();
				self->Listen();
			}).detach();
		} catch (std::exception &) {
			End();
			throw IOException("tsql_serve: the system has no thread for the door");
		}
	}

	//! Cancels what runs and waits for every thread, unless the caller is one of them
	void Stop() {
		stopping = true;
		if (IsDoorThread()) {
			return;
		}
		std::unique_lock<mutex> guard(lock);
		stopped.wait(guard, [&] { return finished; });
	}

	bool Finished() {
		lock_guard<mutex> guard(lock);
		return finished;
	}

	void Describe(vector<TdsClientInfo> &out) {
		lock_guard<mutex> guard(clients_lock);
		for (auto &client : clients) {
			client->connection->Describe(out);
		}
	}

private:
	struct Client {
		unique_ptr<TdsConnection> connection;
		TdsThread thread;
		atomic<bool> left {false};
	};

	void Listen() {
		while (!stopping) {
			// a client's connection keeps the database open: without this it would never close
			if (!clients.empty() && services.references->OnlyOurs()) {
				break;
			}
			RemoveLeft();
			CheckPlatform();
			try {
				const bool no_place = services.before_login >= max_logins;
				const bool is_full = clients.size() >= max_connections && services.before_login > 0;
				if ((no_place || is_full) && !(listener->HasNext() && MakeRoom())) {
					// the next ones wait in the listener's queue: a pool that opens again is no attack, and who signs
					// in may yet fail
					if (listener->HasNext()) {
						EndSlowestLogin();
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(BUSY_MILLISECONDS));
					continue;
				}
				if (auto socket = listener->Accept(ACCEPT_MILLISECONDS)) {
					Admit(std::move(socket));
				}
			} catch (std::exception &) {
				// this client is lost, the next one may do better
			}
		}
		listener.reset();
		for (auto &client : clients) {
			client->connection->Kill();
		}
		for (auto &client : clients) {
			client->thread.Join();
		}
		{
			lock_guard<mutex> guard(clients_lock);
			clients.clear();
		}
		End();
		lock_guard<mutex> guard(lock);
		finished = true;
		stopped.notify_all();
	}

	//! Nobody is connected any more
	void End() {
		if (follower) {
			follower->Stop();
		}
		services.password_checks.Stop();
		services.certificate->Close();
		services.meters->open = false;
		if (platform_knows) {
			TellDoorStopped(*services.platform, services.meters);
		}
	}

	void CheckPlatform() {
		auto now = std::chrono::steady_clock::now();
		if (!services.platform || now - platform_checked < std::chrono::milliseconds(ACCEPT_MILLISECONDS)) {
			return;
		}
		platform_checked = now;
		for (auto &client : clients) {
			client->connection->CheckPlatform();
		}
	}

	void RemoveLeft() {
		for (auto entry = clients.begin(); entry != clients.end();) {
			if ((*entry)->left) {
				(*entry)->thread.Join();
				lock_guard<mutex> guard(clients_lock);
				entry = clients.erase(entry);
			} else {
				++entry;
			}
		}
	}

	//! Sends away the one that has said nothing for the longest time, of this address if there is one. A client begins
	//! at once, so one that has just come is left alone. False when there is none
	bool MakeRoom(const string &address = string()) {
		auto moment = std::chrono::steady_clock::now() - std::chrono::milliseconds(ACCEPT_MILLISECONDS);
		// in the order they came
		for (auto entry = clients.begin(); entry != clients.end(); ++entry) {
			auto &client = **entry;
			if (client.left || !client.connection->SilentSince(moment) ||
			    (!address.empty() && client.connection->Address() != address)) {
				continue;
			}
			client.connection->Kill();
			// it only waits for a byte, so this is quick; its place is free then
			client.thread.Join();
			const auto who = client.connection->Address();
			{
				lock_guard<mutex> guard(clients_lock);
				clients.erase(entry);
			}
			services.Log(who, "sent nothing and made room for another client");
			return true;
		}
		return false;
	}

	//! When nobody is silent: the oldest of those that have had time to sign in and that the door waits for. One at a
	//! time, and without waiting for its thread, which may just have gone on to the platform
	void EndSlowestLogin() {
		if (login_grace.count() == 0) {
			return;
		}
		optional_ptr<TdsConnection> slowest;
		// in the order they came: of two that came together the first
		auto longest = login_grace.count() - 1;
		for (auto &client : clients) {
			auto &connection = *client->connection;
			if (connection.GaveUpLogin() && !client->left) {
				return;
			}
			const auto time = connection.MillisecondsInTheWay();
			if (time > longest) {
				longest = time;
				slowest = connection;
			}
		}
		if (slowest) {
			slowest->GiveUpLogin();
			services.Log(slowest->Address(), "took long to sign in and made room for another client");
		}
	}

	//! Whether one more client of the address may sign in
	bool HasShare(const string &address) {
		idx_t count = 0;
		for (auto &client : clients) {
			auto &connection = *client->connection;
			count += !client->left && !connection.SignedIn() && connection.Address() == address;
		}
		return count < max_logins_per_address;
	}

	void Admit(unique_ptr<TdsSocket> socket) {
		// somebody may have left while the door waited for this one
		RemoveLeft();
		if (clients.size() >= max_connections && !MakeRoom()) {
			return;
		}
		auto client = make_uniq<Client>();
		client->connection = make_uniq<TdsConnection>(services, std::move(socket));
		auto &address = client->connection->Address();
		if (max_logins_per_address > 0 && !HasShare(address) && !MakeRoom(address)) {
			services.Log(address, "too many clients of this address sign in at once");
			return;
		}
		auto &entry = *client;
		services.before_login++;
		try {
			client->thread = TdsThread([&entry] {
				MarkDoorThread();
				entry.connection->Serve();
				entry.left = true;
			});
		} catch (std::system_error &) {
			services.before_login--;
			return;
		}
		lock_guard<mutex> guard(clients_lock);
		clients.push_back(std::move(client));
	}

private:
	TdsDoorServices services;
	unique_ptr<TdsListener> listener;
	//! Null when nobody has to look for a renewed certificate, or a platform does
	unique_ptr<TdsCertificateFollower> follower;
	//! It let the door start, and has to hear of its end
	bool platform_knows = false;
	const uint16_t port;
	const idx_t max_connections;
	//! How many may be before their login
	const idx_t max_logins;
	//! 0: as many as there are places
	const idx_t max_logins_per_address;
	//! How long a client that signs in may keep others waiting once all places are taken. 0: until its time is up
	const std::chrono::milliseconds login_grace;
	//! For the listening thread to change the list and for others to read it
	mutex clients_lock;
	//! Changed by the listening thread alone
	std::list<unique_ptr<Client>> clients;
	std::chrono::steady_clock::time_point platform_checked;
	atomic<bool> stopping {false};

	mutex lock;
	std::condition_variable stopped;
	bool finished = false;
};

//===--------------------------------------------------------------------===//
// The doors of an instance, and of the process
//===--------------------------------------------------------------------===//

//! Doors still listening when the process exits: their threads must not outlive what they use
struct ProcessDoors {
	mutex lock;
	vector<weak_ptr<TdsDoor>> doors;

	static ProcessDoors &Get() {
		// never destroyed: the exit handler reads it
		static auto *doors = new ProcessDoors();
		return *doors;
	}

	void Add(const shared_ptr<TdsDoor> &door) {
		lock_guard<mutex> guard(lock);
		doors.erase(
		    std::remove_if(doors.begin(), doors.end(), [](const weak_ptr<TdsDoor> &entry) { return entry.expired(); }),
		    doors.end());
		doors.push_back(door);
#ifndef _WIN32
		// after OpenSSL's own handler, so this one runs before it. On Windows the other threads are gone by then
		static const int REGISTERED = [] {
			// DuckDB keeps its grammar in a static object, made when it is first needed: now, not by a request of the
			// door, or it would be destroyed before the door stops
			ParserOptions::Builtin();
			return std::atexit([] { Get().StopAll(); });
		}();
		(void)REGISTERED;
#endif
	}

	void StopAll() {
		vector<weak_ptr<TdsDoor>> all;
		{
			lock_guard<mutex> guard(lock);
			all.swap(doors);
		}
		for (auto &entry : all) {
			if (auto door = entry.lock()) {
				door->Stop();
			}
		}
	}
};

//! Destroyed with the database, which stops its doors
class InstanceDoors : public ObjectCacheEntry {
public:
	~InstanceDoors() override {
		for (auto &entry : doors) {
			entry.second->Stop();
		}
	}

	static string ObjectType() {
		return "tsql_doors";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

	static shared_ptr<InstanceDoors> Get(ClientContext &context) {
		return ObjectCache::GetObjectCache(context).GetOrCreate<InstanceDoors>(ObjectType());
	}

	mutex lock;
	//! Shared: to one door the connections of another would look like somebody else's
	shared_ptr<TdsReferences> references;
	//! By address, as tsql_serve returned it
	unordered_map<string, shared_ptr<TdsDoor>> doors;
};

//===--------------------------------------------------------------------===//
// tsql_serve and tsql_stop
//===--------------------------------------------------------------------===//

struct DoorAddress {
	//! Without the brackets of an IPv6 address
	string host;
	uint16_t port = 0;

	static DoorAddress Parse(const string &uri) {
		const string scheme = "tds://";
		if (!StringUtil::StartsWith(StringUtil::Lower(uri), scheme)) {
			throw InvalidInputException("the address must be tds://<host>:<port>, not \"%s\"", uri);
		}
		auto rest = uri.substr(scheme.size());
		auto colon = rest.rfind(':');
		DoorAddress address;
		if (colon != string::npos) {
			address.host = rest.substr(0, colon);
			uint32_t port = 0;
			auto digits = rest.substr(colon + 1);
			bool valid = !digits.empty() && digits.size() <= 5;
			for (auto digit : digits) {
				valid = valid && StringUtil::CharacterIsDigit(digit);
			}
			if (valid) {
				port = UnsafeNumericCast<uint32_t>(std::stoul(digits));
			}
			bool brackets = address.host.size() > 2 && address.host.front() == '[' && address.host.back() == ']';
			if (brackets) {
				address.host = address.host.substr(1, address.host.size() - 2);
			}
			valid = valid && port <= NumericLimits<uint16_t>::Maximum() && !address.host.empty() &&
			        (brackets || address.host.find(':') == string::npos);
			if (valid) {
				address.port = UnsafeNumericCast<uint16_t>(port);
				return address;
			}
		}
		throw InvalidInputException("the address must be tds://<host>:<port>, not \"%s\"", uri);
	}

	string ToString() const {
		auto name = StringUtil::Lower(host);
		return "tds://" + (name.find(':') == string::npos ? name : "[" + name + "]") + ":" + to_string(port);
	}
};

struct DoorFunctionData : public TableFunctionData {
	DoorAddress address;
	string certificate;
	string key;
	//! In the place of both
	string secret;
};

struct DoorFunctionState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> DoorFunctionInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DoorFunctionState>();
}

//! Of the machine itself: such a file is cheap to look at again
bool IsLocalPath(const string &path) {
	return path.find("://") == string::npos || StringUtil::StartsWith(path, "file://");
}

//! What the path means now, whatever directory the process goes to
string FixedPath(ClientContext &context, const string &path) {
	if (StringUtil::StartsWith(path, "file:")) {
		return path;
	}
	auto &files = FileSystem::GetFileSystem(context);
	auto expanded = files.ExpandPath(path);
	return files.IsPathAbsolute(expanded) ? expanded : files.JoinPath(FileSystem::GetWorkingDirectory(), expanded);
}

void CheckOutsideDoor(ClientContext &context, const char *function) {
	// a door that waits for its own request to end would wait for ever
	if (TdsConnectionState::Get(context) || TdsInnerConnection::Is(context)) {
		throw PermissionException("%s cannot be called through a door", function);
	}
}

string TextParameter(TableFunctionBindInput &input, const char *name) {
	auto entry = input.named_parameters.find(name);
	return entry == input.named_parameters.end() || entry->second.IsNull() ? string() : entry->second.ToString();
}

unique_ptr<DoorFunctionData> BindAddress(TableFunctionBindInput &input, vector<LogicalType> &types,
                                         vector<Identifier> &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("the address must be tds://<host>:<port>, not NULL");
	}
	auto data = make_uniq<DoorFunctionData>();
	data->address = DoorAddress::Parse(input.inputs[0].ToString());
	types.push_back(LogicalType::VARCHAR);
	names.emplace_back("address");
	return data;
}

unique_ptr<FunctionData> ServeBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	CheckOutsideDoor(context, "tsql_serve");
	// the zone of the door's connections is its setting. Without it every cast to a datetimeoffset loads it by itself
	ExtensionHelper::TryAutoLoadExtension(context, "icu");
	auto data = BindAddress(input, types, names);
	data->certificate = TextParameter(input, "cert");
	data->key = TextParameter(input, "key");
	data->secret = TextParameter(input, "secret");
	if (!data->secret.empty()) {
		if (!data->certificate.empty() || !data->key.empty()) {
			throw BinderException("tsql_serve: give either cert and key, or secret");
		}
		return std::move(data);
	}
	for (auto name : {"cert", "key"}) {
		if (TextParameter(input, name).empty()) {
			throw BinderException("tsql_serve: %s is missing. A door always encrypts", name);
		}
	}
	return std::move(data);
}

unique_ptr<FunctionData> StopBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                  vector<Identifier> &names) {
	CheckOutsideDoor(context, "tsql_stop");
	return BindAddress(input, types, names);
}

idx_t DoorSetting(ClientContext &context, const char *name) {
	Value value;
	if (!DBConfig::GetConfig(context).TryGetCurrentSetting(name, value) || value.IsNull()) {
		throw InternalException("tsql: no setting %s", name);
	}
	return value.GetValue<uint64_t>();
}

idx_t DoorSize(ClientContext &context, const char *name) {
	Value value;
	if (!DBConfig::GetConfig(context).TryGetCurrentSetting(name, value) || value.IsNull()) {
		throw InternalException("tsql: no setting %s", name);
	}
	return DBConfig::ParseMemoryLimitOrMaximum(StringValue::Get(value));
}

//! Where to look for a renewed pair. Nowhere when a file is not on this machine
TdsCertificateFollower::source_t CertificateSource(ClientContext &context, const DoorFunctionData &data,
                                                   const shared_ptr<TdsReferences> &references) {
	if (!data.secret.empty()) {
		auto name = data.secret;
		return [name, references](TdsPemPair &pair) {
			bool open = references->WithDatabase([&](DatabaseInstance &instance) {
				CatalogTransaction committed(instance, SYSTEM_TRANSACTION_TIMESTAMP, VisibilityBound::AllCommitted());
				ReadCertificateSecret(instance, committed, name, pair);
			});
			if (!open) {
				throw IOException("the database is closed");
			}
		};
	}
	if (!IsLocalPath(data.certificate) || !IsLocalPath(data.key)) {
		return nullptr;
	}
	auto certificate = FixedPath(context, data.certificate);
	auto key = FixedPath(context, data.key);
	// past enable_external_access: these are the files that tsql_serve was allowed to read
	shared_ptr<FileSystem> files = FileSystem::CreateLocal();
	return [certificate, key, files](TdsPemPair &pair) {
		pair.certificate = ReadPemFile(*files, certificate);
		pair.key = ReadPemFile(*files, key);
	};
}

void ServeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DoorFunctionState>();
	if (state.done) {
		return;
	}
	state.done = true;
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("tsql_serve: listening is disabled by enable_external_access");
	}
	auto &data = input.bind_data->Cast<DoorFunctionData>();
	auto &instance = DatabaseInstance::GetDatabase(context);
	TdsPemPair pair;
	if (data.secret.empty()) {
		// through DuckDB's file system, so its limits on access hold
		auto &files = FileSystem::GetFileSystem(context);
		pair.certificate = ReadPemFile(files, data.certificate);
		pair.key = ReadPemFile(files, data.key);
	} else {
		ReadCertificateSecret(instance, CatalogTransaction::GetSystemCatalogTransaction(context), data.secret, pair);
	}
	auto fault = TdsPairFault::NONE;
	auto tls = TdsTlsContext::Make(pair.certificate, pair.key, fault);
	if (!tls) {
		throw InvalidInputException("tsql_serve: %s", TdsFaultText(fault));
	}
	auto platform = FindTdsPlatform(instance);
	if (!platform) {
		LoadTsqlLogins(context);
	}
	// a secret is the door's own to follow
	const bool followed = platform && AskFollowsCertificates(*platform) && data.secret.empty();
	auto doors = InstanceDoors::Get(context);
	lock_guard<mutex> guard(doors->lock);
	auto address = data.address;
	auto existing = doors->doors.find(address.ToString());
	if (existing != doors->doors.end() && !existing->second->Finished()) {
		throw InvalidInputException("tsql_serve: a door already listens on %s", address.ToString());
	}
	if (!doors->references) {
		doors->references = make_shared_ptr<TdsReferences>(instance);
	}
	TdsSizes sizes;
	sizes.answer_piece = DoorSize(context, ANSWER_PIECE_SETTING);
	sizes.send_buffer = DoorSize(context, SEND_BUFFER_SETTING);
	sizes.max_request = DoorSize(context, MAX_REQUEST_SETTING);
	auto door = make_shared_ptr<TdsDoor>(
	    doors->references, make_shared_ptr<TdsCertificate>(std::move(tls)), std::move(platform), address.host,
	    address.port, DoorSetting(context, MAX_CONNECTIONS_SETTING), DoorSetting(context, MAX_LOGINS_SETTING),
	    DoorSetting(context, ADDRESS_LOGINS_SETTING), DoorSetting(context, LOGIN_TIMEOUT_SETTING),
	    DoorSetting(context, LOGIN_GRACE_SETTING), DoorSetting(context, TOKEN_TIMEOUT_SETTING),
	    DoorSetting(context, TOKEN_WAITS_SETTING), sizes,
	    DBConfig::GetSystemMaxThreads(FileSystem::GetFileSystem(context)));
	address.port = door->Port();
	door->Describe(address.ToString(), data.certificate, data.key);
	const std::chrono::seconds interval(DoorSetting(context, CERTIFICATE_REFRESH_SETTING));
	if (!followed && interval.count() > 0) {
		if (auto source = CertificateSource(context, data, doors->references)) {
			door->Follow(std::move(source), pair, interval);
		}
	}
	door->Start();
	ProcessDoors::Get().Add(door);
	doors->doors[address.ToString()] = std::move(door);
	output.data[0].Append(Value(address.ToString()));
}

void StopFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DoorFunctionState>();
	if (state.done) {
		return;
	}
	state.done = true;
	auto address = input.bind_data->Cast<DoorFunctionData>().address.ToString();
	auto doors = InstanceDoors::Get(context);
	shared_ptr<TdsDoor> door;
	{
		lock_guard<mutex> guard(doors->lock);
		auto entry = doors->doors.find(address);
		if (entry == doors->doors.end()) {
			throw InvalidInputException("tsql_stop: no door listens on %s", address);
		}
		door = std::move(entry->second);
		doors->doors.erase(entry);
	}
	door->Stop();
	output.data[0].Append(Value(address));
}

//===--------------------------------------------------------------------===//
// tsql_connections
//===--------------------------------------------------------------------===//

struct ConnectionsState : public GlobalTableFunctionState {
	vector<TdsClientInfo> clients;
	idx_t next = 0;
};

unique_ptr<FunctionData> ConnectionsBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                         vector<Identifier> &names) {
	CheckOutsideDoor(context, "tsql_connections");
	const vector<std::pair<const char *, LogicalType>> columns = {
	    {"id", LogicalType::BIGINT},        {"spid", LogicalType::INTEGER},        {"login", LogicalType::VARCHAR},
	    {"database", LogicalType::VARCHAR}, {"client", LogicalType::VARCHAR},      {"address", LogicalType::VARCHAR},
	    {"state", LogicalType::VARCHAR},    {"started", LogicalType::TIMESTAMP_TZ}};
	for (auto &column : columns) {
		names.emplace_back(column.first);
		types.push_back(column.second);
	}
	return make_uniq<TableFunctionData>();
}

vector<shared_ptr<TdsDoor>> OpenDoors(ClientContext &context) {
	vector<shared_ptr<TdsDoor>> open;
	auto doors = InstanceDoors::Get(context);
	lock_guard<mutex> guard(doors->lock);
	for (auto &entry : doors->doors) {
		open.push_back(entry.second);
	}
	return open;
}

unique_ptr<GlobalTableFunctionState> ConnectionsInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<ConnectionsState>();
	for (auto &door : OpenDoors(context)) {
		door->Describe(state->clients);
	}
	std::sort(state->clients.begin(), state->clients.end(),
	          [](const TdsClientInfo &left, const TdsClientInfo &right) { return left.id < right.id; });
	return std::move(state);
}

void ConnectionsFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ConnectionsState>();
	for (idx_t row = 0; row < STANDARD_VECTOR_SIZE && state.next < state.clients.size(); row++) {
		auto &client = state.clients[state.next++];
		output.data[0].Append(Value::BIGINT(client.id));
		output.data[1].Append(Value::INTEGER(client.spid));
		output.data[2].Append(Value(client.login));
		output.data[3].Append(Value(client.database));
		output.data[4].Append(Value(client.application));
		output.data[5].Append(Value(client.address));
		output.data[6].Append(Value(client.running ? "running" : "idle"));
		output.data[7].Append(Value::TIMESTAMPTZ(client.started));
	}
}

//===--------------------------------------------------------------------===//
// tsql_doors
//===--------------------------------------------------------------------===//

struct DoorColumn {
	const char *name;
	uint64_t TdsDoorNumbers::*number;
};

//! After the address
constexpr DoorColumn DOOR_COLUMNS[] = {{"connections", &TdsDoorNumbers::connections},
                                       {"running", &TdsDoorNumbers::running},
                                       {"waiting", &TdsDoorNumbers::waiting},
                                       {"bytes_held", &TdsDoorNumbers::bytes_held},
                                       {"connections_total", &TdsDoorNumbers::connections_total},
                                       {"failed_logins", &TdsDoorNumbers::failed_logins},
                                       {"requests_complete", &TdsDoorNumbers::complete},
                                       {"requests_cancelled", &TdsDoorNumbers::cancelled},
                                       {"requests_yielded", &TdsDoorNumbers::yielded},
                                       {"requests_refused", &TdsDoorNumbers::refused},
                                       {"requests_failed", &TdsDoorNumbers::failed},
                                       {"out_of_memory", &TdsDoorNumbers::out_of_memory},
                                       {"rows_sent", &TdsDoorNumbers::rows},
                                       {"bytes_in", &TdsDoorNumbers::bytes_in},
                                       {"bytes_out", &TdsDoorNumbers::bytes_out}};

struct DoorsState : public GlobalTableFunctionState {
	vector<TdsDoorNumbers> doors;
	idx_t next = 0;
};

unique_ptr<FunctionData> DoorsBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	CheckOutsideDoor(context, "tsql_doors");
	names.emplace_back("address");
	types.push_back(LogicalType::VARCHAR);
	for (auto &column : DOOR_COLUMNS) {
		names.emplace_back(column.name);
		types.push_back(LogicalType::UBIGINT);
	}
	for (auto name : {"certificate_expires", "certificate_taken"}) {
		names.emplace_back(name);
		types.push_back(LogicalType::TIMESTAMP_TZ);
	}
	names.emplace_back("certificate_error");
	types.push_back(LogicalType::VARCHAR);
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> DoorsInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<DoorsState>();
	for (auto &door : OpenDoors(context)) {
		auto numbers = door->Meters().Read();
		if (numbers.open) {
			state->doors.push_back(std::move(numbers));
		}
	}
	std::sort(state->doors.begin(), state->doors.end(),
	          [](const TdsDoorNumbers &left, const TdsDoorNumbers &right) { return left.address < right.address; });
	return std::move(state);
}

void DoorsFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DoorsState>();
	for (idx_t row = 0; row < STANDARD_VECTOR_SIZE && state.next < state.doors.size(); row++) {
		auto &door = state.doors[state.next++];
		idx_t at = 0;
		output.data[at++].Append(Value(door.address));
		for (auto &column : DOOR_COLUMNS) {
			output.data[at++].Append(Value::UBIGINT(door.*column.number));
		}
		output.data[at++].Append(Value::TIMESTAMPTZ(timestamp_tz_t(door.certificate_expires)));
		output.data[at++].Append(Value::TIMESTAMPTZ(timestamp_tz_t(door.certificate_taken)));
		output.data[at++].Append(Value(door.certificate_error));
	}
}

//===--------------------------------------------------------------------===//
// Settings
//===--------------------------------------------------------------------===//

void CheckDoorScope(SetScope scope) {
	if (scope == SetScope::SESSION || scope == SetScope::LOCAL) {
		throw InvalidInputException("the settings of a door are global: use SET GLOBAL");
	}
}

//! OpenSSL counts what it encrypts at once in an int
void CheckDoorSize(ClientContext &, SetScope scope, Value &value) {
	CheckDoorScope(scope);
	auto size = value.IsNull() ? 0 : DBConfig::ParseMemoryLimitOrMaximum(StringValue::Get(value));
	if (size == 0 || size > NumericLimits<int32_t>::Maximum()) {
		throw InvalidInputException("the setting must be a size like '1MB', under 2 GiB");
	}
}

void CheckDoorSetting(ClientContext &, SetScope scope, Value &value) {
	CheckDoorScope(scope);
	if (value.IsNull() || value.GetValue<uint64_t>() == 0 || value.GetValue<uint64_t>() > 1000000) {
		throw InvalidInputException("the setting must be between 1 and 1000000");
	}
}

//! 0 switches it off
void CheckOptionalSetting(ClientContext &, SetScope scope, Value &value) {
	CheckDoorScope(scope);
	if (value.IsNull() || value.GetValue<uint64_t>() > 1000000) {
		throw InvalidInputException("the setting must be between 0 and 1000000");
	}
}

} // namespace

void RegisterTsqlDoor(ExtensionLoader &loader) {
	RegisterTsqlLoginSecret(loader);
	RegisterTsqlCertificateSecret(loader);

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(MAX_CONNECTIONS_SETTING,
	                          "Clients a TDS door serves at once. A door reads it when it starts", LogicalType::UBIGINT,
	                          Value::UBIGINT(1000), CheckDoorSetting, SetScope::GLOBAL);
	config.AddExtensionOption(MAX_LOGINS_SETTING,
	                          "Clients that may sign in to a TDS door at once, others wait. A door reads it when it "
	                          "starts",
	                          LogicalType::UBIGINT, Value::UBIGINT(100), CheckDoorSetting, SetScope::GLOBAL);
	config.AddExtensionOption(ADDRESS_LOGINS_SETTING,
	                          "Clients of one address that may sign in to a TDS door at once, 0 for no limit. "
	                          "A door reads it when it starts",
	                          LogicalType::UBIGINT, Value::UBIGINT(0), CheckOptionalSetting, SetScope::GLOBAL);
	config.AddExtensionOption(LOGIN_TIMEOUT_SETTING,
	                          "Seconds a client of a TDS door has to sign in. A door reads it when it starts",
	                          LogicalType::UBIGINT, Value::UBIGINT(15), CheckDoorSetting, SetScope::GLOBAL);
	config.AddExtensionOption(
	    LOGIN_GRACE_SETTING,
	    "Seconds after which a client of a TDS door that has not signed in makes room for another "
	    "one, when all places are taken, 0 for never. A door reads it when it starts",
	    LogicalType::UBIGINT, Value::UBIGINT(2), CheckOptionalSetting, SetScope::GLOBAL);
	config.AddExtensionOption(
	    TOKEN_TIMEOUT_SETTING,
	    "Seconds a client of a TDS door has to get a token, when it signs in by one and has none. "
	    "A door reads it when it starts",
	    LogicalType::UBIGINT, Value::UBIGINT(300), CheckDoorSetting, SetScope::GLOBAL);

	config.AddExtensionOption(TOKEN_WAITS_SETTING,
	                          "Clients of a TDS door that may get a token at once, 0 for half of "
	                          "tsql_max_connections. A door reads it when it starts",
	                          LogicalType::UBIGINT, Value::UBIGINT(0), CheckOptionalSetting, SetScope::GLOBAL);
	config.AddExtensionOption(CERTIFICATE_REFRESH_SETTING,
	                          "Seconds after which a TDS door looks again for a renewed certificate, 0 for never. "
	                          "A door reads it when it starts",
	                          LogicalType::UBIGINT, Value::UBIGINT(60), CheckOptionalSetting, SetScope::GLOBAL);

	auto add_size = [&](const char *name, const char *description, const char *value) {
		config.AddExtensionOption(name, string(description) + ". A door reads it when it starts", LogicalType::VARCHAR,
		                          Value(value), CheckDoorSize, SetScope::GLOBAL);
	};
	add_size(ANSWER_PIECE_SETTING, "Rows of an answer a TDS door encodes and sends at once, about", "1MB");
	add_size(SEND_BUFFER_SETTING, "Packets a TDS door encrypts and sends at once, one at least", "64KB");
	add_size(MAX_REQUEST_SETTING, "The largest request a TDS door takes from a client", "64MB");

	TableFunction serve("tsql_serve", {LogicalType::VARCHAR}, ServeFunction, ServeBind, DoorFunctionInit);
	serve.GetSignature().AddKeywordOnly("cert", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	serve.GetSignature().AddKeywordOnly("key", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	serve.GetSignature().AddKeywordOnly("secret", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	loader.RegisterFunction(serve);
	loader.RegisterFunction(
	    TableFunction("tsql_stop", {LogicalType::VARCHAR}, StopFunction, StopBind, DoorFunctionInit));
	loader.RegisterFunction(
	    TableFunction("tsql_connections", {}, ConnectionsFunction, ConnectionsBind, ConnectionsInit));
	loader.RegisterFunction(TableFunction("tsql_doors", {}, DoorsFunction, DoorsBind, DoorsInit));
}

} // namespace door
} // namespace tsql
} // namespace duckdb
