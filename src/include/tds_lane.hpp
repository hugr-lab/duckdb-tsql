#pragma once

#include "tds_channel.hpp"
#include "tds_thread.hpp"
#include "tds_worker.hpp"

#include <condition_variable>
#include <deque>

namespace duckdb {
namespace tsql {
namespace door {

//! How much a door holds and takes at once, by its settings
struct TdsSizes {
	//! Rows of an answer are encoded and sent in pieces of about this size
	idx_t answer_piece = 0;
	//! Packets are encrypted and sent in blocks of this size, one at least
	idx_t send_buffer = 0;
	idx_t max_request = 0;
};

//! Writes one packet with what `body` has from `position` on. `last`: the message ends with the body. True when the
//! packet ends the message
bool AppendTdsPacket(const TdsBytes &body, idx_t &position, bool last, idx_t packet_size, uint16_t spid,
                     uint8_t &packet_id, TdsBuffer &out);

constexpr uint8_t SMP_MAGIC = 0x53;
constexpr idx_t SMP_HEADER = 16;
constexpr uint8_t SMP_SYN = 1;
constexpr uint8_t SMP_ACK = 2;
constexpr uint8_t SMP_FIN = 4;
constexpr uint8_t SMP_DATA = 8;

//! What the lanes of a connection share
struct TdsLaneContext {
	TdsLaneContext(TdsChannel &channel, TdsSession &session, const TdsSizes &sizes, shared_ptr<TdsDoorMeters> meters)
	    : channel(channel), session(session), sizes(sizes), meters(std::move(meters)) {
	}

	TdsChannel &channel;
	TdsSession &session;
	const TdsSizes sizes;
	const shared_ptr<TdsDoorMeters> meters;
	std::function<void(const string &)> log;
	idx_t packet_size = 4096;
	bool utf8 = false;
	atomic<uint16_t> spid {0};
	//! The connection is over
	atomic<bool> dead {false};
};

//! The messages of one MARS session, or of a whole connection without MARS: puts packets together, runs one request at
//! a time and sends its answer as far as the client's window allows. What the connection's reader calls never waits for
//! the client to read, except Receive without MARS
class TdsLane {
public:
	//! `window` is the client's; without MARS there is none
	TdsLane(TdsLaneContext &context, uint16_t id, bool mars, uint32_t window);
	~TdsLane();
	TdsLane(const TdsLane &) = delete;
	TdsLane &operator=(const TdsLane &) = delete;

public:
	//! One packet with its header
	void Receive(const_data_ptr_t packet, idx_t size);
	//! A frame's sequence number, before Receive
	void CheckSequence(uint32_t sequence);
	//! The client can take packets up to this sequence number
	void OpenWindow(uint32_t window);
	//! The client closes the MARS session
	void End();
	bool Closed();
	//! The connection is over: stops the running request without waiting
	void Interrupt();

private:
	struct Message {
		explicit Message(const shared_ptr<TdsMemory> &memory) : body(memory) {
		}

		TdsPacketType type = TdsPacketType::PRELOGIN;
		uint8_t status = 0;
		TdsBuffer body;
		//! With what was dropped
		idx_t size = 0;
		//! There was no memory for all of it: it is read to its end, and refused
		bool dropped = false;
	};
	class Answer;

	void Cancel();
	void Start(Message message);
	//! Runs the waiting messages, on a thread that exists meanwhile
	void Work();
	void Handle(Message &message);
	TdsRequest ParseRequest(Message &message);
	const shared_ptr<TdsMemory> &Memory() const {
		return memory;
	}
	//! Waits for the running request, and interrupts it when nobody waits for its answer
	void Join();
	//! Packets of an answer, as the window allows. Returns when all are sent
	void Send(TdsBytes &tokens, bool last, uint8_t &packet_id, TdsBuffer &block, TdsRequestTicket &ticket);
	void SendFrame(uint8_t flags);
	//! The header of a frame. Under `lock`
	TdsWriter Frame(uint8_t flags, idx_t length, uint32_t sequence) const;
	//! Tells the client it may send more
	void Acknowledge();

private:
	TdsLaneContext &context;
	const uint16_t id;
	const bool mars;
	//! What this MARS session's requests and answers take
	const shared_ptr<TdsMemory> memory;
	TdsWorker worker;
	//! The message being received
	Message incoming;
	//! The reset of requests that were dropped: the client takes it for done
	uint8_t owed_reset = 0;
	TdsThread thread;

	//! Held from numbering a frame to sending it: the client takes the last window it saw for the current one
	mutex send_lock;
	//! Guards what follows
	mutex lock;
	std::condition_variable changed;
	std::deque<Message> waiting;
	bool running = false;
	//! From the start of a request to its last packet
	bool answering = false;
	bool cancelled = false;
	//! The client closed the MARS session, and so did we
	bool ended = false;
	bool closed = false;
	uint32_t sent = 0;
	uint32_t client_window;
	uint32_t received = 0;
	uint32_t window;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
