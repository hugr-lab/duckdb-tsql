#pragma once

#include "tds_lane.hpp"

namespace duckdb {
namespace door {

//! What a client's connection needs of its door
struct TdsDoorServices {
	TdsDoorServices(shared_ptr<TdsReferences> references, TdsTlsContext tls);

	shared_ptr<TdsReferences> references;
	TdsTlsContext tls;
	idx_t login_timeout = 0;
	//! Connections that have not signed in yet
	atomic<idx_t> before_login {0};

	void Log(const string &text) const;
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

private:
	//! A whole message before the login: anyone may send it
	TdsBytes ReadLoginMessage(TdsPacketType expected, idx_t limit);
	void SignIn();
	[[noreturn]] void Refuse(uint32_t number, const string &text, const string &reason);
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
	TdsLaneContext lane_context;
	//! One for each MARS session, or a single one
	map<uint16_t, unique_ptr<TdsLane>> lanes;
};

} // namespace door
} // namespace duckdb
