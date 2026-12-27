#pragma once

#include "tds_lane.hpp"

#include <condition_variable>

namespace duckdb {
namespace tsql {
namespace door {

//! The passwords a door checks at once: a check takes a core for 0.1 s, and anyone may ask for one
class TdsPasswordChecks {
public:
	static constexpr idx_t MAX_AT_ONCE = 4;

	//! Waits for a turn, which come in the order of the calls. TdsDisconnect when the socket is killed or its deadline
	//! passes meanwhile
	void Begin(const TdsSocket &socket);
	void End();

private:
	mutex lock;
	std::condition_variable ended;
	idx_t running = 0;
	idx_t next_ticket = 0;
	//! The tickets of those who wait
	set<idx_t> waiting;
};

//! What a client's connection needs of its door
struct TdsDoorServices {
	TdsDoorServices(shared_ptr<TdsReferences> references, shared_ptr<TdsCertificate> certificate);

	shared_ptr<TdsReferences> references;
	const shared_ptr<TdsCertificate> certificate;
	//! Decides about the clients. A door keeps the one it started with, or none
	shared_ptr<TdsPlatform> platform;
	idx_t login_timeout = 0;
	//! Seconds a client may take to get a token: a person types a password and a second factor meanwhile
	idx_t token_timeout = 0;
	//! Those who do so at once. The rest of a door's connections is for the others
	idx_t max_without_token = 0;
	TdsSizes sizes;
	//! Connections that have not signed in yet
	atomic<idx_t> before_login {0};
	//! Of them, but not counted there: clients that get a token
	atomic<idx_t> without_token {0};
	TdsPasswordChecks password_checks;
	shared_ptr<TdsDoorMeters> meters;

	void Log(const string &text) const;
};

//! A client that signed in, as tsql_connections shows it
struct TdsClientInfo {
	int64_t id = 0;
	uint16_t spid = 0;
	string login;
	string database;
	//! The program's name, as the client gives it
	string application;
	string address;
	bool running = false;
	timestamp_tz_t started;
};

//! One client: signs it in, then reads its packets and hands them to its lanes.
//! The thread in Serve only reads, so it can take a cancel while requests run on threads of their own
class TdsConnection {
public:
	TdsConnection(TdsDoorServices &services, unique_ptr<TdsSocket> socket);
	~TdsConnection();

public:
	//! Until the client leaves or the connection is killed. Throws nothing
	void Serve();
	//! From another thread. Serve returns soon after
	void Kill();
	//! From another thread. Nothing before the login and after the end
	void Describe(vector<TdsClientInfo> &out);
	//! From another thread, again and again: disconnects a client whose session the platform ended
	void CheckPlatform();

private:
	//! A whole message before the login: anyone may send it
	TdsBytes ReadLoginMessage(TdsPacketType expected, idx_t limit);
	void AcceptTls(bool inside_prelogin);
	void SignIn();
	//! Tells the client where to get a token, and waits for it
	void FetchToken(TdsLogin &login, const string &refusal, const string &who);
	//! Whether a tsql_login secret lets the login in
	bool CheckPassword(const TdsLogin &login);
	//! The platform's session for the client, or none without a platform. Refuses who may not come in
	shared_ptr<TdsPlatformLink> Authenticate(const TdsLogin &login, const string &refusal, const string &who,
	                                         std::chrono::steady_clock::time_point deadline);
	[[noreturn]] void Refuse(uint32_t number, const string &text, const string &reason, uint8_t state = 1);
	//! The same, with the errors that are written
	[[noreturn]] void Refuse(TdsWriter &errors, const string &reason);
	void SendMessage(const TdsBytes &body);
	void ReadRequests();
	//! What follows the first byte of a frame of MARS
	void ReadFrame();
	//! The lane of a new MARS session
	void Open(uint16_t id, uint32_t window);
	void EndLanes();

private:
	TdsDoorServices &services;
	TdsChannel channel;
	TdsSession session;
	string address;
	//! Whether the client may open MARS sessions
	bool mars = false;
	bool signed_in = false;
	//! The door ends this connection
	atomic<bool> stopped {false};
	mutex info_lock;
	//! While the client is signed in
	optional<TdsClientInfo> info;
	TdsLaneContext lane_context;
	//! Counts the messages of the login
	TdsCharge login_charge;
	//! The packet being read
	TdsBuffer packet;
	//! One for each MARS session, or a single one
	map<uint16_t, unique_ptr<TdsLane>> lanes;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
