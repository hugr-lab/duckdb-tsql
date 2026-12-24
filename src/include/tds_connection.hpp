#pragma once

#include "tds_channel.hpp"
#include "tds_session.hpp"
#include "tds_thread.hpp"

#include <condition_variable>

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

//! One client: signs it in, then reads its packets and runs one request at a time.
//! The thread in Serve only reads, so it can take a cancel while a request runs on a thread of its own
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
	struct Message {
		TdsPacketType type = TdsPacketType::PRELOGIN;
		uint8_t status = 0;
		TdsBytes body;
	};
	class Answer;

	//! A whole message before the login: anyone may send it
	Message ReadLoginMessage(TdsPacketType expected, idx_t limit);
	void SignIn();
	[[noreturn]] void Refuse(uint32_t number, const string &text, const string &reason);
	void ReadRequests();
	void ReadPacket(Message &message);
	void Start(Message message);
	void Handle(Message &message);
	void CancelRequest();
	//! Waits for the running request, and interrupts it when the connection is over
	void JoinRequest();
	//! Cuts a message into packets
	void AppendPackets(const TdsBytes &body, idx_t &position, bool last, uint8_t &packet_id, TdsBytes &out) const;
	void SendMessage(const TdsBytes &body);

private:
	TdsDoorServices &services;
	TdsChannel channel;
	TdsSession session;
	string address;
	bool utf8 = false;
	bool signed_in = false;
	idx_t packet_size = 4096;
	atomic<uint16_t> spid {0};
	atomic<bool> dead {false};

	TdsThread request;
	//! Guards the three below. The answer's last packet is sent under it, so a cancel is confirmed exactly once
	mutex request_lock;
	std::condition_variable request_done;
	bool answering = false;
	bool running = false;
	bool cancelled = false;
};

} // namespace door
} // namespace duckdb
