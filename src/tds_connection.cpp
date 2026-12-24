#include "tds_connection.hpp"

#include "duckdb/logging/logger.hpp"

#include <openssl/crypto.h>

#include <chrono>

namespace duckdb {
namespace door {

namespace {

constexpr idx_t MAX_PRELOGIN = 4096;
constexpr idx_t MAX_LOGIN = 128ULL << 10;
constexpr idx_t MAX_REQUEST = 64ULL << 20;
constexpr idx_t DEFAULT_PACKET = 4096;
constexpr idx_t MIN_PACKET = 512;
constexpr idx_t MAX_PACKET = 16383;
constexpr idx_t MAX_PACKET_TDS8 = 32767;
//! Rows are sent in pieces of about this size
constexpr idx_t SEND_SIZE = 64ULL << 10;

constexpr uint8_t ENVIRONMENT_DATABASE = 1;
constexpr uint8_t ENVIRONMENT_LANGUAGE = 2;
constexpr uint8_t ENVIRONMENT_PACKET_SIZE = 4;
constexpr uint8_t ENVIRONMENT_COLLATION = 7;
constexpr uint8_t ENVIRONMENT_RESET = 18;

//! Latin1_General_100_BIN2_UTF8, as in the column descriptions
const TdsBytes &ServerCollation() {
	static const TdsBytes COLLATION {0x09, 0x04, 0x00, 0x26, 0x00};
	return COLLATION;
}

} // namespace

TdsDoorServices::TdsDoorServices(shared_ptr<TdsReferences> references_p, TdsTlsContext tls_p)
    : references(std::move(references_p)), tls(std::move(tls_p)) {
}

void TdsDoorServices::Log(const string &text) const {
	if (auto instance = references->Lock()) {
		DUCKDB_LOG_WARNING(*instance, "tsql door: " + text);
	}
}

//===--------------------------------------------------------------------===//
// Answers
//===--------------------------------------------------------------------===//

class TdsConnection::Answer : public TdsAnswer {
public:
	explicit Answer(TdsConnection &connection_p) : connection(connection_p) {
	}

	void Flush() override {
		if (tokens.bytes.size() < SEND_SIZE) {
			return;
		}
		TdsBytes packets;
		idx_t position = 0;
		connection.AppendPackets(tokens.bytes, position, false, packet_id, packets);
		tokens.bytes.erase(tokens.bytes.begin(), tokens.bytes.begin() + UnsafeNumericCast<int64_t>(position));
		connection.channel.Write(packets);
	}

	bool Cancelled() override {
		lock_guard<mutex> guard(connection.request_lock);
		return connection.cancelled || connection.dead;
	}

	void Finish(uint16_t status, uint16_t command, uint64_t rows) override {
		lock_guard<mutex> guard(connection.request_lock);
		if (connection.cancelled) {
			tokens.WriteDone(TDS_DONE_ATTENTION);
		} else {
			tokens.WriteDone(status, command, rows);
		}
		connection.cancelled = false;
		connection.answering = false;
		TdsBytes packets;
		idx_t position = 0;
		connection.AppendPackets(tokens.bytes, position, true, packet_id, packets);
		connection.channel.Write(packets);
	}

private:
	TdsConnection &connection;
	uint8_t packet_id = 1;
};

void TdsConnection::AppendPackets(const TdsBytes &body, idx_t &position, bool last, uint8_t &packet_id,
                                  TdsBytes &out) const {
	const idx_t payload = packet_size - TDS_PACKET_HEADER;
	uint16_t id = spid;
	while (true) {
		auto count = MinValue<idx_t>(payload, body.size() - position);
		bool ends = last && position + count == body.size();
		if (count < payload && !ends) {
			return;
		}
		auto length = count + TDS_PACKET_HEADER;
		const uint8_t header[TDS_PACKET_HEADER] = {static_cast<uint8_t>(TdsPacketType::RESPONSE),
		                                           ends ? TDS_STATUS_LAST : uint8_t(0),
		                                           UnsafeNumericCast<uint8_t>(length >> 8),
		                                           UnsafeNumericCast<uint8_t>(length & 0xFF),
		                                           UnsafeNumericCast<uint8_t>(id >> 8),
		                                           UnsafeNumericCast<uint8_t>(id & 0xFF),
		                                           packet_id++,
		                                           0};
		out.insert(out.end(), header, header + TDS_PACKET_HEADER);
		out.insert(out.end(), body.data() + position, body.data() + position + count);
		position += count;
		if (ends) {
			return;
		}
	}
}

void TdsConnection::SendMessage(const TdsBytes &body) {
	TdsBytes packets;
	idx_t position = 0;
	uint8_t packet_id = 1;
	AppendPackets(body, position, true, packet_id, packets);
	channel.Write(packets);
}

//===--------------------------------------------------------------------===//
// Login
//===--------------------------------------------------------------------===//

TdsConnection::TdsConnection(TdsDoorServices &services_p, unique_ptr<TdsSocket> socket)
    : services(services_p), channel(std::move(socket)), session(services.references) {
	address = channel.Socket().PeerAddress();
}

TdsConnection::~TdsConnection() {
	JoinRequest();
}

TdsConnection::Message TdsConnection::ReadLoginMessage(TdsPacketType expected, idx_t limit) {
	Message message;
	message.type = expected;
	while (true) {
		uint8_t header[TDS_PACKET_HEADER];
		channel.Read(header, sizeof(header));
		idx_t length = idx_t(header[2]) << 8 | header[3];
		if (header[0] != static_cast<uint8_t>(expected)) {
			throw TdsDisconnect("another message than the login needs");
		}
		if (length < TDS_PACKET_HEADER || message.body.size() + length - TDS_PACKET_HEADER > limit) {
			throw TdsDisconnect("a login message of a wrong size");
		}
		auto at = message.body.size();
		message.body.resize(at + length - TDS_PACKET_HEADER);
		channel.Read(message.body.data() + at, length - TDS_PACKET_HEADER);
		if (header[1] & TDS_STATUS_LAST) {
			return message;
		}
	}
}

void TdsConnection::Refuse(uint32_t number, const string &text, const string &reason) {
	TdsWriter answer;
	answer.WriteError(number, 14, text);
	answer.WriteDone(TDS_DONE_ERROR);
	SendMessage(answer.bytes);
	throw TdsDisconnect(reason);
}

void TdsConnection::SignIn() {
	channel.Socket().SetDeadline(services.login_timeout);
	bool strict = channel.StartsWithTls();
	if (strict) {
		channel.AcceptTls(services.tls, false);
	}
	auto prelogin = TdsPrelogin::Parse(ReadLoginMessage(TdsPacketType::PRELOGIN, MAX_PRELOGIN).body);
	bool agrees = strict || prelogin.encryption == TdsEncryption::ON || prelogin.encryption == TdsEncryption::REQUIRED;
	SendMessage(TdsPrelogin::Answer(agrees ? TdsEncryption::ON : TdsEncryption::REQUIRED, false));
	if (!strict) {
		if (prelogin.encryption == TdsEncryption::NOT_SUPPORTED) {
			throw TdsDisconnect("the client cannot encrypt");
		}
		channel.AcceptTls(services.tls, true);
	}

	auto message = ReadLoginMessage(TdsPacketType::LOGIN7, MAX_LOGIN);
	auto login = TdsLogin::Parse(message.body);
	OPENSSL_cleanse(message.body.data(), message.body.size());
	auto who = "login \"" + login.user + "\": ";
	auto refusal = "Login failed for user '" + login.user + "'.";
	if (login.version < TDS_VERSION_74 && login.version != TDS_VERSION_80) {
		Refuse(18456, refusal, who + "the client speaks a TDS older than 7.4");
	}
	if (login.integrated || login.federated) {
		Refuse(18456, refusal, who + "only SQL logins are supported");
	}
	bool known = session.SignIn(login.user, login.password);
	OPENSSL_cleanse(&login.password[0], login.password.size());
	if (!known) {
		Refuse(18456, refusal, who + "no such tsql_login secret, or another password");
	}
	if (!session.OpenDatabase(login.database)) {
		Refuse(4060, "Cannot open database \"" + login.database + "\" requested by the login. The login failed.",
		       who + "no database \"" + login.database + "\"");
	}

	auto database = session.Database();
	idx_t asked = login.packet_size == 0 ? DEFAULT_PACKET : login.packet_size;
	asked = MaxValue<idx_t>(MIN_PACKET, MinValue<idx_t>(asked, strict ? MAX_PACKET_TDS8 : MAX_PACKET));
	utf8 = login.utf8;
	spid = session.Spid();
	TdsWriter answer;
	answer.WriteEnvironmentChange(ENVIRONMENT_DATABASE, database, "master");
	answer.WriteInfo(5701, "Changed database context to '" + database + "'.");
	answer.WriteEnvironmentChange(ENVIRONMENT_COLLATION, ServerCollation(), TdsBytes());
	answer.WriteEnvironmentChange(ENVIRONMENT_LANGUAGE, "us_english", "");
	answer.WriteInfo(5703, "Changed language setting to us_english.");
	answer.WriteLoginAck(login.version);
	answer.WriteEnvironmentChange(ENVIRONMENT_PACKET_SIZE, to_string(asked), to_string(DEFAULT_PACKET));
	if (utf8) {
		answer.WriteUtf8Ack();
	}
	answer.WriteDone(0);
	SendMessage(answer.bytes);
	packet_size = asked;
	channel.Socket().SetDeadline(0);
}

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//

void TdsConnection::Serve() {
	try {
		SignIn();
		signed_in = true;
		services.before_login--;
		ReadRequests();
	} catch (TdsDisconnect &ex) {
		if (!signed_in && !dead) {
			services.Log(address + ": " + ex.what());
		}
	} catch (std::exception &ex) {
		services.Log(address + ": " + ErrorData(ex).Message());
	}
	if (!signed_in) {
		services.before_login--;
	}
	dead = true;
	JoinRequest();
	session.Close();
	channel.Socket().Kill();
}

void TdsConnection::Kill() {
	dead = true;
	channel.Socket().Kill();
}

void TdsConnection::ReadPacket(Message &message) {
	uint8_t header[TDS_PACKET_HEADER];
	channel.Read(header, sizeof(header));
	auto type = static_cast<TdsPacketType>(header[0]);
	idx_t length = idx_t(header[2]) << 8 | header[3];
	if (length < TDS_PACKET_HEADER) {
		throw TdsDisconnect("a packet shorter than its header");
	}
	length -= TDS_PACKET_HEADER;
	if (type == TdsPacketType::ATTENTION) {
		TdsBytes ignored(length);
		channel.Read(ignored.data(), length);
		message = Message();
		CancelRequest();
		return;
	}
	if (message.body.empty()) {
		message.type = type;
		message.status = header[1];
	} else if (message.type != type) {
		throw TdsDisconnect("a packet of another message");
	}
	if (message.body.size() + length > MAX_REQUEST) {
		throw TdsDisconnect("a request over 64 MB");
	}
	auto at = message.body.size();
	message.body.resize(at + length);
	channel.Read(message.body.data() + at, length);
	if ((header[1] & TDS_STATUS_LAST) == 0) {
		return;
	}
	Message complete;
	std::swap(complete, message);
	if (header[1] & TDS_STATUS_IGNORE) {
		// the client changed its mind while sending
		TdsWriter answer;
		answer.WriteDone(0);
		SendMessage(answer.bytes);
		return;
	}
	Start(std::move(complete));
}

void TdsConnection::ReadRequests() {
	Message message;
	while (true) {
		ReadPacket(message);
	}
}

void TdsConnection::Start(Message message) {
	JoinRequest();
	{
		lock_guard<mutex> guard(request_lock);
		answering = true;
		running = true;
		cancelled = false;
	}
	auto received = make_shared_ptr<Message>(std::move(message));
	auto work = [this, received] {
		MarkDoorThread();
		try {
			Handle(*received);
		} catch (TdsDisconnect &) {
			channel.Socket().Kill();
		} catch (std::exception &ex) {
			services.Log(address + ": " + ErrorData(ex).Message());
			channel.Socket().Kill();
		}
		lock_guard<mutex> guard(request_lock);
		running = false;
		request_done.notify_all();
	};
	try {
		request = TdsThread(work);
	} catch (std::system_error &) {
		running = false;
		throw TdsDisconnect("no thread for a request");
	}
}

void TdsConnection::JoinRequest() {
	if (!request.Joinable()) {
		return;
	}
	{
		std::unique_lock<mutex> guard(request_lock);
		while (running) {
			if (dead) {
				// again and again: an interrupt between two queries is forgotten
				guard.unlock();
				session.Interrupt();
				guard.lock();
			}
			request_done.wait_for(guard, std::chrono::milliseconds(50), [&] { return !running; });
		}
	}
	request.Join();
}

void TdsConnection::CancelRequest() {
	{
		lock_guard<mutex> guard(request_lock);
		if (!answering) {
			// the answer was already complete: the client still waits for the confirmation
			TdsWriter answer;
			answer.WriteDone(TDS_DONE_ATTENTION);
			SendMessage(answer.bytes);
			return;
		}
		cancelled = true;
	}
	session.Interrupt();
}

void TdsConnection::Handle(Message &message) {
	Answer answer(*this);
	if ((message.status & TDS_STATUS_RESET_KEEP_TRANSACTION) && session.InTransaction()) {
		// a reset replaces the DuckDB connection, and the transaction would go with it unnoticed
		answer.tokens.WriteError(50000, 16, "A reset that keeps the open transaction is not supported yet.");
		answer.Finish(TDS_DONE_ERROR, 0, 0);
		return;
	}
	if (message.status & (TDS_STATUS_RESET | TDS_STATUS_RESET_KEEP_TRANSACTION)) {
		session.Reset();
		spid = session.Spid();
		answer.tokens.WriteEnvironmentChange(ENVIRONMENT_RESET, TdsBytes(), TdsBytes());
	}
	switch (message.type) {
	case TdsPacketType::SQL_BATCH: {
		TdsReader reader(message.body);
		auto headers = reader.ReadUInt32();
		if (headers < sizeof(uint32_t)) {
			throw TdsDisconnect("a batch without its headers");
		}
		reader.Skip(headers - sizeof(uint32_t));
		if (reader.Remaining() % 2 != 0) {
			throw TdsDisconnect("a batch that ends inside a character");
		}
		auto text = reader.ReadText(reader.Remaining() / 2);
		TdsBytes().swap(message.body);
		session.Batch(text, utf8, answer);
		return;
	}
	case TdsPacketType::RPC:
		answer.tokens.WriteError(50000, 16, "Calls with parameters are not supported yet.");
		break;
	case TdsPacketType::TRANSACTION_MANAGER:
		answer.tokens.WriteError(50000, 16, "Transactions of the client's library are not supported yet.");
		break;
	case TdsPacketType::BULK_LOAD:
		answer.tokens.WriteError(50000, 16, "Bulk load is not supported.");
		break;
	default:
		throw TdsDisconnect("an unknown message");
	}
	answer.Finish(TDS_DONE_ERROR, 0, 0);
}

} // namespace door
} // namespace duckdb
