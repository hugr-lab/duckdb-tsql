#pragma once

#include "tds_lane.hpp"
#include "tds_thread.hpp"

#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>

namespace duckdb {
namespace tsql {
namespace door {

//! The passwords a door checks at once: a check takes a core for 0.1 s, and anyone may ask for one
class TdsPasswordChecks {
public:
	//! Each takes a core and 16 MB for a moment: more at once would take them from the queries
	static constexpr idx_t MAX_AT_ONCE = 4;

	//! One of the cores is left for those who have signed in, if there are two
	explicit TdsPasswordChecks(idx_t cores);
	~TdsPasswordChecks();

	//! Waits for a turn, which come in the order of the calls. TdsDisconnect when the client leaves, the socket is
	//! killed or its deadline passes meanwhile
	void Begin(const TdsSocket &socket);
	void End();
	//! For who has a turn: does the work on one of `at_once` threads that stay, and waits for it. Where DuckDB's
	//! allocator is malloc, glibc keeps the 16 MB of a check for the thread that took them: on its own thread each
	//! client would leave as much
	void Run(const std::function<void()> &work);
	//! When nobody has a turn or waits for one
	void Stop();

private:
	struct Job {
		explicit Job(const std::function<void()> &work_p) : work(work_p) {
		}
		const std::function<void()> &work;
		std::exception_ptr failure;
		bool done = false;
	};
	//! Under the lock: one more thread, if there are fewer than who have a turn. False when there is none at all
	bool HasThread();
	void Work();

private:
	const idx_t at_once;
	mutex lock;
	std::condition_variable ended;
	//! For the threads: a job came, or the end
	std::condition_variable came;
	//! For who gave a job
	std::condition_variable done;
	std::deque<reference<Job>> jobs;
	vector<TdsThread> threads;
	bool stopping = false;
	idx_t running = 0;
	idx_t next_ticket = 0;
	//! The tickets of those who wait
	set<idx_t> waiting;
};

//! Clients that get a token, each for as long as a person needs. When all places are taken, the address that has the
//! most of them gives its first one up, unless the next client's address would then have more itself
class TdsTokenWaits {
public:
	class Place {
	public:
		//! Without a place `taken` is false
		Place(TdsTokenWaits &waits, const string &host, TdsSocket &socket, idx_t places);
		~Place();
		Place(const Place &) = delete;
		Place &operator=(const Place &) = delete;

		bool taken = false;

	private:
		TdsTokenWaits &waits;
		TdsSocket &socket;
	};

private:
	struct Wait {
		string host;
		reference<TdsSocket> socket;
	};

	mutex lock;
	//! The first to come first
	vector<Wait> clients;
};

//! What a client's connection needs of its door
struct TdsDoorServices {
	TdsDoorServices(shared_ptr<TdsReferences> references, shared_ptr<TdsCertificate> certificate, idx_t cores);

	shared_ptr<TdsReferences> references;
	const shared_ptr<TdsCertificate> certificate;
	//! Decides about the clients. A door keeps the one it started with, or none
	shared_ptr<TdsPlatform> platform;
	idx_t login_timeout = 0;
	//! Seconds a client may take to get a token: a person types a password and a second factor meanwhile
	idx_t token_timeout = 0;
	//! Those who do so at once. By default half of a door's connections: the rest is for the others
	idx_t max_without_token = 0;
	TdsSizes sizes;
	//! Connections that have not signed in yet
	atomic<idx_t> before_login {0};
	//! Not counted there
	TdsTokenWaits token_waits;
	TdsPasswordChecks password_checks;
	shared_ptr<TdsDoorMeters> meters;

	//! See LogWarning. `who`: a client or the door
	void Log(const string &who, const string &text) const noexcept;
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
	const string &Address() const {
		return address;
	}
	bool SignedIn() const {
		return signed_in;
	}
	//! Whether the client came before `moment` and has sent nothing, not even what its thread has yet to read
	bool SilentSince(std::chrono::steady_clock::time_point moment) {
		// the socket first: what its thread takes from there is no longer silence
		return came <= moment && !channel.Socket().HasNews() && silent;
	}
	//! From another thread: how long ago the client came that has yet to sign in, 0 while the door is what it waits for
	int64_t MillisecondsInTheWay() const;
	//! From another thread: ends a sign-in that has not come to its end. Serve returns soon after
	void GiveUpLogin();
	bool GaveUpLogin() const {
		return gave_up;
	}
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
	atomic<bool> signed_in {false};
	const std::chrono::steady_clock::time_point came = std::chrono::steady_clock::now();
	//! It has not sent a byte
	atomic<bool> silent {true};
	//! Counted in `before_login`
	atomic<bool> signs_in {true};
	atomic<bool> gave_up {false};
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
