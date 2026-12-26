#include "tds_lane.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"

#include <chrono>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! Packets a MARS session may send ahead
constexpr uint32_t WINDOW = 4;
constexpr uint16_t HEADER_TRANSACTION = 2;
constexpr uint8_t RESET_STATUS = TDS_STATUS_RESET | TDS_STATUS_RESET_KEEP_TRANSACTION;

//! Sequence numbers start over after the largest
int32_t Distance(uint32_t from, uint32_t to) {
	return static_cast<int32_t>(to - from);
}

} // namespace

bool AppendTdsPacket(const TdsBytes &body, idx_t &position, bool last, idx_t packet_size, uint16_t spid,
                     uint8_t &packet_id, TdsBuffer &out) {
	const auto count = MinValue<idx_t>(packet_size - TDS_PACKET_HEADER, body.size() - position);
	const auto length = count + TDS_PACKET_HEADER;
	const bool ends = last && position + count == body.size();
	const uint8_t header[TDS_PACKET_HEADER] = {static_cast<uint8_t>(TdsPacketType::RESPONSE),
	                                           ends ? TDS_STATUS_LAST : uint8_t(0),
	                                           UnsafeNumericCast<uint8_t>(length >> 8),
	                                           UnsafeNumericCast<uint8_t>(length & 0xFF),
	                                           UnsafeNumericCast<uint8_t>(spid >> 8),
	                                           UnsafeNumericCast<uint8_t>(spid & 0xFF),
	                                           packet_id++,
	                                           0};
	out.Append(header, sizeof(header));
	out.Append(body.data() + position, count);
	position += count;
	return ends;
}

//===--------------------------------------------------------------------===//
// Answers
//===--------------------------------------------------------------------===//

class TdsLane::Answer : public TdsAnswer {
public:
	Answer(TdsLane &lane_p, shared_ptr<TdsRequestTicket> ticket_p) : lane(lane_p), block(lane_p.Memory()) {
		ticket = std::move(ticket_p);
		charge = TdsCharge(lane_p.Memory());
	}

	void Flush() override {
		if (tokens.bytes.size() >= lane.context.sizes.send_buffer) {
			charge.Set(tokens.bytes.capacity());
			lane.Send(tokens.bytes, false, packet_id, block, *ticket);
			if (tokens.bytes.capacity() / 2 > PieceSize()) {
				// one value was that large, and the next ones need not be
				TdsBytes(tokens.bytes).swap(tokens.bytes);
			}
		}
		charge.Set(tokens.bytes.capacity());
	}

	idx_t PieceSize() const override {
		return lane.context.sizes.answer_piece;
	}

	bool CancelledByClient() override {
		lock_guard<mutex> guard(lane.lock);
		return lane.cancelled || lane.ended || lane.context.dead;
	}

	bool Over() override {
		lock_guard<mutex> guard(lane.lock);
		return lane.ended || lane.context.dead;
	}

	void Finish(uint16_t status, uint16_t command, uint64_t rows, TdsDone token) override {
		bool confirmed;
		{
			lock_guard<mutex> guard(lane.lock);
			confirmed = lane.cancelled;
			lane.cancelled = false;
		}
		if (confirmed) {
			tokens.WriteDone(TDS_DONE_ATTENTION);
		} else {
			tokens.WriteDone(status, command, rows, token);
		}
		lane.Send(tokens.bytes, true, packet_id, block, *ticket);
		{
			lock_guard<mutex> guard(lane.lock);
			lane.answering = false;
			if (!lane.cancelled) {
				return;
			}
			lane.cancelled = false;
		}
		// a cancel that came while the last packets left
		TdsWriter confirmation;
		confirmation.WriteDone(TDS_DONE_ATTENTION);
		packet_id = 1;
		lane.Send(confirmation.bytes, true, packet_id, block, *ticket);
	}

private:
	TdsLane &lane;
	uint8_t packet_id = 1;
	//! The packets on their way: kept for the whole answer
	TdsBuffer block;
};

void TdsLane::Send(TdsBytes &tokens, bool last, uint8_t &packet_id, TdsBuffer &block, TdsRequestTicket &ticket) {
	idx_t position = 0;
	const idx_t payload = context.packet_size - TDS_PACKET_HEADER;
	const idx_t packet_space = context.packet_size + (mars ? SMP_HEADER : 0);
	bool complete = false;
	while (!complete && (last || tokens.size() - position >= payload)) {
		idx_t room = NumericLimits<idx_t>::Maximum();
		if (mars) {
			std::unique_lock<mutex> guard(lock);
			auto ready = [&] {
				return context.dead || ended || Distance(sent, client_window) > 0;
			};
			if (!ready()) {
				TdsReading::Wait waiting(ticket.reading);
				changed.wait(guard, ready);
			}
			auto distance = Distance(sent, client_window);
			if (context.dead || distance <= 0) {
				throw TdsDisconnect("nobody reads the answer");
			}
			room = UnsafeNumericCast<idx_t>(distance);
		}
		block.Clear();
		block.Grow(MinValue<idx_t>(MaxValue<idx_t>(context.sizes.send_buffer, packet_space),
		                           tokens.size() - position + packet_space * (tokens.size() / payload + 1)));
		lock_guard<mutex> sending(send_lock);
		do {
			if (mars) {
				lock_guard<mutex> guard(lock);
				auto length = TDS_PACKET_HEADER + MinValue<idx_t>(payload, tokens.size() - position);
				auto frame = Frame(SMP_DATA, SMP_HEADER + length, ++sent);
				block.Append(frame.bytes.data(), frame.bytes.size());
			}
			complete = AppendTdsPacket(tokens, position, last, context.packet_size, context.spid, packet_id, block);
			room--;
		} while (!complete && room > 0 && (last || tokens.size() - position >= payload) &&
		         block.Size() + packet_space <= context.sizes.send_buffer);
		context.channel.Write(block.Data(), block.Size(), ticket.reading);
	}
	ticket.CountSent(position);
	tokens.erase(tokens.begin(), tokens.begin() + UnsafeNumericCast<int64_t>(position));
}

TdsWriter TdsLane::Frame(uint8_t flags, idx_t length, uint32_t sequence) const {
	TdsWriter frame;
	frame.WriteByte(SMP_MAGIC);
	frame.WriteByte(flags);
	frame.WriteUInt16(id);
	frame.WriteUInt32(UnsafeNumericCast<uint32_t>(length));
	frame.WriteUInt32(sequence);
	frame.WriteUInt32(window);
	return frame;
}

void TdsLane::SendFrame(uint8_t flags) {
	lock_guard<mutex> sending(send_lock);
	TdsWriter frame;
	{
		lock_guard<mutex> guard(lock);
		frame = Frame(flags, SMP_HEADER, sent);
	}
	context.channel.Write(frame.bytes.data(), frame.bytes.size());
}

void TdsLane::Acknowledge() {
	if (!mars) {
		return;
	}
	{
		lock_guard<mutex> guard(lock);
		// a client that sends requests ahead waits until the first of them begins
		if (!waiting.empty() || ended || Distance(received, window) > int32_t(WINDOW / 2)) {
			return;
		}
		window = received + WINDOW;
	}
	SendFrame(SMP_ACK);
}

//===--------------------------------------------------------------------===//
// Packets
//===--------------------------------------------------------------------===//

TdsLane::TdsLane(TdsLaneContext &context_p, uint16_t id_p, bool mars_p, uint32_t client_window_p)
    : context(context_p), id(id_p), mars(mars_p), memory(make_shared_ptr<TdsMemory>(context.meters->memory)),
      worker(context.session, mars), incoming(Memory()), client_window(client_window_p), window(WINDOW) {
}

TdsLane::~TdsLane() {
	Join();
}

void TdsLane::CheckSequence(uint32_t sequence) {
	lock_guard<mutex> guard(lock);
	if (ended || sequence != received + 1 || Distance(sequence, window) < 0) {
		throw TdsDisconnect("a frame out of its order or window");
	}
	received = sequence;
}

void TdsLane::OpenWindow(uint32_t client_window_p) {
	lock_guard<mutex> guard(lock);
	if (Distance(client_window, client_window_p) > 0) {
		client_window = client_window_p;
		changed.notify_all();
	}
}

void TdsLane::Receive(const_data_ptr_t packet, idx_t size) {
	auto type = static_cast<TdsPacketType>(packet[0]);
	const auto status = packet[1];
	const auto length = size - TDS_PACKET_HEADER;
	if (type == TdsPacketType::ATTENTION) {
		owed_reset |= incoming.status & RESET_STATUS;
		incoming = Message(Memory());
		Cancel();
		Acknowledge();
		return;
	}
	if (incoming.size == 0) {
		incoming.type = type;
		incoming.status = status;
	} else if (incoming.type != type) {
		throw TdsDisconnect("a packet of another message");
	}
	if (incoming.size + length > context.sizes.max_request) {
		throw TdsDisconnect("a request over " + StringUtil::BytesToHumanReadableString(context.sizes.max_request));
	}
	incoming.size += length;
	if (!incoming.dropped) {
		try {
			auto &body = incoming.body;
			if (incoming.size > body.Capacity()) {
				// a request of one packet is never refused: it may be the end of a transaction
				auto &references = context.session.References();
				const auto doubled = MinValue<idx_t>(body.Capacity() * 2, context.sizes.max_request);
				try {
					references.Reserve(body, MaxValue<idx_t>(incoming.size, doubled), context.packet_size);
				} catch (OutOfMemoryException &) {
					references.Reserve(body, incoming.size, context.packet_size);
				}
			}
			body.Append(packet + TDS_PACKET_HEADER, length);
		} catch (OutOfMemoryException &) {
			incoming.body.Free();
			incoming.dropped = true;
		}
	}
	if (status & TDS_STATUS_LAST) {
		Message complete(Memory());
		std::swap(complete, incoming);
		// a status of the last packet: the client changed its mind while sending
		complete.status |= status & TDS_STATUS_IGNORE;
		Start(std::move(complete));
	}
	Acknowledge();
}

void TdsLane::Cancel() {
	bool runs;
	{
		lock_guard<mutex> guard(lock);
		for (auto &message : waiting) {
			owed_reset |= message.status & RESET_STATUS;
		}
		waiting.clear();
		runs = answering;
		cancelled = runs;
	}
	if (runs) {
		worker.Interrupt();
		return;
	}
	// the answer was already complete: the client still waits for the confirmation
	Message confirmation(Memory());
	confirmation.type = TdsPacketType::ATTENTION;
	Start(std::move(confirmation));
}

void TdsLane::Start(Message message) {
	message.status |= owed_reset;
	owed_reset = 0;
	if (!mars) {
		Join();
	}
	{
		lock_guard<mutex> guard(lock);
		waiting.push_back(std::move(message));
		if (running) {
			return;
		}
		running = true;
	}
	if (thread.Joinable()) {
		thread.Join();
	}
	try {
		thread = TdsThread([this] { Work(); });
	} catch (std::system_error &) {
		running = false;
		throw TdsDisconnect("no thread for a request");
	}
}

void TdsLane::Join() {
	if (!thread.Joinable()) {
		return;
	}
	{
		std::unique_lock<mutex> guard(lock);
		changed.notify_all();
		while (running) {
			if (context.dead || ended) {
				// again and again: an interrupt between two queries is forgotten
				guard.unlock();
				worker.Interrupt();
				guard.lock();
			}
			changed.wait_for(guard, std::chrono::milliseconds(50), [&] { return !running; });
		}
	}
	thread.Join();
}

void TdsLane::Interrupt() {
	{
		lock_guard<mutex> guard(lock);
		changed.notify_all();
	}
	worker.Interrupt();
}

void TdsLane::End() {
	bool idle;
	{
		lock_guard<mutex> guard(lock);
		if (ended) {
			return;
		}
		ended = true;
		waiting.clear();
		idle = !running;
		closed = idle;
		changed.notify_all();
	}
	if (idle) {
		SendFrame(SMP_FIN);
	} else {
		worker.Abandon();
	}
}

bool TdsLane::Closed() {
	lock_guard<mutex> guard(lock);
	return closed;
}

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//

void TdsLane::Work() {
	MarkDoorThread();
	bool close = false;
	try {
		while (true) {
			Message message(Memory());
			{
				lock_guard<mutex> guard(lock);
				if (waiting.empty() || context.dead) {
					close = ended;
					running = close;
					changed.notify_all();
					break;
				}
				message = std::move(waiting.front());
				waiting.pop_front();
				answering = true;
				// a cancel of nothing is a request whose answer confirms it
				cancelled = message.type == TdsPacketType::ATTENTION;
			}
			Acknowledge();
			try {
				Handle(message);
			} catch (TdsDisconnect &) {
				lock_guard<mutex> guard(lock);
				if (!ended || context.dead) {
					throw;
				}
				// only this MARS session is over
				answering = false;
			}
		}
		if (!close) {
			return;
		}
		{
			lock_guard<mutex> guard(lock);
			closed = true;
		}
		SendFrame(SMP_FIN);
	} catch (TdsDisconnect &) {
		context.channel.Socket().Kill();
	} catch (std::exception &ex) {
		context.log(ErrorData(ex).Message());
		context.channel.Socket().Kill();
	}
	lock_guard<mutex> guard(lock);
	running = false;
	changed.notify_all();
}

void TdsLane::Handle(Message &message) {
	const auto size = message.size;
	TdsRequest request;
	try {
		request = ParseRequest(message);
	} catch (OutOfMemoryException &) {
		message.dropped = true;
		request = ParseRequest(message);
	}
	auto kind = TdsRequestKind::SESSION;
	if (request.kind != TdsRequest::Kind::NOTHING) {
		kind = message.type == TdsPacketType::RPC                   ? TdsRequestKind::CALL
		       : message.type == TdsPacketType::TRANSACTION_MANAGER ? TdsRequestKind::TRANSACTION
		                                                            : TdsRequestKind::BATCH;
	}
	Answer answer(*this, make_shared_ptr<TdsRequestTicket>(context.meters, memory, kind, size));
	worker.Run(request, context.utf8, answer);
}

TdsRequest TdsLane::ParseRequest(Message &message) {
	TdsRequest request;
	request.reset = message.status & RESET_STATUS;
	// with both, one of them is of a dropped request
	request.keep_transaction = request.reset && !(message.status & TDS_STATUS_RESET);
	if (message.type == TdsPacketType::ATTENTION || (message.status & TDS_STATUS_IGNORE)) {
		request.kind = TdsRequest::Kind::NOTHING;
		return request;
	}
	if (message.dropped) {
		message.body.Free();
		request.error = TdsError::NO_MEMORY;
		request.text = TdsError::NO_MEMORY_TEXT;
		return request;
	}
	if (message.type == TdsPacketType::BULK_LOAD) {
		request.text = "Bulk load is not supported.";
		return request;
	}
	auto &references = context.session.References();
	request.charge = TdsCharge(Memory());
	TdsReader reader(message.body.Data(), message.body.Size());
	if (message.type != TdsPacketType::SQL_BATCH && message.type != TdsPacketType::RPC &&
	    message.type != TdsPacketType::TRANSACTION_MANAGER) {
		throw TdsDisconnect("an unknown message");
	}
	idx_t headers = reader.ReadUInt32();
	if (headers < sizeof(uint32_t) || headers - sizeof(uint32_t) > reader.Remaining()) {
		throw TdsDisconnect("a request without its headers");
	}
	const auto after = reader.Remaining() - (headers - sizeof(uint32_t));
	while (reader.Remaining() > after) {
		idx_t size = reader.ReadUInt32();
		auto type = reader.ReadUInt16();
		const idx_t fixed = sizeof(uint32_t) + sizeof(uint16_t);
		if (size < fixed || size - fixed > reader.Remaining() - after) {
			throw TdsDisconnect("a request with a damaged header");
		}
		size -= fixed;
		if (type == HEADER_TRANSACTION && size >= sizeof(uint64_t)) {
			uint64_t low = reader.ReadUInt32();
			request.descriptor = low | uint64_t(reader.ReadUInt32()) << 32;
			size -= sizeof(uint64_t);
		}
		reader.Skip(size);
	}
	switch (message.type) {
	case TdsPacketType::SQL_BATCH:
		if (reader.Remaining() % 2 != 0) {
			throw TdsDisconnect("a batch that ends inside a character");
		}
		request.kind = TdsRequest::Kind::BATCH;
		references.Reserve(request.charge, reader.Remaining(), context.packet_size);
		request.text = reader.ReadText(reader.Remaining() / 2);
		request.charge.Set(request.text.capacity());
		message.body.Free();
		break;
	case TdsPacketType::TRANSACTION_MANAGER:
		request.kind = TdsRequest::Kind::TRANSACTION;
		request.transaction = TdsTransactionRequest::Parse(reader);
		break;
	default:
		// their values, which are copies
		references.Reserve(request.charge, reader.Remaining(), context.packet_size);
		try {
			request.calls = TdsCall::Parse(reader);
			request.kind = TdsRequest::Kind::CALLS;
		} catch (TdsError &ex) {
			request.error = ex.number;
			request.text = ex.what();
		}
		message.body.Free();
		break;
	}
	return request;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
