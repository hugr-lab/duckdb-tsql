// The door on the wire: a small TDS client of our own signs in, sends batches, cancels, and sends garbage.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "core_functions_extension.hpp"
#ifdef TSQL_TEST_ICU
#include "icu_extension.hpp"
#endif
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/log_sink.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "tds_certificate.hpp"
#include "tds_connection.hpp"
#include "tds_login.hpp"
#include "tds_platform.hpp"
#include "tds_scrypt.hpp"
#include "tds_session.hpp"
#include "tds_socket.hpp"
#include "tds_wire.hpp"
#include "tsql_dialect.hpp"
#ifdef TSQL_TEST_HOST
#include "tsql_embedding.hpp"
#else
#include "tsql_extension.hpp"
#endif
#include "tsql_variables.hpp"

#include "tds/encoding/utf16.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <random>
#include <thread>

#ifdef _WIN32
#include "duckdb/common/windows_undefs.hpp"
#endif

using namespace duckdb;
using namespace duckdb::tsql;
using namespace duckdb::tsql::door;

static int failures = 0;

static void Check(bool ok, const string &what) {
	if (!ok) {
		failures++;
		std::cerr << "FAILED: " << what << std::endl;
	}
}

static double Seconds(const std::function<void()> &work) {
	auto start = std::chrono::steady_clock::now();
	work();
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

//===--------------------------------------------------------------------===//
// Client
//===--------------------------------------------------------------------===//

//! In seconds: a test that waits for ever tells nothing
constexpr idx_t LONGEST_SILENCE = 30;

static unique_ptr<TdsSocket> Dial(uint16_t port) {
	auto handle = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address {};
	address.sin_family = AF_INET;
	address.sin_port = htons(port);
	inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
	if (connect(handle, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
#ifdef _WIN32
		closesocket(handle);
#else
		close(handle);
#endif
		throw TdsDisconnect("no connection");
	}
	auto result = make_uniq<TdsSocket>(static_cast<TdsSocket::handle_t>(handle));
	result->SetDeadline(LONGEST_SILENCE);
	return result;
}

struct LoginOptions {
	string user = "reader";
	string password = "pass-word";
	string database;
	uint32_t version = TDS_VERSION_74;
	uint8_t encryption = 1;
	bool strict = false;
	bool alpn = true;
	bool integrated = false;
	uint32_t packet_size = 4096;
	bool mars = false;
	bool utf8 = true;
	//! A sign-in by token: how the client gets it (1: it has one, 2: where the door says), and what it was told
	uint8_t library = 0;
	string token;
	bool asks_for_tokens = true;
	bool lies_about_it = false;
};

//! What the answer consists of
struct Answer {
	vector<uint32_t> errors;
	string error_text;
	//! Of each error
	vector<string> error_texts;
	vector<uint8_t> states;
	vector<string> environment;
	idx_t rows = 0;
	//! The status, command and row count of every DONE
	vector<uint16_t> done;
	vector<uint16_t> commands;
	vector<uint64_t> counts;
	//! Which of the DONE tokens each was
	vector<uint8_t> ends;
	vector<uint32_t> statuses;
	//! 0: NULL
	optional<uint32_t> handle;
	//! Of the OUTPUT parameters: position, name, size and value
	vector<string> outputs;
	vector<string> columns;
	//! The type's token of each column, and whether its description says NOT NULL
	vector<uint8_t> types;
	vector<bool> required;
	//! Of the first rows, column by column
	vector<string> values;
	bool login_ack = false;
	bool utf8 = false;
	//! Its token was taken
	bool federated = false;
	//! The transaction that began, and the one that ended
	uint64_t begun = 0;
	uint64_t ended = 0;
	idx_t largest_packet = 0;
};

struct WireColumn {
	uint8_t type;
	uint16_t size;
};

//! A value as text: integers, bits, VARCHAR, NVARCHAR and VARBINARY. Of a GUID only NULL
static string ReadWireValue(TdsReader &reader, const WireColumn &column) {
	if (column.type == 0x24) {
		Check(reader.ReadByte() == 0, "a GUID that is NULL");
		return "NULL";
	}
	if (column.type == 0x26 || column.type == 0x68 || column.type == 0x2A) {
		auto size = reader.ReadByte();
		uint64_t number = 0;
		for (idx_t i = 0; i < size; i++) {
			number |= uint64_t(reader.ReadByte()) << (8 * i);
		}
		return size == 0 ? "NULL" : to_string(number);
	}
	if (column.size != 0xFFFF) {
		auto size = reader.ReadUInt16();
		if (size == 0xFFFF) {
			return "NULL";
		}
		auto bytes = reader.ReadBytes(size);
		return column.type == 0xE7 ? tds::encoding::Utf16LEDecode(bytes, size)
		                           : string(const_char_ptr_cast(bytes), size);
	}
	// (max): a length of 8 bytes, chunks, an empty chunk
	auto low = reader.ReadUInt32();
	auto high = reader.ReadUInt32();
	if (low == 0xFFFFFFFF && high == 0xFFFFFFFF) {
		return "NULL";
	}
	string value;
	while (auto size = reader.ReadUInt32()) {
		value += string(const_char_ptr_cast(reader.ReadBytes(size)), size);
	}
	return value;
}

//! What a client reads. TdsBytes, which the encoders write into, copies byte by byte in libstdc++: too slow for whole
//! answers under a sanitizer
using Received = vector<uint8_t>;

static Answer ParseAnswer(const Received &body) {
	Answer answer;
	TdsReader reader(body.data(), body.size());
	vector<WireColumn> columns;
	while (reader.Remaining() > 0) {
		auto token = reader.ReadByte();
		switch (token) {
		case 0xAA:
		case 0xAB: {
			reader.ReadUInt16();
			auto number = reader.ReadUInt32();
			auto state = reader.ReadByte();
			reader.Skip(1);
			auto text = reader.ReadText(reader.ReadUInt16());
			reader.ReadText(reader.ReadByte());
			reader.ReadText(reader.ReadByte());
			reader.ReadUInt32();
			if (token == 0xAA) {
				answer.errors.push_back(number);
				answer.error_text = text;
				answer.error_texts.push_back(text);
				answer.states.push_back(state);
			}
			break;
		}
		case 0xE3: {
			auto length = reader.ReadUInt16();
			auto type = reader.ReadByte();
			if (type >= 8 && type <= 10) {
				auto read = [&] {
					if (reader.ReadByte() == 0) {
						return uint64_t(0);
					}
					uint64_t low = reader.ReadUInt32();
					return low | uint64_t(reader.ReadUInt32()) << 32;
				};
				answer.begun = read();
				answer.ended = read();
				answer.environment.push_back(to_string(type));
				break;
			}
			if (type == 7 || type == 18) {
				reader.Skip(length - 1);
				answer.environment.push_back(to_string(type));
				break;
			}
			auto now = reader.ReadText(reader.ReadByte());
			reader.ReadText(reader.ReadByte());
			answer.environment.push_back(to_string(type) + "=" + now);
			break;
		}
		case 0xAD:
			reader.Skip(reader.ReadUInt16());
			answer.login_ack = true;
			break;
		case 0xAE:
			for (auto feature = reader.ReadByte(); feature != 0xFF; feature = reader.ReadByte()) {
				if (feature == 0x02) {
					Check(reader.ReadUInt32() == 0, "the token is acknowledged without data");
					answer.federated = true;
					continue;
				}
				Check(feature == 0x0A && reader.ReadUInt32() == 1, "only UTF8_SUPPORT is acknowledged besides");
				answer.utf8 = reader.ReadByte() == 1;
			}
			break;
		case 0x81: {
			columns.resize(reader.ReadUInt16());
			for (auto &column : columns) {
				reader.Skip(4);
				answer.required.push_back((reader.ReadUInt16() & 1) == 0);
				column.type = reader.ReadByte();
				answer.types.push_back(column.type);
				if (column.type == 0x24 || column.type == 0x26 || column.type == 0x68 || column.type == 0x6D ||
				    column.type == 0x2A) {
					column.size = reader.ReadByte();
				} else if (column.type == 0xA7 || column.type == 0xE7) {
					column.size = reader.ReadUInt16();
					reader.Skip(5);
				} else if (column.type == 0xA5) {
					column.size = reader.ReadUInt16();
				} else {
					throw std::runtime_error("the test cannot read type " + to_string(column.type));
				}
				answer.columns.push_back(reader.ReadText(reader.ReadByte()));
			}
			break;
		}
		case 0xD1: {
			answer.rows++;
			for (auto &column : columns) {
				auto value = ReadWireValue(reader, column);
				if (answer.rows <= 10) {
					answer.values.push_back(value);
				}
			}
			break;
		}
		case 0x79:
			answer.statuses.push_back(reader.ReadUInt32());
			break;
		case 0xAC: {
			auto output = to_string(reader.ReadUInt16());
			output += reader.ReadText(reader.ReadByte());
			reader.Skip(1 + 4 + 2 + 1); // an output parameter, UserType, flags, INTN
			auto size = reader.ReadByte();
			auto value = ReadWireValue(reader, {0x26, size});
			answer.outputs.push_back(output + ":" + to_string(size) + "=" + value);
			answer.handle = value == "NULL" ? 0 : static_cast<uint32_t>(std::stoull(value));
			break;
		}
		case 0xFE:
		case 0xFF:
		case 0xFD:
			answer.ends.push_back(token);
			answer.done.push_back(reader.ReadUInt16());
			answer.commands.push_back(reader.ReadUInt16());
			answer.counts.push_back(reader.ReadUInt32());
			reader.ReadUInt32();
			break;
		default:
			throw std::runtime_error("an unknown token " + to_string(token));
		}
	}
	return answer;
}

//! What precedes the text of a batch, a call or a transaction request
static TdsWriter Headers(uint64_t descriptor) {
	TdsWriter body;
	body.WriteUInt32(22);
	body.WriteUInt32(18);
	body.WriteUInt16(2);
	body.WriteUInt64(descriptor);
	body.WriteUInt32(1);
	return body;
}

//! A request of calls. Every Add appends an argument to the last one
struct Rpc {
	explicit Rpc(uint16_t procedure) {
		Next(procedure);
	}
	explicit Rpc(const string &procedure) {
		body.WriteUInt16(static_cast<uint16_t>(tds::encoding::Utf16LEEncode(procedure).size() / 2));
		Text(procedure);
		body.WriteUInt16(0);
	}
	Rpc &Next(uint16_t procedure) {
		if (!body.bytes.empty()) {
			body.WriteByte(0xFF);
		}
		body.WriteUInt16(0xFFFF);
		body.WriteUInt16(procedure);
		body.WriteUInt16(0);
		return *this;
	}
	Rpc &Name(const string &name, uint8_t status) {
		body.WriteByte(static_cast<uint8_t>(name.size()));
		Text(name);
		body.WriteByte(status);
		return *this;
	}
	Rpc &Add(int32_t value, const string &name = "", uint8_t status = 0) {
		Name(name, status).body.WriteByte(0x26);
		body.WriteByte(4);
		body.WriteByte(4);
		body.WriteUInt32(static_cast<uint32_t>(value));
		return *this;
	}
	Rpc &AddNull(const string &name = "", uint8_t status = 0, uint8_t size = 4) {
		Name(name, status).body.WriteByte(0x26);
		body.WriteByte(size);
		body.WriteByte(0);
		return *this;
	}
	//! nvarchar(4000)
	Rpc &Add(const string &value, const string &name = "") {
		auto encoded = tds::encoding::Utf16LEEncode(value);
		Name(name, 0).body.WriteByte(0xE7);
		body.WriteUInt16(8000);
		Collation(0x0409);
		body.WriteUInt16(static_cast<uint16_t>(encoded.size()));
		body.WriteBytes(encoded.data(), encoded.size());
		return *this;
	}
	//! nvarchar(max)
	Rpc &AddLong(const string &value, const string &name = "") {
		auto encoded = tds::encoding::Utf16LEEncode(value);
		Name(name, 0).body.WriteByte(0xE7);
		body.WriteUInt16(0xFFFF);
		Collation(0x0409);
		body.WriteUInt64(encoded.size());
		body.WriteUInt32(static_cast<uint32_t>(encoded.size()));
		body.WriteBytes(encoded.data(), encoded.size());
		body.WriteUInt32(0);
		return *this;
	}
	void Collation(uint32_t lcid, uint8_t sort = 0) {
		body.WriteUInt32(lcid);
		body.WriteByte(sort);
	}
	Rpc &Bytes(const TdsBytes &bytes) {
		body.WriteBytes(bytes);
		return *this;
	}
	TdsBytes Message(uint64_t descriptor = 0) const {
		auto result = Headers(descriptor);
		result.WriteBytes(body.bytes);
		return result.bytes;
	}

	TdsWriter body;

private:
	void Text(const string &text) {
		auto encoded = tds::encoding::Utf16LEEncode(text);
		body.WriteBytes(encoded.data(), encoded.size());
	}
};

class Client {
public:
	explicit Client(uint16_t port) : socket(Dial(port)), context(nullptr, SSL_CTX_free), tls(nullptr, SSL_free) {
	}

	unique_ptr<TdsSocket> socket;
	//! The open transaction, which every request names
	uint64_t descriptor = 0;
	//! The door takes tokens
	bool federated = false;

public:
	void SendPacket(uint8_t type, const TdsBytes &body, uint8_t status = TDS_STATUS_LAST) {
		auto length = body.size() + TDS_PACKET_HEADER;
		TdsWriter packet;
		packet.WriteByte(type);
		packet.WriteByte(status);
		packet.WriteByte(static_cast<uint8_t>(length >> 8));
		packet.WriteByte(static_cast<uint8_t>(length & 0xFF));
		packet.WriteUInt32(0);
		packet.WriteBytes(body);
		Send(packet.bytes);
	}

	void Send(const TdsBytes &bytes) {
		if (!tls) {
			socket->Send(bytes.data(), bytes.size());
			return;
		}
		SSL_write(tls.get(), bytes.data(), static_cast<int>(bytes.size()));
		Flush();
	}

	//! Before a packet or a frame of MARS: a linked server of SQL Server 2022 hangs up on a TLS record with two
	void CheckRecordEnds() {
		Check(!tls || SSL_pending(tls.get()) == 0, "a TLS record holds one packet");
	}

	//! What is left of the TLS record that is being read
	idx_t LeftOfRecord() const {
		return static_cast<idx_t>(SSL_pending(tls.get()));
	}

	Received ReadMessage(idx_t *largest = nullptr) {
		Received body;
		while (true) {
			uint8_t header[TDS_PACKET_HEADER];
			CheckRecordEnds();
			Read(header, sizeof(header));
			idx_t length = idx_t(header[2]) << 8 | header[3];
			if (largest) {
				*largest = MaxValue<idx_t>(*largest, length);
			}
			auto at = body.size();
			body.resize(at + length - TDS_PACKET_HEADER);
			Read(body.data() + at, length - TDS_PACKET_HEADER);
			if (header[1] & TDS_STATUS_LAST) {
				return body;
			}
		}
	}

	Answer ReadAnswer() {
		idx_t largest = 0;
		auto answer = ParseAnswer(ReadMessage(&largest));
		answer.largest_packet = largest;
		Follow(answer);
		return answer;
	}

	void Follow(const Answer &answer) {
		if (answer.begun != 0 || answer.ended != 0) {
			descriptor = answer.begun;
		}
	}

	//! TLS 1.3: a message of a few bytes that the door has to answer with another. Nobody reads that one
	void AskForNewKey() {
		SSL_key_update(tls.get(), SSL_KEY_UPDATE_REQUESTED);
		SSL_do_handshake(tls.get());
		Flush();
	}

	//! Of the certificate the door showed
	int64_t CertificateNumber() const {
		int64_t number = 0;
		ASN1_INTEGER_get_int64(&number, X509_get0_serialNumber(SSL_get0_peer_certificate(tls.get())));
		return number;
	}
	int CertificatesShown() const {
		return sk_X509_num(SSL_get_peer_cert_chain(tls.get()));
	}

	void StartTls(bool inside_prelogin, bool alpn) {
		context.reset(SSL_CTX_new(TLS_client_method()));
		tls.reset(SSL_new(context.get()));
		if (alpn) {
			const unsigned char protocol[] = "\x07tds/8.0";
			SSL_set_alpn_protos(tls.get(), protocol, 8);
		}
		incoming = BIO_new(BIO_s_mem());
		outgoing = BIO_new(BIO_s_mem());
		SSL_set_bio(tls.get(), incoming, outgoing);
		SSL_set_connect_state(tls.get());
		while (true) {
			auto result = SSL_do_handshake(tls.get());
			if (result != 1 && SSL_get_error(tls.get(), result) != SSL_ERROR_WANT_READ) {
				throw TdsDisconnect("the client's TLS failed");
			}
			TdsBytes bytes(BIO_ctrl_pending(outgoing));
			if (!bytes.empty()) {
				BIO_read(outgoing, bytes.data(), static_cast<int>(bytes.size()));
				if (inside_prelogin) {
					TdsWriter packet;
					packet.WriteByte(18);
					packet.WriteByte(1);
					packet.WriteByte(static_cast<uint8_t>((bytes.size() + 8) >> 8));
					packet.WriteByte(static_cast<uint8_t>((bytes.size() + 8) & 0xFF));
					packet.WriteUInt32(0);
					packet.WriteBytes(bytes);
					bytes = packet.bytes;
				}
				socket->Send(bytes.data(), bytes.size());
			}
			if (result == 1) {
				return;
			}
			if (inside_prelogin) {
				uint8_t header[TDS_PACKET_HEADER];
				ReadRaw(header, sizeof(header));
				bytes.resize((idx_t(header[2]) << 8 | header[3]) - TDS_PACKET_HEADER);
				ReadRaw(bytes.data(), bytes.size());
			} else {
				bytes.resize(4096);
				bytes.resize(socket->Receive(bytes.data(), bytes.size()));
			}
			BIO_write(incoming, bytes.data(), static_cast<int>(bytes.size()));
		}
	}

	static TdsBytes LoginMessage(const LoginOptions &options) {
		TdsWriter tail;
		TdsWriter table;
		const idx_t start = 94;
		auto add = [&](const string &text, bool hidden) {
			auto encoded = tds::encoding::Utf16LEEncode(text);
			table.WriteUInt16(static_cast<uint16_t>(start + tail.bytes.size()));
			table.WriteUInt16(static_cast<uint16_t>(encoded.size() / 2));
			for (auto byte : encoded) {
				tail.WriteByte(hidden ? static_cast<uint8_t>(((byte << 4 | byte >> 4) & 0xFF) ^ 0xA5) : byte);
			}
		};
		add("client", false);
		add(options.user, false);
		add(options.password, true);
		add("test", false);
		add("server", false);
		auto extension = table.bytes.size();
		table.WriteUInt32(0);
		add("lib", false);
		add("", false);
		add(options.database, false);
		// the feature list: UTF8_SUPPORT
		auto pointer = start + tail.bytes.size();
		table.bytes[extension] = static_cast<uint8_t>(pointer & 0xFF);
		table.bytes[extension + 1] = static_cast<uint8_t>(pointer >> 8);
		table.bytes[extension + 2] = 4;
		tail.WriteUInt32(static_cast<uint32_t>(pointer + 4));
		if (options.utf8) {
			tail.WriteByte(0x0A);
			tail.WriteUInt32(1);
			tail.WriteByte(1);
		}
		if (options.library != 0) {
			const bool told = options.asks_for_tokens != options.lies_about_it;
			auto token = tds::encoding::Utf16LEEncode(options.token);
			const bool has_token = options.library == 1;
			tail.WriteByte(0x02);
			tail.WriteUInt32(static_cast<uint32_t>(has_token ? 5 + token.size() : 2));
			tail.WriteByte(static_cast<uint8_t>(options.library << 1 | (told ? 1 : 0)));
			if (has_token) {
				tail.WriteUInt32(static_cast<uint32_t>(token.size()));
				tail.WriteBytes(token.data(), token.size());
			} else {
				tail.WriteByte(1);
			}
		}
		tail.WriteByte(0xFF);

		TdsWriter message;
		message.WriteUInt32(static_cast<uint32_t>(start + tail.bytes.size()));
		message.WriteUInt32(options.version);
		message.WriteUInt32(options.packet_size);
		message.WriteUInt32(7);
		message.WriteUInt32(1);
		message.WriteUInt32(0);
		message.WriteByte(0xE0);
		message.WriteByte(options.integrated ? 0x83 : 0x03);
		message.WriteByte(0);
		message.WriteByte(0x10);
		message.WriteUInt32(0);
		message.WriteUInt32(0x409);
		message.WriteBytes(table.bytes);
		while (message.bytes.size() < start) {
			message.WriteByte(0);
		}
		message.WriteBytes(tail.bytes);
		return message.bytes;
	}

	static TdsBytes PreloginMessage(uint8_t encryption, bool mars, bool federated = false) {
		return TdsPrelogin::Answer(static_cast<TdsEncryption>(encryption), mars, federated);
	}
	static TdsBytes TokenMessage(const string &token, const TdsBytes &nonce = TdsBytes()) {
		auto encoded = tds::encoding::Utf16LEEncode(token);
		TdsWriter message;
		message.WriteUInt32(static_cast<uint32_t>(4 + encoded.size() + nonce.size()));
		message.WriteUInt32(static_cast<uint32_t>(encoded.size()));
		message.WriteBytes(encoded.data(), encoded.size());
		message.WriteBytes(nonce);
		return message.bytes;
	}
	//! What the door answered to a sign-in without a token: the authority and the resource
	vector<string> TokenSource(const LoginOptions &options) {
		Prepare(options);
		SendPacket(16, LoginMessage(options));
		auto message = ReadMessage();
		const TdsBytes body(message.begin(), message.end());
		TdsReader reader(body);
		const auto kind = reader.ReadByte();
		const idx_t length = reader.ReadUInt32();
		Check(kind == 0xEE && length == reader.Remaining(), "FEDAUTHINFO");
		auto start = body.size() - reader.Remaining();
		vector<string> result;
		auto count = reader.ReadUInt32();
		for (uint32_t i = 0; i < count; i++) {
			Check(reader.ReadByte() == i + 1, "the authority, then the resource");
			auto size = reader.ReadUInt32();
			result.push_back(TdsReader(body, start + reader.ReadUInt32()).ReadText(size / 2));
		}
		return result;
	}

	//! Up to the login message
	void Prepare(const LoginOptions &options) {
		if (options.strict) {
			StartTls(false, options.alpn);
		}
		SendPacket(18,
		           PreloginMessage(options.encryption, options.mars, options.library != 0 && options.asks_for_tokens));
		auto body = ReadMessage();
		auto answer = TdsPrelogin::Parse(TdsBytes(body.begin(), body.end()));
		federated = answer.federated;
		Check(answer.encryption == TdsEncryption::ON || answer.encryption == TdsEncryption::REQUIRED,
		      "the door always encrypts");
		Check(answer.mars == options.mars, "MARS is there when the client asks for it");
		if (!options.strict) {
			StartTls(true, false);
		}
	}

	Answer SignIn(const LoginOptions &options = LoginOptions()) {
		Prepare(options);
		SendPacket(16, LoginMessage(options));
		return ReadAnswer();
	}

	static TdsBytes BatchMessage(const string &sql, uint64_t descriptor = 0) {
		auto body = Headers(descriptor);
		auto text = tds::encoding::Utf16LEEncode(sql);
		body.WriteBytes(text.data(), text.size());
		return body.bytes;
	}

	void SendBatch(const string &sql, uint8_t status = TDS_STATUS_LAST) {
		SendLong(1, BatchMessage(sql, descriptor), status);
	}

	Answer Batch(const string &sql, uint8_t status = TDS_STATUS_LAST) {
		SendBatch(sql, status);
		return ReadAnswer();
	}

	//! A request of the client's library. `next`: a new transaction right after
	static TdsBytes TransactionMessage(uint16_t kind, uint64_t descriptor, const string &name = "", bool next = false,
	                                   uint8_t isolation = 2) {
		auto body = Headers(descriptor);
		auto add_name = [&](const string &text) {
			auto encoded = tds::encoding::Utf16LEEncode(text);
			body.WriteByte(static_cast<uint8_t>(encoded.size()));
			body.WriteBytes(encoded.data(), encoded.size());
		};
		body.WriteUInt16(kind);
		if (kind == 5) {
			body.WriteByte(isolation);
		}
		add_name(name);
		if (kind == 7 || kind == 8) {
			body.WriteByte(next);
			if (next) {
				body.WriteByte(isolation);
				add_name("");
			}
		}
		return body.bytes;
	}

	Answer Transaction(uint16_t kind, const string &name = "", bool next = false, uint8_t isolation = 2) {
		SendPacket(14, TransactionMessage(kind, descriptor, name, next, isolation));
		return ReadAnswer();
	}

	//! In as many packets as it needs
	void SendLong(uint8_t type, const TdsBytes &body, uint8_t status = TDS_STATUS_LAST) {
		const idx_t payload = 32000;
		idx_t position = 0;
		for (; body.size() - position > payload; position += payload) {
			auto from = body.begin() + static_cast<int64_t>(position);
			SendPacket(type, TdsBytes(from, from + payload), status & ~TDS_STATUS_LAST);
		}
		SendPacket(type, TdsBytes(body.begin() + static_cast<int64_t>(position), body.end()), status);
	}

	Answer Call(const Rpc &rpc, uint8_t status = TDS_STATUS_LAST) {
		SendLong(3, rpc.Message(descriptor), status);
		return ReadAnswer();
	}

	void Read(data_ptr_t buffer, idx_t size) {
		// not since the connection: a sanitizer makes a whole group last about as long
		socket->SetDeadline(LONGEST_SILENCE);
		if (!tls) {
			ReadRaw(buffer, size);
			return;
		}
		while (size > 0) {
			auto count = SSL_read(tls.get(), buffer, static_cast<int>(size));
			if (count > 0) {
				buffer += count;
				size -= static_cast<idx_t>(count);
				continue;
			}
			if (SSL_get_error(tls.get(), count) != SSL_ERROR_WANT_READ) {
				throw TdsDisconnect("the door closed TLS");
			}
			uint8_t raw[4096];
			auto received = socket->Receive(raw, sizeof(raw));
			BIO_write(incoming, raw, static_cast<int>(received));
		}
	}

private:
	void Flush() {
		TdsBytes bytes(BIO_ctrl_pending(outgoing));
		if (!bytes.empty()) {
			BIO_read(outgoing, bytes.data(), static_cast<int>(bytes.size()));
			socket->Send(bytes.data(), bytes.size());
		}
	}
	void ReadRaw(data_ptr_t buffer, idx_t size) {
		while (size > 0) {
			auto count = socket->Receive(buffer, size);
			buffer += count;
			size -= count;
		}
	}

private:
	unique_ptr<SSL_CTX, void (*)(SSL_CTX *)> context;
	unique_ptr<SSL, void (*)(SSL *)> tls;
	BIO *incoming = nullptr;
	BIO *outgoing = nullptr;
};

//! A client with several MARS sessions. Reads only when asked to, so the door's windows close
class MarsClient {
public:
	explicit MarsClient(uint16_t port, idx_t sessions = 2, uint32_t packet_size = 4096) : client(port) {
		LoginOptions options;
		options.mars = true;
		options.packet_size = packet_size;
		client.SignIn(options);
		for (uint16_t id = 0; id < sessions; id++) {
			Open(id);
		}
	}

	struct Session {
		uint32_t sent = 0;
		uint32_t received = 0;
		uint32_t window = 4;
		uint32_t door_window = 4;
		bool ended = false;
		Received body;
		std::deque<Received> messages;
	};

	Client client;
	map<uint16_t, Session> sessions;
	idx_t largest_frame = 0;
	//! Whether to keep to the door's window
	bool careful = true;

public:
	void Frame(uint8_t flags, uint16_t id, const TdsBytes &packet = TdsBytes()) {
		auto &session = sessions[id];
		while (careful && flags == 8 && session.sent >= session.door_window) {
			ReadFrame(NumericLimits<uint16_t>::Maximum());
		}
		TdsWriter frame;
		frame.WriteByte(0x53);
		frame.WriteByte(flags);
		frame.WriteUInt16(id);
		frame.WriteUInt32(static_cast<uint32_t>(16 + packet.size()));
		frame.WriteUInt32(flags == 8 ? ++session.sent : session.sent);
		frame.WriteUInt32(session.window);
		frame.WriteBytes(packet);
		client.Send(frame.bytes);
	}
	void Open(uint16_t id) {
		sessions[id] = Session();
		Frame(1, id);
	}
	void Send(uint16_t id, uint8_t type, const TdsBytes &body, uint8_t status = TDS_STATUS_LAST) {
		auto length = body.size() + TDS_PACKET_HEADER;
		TdsWriter packet;
		packet.WriteByte(type);
		packet.WriteByte(status);
		packet.WriteByte(static_cast<uint8_t>(length >> 8));
		packet.WriteByte(static_cast<uint8_t>(length & 0xFF));
		packet.WriteUInt32(0);
		packet.WriteBytes(body);
		Frame(8, id, packet.bytes);
	}
	void SendBatch(uint16_t id, const string &sql, uint8_t status = TDS_STATUS_LAST) {
		Send(id, 1, Client::BatchMessage(sql, client.descriptor), status);
	}

	//! Takes one frame of any session. A reader that does not `accept` leaves its window as it is
	void ReadFrame(uint16_t accept) {
		TdsBytes header(16);
		client.CheckRecordEnds();
		client.Read(header.data(), header.size());
		TdsReader reader(header);
		Check(reader.ReadByte() == 0x53, "a frame");
		auto flags = reader.ReadByte();
		auto id = reader.ReadUInt16();
		Received packet(reader.ReadUInt32() - header.size());
		auto sequence = reader.ReadUInt32();
		auto window = reader.ReadUInt32();
		Check(client.LeftOfRecord() == packet.size(), "a frame is one TLS record");
		largest_frame = MaxValue<idx_t>(largest_frame, header.size() + packet.size());
		client.Read(packet.data(), packet.size());
		auto &session = sessions[id];
		Check(window >= session.door_window, "a window only grows");
		session.door_window = window;
		if (flags == 4) {
			session.ended = true;
			return;
		}
		if (flags != 8) {
			return;
		}
		Check(sequence == session.received + 1, "frames in their order");
		Check(sequence <= session.window, "the door keeps to the window");
		session.received = sequence;
		session.body.insert(session.body.end(), packet.begin() + 8, packet.end());
		if (packet[1] & TDS_STATUS_LAST) {
			session.messages.push_back(std::move(session.body));
			session.body.clear();
		}
		if (id == accept) {
			Accept(id);
		}
	}
	void Accept(uint16_t id) {
		auto &session = sessions[id];
		if (session.window != session.received + 4) {
			session.window = session.received + 4;
			Frame(2, id);
		}
	}
	Answer ReadAnswer(uint16_t id) {
		auto &session = sessions[id];
		Accept(id);
		while (session.messages.empty()) {
			ReadFrame(id);
		}
		auto answer = ParseAnswer(session.messages.front());
		session.messages.pop_front();
		client.Follow(answer);
		return answer;
	}
	Answer Batch(uint16_t id, const string &sql, uint8_t status = TDS_STATUS_LAST) {
		SendBatch(id, sql, status);
		return ReadAnswer(id);
	}
	Answer Call(uint16_t id, const Rpc &rpc, uint8_t status = TDS_STATUS_LAST) {
		Send(id, 3, rpc.Message(client.descriptor), status);
		return ReadAnswer(id);
	}
	Answer Transaction(uint16_t id, uint16_t kind) {
		Send(id, 14, Client::TransactionMessage(kind, client.descriptor));
		return ReadAnswer(id);
	}
};

//===--------------------------------------------------------------------===//
// Server
//===--------------------------------------------------------------------===//

static string certificate_path = "tsql_door_test_cert.pem";
static string key_path = "tsql_door_test_key.pem";

static void WriteText(const string &path, const string &text) {
	auto out = BIO_new_file(path.c_str(), "wb");
	BIO_write(out, text.data(), static_cast<int>(text.size()));
	BIO_free(out);
}

//! A certificate with a number, signed by itself or by another one, whose certificate follows it then
struct TestPair {
	string certificate;
	string key;

	explicit TestPair(int64_t number, const TestPair *issuer = nullptr) {
		auto own = EVP_RSA_gen(2048);
		auto signer = own;
		auto made = X509_new();
		X509_set_version(made, 2);
		ASN1_INTEGER_set_int64(X509_get_serialNumber(made), number);
		X509_gmtime_adj(X509_getm_notBefore(made), -3600);
		X509_gmtime_adj(X509_getm_notAfter(made), 3600 * static_cast<long>(number));
		X509_set_pubkey(made, own);
		auto name = X509_get_subject_name(made);
		X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1,
		                           -1, 0);
		X509_set_issuer_name(made, name);
		if (issuer) {
			auto text = BIO_new_mem_buf(issuer->key.data(), static_cast<int>(issuer->key.size()));
			signer = PEM_read_bio_PrivateKey(text, nullptr, nullptr, nullptr);
			BIO_free(text);
		}
		X509_sign(made, signer, EVP_sha256());
		certificate = Text([&](BIO *out) { PEM_write_bio_X509(out, made); });
		key = Text([&](BIO *out) { PEM_write_bio_PrivateKey(out, own, nullptr, nullptr, 0, nullptr, nullptr); });
		if (issuer) {
			certificate += issuer->certificate;
			EVP_PKEY_free(signer);
		}
		X509_free(made);
		EVP_PKEY_free(own);
	}

private:
	static string Text(const std::function<void(BIO *)> &write) {
		auto out = BIO_new(BIO_s_mem());
		write(out);
		char *bytes = nullptr;
		auto size = BIO_get_mem_data(out, &bytes);
		string result(bytes, static_cast<idx_t>(size));
		BIO_free(out);
		return result;
	}
};

static void MakeCertificate() {
	TestPair pair(1);
	WriteText(certificate_path, pair.certificate);
	WriteText(key_path, pair.key);
}

static unique_ptr<QueryResult> Run(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Check(!result->HasError(), sql + ": " + (result->HasError() ? result->GetError() : ""));
	return result;
}

#ifdef TSQL_TEST_HOST
//! An extension with tsql built in
class HostExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
		if (tsql::IsLoaded(loader.GetDatabaseInstance())) {
			throw InvalidInputException("host: tsql is there already");
		}
		loader.UseDedicatedSchemaForExtension("host");
		loader.RegisterFunction(ScalarFunction("host_first", {}, LogicalType::INTEGER,
		                                       [](DataChunk &args, ExpressionState &, Vector &result) {
			                                       result.Reference(Value::INTEGER(1), count_t(args.size()));
		                                       }));
		tsql::Load(loader, Platform());
	}
	std::string Name() override {
		return "host";
	}
	std::string Version() const override {
		return "of the host";
	}

	//! For the databases that load it from now on
	static shared_ptr<TdsPlatform> &Platform() {
		static shared_ptr<TdsPlatform> platform;
		return platform;
	}
};
using TestedExtension = HostExtension;
#else
using TestedExtension = TsqlExtension;
#endif

struct Server {
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> con;
	string address;
	uint16_t port = 0;

	explicit Server(const string &setup = "", const std::function<void(DuckDB &)> &prepare = nullptr) {
		db = make_uniq<DuckDB>(nullptr);
		db->LoadStaticExtension<CoreFunctionsExtension>();
#ifdef TSQL_TEST_ICU
		db->LoadStaticExtension<IcuExtension>();
#endif
		db->LoadStaticExtension<TestedExtension>();
		con = make_uniq<Connection>(*db);
		Run(*con, "SET memory_limit = '2GB'");
		Run(*con, "SET secret_directory = 'tsql_door_test_secrets'");
		Run(*con, "CREATE SECRET r (TYPE tsql_login, USER 'reader', PASSWORD 'pass-word')");
		Run(*con, "ATTACH ':memory:' AS sales");
		Run(*con, "CREATE TABLE sales.o AS SELECT 7::INTEGER AS x");
		if (!setup.empty()) {
			Run(*con, setup);
		}
		if (prepare) {
			prepare(*db);
		}
		Serve();
	}
	void Serve() {
		ServeWith("cert := '" + certificate_path + "', key := '" + key_path + "'");
	}
	void ServeWith(const string &certificate) {
		auto result = Run(*con, "CALL tsql_serve('tds://127.0.0.1:0', " + certificate + ")");
		address = result->Fetch()->GetValue(0, 0).ToString();
		port = static_cast<uint16_t>(std::stoi(address.substr(address.rfind(':') + 1)));
	}
	void Stop() {
		Run(*con, "CALL tsql_stop('" + address + "')");
	}
};

static bool Refused(uint16_t port) {
	try {
		Dial(port);
		return false;
	} catch (std::exception &) {
		return true;
	}
}

//! Whether the door ends the connection without an answer
static bool HangsUp(Client &client) {
	try {
		client.ReadMessage();
		return false;
	} catch (std::exception &) {
		return true;
	}
}

//===--------------------------------------------------------------------===//
// Tests
//===--------------------------------------------------------------------===//

//! Every byte is asked for of one allocator, and given back clean
struct WatchedMemory : public PrivateAllocatorData {
	idx_t allocated = 0;
	idx_t freed = 0;
	bool clean = true;
};

static string OpenSslScrypt(const string &password, const string &salt, const TdsScryptCost &cost, idx_t size) {
	string hash(size, '\0');
	Check(EVP_PBE_scrypt(password.data(), password.size(), const_data_ptr_cast(salt.data()), salt.size(), cost.n,
	                     cost.r, cost.p, 64 << 20, data_ptr_cast(&hash[0]), size) == 1,
	      "OpenSSL's scrypt");
	return hash;
}

static void TestScrypt() {
	auto data = make_uniq<WatchedMemory>();
	auto &watched = *data;
	Allocator allocator(
	    [](PrivateAllocatorData *data, idx_t size) {
		    data->Cast<WatchedMemory>().allocated += size;
		    return Allocator::DefaultAllocate(data, size);
	    },
	    [](PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
		    auto &watched = data->Cast<WatchedMemory>();
		    watched.freed += size;
		    watched.clean =
		        watched.clean && std::all_of(pointer, pointer + size, [](uint8_t byte) { return byte == 0; });
		    Allocator::DefaultFree(data, pointer, size);
	    },
	    Allocator::DefaultReallocate, std::move(data));
	// RFC 7914, 12
	const char *digits = "0123456789abcdef";
	string hex;
	for (auto byte : TdsScrypt("", "", {16, 1, 1}, 64, allocator)) {
		hex += digits[static_cast<uint8_t>(byte) >> 4];
		hex += digits[static_cast<uint8_t>(byte) & 15];
	}
	Check(hex == "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442"
	             "fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906",
	      "the first vector of RFC 7914");
	std::mt19937 random(7914);
	for (const auto &cost :
	     vector<TdsScryptCost> {{2, 1, 1}, {1024, 8, 16}, {16, 3, 2}, {16384, 8, 1}, {16384, 8, 5}}) {
		for (idx_t i = 0; i < 4; i++) {
			string password(random() % 200, '\0');
			string salt(random() % 40, '\0');
			for (auto &byte : password) {
				byte = static_cast<char>(random());
			}
			for (auto &byte : salt) {
				byte = static_cast<char>(random());
			}
			const idx_t size = 1 + random() % 100;
			watched.allocated = watched.freed = 0;
			Check(TdsScrypt(password, salt, cost, size, allocator) == OpenSslScrypt(password, salt, cost, size),
			      "scrypt is OpenSSL's");
			Check(watched.allocated == cost.Memory() && watched.freed == cost.Memory(),
			      "its memory is the allocator's");
		}
	}
	Check(watched.clean, "nothing made of a password is left in it");
	double own = 1000;
	double openssl = 1000;
	for (idx_t i = 0; i < 10; i++) {
		own = MinValue(own, Seconds([&] { TdsScrypt("x", "y", {16384, 8, 5}, 32, allocator); }));
		openssl = MinValue(openssl, Seconds([&] { OpenSslScrypt("x", "y", {16384, 8, 5}, 32); }));
	}
	std::cout << "scrypt: " << own * 1000 << " ms, OpenSSL's " << openssl * 1000 << " ms" << std::endl;
}

static void TestVerifier() {
	TestScrypt();
	Server server;
	auto check = [&](const string &user, const string &password) {
		return CheckTsqlLogin(*server.con->context, user, password, Allocator::DefaultAllocator(),
		                      [](const std::function<void()> &work) { work(); });
	};
	Check(check("reader", "pass-word"), "the password is right");
	Check(!check("reader", "pass-worD"), "the password is wrong");
	Check(!check("reader", ""), "the password is empty");
	Check(!check("reader2", "pass-word"), "another login under the same scope prefix");
	Check(!check("", ""), "no login");
	auto &allocator = Allocator::DefaultAllocator();
	auto verifier = MakeTsqlVerifier("секрет", allocator);
	Check(verifier != MakeTsqlVerifier("секрет", allocator), "every verifier has its own salt");
	Run(*server.con, "CREATE SECRET v (TYPE tsql_login, USER 'проверка', VERIFIER '" + verifier + "')");
	Check(check("проверка", "секрет"), "a verifier made elsewhere");
	auto known = Seconds([&] { check("reader", "x"); });
	auto unknown = Seconds([&] { check("nobody", "x"); });
	Check(unknown > known / 3 && unknown < known * 3, "an unknown login takes the same time");
}

static void TestLogin() {
	Server server("CALL enable_logging(level := 'warning')");
	auto sign_in = [&](const std::function<void(LoginOptions &)> &change) {
		LoginOptions options;
		change(options);
		Client client(server.port);
		return client.SignIn(options);
	};
	auto accepted = sign_in([](LoginOptions &) {});
	Check(accepted.login_ack && accepted.errors.empty() && accepted.utf8, "the login is accepted");
	Check(accepted.environment.size() == 4 && accepted.environment[0] == "1=memory" &&
	          accepted.environment[3] == "4=4096",
	      "the login's environment");
	Check(sign_in([](LoginOptions &o) { o.database = "sales"; }).environment[0] == "1=sales", "a database");
	Check(sign_in([](LoginOptions &o) { o.database = "master"; }).environment[0] == "1=memory",
	      "master is the default");
	Check(sign_in([](LoginOptions &o) { o.encryption = 0; }).login_ack, "a client that asked for no encryption");
	Check(sign_in([](LoginOptions &o) { o.packet_size = 100; }).environment[3] == "4=512", "the smallest packet");
	Check(sign_in([](LoginOptions &o) { o.packet_size = 100000; }).environment[3] == "4=16192", "the largest packet");
	Check(sign_in([](LoginOptions &o) { o.packet_size = 0; }).environment[3] == "4=4096", "a size left to the door");
	auto strict = sign_in([](LoginOptions &o) {
		o.strict = true;
		o.version = TDS_VERSION_80;
		o.packet_size = 100000;
	});
	Check(strict.login_ack && strict.environment[3] == "4=32767", "TDS 8");

	const string refusal = "Login failed for user 'reader'.";
	auto refused = [&](const string &what, const std::function<void(LoginOptions &)> &change) {
		auto answer = sign_in(change);
		Check(!answer.login_ack && answer.errors == vector<uint32_t> {18456} && answer.error_text == refusal, what);
	};
	refused("another password", [](LoginOptions &o) { o.password = "hidden-from-log"; });
	refused("no password", [](LoginOptions &o) { o.password = ""; });
	refused("Windows authentication", [](LoginOptions &o) { o.integrated = true; });
	refused("TDS 7.3", [](LoginOptions &o) { o.version = 0x730B0003; });
	auto nobody = sign_in([](LoginOptions &o) { o.user = "nobody"; });
	Check(nobody.errors == vector<uint32_t> {18456}, "an unknown login");
	auto missing = sign_in([](LoginOptions &o) { o.database = "nope"; });
	Check(!missing.login_ack && missing.errors == vector<uint32_t> {4060}, "an unknown database");
	missing = sign_in([](LoginOptions &o) { o.database = "main"; });
	Check(missing.errors == vector<uint32_t> {4060}, "a schema is not a database");

	{
		Client client(server.port);
		client.SendPacket(18, Client::PreloginMessage(2, false));
		client.ReadMessage();
		Check(HangsUp(client), "a client that cannot encrypt");
	}
	{
		Client client(server.port);
		bool failed = false;
		try {
			client.StartTls(false, false);
			failed = HangsUp(client);
		} catch (std::exception &) {
			failed = true;
		}
		Check(failed, "TLS first without ALPN");
	}

	auto log = Run(*server.con, "SELECT string_agg(message, '|') FROM duckdb_logs WHERE message LIKE 'tsql door%'")
	               ->Fetch()
	               ->GetValue(0, 0)
	               .ToString();
	Check(StringUtil::Contains(log, "another password") && StringUtil::Contains(log, "no database"),
	      "the log has the reasons");
	Check(!StringUtil::Contains(log, "hidden-from-log") && !StringUtil::Contains(log, "pass-word"),
	      "the log has no passwords");
}

//! Who comes back for another turn does not pass one who waits: with that the first clients of many ran out of time
static void TestPasswordTurns() {
	Server server;
	auto socket = Dial(server.port);
	TdsPasswordChecks checks(8);
	for (idx_t i = 0; i < TdsPasswordChecks::MAX_AT_ONCE; i++) {
		checks.Begin(*socket);
	}
	for (idx_t i = 0; i < 5; i++) {
		atomic<bool> had_turn {false};
		std::thread waiting([&] {
			checks.Begin(*socket);
			had_turn = true;
			checks.End();
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		checks.End();
		checks.Begin(*socket);
		const bool in_order = had_turn;
		checks.End();
		waiting.join();
		checks.Begin(*socket);
		Check(in_order, "the one who waited has the first turn");
		if (!in_order) {
			break;
		}
	}
	// one who gives up leaves the queue
	auto gone = Dial(server.port);
	std::thread leaving([&] {
		try {
			checks.Begin(*gone);
			Check(false, "a turn for a killed socket");
		} catch (std::exception &) {
		}
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	gone->Kill();
	leaving.join();
	checks.End();
	checks.Begin(*socket);
}

//! The checks of any number of clients are done by a few threads, which end with the door
static void TestPasswordThreads() {
	Server server;
	auto socket = Dial(server.port);
	TdsPasswordChecks checks(8);
	mutex lock;
	set<std::thread::id> workers;
	set<std::thread::id> clients;
	atomic<idx_t> failures {0};
	auto client = [&](bool fails) {
		checks.Begin(*socket);
		try {
			checks.Run([&] {
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				lock_guard<mutex> guard(lock);
				workers.insert(std::this_thread::get_id());
				if (fails) {
					throw IOException("no hash");
				}
			});
		} catch (IOException &) {
			failures++;
		}
		checks.End();
	};
	vector<std::thread> threads;
	for (idx_t i = 0; i < 40; i++) {
		threads.emplace_back([&, i] {
			{
				lock_guard<mutex> guard(lock);
				clients.insert(std::this_thread::get_id());
			}
			client(i % 8 == 0);
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	Check(!workers.empty() && workers.size() <= TdsPasswordChecks::MAX_AT_ONCE, "a few threads for all clients");
	Check(std::none_of(workers.begin(), workers.end(), [&](std::thread::id id) { return clients.count(id) > 0; }),
	      "none of them is a client's");
	Check(failures == 5, "a failure is the client's own");
	checks.Stop();
	workers.clear();
	client(false);
	Check(workers.count(std::this_thread::get_id()) == 1, "after the end a check runs where it is asked for");
	checks.Stop();
}

static void TestPasswords() {
	TestPasswordTurns();
	TestPasswordThreads();
	const idx_t at_once = 4;
	// the quickest of a few: a busy machine must not make the limit look broken
	double check = 1000;
	for (idx_t i = 0; i < 5; i++) {
		check = MinValue(check, Seconds([] { MakeTsqlVerifier("x", Allocator::DefaultAllocator()); }));
	}
	atomic<idx_t> answered {0};
	atomic<idx_t> hung_up {0};
	auto guess = [&](uint16_t port, idx_t count) {
		vector<std::thread> guests;
		for (idx_t i = 0; i < count; i++) {
			guests.emplace_back([&, port] {
				try {
					Client client(port);
					LoginOptions options;
					options.password = "a guess";
					answered += client.SignIn(options).errors == vector<uint32_t> {18456};
				} catch (std::exception &) {
					hung_up++;
				}
			});
		}
		return guests;
	};
	{
		// under a sanitizer a check takes a second and more, and all of them have to end before the login's time does
		const idx_t guesses = 12;
		Server server("SET GLOBAL tsql_login_timeout = 60");
		auto time = Seconds([&] {
			auto guests = guess(server.port, guesses);
			Client client(server.port);
			Check(client.SignIn().login_ack, "the right password among guesses");
			for (auto &guest : guests) {
				guest.join();
			}
		});
		Check(answered == guesses && hung_up == 0, "every guess has its answer");
		Check(time > check * guesses / at_once * 0.8, "no more than four at once: " + to_string(time / check));

		// those who wait for their turn do not hold the door up
		auto guests = guess(server.port, 60);
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		Check(Seconds([&] { server.Stop(); }) < MaxValue(3.0, check * 10), "stopping with a queue");
		for (auto &guest : guests) {
			guest.join();
		}
		Check(hung_up > 0, "the queue is gone");
	}
	{
		Server server("SET GLOBAL tsql_login_timeout = 1");
		hung_up = 0;
		auto guests = guess(server.port, 90);
		for (auto &guest : guests) {
			guest.join();
		}
		Check(hung_up > 0 || check * 90 / at_once < 1.2, "the login's time runs in the queue too");
		// each turn came back
		bool signed_in = false;
		for (idx_t i = 0; i < 10 && !signed_in; i++) {
			try {
				Client client(server.port);
				signed_in = client.SignIn().login_ack;
			} catch (std::exception &) {
				// a slow machine, too late again
			}
		}
		Check(signed_in, "a login after the queue");
	}
}

static void TestBatches() {
	Server server;
	Client client(server.port);
	client.SignIn();
	auto one = client.Batch("SELECT 42::INTEGER AS x");
	Check(one.values == vector<string> {"42"} && one.done == vector<uint16_t> {TDS_DONE_COUNT} &&
	          one.commands == vector<uint16_t> {0xC1} && one.counts == vector<uint64_t> {1},
	      "one row");
	Check(client.Batch(u8"SELECT N'Привет, 世界 😀' AS x").values == vector<string> {u8"Привет, 世界 😀"}, "text");
	auto several =
	    client.Batch("CREATE TABLE #t (a int); INSERT INTO #t VALUES (1), (2) SELECT a FROM #t DELETE FROM #t");
	Check(several.errors.empty() && several.values == vector<string> {"1", "2"}, "several statements");
	Check(several.done == vector<uint16_t> {0x01, 0x11, 0x11, 0x10}, "every statement ends, the last one without MORE");
	Check(several.commands == vector<uint16_t> {0xC6, 0xC3, 0xC1, 0xC4}, "the commands");
	Check(several.counts == vector<uint64_t> {0, 2, 2, 2}, "the row counts");
	auto quiet = client.Batch("SET NOCOUNT ON; INSERT INTO #t VALUES (1); SET NOCOUNT OFF; INSERT INTO #t VALUES (1)");
	Check(quiet.done == vector<uint16_t> {0x01, 0x01, 0x01, 0x10}, "NOCOUNT");
	Check(client.Batch("").done.size() == 1 && client.Batch("-- nothing").done.size() == 1, "an empty batch");

	auto used = client.Batch("USE sales; SELECT x FROM o");
	Check(used.environment == vector<string> {"1=sales"} && used.values == vector<string> {"7"}, "USE");
	Check(client.Batch("SELECT DB_NAME()").values == vector<string> {"sales"}, "the database stays");
	Check(client.Batch("SELECT SYSTEM_USER").values == vector<string> {"reader"}, "SYSTEM_USER");

	auto number = [&](const string &sql) {
		auto answer = client.Batch(sql);
		Check(answer.done.size() >= 1 && answer.done.back() == TDS_DONE_ERROR, "an error ends its answer: " + sql);
		return answer.errors.size() == 1 ? answer.errors[0] : 0;
	};
	Check(number("SELEC 1") == 102, "102");
	Check(number("SELECT * FROM nosuch") == 208, "208");
	Check(number("SELECT nosuch FROM o") == 207, "207");
	Check(number("SELECT CAST('x' AS int)") == 245, "245");
	Check(number("SELECT CAST(CAST('x' AS decimal(5,2)) AS int)") == 8114, "8114");
	Check(number("SELECT CAST('9223372036854775808' AS bigint)") == 8115, "a text too large for the type");
	Check(number("SELECT CAST(CAST('x' AS money) AS int)") == 235, "235");
	Check(number("SELECT CAST(CAST('x' AS smallmoney) AS int)") == 293, "293");
	Check(number("SELECT 1/0") == 8134, "8134");
	Check(number("SELECT CAST(3000000 AS datetime)") == 8115, "a day that no datetime has");
	for (auto value : {"'nan'::DOUBLE", "'-infinity'::DOUBLE", "'nan'::FLOAT"}) {
		auto sql = "QUACK SELECT 1.5::DOUBLE AS a, " + string(value) + " AS b";
		Check(number(sql) == 50000, "a number SQL Server has not");
	}
	Check(client.Batch("SELECT 1::INTEGER AS x").values == vector<string> {"1"}, "and the connection goes on");
	Check(number("SELECT SUM(x) FROM (SELECT 2147483647 AS x UNION ALL SELECT 1) q") == 8115, "8115");
	Check(number("EXEC nosuch") == 2812, "2812");
	Check(number("SELECT nosuch(1)") == 195, "195");
	Check(number("USE nosuch") == 911, "911");
	Check(number("SET ANSI_NULLS OFF") == 102, "an option that would change the meaning");
	Check(number("EXEC tsql_stop '" + server.address + "'") == 50000, "a door does not stop itself");
	Check(number("SELECT 1::INTEGER AS x SELECT * FROM nosuch") == 208, "a result, then an error");
	auto late =
	    client.Batch("SELECT CAST(CASE WHEN range = 99999 THEN 'x' ELSE '1' END AS int) AS x FROM range(100000)");
	Check(late.errors == vector<uint32_t> {245}, "an error after rows");

	// rows over many packets
	auto many = client.Batch("SELECT range::INTEGER AS x FROM range(200000)");
	Check(many.rows == 200000 && many.counts == vector<uint64_t> {200000} && many.largest_packet == 4096, "many rows");
	auto large = client.Batch("SELECT repeat('x', CASE WHEN range % 700 = 0 THEN 9000000 ELSE 10 END) AS x "
	                          "FROM range(2048)");
	Check(large.rows == 2048 && large.values[0].size() == 9000000 && large.values[1].size() == 10, "large values");
	auto wide = client.Batch("SELECT repeat('x', 1000000) AS x");
	Check(wide.values.size() == 1 && wide.values[0].size() == 1000000, "a long value");

	// a request in several packets
	auto body = Client::BatchMessage("SELECT 5::INTEGER AS x");
	client.SendPacket(1, TdsBytes(body.begin(), body.begin() + 30), 0);
	client.SendPacket(1, TdsBytes(body.begin() + 30, body.end()));
	Check(client.ReadAnswer().values == vector<string> {"5"}, "a request in two packets");
	client.SendPacket(1, body, TDS_STATUS_LAST | TDS_STATUS_IGNORE);
	Check(client.ReadAnswer().rows == 0, "an ignored request");

	// what the client pools and hands to the next user
	auto reset = client.Batch("SELECT DB_NAME()", TDS_STATUS_LAST | TDS_STATUS_RESET);
	Check(reset.environment == vector<string> {"18"} && reset.values == vector<string> {"memory"}, "a reset");
	Check(number("SELECT a FROM #t") == 208, "temporary tables are gone after a reset");

	for (uint8_t type : {3, 7}) {
		client.SendPacket(type, body);
		Check(client.ReadAnswer().errors.size() == 1, "an unsupported request is an error, not the end");
	}
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the connection still works");
}

static string Nested(const string &open, const string &inside, const string &close, idx_t depth) {
	string text;
	for (idx_t i = 0; i < depth; i++) {
		text += open;
	}
	text += inside;
	for (idx_t i = 0; i < depth; i++) {
		text += close;
	}
	return text;
}

static void TestDeep() {
	Server server;
	Client client(server.port);
	client.SignIn();
	// what the main thread takes, a request's thread takes too
	for (auto depth : {500, 900}) {
		Check(client.Batch("SELECT CAST(" + Nested("1+", "1", "", depth) + " AS int) AS x").rows == 1,
		      "many additions");
		Check(client.Batch("SELECT CAST(" + Nested("abs(", "1", ")", depth) + " AS int) AS x").rows == 1,
		      "nested functions");
	}
	client.Batch("SELECT " + Nested("(SELECT ", "1", ")", 300) + " AS x");
	// an error is fine, the end of the process is not
	for (auto depth : {5000, 20000}) {
		client.Batch("SELECT " + Nested("1+", "1", "", depth) + " AS x");
		client.Batch("SELECT " + Nested("(", "1", ")", depth) + " AS x");
		client.Batch("SELECT " + Nested("(SELECT ", "1", ")", depth) + " AS x");
	}
	// a chain is as deep, and its tree would be destroyed by recursion too. The limit is no client's to raise
	client.Batch("QUACK SET max_expression_depth = 100000000");
	const string source = "SELECT 1 AS x FROM (SELECT 1 AS y) p";
	for (string quack : {"", "QUACK "}) {
		for (string chain : {" EXCEPT SELECT 1 AS x", " CROSS JOIN (SELECT 1 AS y) q"}) {
			auto refused = client.Batch(quack + source + Nested(chain, "", "", 10000));
			Check(refused.errors == vector<uint32_t> {102}, "a chain without an end: " + quack + chain);
		}
		// no chain of the text, but one of the plan
		Check(!client.Batch(quack + "SELECT 1 AS x" + Nested(", (SELECT 1 AS y) AS q", "", "", 3000)).errors.empty(),
		      "subqueries without an end");
	}
	Check(client.Batch("QUACK SELECT current_setting('max_expression_depth')::INTEGER AS x").values ==
	          vector<string> {"1000"},
	      "the limit holds");
	// nested queries, and the text that DuckDB reads itself: with our grammar, and the setting held again after a SET
	auto too_deep = [&](const string &text) {
		auto refused = client.Batch(text);
		Check(refused.errors == vector<uint32_t> {102} && StringUtil::Contains(refused.error_text, "depth"),
		      text.substr(0, 60) + ": " + refused.error_text.substr(0, 200));
	};
	const string pivot = "SELECT * FROM query('PIVOT sales.o ON x IN (SELECT 1 FROM sales.o" +
	                     Nested(",sales.o", "", "", 200000) + ") USING sum(x)')";
	const string sum = "SELECT * FROM query('SELECT 1" + Nested("+1", "", "", 100000) + " AS x')";
	for (string quack : {"", "QUACK "}) {
		too_deep(quack + pivot);
		too_deep(quack + sum);
		Check(client.Batch(quack + "SELECT * FROM query('SELECT 5::INTEGER AS x')").values == vector<string> {"5"},
		      "query() still works");
	}
	too_deep("QUACK " + Nested("WITH c AS (", "SELECT 1", ") SELECT 1", 100000));
	too_deep("QUACK " + Nested("DESCRIBE ", "SELECT 1", "", 100000));
	for (string scope : {"", "GLOBAL "}) {
		too_deep("QUACK SET " + scope + "max_expression_depth = 100000000; " + sum);
		client.Batch("QUACK RESET " + scope + "max_expression_depth");
	}
	{
		Client changing(server.port);
		changing.SignIn();
		auto refused = changing.Batch("QUACK RESET active_grammar_extensions; " + pivot);
		Check(StringUtil::Contains(refused.error_text, "grammar of a door's connection"),
		      "without our grammar: " + refused.error_text.substr(0, 200));
	}
	// DuckDB plans a longer one for many seconds
	Check(client.Batch("SELECT 1 AS x" + Nested(" EXCEPT SELECT 1 AS x", "", "", 150)).rows == 0, "a chain of 150");
	Check(client.Batch("SELECT SUM(SUM(1)) AS x").errors == vector<uint32_t> {130}, "130 for SUM in SUM");
	Check(client.Batch("SELECT MAX(MIN(1)) AS x").errors == vector<uint32_t> {130}, "130 for MIN in MAX");
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the process survived");
}

static string Listed(idx_t count, const string &separator, const std::function<string(idx_t)> &item) {
	string result;
	for (idx_t i = 0; i < count; i++) {
		result += (i > 0 ? separator : "") + item(i);
	}
	return result;
}

//! A schema in the temporary catalog, as a platform may make one: SQL cannot
static void MakeTemporarySchema(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto &catalog = ClientData::Get(context).temporary_objects->GetCatalog().Cast<DuckCatalog>();
	const Identifier name("own");
	CreateSchemaInfo info;
	info.SetQualifiedName(QualifiedName({name}, Identifier()));
	auto entry = make_uniq<DuckSchemaEntry>(catalog, info);
	entry->temporary = true;
	auto transaction = CatalogTransaction::GetSystemTransaction(DatabaseInstance::GetDatabase(context));
	catalog.GetSchemaCatalogSet().CreateEntry(transaction, name, std::move(entry), LogicalDependencyList());
	result.Reference(Value::INTEGER(1), count_t(args.size()));
}

//! Temporary objects outside of temp.main go where the others go
static void TestTemporarySchema() {
	using texts = vector<string>;
	using numbers = vector<uint32_t>;
	Server server;
	{
		ExtensionLoader loader(*server.db->instance, "toy");
		ScalarFunction make("make_own", {}, LogicalType::INTEGER, MakeTemporarySchema);
		make.SetVolatile();
		make.SetFallible();
		loader.RegisterFunction(std::move(make));
	}
	const string left =
	    "QUACK SELECT ((SELECT count(*) FROM duckdb_tables() WHERE temporary) + "
	    "(SELECT count(*) FROM duckdb_views() WHERE temporary AND NOT internal) + "
	    "(SELECT count(*) FROM duckdb_sequences() WHERE temporary) + "
	    "(SELECT count(*) FROM duckdb_types() WHERE database_name = 'temp' AND NOT internal))::INTEGER AS x";
	Client client(server.port);
	client.SignIn();
	auto made = client.Batch("QUACK SELECT make_own() AS x");
	Check(made.values == texts {"1"}, "a schema in temp: " + made.error_text);
	for (auto name : {"temp.own.\"a b\"", "temp.main.c", "temp.c", "c"}) {
		for (idx_t i = 0; i < 2; i++) {
			auto call = client.Call(Rpc("sp_executesql").Add(string("QUACK CREATE TEMP TABLE ") + name + " (x int)"));
			Check(call.errors.empty(), string("a call makes ") + name + ": " + call.error_text);
			Check(client.Batch(left).values == texts {"0"}, string("it ends with the call: ") + name);
		}
	}
	client.Batch("BEGIN TRANSACTION INSERT INTO sales.o VALUES (8)");
	for (auto text : {"TABLE temp.own.a (x int PRIMARY KEY)", "TABLE temp.own.b (x int REFERENCES temp.own.a (x))",
	                  "TABLE a (x int)", "VIEW temp.own.v AS SELECT 1 AS x", "SEQUENCE temp.own.s",
	                  "TYPE temp.own.e AS ENUM ('a')"}) {
		auto answer = client.Batch(string("QUACK CREATE TEMP ") + text);
		Check(answer.errors.empty(), string(text) + ": " + answer.error_text);
	}
	auto kept = client.Batch(left, TDS_STATUS_LAST | TDS_STATUS_RESET_KEEP_TRANSACTION);
	Check(kept.errors == numbers {} && kept.values == texts {"0"} && client.descriptor != 0,
	      "a reset that keeps the transaction drops them: " + kept.error_text);
	Check(client.Batch("COMMIT").errors.empty(), "the transaction is whole");
}

static void TestReset() {
	Server server;
	const uint8_t reset = TDS_STATUS_LAST | TDS_STATUS_RESET;
	const uint8_t keep = TDS_STATUS_LAST | TDS_STATUS_RESET_KEEP_TRANSACTION;
	Client client(server.port);
	LoginOptions options;
	options.database = "sales";
	client.SignIn(options);
	client.Batch("BEGIN TRANSACTION INSERT INTO o VALUES (8)");
	client.Batch("CREATE TABLE #a (a int) SET NOCOUNT ON USE memory");
	auto kept = client.Batch("SELECT count(*)::INTEGER AS x FROM o", keep);
	Check(kept.values == vector<string> {"2"} && kept.environment == vector<string> {"18"} && client.descriptor != 0 &&
	          kept.done == vector<uint16_t> {TDS_DONE_COUNT},
	      "a reset keeps the transaction, not the database and the options");
	Check(client.Batch("SELECT * FROM #a").errors == vector<uint32_t> {208}, "nor the temporary tables");
	client.Batch("COMMIT");
	Check(client.Batch("SELECT count(*)::INTEGER AS x FROM o", keep).values == vector<string> {"2"},
	      "without a transaction it is a plain reset");
	client.Batch("CREATE TABLE #a (a int) BEGIN TRAN CREATE TABLE #b (a int)");
	client.Batch("CREATE TABLE #c (a int)", keep);
	Check(client.Batch("ROLLBACK").errors.empty(), "a rollback after a reset");
	for (auto name : {"#a", "#b", "#c"}) {
		Check(client.Batch(string("SELECT * FROM ") + name).errors == vector<uint32_t> {208},
		      "a rollback brings nothing of the previous user back");
	}
	client.Batch("BEGIN TRANSACTION INSERT INTO o VALUES (9)");
	auto dropped = client.Batch("SELECT count(*)::INTEGER AS x FROM o", reset);
	Check(dropped.values == vector<string> {"2"} && dropped.environment == vector<string> {"10", "18"} &&
	          client.descriptor == 0,
	      "a reset rolls back and says so");
	client.Batch("BEGIN TRAN CREATE TABLE #m (id int PRIMARY KEY) CREATE TABLE #n (id int REFERENCES #m (id)) "
	             "CREATE TEMP SEQUENCE s CREATE TEMP MACRO f(x) AS x CREATE TEMP TYPE e AS ENUM ('a')");
	Check(client
	          .Batch("CREATE TABLE #m (a int) INSERT INTO #m VALUES (1) CREATE TEMP SEQUENCE s "
	                 "CREATE TEMP MACRO f(x) AS x CREATE TEMP TYPE e AS ENUM ('a') COMMIT",
	                 keep)
	          .errors.empty(),
	      "tables that refer to each other are gone too");
	Check(client.Batch("SELECT a FROM #m").rows == 1, "the new one is committed");
	if (server.con->Query("SET GLOBAL TimeZone = 'Asia/Tokyo'")->HasError()) {
		std::printf("reset: no ICU, the zone is not tested\n");
	} else {
		const string zones = "SELECT CONVERT(varchar(40), CAST('2024-01-01T10:00:00' AS datetimeoffset), 127) AS x";
		auto zone = client.Batch(zones, reset);
		Check(zone.values == vector<string> {"2024-01-01T10:00:00Z"},
		      "a datetime has the offset zero, not the machine's");
		client.Batch("QUACK SET TimeZone = 'America/New_York'");
		Check(client.Batch("QUACK SELECT current_setting('TimeZone') AS x").values ==
		              vector<string> {"America/New_York"} &&
		          client.Batch(zones, reset).values == zone.values,
		      "a zone the client sets stays until a reset");
	}
	// a cancel may arrive at any moment of the reset
	for (idx_t i = 0; i < 300; i++) {
		client.Batch("CREATE TABLE #left (a int)");
		client.SendBatch("SELECT 1::INTEGER AS x", reset);
		if (i >= 100) {
			std::this_thread::sleep_for(std::chrono::microseconds(i * 5));
		}
		client.SendPacket(6, TdsBytes());
		auto answer = client.ReadAnswer();
		if (answer.done.back() != TDS_DONE_ATTENTION) {
			answer = client.ReadAnswer();
		}
		Check(answer.done.back() == TDS_DONE_ATTENTION, "a cancel during a reset is confirmed");
		Check(client.Batch("SELECT * FROM #left").errors == vector<uint32_t> {208}, "and the reset is done");
	}
	Check(client.Batch("SELECT DB_NAME()", reset).values == vector<string> {"sales"}, "the login's database");
	// DuckDB's connection ids only grow
	for (idx_t i = 0; i < 33000; i++) {
		Connection connection(*server.db);
	}
	auto before = client.Batch("SELECT CAST(@@SPID AS int) AS x");
	Check(client.Batch("SELECT CAST(@@SPID AS int) AS x", reset).values == before.values, "a client keeps its @@SPID");
	Client later(server.port);
	later.SignIn();
	auto spid = later.Batch("SELECT CAST(@@SPID AS int) AS x");
	Check(spid.errors.empty() && spid.values.size() == 1, "@@SPID is always a SMALLINT");
}

static const string LONG_QUERY = "SELECT count(*)::INTEGER AS x FROM range(10000000000) a, range(1000) b "
                                 "WHERE (a.range * b.range) % 7 = 3";

static void TestCancel() {
	Server server;
	Client client(server.port);
	client.SignIn();
	for (auto wait : {0, 1, 20, 200}) {
		client.SendBatch(LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(wait));
		Answer answer;
		auto time = Seconds([&] {
			client.SendPacket(6, TdsBytes());
			answer = client.ReadAnswer();
		});
		Check(answer.done.back() == TDS_DONE_ATTENTION && answer.errors.empty(), "a cancel is confirmed");
		Check(time < 5, "a cancel is quick");
	}
	client.SendBatch("SELECT range::INTEGER AS x FROM range(1000000000)");
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	client.SendPacket(6, TdsBytes());
	Check(client.ReadAnswer().done.back() == TDS_DONE_ATTENTION, "a cancel between rows");
	client.SendPacket(6, TdsBytes());
	Check(client.ReadAnswer().done == vector<uint16_t> {TDS_DONE_ATTENTION}, "a cancel of nothing is confirmed too");
	Check(client.Batch("SELECT 1::INTEGER AS x").values == vector<string> {"1"}, "the connection still works");
	// a race on purpose: the query may end before the cancel arrives
	for (idx_t i = 0; i < 200; i++) {
		client.SendBatch("SELECT 1::INTEGER AS x");
		client.SendPacket(6, TdsBytes());
		auto answer = client.ReadAnswer();
		if (answer.done.back() != TDS_DONE_ATTENTION) {
			answer = client.ReadAnswer();
		}
		Check(answer.done.back() == TDS_DONE_ATTENTION, "exactly one confirmation");
	}
	Check(client.Batch("SELECT 3::INTEGER AS x").values == vector<string> {"3"}, "nothing is left over");
}

static void TestTransactions() {
	Server server;
	Client client(server.port);
	Client other(server.port);
	client.SignIn();
	other.SignIn();
	using numbers = vector<uint32_t>;
	auto count = [](Client &from) {
		return from.Batch("SELECT count(*)::INTEGER AS x FROM sales.o").values[0];
	};
	auto level = [&] {
		return client.Batch("SELECT CAST(@@TRANCOUNT AS int) AS x").values[0];
	};
	// in T-SQL
	auto begin = client.Batch("BEGIN TRAN");
	Check(begin.environment == vector<string> {"8"} && begin.begun != 0 && begin.commands == vector<uint16_t> {0xD4},
	      "BEGIN TRAN");
	Check(client.Batch("BEGIN TRANSACTION inner_one").environment.empty() && level() == "2", "transactions nest");
	client.Batch("INSERT INTO sales.o VALUES (1)");
	Check(count(client) == "2" && count(other) == "1", "only the transaction sees its rows");
	Check(client.Batch("COMMIT").environment.empty() && level() == "1" && count(other) == "1", "an inner COMMIT");
	auto commit = client.Batch("COMMIT TRAN");
	Check(commit.environment == vector<string> {"9"} && commit.ended == begin.begun &&
	          commit.commands == vector<uint16_t> {0xD5} && level() == "0" && count(other) == "2",
	      "the last COMMIT");
	Check(client.Batch("COMMIT").errors == numbers {3902}, "3902");
	Check(client.Batch("ROLLBACK").errors == numbers {3903}, "3903");
	client.Batch("BEGIN TRAN outer_one BEGIN TRAN INSERT INTO sales.o VALUES (1)");
	Check(client.Batch("ROLLBACK TRAN nosuch").errors == numbers {6401} && level() == "2", "6401");
	auto rollback = client.Batch("ROLLBACK TRAN outer_one");
	Check(rollback.environment == vector<string> {"10"} && rollback.commands == vector<uint16_t> {0xD2} &&
	          level() == "0" && count(client) == "2",
	      "ROLLBACK ends all levels");
	auto condition = client.Batch("IF @@TRANCOUNT > 0 ROLLBACK TRAN");
	Check(condition.errors.empty() && condition.commands == vector<uint16_t> {0xC0}, "IF without a transaction");
	client.Batch("BEGIN TRAN");
	Check(client.Batch("IF @@TRANCOUNT > 0 COMMIT TRAN").commands == vector<uint16_t> {0xC0, 0xD5} && level() == "0",
	      "IF with one");
	Check(client.Batch("SAVE TRAN s").errors == numbers {50000}, "no savepoints");
	Check(client.Batch("BEGIN").errors == numbers {102} && level() == "0", "a bare BEGIN is no transaction");

	// errors
	client.Batch("BEGIN TRAN INSERT INTO sales.o VALUES (1)");
	Check(client.Batch("SELECT * FROM nosuch").errors == numbers {208} && level() == "1", "208 changes nothing");
	Check(client.Batch("SELECT 1/0").errors == numbers {8134}, "8134");
	Check(client.Batch("SELECT 1").errors == numbers {3930}, "after an error a transaction is of no use");
	Check(client.Batch("COMMIT").errors == numbers {3930} && client.descriptor != 0,
	      "a COMMIT that would roll back is an error");
	Check(client.Batch("IF @@TRANCOUNT > 0 ROLLBACK").errors.empty() && level() == "0" && count(client) == "2",
	      "and it can be rolled back");
	client.Batch("CREATE TABLE sales.k (a int PRIMARY KEY, b int NOT NULL, c int CHECK (c > 0))");
	client.Batch("INSERT INTO sales.k VALUES (1, 1, 1)");
	Check(client.Batch("INSERT INTO sales.k VALUES (1, 1, 1)").errors == numbers {2627}, "2627");
	Check(client.Batch("INSERT INTO sales.k VALUES (2, NULL, 1)").errors == numbers {515}, "515");
	Check(client.Batch("INSERT INTO sales.k VALUES (2, 1, 0)").errors == numbers {547}, "547");
	other.Batch("BEGIN TRAN UPDATE sales.k SET b = 5");
	client.Batch("BEGIN TRAN");
	Check(client.Batch("UPDATE sales.k SET b = 6").errors == numbers {3960}, "3960");
	client.Batch("ROLLBACK");
	Check(other.Batch("COMMIT").errors.empty(), "the first writer wins");
	client.Batch("BEGIN TRAN INSERT INTO sales.k VALUES (3, 1, 1)");
	other.Batch("INSERT INTO sales.k VALUES (3, 1, 1)");
	auto failed = client.Batch("COMMIT");
	Check(failed.errors == numbers {2627} && failed.environment == vector<string> {"10"} && level() == "0",
	      "a failed COMMIT ends the transaction");

	// of the client's library
	Check(client.Transaction(5, "named").environment == vector<string> {"8"} && level() == "1", "begin");
	Check(client.Transaction(5).environment.empty() && level() == "2", "begin again");
	client.Batch("INSERT INTO sales.o VALUES (1)");
	Check(client.Transaction(7).environment.empty() && client.Transaction(7).environment == vector<string> {"9"} &&
	          count(other) == "3",
	      "commit");
	Check(client.Transaction(7).errors == numbers {3902} && client.Transaction(8).errors == numbers {3903},
	      "nothing to end");
	client.Transaction(5);
	Check(client.Transaction(7, "", true).environment == vector<string> {"9", "8"} && level() == "1",
	      "commit and begin");
	Check(client.Transaction(8, "", true).environment == vector<string> {"10", "8"} && level() == "1",
	      "roll back and begin");
	Check(client.Transaction(9, "s").errors == numbers {50000} && level() == "1", "no savepoints here either");
	Check(client.Transaction(8).errors.empty() && level() == "0", "rollback");
	Check(client.Transaction(5, "", false, 4).errors == numbers {50000} && level() == "0", "SERIALIZABLE");
	Check(client.Transaction(0).errors == numbers {50000}, "a distributed transaction");
	auto descriptor = client.descriptor = 77;
	Check(client.Batch("SELECT 1").errors == numbers {3989} && client.Transaction(5).errors == numbers {3989} &&
	          client.descriptor == descriptor,
	      "a request of another transaction");
	client.descriptor = 0;

	// implicit ones
	client.Batch("SET IMPLICIT_TRANSACTIONS ON");
	Check(client.Batch("SELECT 1").environment.empty() && level() == "0", "no table, no transaction");
	Check(client.Batch("INSERT INTO sales.o VALUES (1)").environment == vector<string> {"8"} && level() == "1",
	      "an implicit transaction");
	Check(client.Batch("IF @@TRANCOUNT > 0 ROLLBACK TRAN").errors.empty() && count(other) == "3", "is rolled back");
	Check(client.Batch("SELECT x FROM sales.o").begun != 0, "a read begins one too");
	client.Batch("COMMIT SET IMPLICIT_TRANSACTIONS OFF");
	Check(client.Batch("SELECT x FROM sales.o").begun == 0 && level() == "0", "off again");

	// DuckDB fails after it let go of the transaction
	class FailingState : public ClientContextState {
	public:
		using ClientContextState::TransactionRollback;
		void TransactionRollback(MetaTransaction &, ClientContext &) override {
			throw IOException("a rollback that fails");
		}
	};
	client.Batch("BEGIN TRAN");
	for (auto &context : ConnectionManager::Get(*server.db->instance).GetConnectionList()) {
		if (!context->transaction.IsAutoCommit()) {
			context->registered_state->Insert("failing", make_shared_ptr<FailingState>());
		}
	}
	auto broken = client.Batch("ROLLBACK");
	Check(broken.errors == numbers {50000} && broken.environment == vector<string> {"10"} && level() == "0",
	      "a rollback that fails ends the transaction");

	// a client that leaves
	auto leaving = make_uniq<Client>(server.port);
	leaving->SignIn();
	leaving->Batch("BEGIN TRAN INSERT INTO sales.o VALUES (1)");
	leaving.reset();
	Check(count(other) == "3", "a client that leaves rolls back");
}

//! A checkpoint that fails after the commit is no reason to run the transaction again
static void TestDurable() {
	const string path = "tsql_door_test.db";
	std::remove(path.c_str());
	{
		Server server("ATTACH '" + path +
		              "' AS disk; CREATE TABLE disk.t (a INTEGER); CHECKPOINT disk; "
		              "SET GLOBAL debug_checkpoint_abort = 'before_header'; SET GLOBAL wal_autocheckpoint = '1KB'");
		Client client(server.port);
		client.SignIn();
		client.Batch("BEGIN TRAN INSERT INTO disk.t SELECT range FROM range(10000)");
		auto commit = client.Batch("COMMIT");
		Check(commit.errors.empty() && commit.environment == vector<string> {"9"},
		      "a commit whose checkpoint failed: " + commit.error_text);
	}
	{
		DuckDB db(path);
		Connection con(db);
		Check(con.Query("SELECT count(*) FROM t")->Fetch()->GetValue(0, 0).ToString() == "10000", "is durable");
	}
	std::remove(path.c_str());
	std::remove((path + ".wal").c_str());
}

static const string MANY_ROWS = "SELECT range::INTEGER AS x FROM range(100000)";

static void TestConnections() {
	Server server;
	auto list = [&](const string &columns) {
		return Run(*server.con,
		           "SELECT string_agg(concat_ws(' ', " + columns + "), '|' ORDER BY id) " + "FROM tsql_connections()")
		    ->Fetch()
		    ->GetValue(0, 0)
		    .ToString();
	};
	auto becomes = [&](const string &columns, const string &expected) {
		string found;
		for (idx_t i = 0; i < 250; i++) {
			found = list(columns);
			if (found == expected) {
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		std::cerr << "found: " << found << std::endl;
		return false;
	};
	Check(list("id") == "NULL", "nobody yet");
	const auto before = Timestamp::GetCurrentTimestamp().value;
	Client silent(server.port);
	Client one(server.port);
	one.SignIn();
	const string all = "id, login, database, client, state";
	Check(list(all) == "1 reader memory test idle", "a client that signed in: " + list(all));
	auto spid = one.Batch("SELECT @@SPID AS x").values;
	Check(spid == vector<string> {list("spid")}, "its @@SPID");
	Check(StringUtil::StartsWith(list("address"), "127.0.0.1"), "its address: " + list("address"));
	auto started =
	    Run(*server.con, "SELECT started FROM tsql_connections()")->Fetch()->GetValue(0, 0).GetValue<timestamp_tz_t>();
	Check(before <= started.value && started.value <= Timestamp::GetCurrentTimestamp().value, "when it came");
	{
		Client refused(server.port);
		LoginOptions options;
		options.password = "a guess";
		refused.SignIn(options);
	}

	// another door of the same database
	server.Serve();
	MarsClient mars(server.port);
	Check(list("id, database, state") == "1 memory idle|2 memory idle", "two doors");
	one.Batch("USE sales");
	Check(list("database") == "sales|memory", "USE");
	one.Batch("EXEC sp_executesql N'USE memory'");
	Check(list("database") == "sales|memory", "USE of a call ends with it");
	one.Batch("SELECT 1::INTEGER AS x", TDS_STATUS_LAST | TDS_STATUS_RESET);
	Check(list("database") == "memory|memory" && list("id") == "1|2", "a reset");
	mars.Batch(1, "USE sales");
	Check(list("database") == "memory|sales", "USE of a MARS session");
	mars.SendBatch(1, LONG_QUERY);
	one.SendBatch(LONG_QUERY);
	Check(becomes("state", "running|running"), "requests that run");
	mars.Send(1, 6, TdsBytes());
	mars.ReadAnswer(1);
	Check(becomes("state", "running|idle"), "one was cancelled");

	auto inside = mars.Batch(0, "SELECT * FROM tsql_connections()");
	Check(inside.errors.size() == 1 && inside.rows == 0, "not through a door");

	// the list is read while clients come and go
	atomic<bool> over {false};
	std::thread reader([&] {
		Connection other(*server.db);
		while (!over) {
			if (other.Query("SELECT count(*) FROM tsql_connections()")->HasError()) {
				Check(false, "a list beside a change");
			}
		}
	});
	for (idx_t i = 0; i < 5; i++) {
		Client guest(server.port);
		guest.SignIn();
		guest.Batch("USE sales");
	}
	over = true;
	reader.join();
	Check(becomes("id", "1|2"), "those who left");
	Client last(server.port);
	last.SignIn();
	Check(list("id") == "1|2|8", "a number is not used again: " + list("id"));
	server.Stop();
	Check(list("id") == "1", "a door that stopped");
}

static void TestMars() {
	Server server;
	using numbers = vector<uint32_t>;
	auto door = server.port;
	{
		// a linked server leaves the size of a packet to the door
		MarsClient mars(door, 1, 0);
		Check(mars.Batch(0, MANY_ROWS).rows == 100000 && mars.largest_frame == 16208, "it chooses large ones");
	}
	{
		MarsClient mars(door);
		// a reader nobody reads does not hold the others
		mars.SendBatch(0, MANY_ROWS);
		for (idx_t i = 0; i < 100; i++) {
			Check(mars.Batch(1, "SELECT " + to_string(i) + "::INTEGER AS x").values[0] == to_string(i), "beside it");
		}
		Check(mars.sessions[0].received == 4, "a closed window holds the answer");
		Check(mars.ReadAnswer(0).rows == 100000, "and nothing of it is lost");
		// one session is cancelled, the other goes on
		mars.SendBatch(0, MANY_ROWS);
		mars.SendBatch(1, LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		mars.Send(1, 6, TdsBytes());
		Check(mars.ReadAnswer(1).done.back() == TDS_DONE_ATTENTION, "a cancel of one session");
		Check(mars.ReadAnswer(0).rows == 100000, "is not one of the other");
		mars.SendBatch(0, MANY_ROWS);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		mars.Send(0, 6, TdsBytes());
		Check(mars.ReadAnswer(0).done.back() == TDS_DONE_ATTENTION, "a cancel with a closed window");
		for (idx_t i = 0; i < 200; i++) {
			mars.SendBatch(1, "SELECT 1::INTEGER AS x");
			mars.Send(1, 6, TdsBytes());
			auto answer = mars.ReadAnswer(1);
			if (answer.done.back() != TDS_DONE_ATTENTION) {
				answer = mars.ReadAnswer(1);
			}
			Check(answer.done.back() == TDS_DONE_ATTENTION, "exactly one confirmation");
		}
		// what the sessions share
		mars.Batch(0, "CREATE TABLE #t (a int) INSERT INTO #t VALUES (3) USE sales SET NOCOUNT ON");
		auto shared = mars.Batch(1, "SELECT a FROM #t SELECT x FROM o");
		Check(shared.values == vector<string> {"3", "7"} && shared.done.back() == 0, "one environment");
		Check(mars.Batch(0, "SELECT CAST(@@SPID AS int) AS x").values ==
		          mars.Batch(1, "SELECT CAST(@@SPID AS int) AS x").values,
		      "one @@SPID");
		mars.Batch(1, "SET NOCOUNT OFF");
		// requests sent ahead
		for (idx_t i = 0; i < 4; i++) {
			mars.SendBatch(1, "SELECT " + to_string(i) + "::INTEGER AS x");
		}
		for (idx_t i = 0; i < 4; i++) {
			Check(mars.ReadAnswer(1).values[0] == to_string(i), "requests sent ahead are answered in turn");
		}
		// a reset
		auto reset = mars.Batch(1, "SELECT DB_NAME()", TDS_STATUS_LAST | TDS_STATUS_RESET);
		Check(reset.environment == vector<string> {"18"} && reset.values == vector<string> {"memory"}, "a reset");
		Check(mars.Batch(0, "SELECT a FROM #t").errors == numbers {208}, "is one for all sessions");
	}
	{
		// a transaction of the client's library is one for all sessions
		MarsClient mars(door, 3);
		Check(mars.Transaction(0, 5).environment == vector<string> {"8"}, "begin");
		mars.Batch(0, "CREATE TABLE sales.big AS SELECT range::INTEGER AS x FROM range(100000)");
		mars.SendBatch(0, "SELECT x FROM sales.big");
		for (idx_t i = 0; i < 20; i++) {
			Check(mars.Batch(1, "INSERT INTO sales.o VALUES (1)").errors.empty(), "a write beside a reader");
		}
		Check(mars.Batch(2, "SELECT count(*)::INTEGER AS x FROM sales.o").values[0] == "21", "seen by the third");
		Check(mars.Batch(1, "SELECT CAST(@@TRANCOUNT AS int) AS x").values[0] == "1", "@@TRANCOUNT");
		Check(mars.ReadAnswer(0).rows == 100000, "the reader reads on");
		auto end = mars.Transaction(1, 8);
		Check(end.environment == vector<string> {"10"} && mars.client.descriptor == 0, "rollback");
		Check(mars.Batch(0, "SELECT count(*)::INTEGER AS x FROM sales.o").values[0] == "1", "of all sessions");

		// in the way of an open request
		mars.SendBatch(0, MANY_ROWS);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		Check(mars.Transaction(1, 5).errors == numbers {3988}, "3988");
		mars.ReadAnswer(0);
		mars.Transaction(1, 5);
		mars.Batch(1, "INSERT INTO sales.o VALUES (1)");
		mars.SendBatch(0, MANY_ROWS + " INSERT INTO sales.o VALUES (2)");
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		auto refused = mars.Transaction(1, 7);
		Check(refused.errors == numbers {3981} && refused.environment == vector<string> {"10"}, "3981");
		auto lost = mars.ReadAnswer(0);
		Check(lost.rows == 100000 && lost.errors == numbers {3998}, "a request that lost its transaction ends");
		Check(mars.Batch(0, "SELECT count(*)::INTEGER AS x FROM sales.o").values[0] == "1",
		      "and writes nothing outside of it");
		mars.Transaction(1, 5);
		mars.SendBatch(0, LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		mars.SendBatch(1, "SELECT 1::INTEGER AS x");
		mars.Send(1, 6, TdsBytes());
		Check(mars.ReadAnswer(1).done.back() == TDS_DONE_ATTENTION, "a cancel of a request that waits for its turn");
		mars.Send(0, 6, TdsBytes());
		Check(mars.ReadAnswer(0).done.back() == TDS_DONE_ATTENTION, "a cancel in a transaction");
		mars.Transaction(0, 8);

		// a transaction of a batch ends with it
		auto batch = mars.Batch(0, "BEGIN TRAN INSERT INTO sales.o VALUES (1) COMMIT");
		Check(batch.errors.empty() && batch.environment.empty(), "a transaction inside a batch");
		auto left = mars.Batch(0, "BEGIN TRAN INSERT INTO sales.o VALUES (1)");
		Check(left.errors == numbers {3997} && left.environment.empty() && left.done.back() == TDS_DONE_ERROR, "3997");
		auto broken = mars.Batch(0, "BEGIN TRAN INSERT INTO sales.o VALUES (1) SELECT CAST('x' AS int) COMMIT");
		Check(broken.errors == numbers {245} && broken.done.back() == TDS_DONE_ERROR, "the error alone, no 3997");
		Check(mars.Batch(1, "SELECT count(*)::INTEGER AS x FROM sales.o").values[0] == "2", "is rolled back");
		mars.Transaction(0, 5);
		Check(mars.Batch(1, "BEGIN TRAN COMMIT").errors.empty() && mars.client.descriptor != 0, "nested in T-SQL");
		Check(mars.Batch(1, "COMMIT USE sales SELECT DB_NAME()").values == vector<string> {"sales"} &&
		          mars.client.descriptor == 0 && mars.Batch(0, "SELECT x FROM o").errors.empty(),
		      "the environment outlives the transaction");
	}
	{
		MarsClient mars(door);
		// USE of a schema in the default database
		mars.Batch(0, "CREATE SCHEMA app CREATE TABLE app.only_there (a int)");
		Check(mars.Batch(0, "USE app").errors.empty() && mars.Batch(1, "SELECT a FROM only_there").errors.empty(),
		      "a schema of the default database");
		// a rollback does not wait for the query of another session
		mars.Transaction(1, 5);
		mars.SendBatch(0, LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		Check(Seconds([&] { mars.Transaction(1, 8); }) < 5 && mars.client.descriptor == 0, "a rollback beside a query");
		Check(!mars.ReadAnswer(0).errors.empty(), "ends the query");
		mars.Transaction(1, 5);
		mars.SendBatch(0, LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		Check(mars.Batch(1, "ROLLBACK").environment == vector<string> {"10"}, "in T-SQL too");
		mars.ReadAnswer(0);
		mars.Transaction(1, 5);
		mars.SendBatch(0, LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		Check(Seconds([&] { mars.Batch(1, "/* undo */ IF @@TRANCOUNT > 0 ROLLBACK"); }) < 5 &&
		          mars.client.descriptor == 0,
		      "however it is written");
		mars.ReadAnswer(0);
		// a closed session is no pending request (3981), but closing it during its query is a cancel (3930)
		for (idx_t i = 0; i < 50; i++) {
			const bool sends_rows = i % 2 == 0;
			mars.Transaction(1, 5);
			mars.SendBatch(0, MANY_ROWS);
			if (sends_rows) {
				// the first frame may only say that the request has arrived
				for (auto received = mars.sessions[0].received; mars.sessions[0].received == received;) {
					mars.ReadFrame(0);
				}
			} else {
				std::this_thread::sleep_for(std::chrono::microseconds(i * 100));
			}
			mars.Frame(4, 0);
			auto commit = mars.Transaction(1, 7);
			Check(commit.errors.empty() || (!sends_rows && commit.errors == numbers {3930}),
			      "a COMMIT after a session closed: " + commit.error_text);
			if (!commit.errors.empty()) {
				mars.Transaction(1, 8);
			}
			Check(mars.client.descriptor == 0, "the transaction is over");
			while (!mars.sessions[0].ended) {
				mars.ReadFrame(0);
			}
			mars.Open(0);
		}
	}
	{
		// a rollback after a reset that kept the transaction renews the temporary objects of every session, and one of
		// them begins or ends a request at that moment
		MarsClient mars(door);
		const string count = "SELECT count(*)::INTEGER AS x FROM range(1000)";
		for (idx_t i = 0; i < 150; i++) {
			mars.Batch(1, "SELECT 1::INTEGER AS x");
			mars.Transaction(0, 5);
			auto kept = mars.Batch(0, "SELECT 1::INTEGER AS x", TDS_STATUS_LAST | TDS_STATUS_RESET_KEEP_TRANSACTION);
			Check(kept.errors.empty() && mars.client.descriptor != 0, "a reset keeps the transaction");
			mars.Batch(0, "CREATE TABLE #kept (a int)");
			const bool within = i % 2 == 0;
			mars.Send(1, 1, Client::BatchMessage(count, within ? mars.client.descriptor : 0));
			std::this_thread::sleep_for(std::chrono::microseconds(i % 30 * 20));
			Check(mars.Transaction(0, 8).environment == vector<string> {"10"}, "a rollback after it");
			auto beside = mars.ReadAnswer(1);
			Check(beside.values == vector<string> {"1000"} || !beside.errors.empty(), "a request beside the rollback");
			Check(mars.Batch(1, "SELECT a FROM #kept").errors == numbers {208}, "the temporary objects are gone");
		}
	}
	{
		// a call puts back what it set, also when another session has ended its transaction
		MarsClient mars(door);
		for (idx_t i = 0; i < 20; i++) {
			mars.Transaction(1, 5);
			mars.Send(0, 3, Rpc(uint16_t(10)).Add("SET NOCOUNT ON; " + LONG_QUERY).Message(mars.client.descriptor));
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			mars.Transaction(1, 8);
			for (idx_t beside = 0; beside < 5; beside++) {
				mars.Batch(1, "SELECT 1::INTEGER AS x");
			}
			Check(!mars.ReadAnswer(0).errors.empty(), "the call lost its transaction");
			Check(mars.Batch(0, "SELECT 1::INTEGER AS x").done == vector<uint16_t> {TDS_DONE_COUNT}, "NOCOUNT is off");
		}
	}
	{
		// nor does a request beside a call take what the call has set, and leave it to the session. The call ends its
		// transaction itself, before the other one begins or after
		MarsClient mars(door);
		for (idx_t i = 0; i < 20; i++) {
			mars.Transaction(1, 5);
			mars.Send(0, 3,
			          Rpc(uint16_t(10))
			              .Add("SET NOCOUNT ON; SELECT count(*) AS x FROM range(20000000); ROLLBACK; "
			                   "SELECT count(*) AS x FROM range(20000000)")
			              .Message(mars.client.descriptor));
			std::this_thread::sleep_for(std::chrono::milliseconds(i % 5 * 5));
			mars.Send(1, 1, Client::BatchMessage("SELECT count(*)::INTEGER AS x FROM range(200000000)", 0));
			Check(mars.ReadAnswer(0).errors.empty(), "a call that rolls back");
			auto beside = mars.ReadAnswer(1);
			// 3989: the transaction was still open
			Check(beside.errors == numbers {3989} || beside.done == vector<uint16_t> {TDS_DONE_COUNT},
			      "NOCOUNT is off beside it");
			Check(mars.Batch(0, "SELECT 1::INTEGER AS x").done == vector<uint16_t> {TDS_DONE_COUNT},
			      "NOCOUNT is off after it");
		}
	}
	{
		// two calls beside one another: each keeps what it has set, whoever ends first, and nothing stays
		for (uint16_t first : {0, 1}) {
			MarsClient mars(door, 3);
			mars.Transaction(2, 5);
			const auto descriptor = mars.client.descriptor;
			mars.Send(0, 3, Rpc(uint16_t(10)).Add(string("SET NOCOUNT ON; ") + MANY_ROWS).Message(descriptor));
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			mars.Send(
			    1, 3,
			    Rpc(uint16_t(10)).Add(string("USE sales; ") + MANY_ROWS + "; SELECT x FROM o").Message(descriptor));
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			mars.ReadAnswer(first);
			auto other = mars.ReadAnswer(1 - first);
			Check(other.errors.empty(), "a call keeps its database: " + other.error_text);
			auto after = mars.Batch(2, "SELECT DB_NAME() AS x");
			Check(after.values == vector<string> {"memory"}, "the database is the client's again");
			Check(after.done == vector<uint16_t> {TDS_DONE_COUNT}, "and NOCOUNT is off");
			mars.Transaction(2, 8);
		}
	}
	{
		// a COMMIT and a write of another session at the same moment
		MarsClient mars(door);
		mars.Batch(0, "CREATE TABLE sales.race (a int)");
		idx_t expected = 0;
		for (idx_t i = 0; i < 300; i++) {
			mars.Transaction(1, 5);
			auto descriptor = mars.client.descriptor;
			mars.Send(0, 1, Client::BatchMessage("INSERT INTO sales.race VALUES (1)", descriptor));
			std::this_thread::sleep_for(std::chrono::microseconds(i % 50 * 10));
			auto committed = mars.Transaction(1, 7).errors.empty();
			auto written = mars.ReadAnswer(0).errors.empty();
			expected += committed && written;
		}
		Check(mars.Batch(0, "SELECT count(*)::INTEGER AS x FROM sales.race").values[0] == to_string(expected),
		      "nothing is written outside of the transaction");
	}
	{
		// a session is closed in a call, while another request has the turn: what the call has set does not stay
		MarsClient mars(door);
		mars.Transaction(1, 5);
		mars.Send(0, 3, Rpc("sp_executesql").Add("USE sales " + MANY_ROWS).Message(mars.client.descriptor));
		// its rows wait for the client
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		mars.SendBatch(1, "SELECT count(*)::INTEGER AS x FROM range(1000000000) r(i) WHERE i % 7 = 3");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		mars.Frame(4, 0);
		Check(mars.ReadAnswer(1).rows == 1, "a request beside it goes on");
		Check(mars.Batch(1, "SELECT DB_NAME()").values == vector<string> {"memory"}, "the USE of a closed session");
		mars.Transaction(1, 8);
	}
	{
		// sessions come and go
		MarsClient mars(door, 32);
		for (idx_t i = 0; i < 100; i++) {
			if (i % 2 == 0) {
				mars.SendBatch(5, i % 4 == 0 ? LONG_QUERY : MANY_ROWS);
			}
			mars.Frame(4, 5);
			while (!mars.sessions[5].ended) {
				mars.ReadFrame(0);
			}
			mars.Open(5);
			Check(mars.Batch(5, "SELECT 1::INTEGER AS x").rows == 1, "a session opened again");
		}
		for (uint16_t id = 0; id < 32; id++) {
			mars.SendBatch(id, "SELECT range::INTEGER AS x FROM range(10000)");
		}
		for (uint16_t id = 0; id < 32; id++) {
			Check(mars.ReadAnswer(id).rows == 10000, "32 readers at once");
		}
		mars.Open(32);
		try {
			mars.Batch(32, "SELECT 1");
			Check(false, "too many sessions");
		} catch (std::exception &) {
		}
	}
	// frames that are none
	const vector<std::function<void(MarsClient &)>> damages = {
	    [](MarsClient &mars) { mars.Frame(1, 0); },
	    [](MarsClient &mars) { mars.Frame(16, 0); },
	    [](MarsClient &mars) { mars.Frame(8, 9, TdsBytes(20)); },
	    [](MarsClient &mars) { mars.Frame(8, 0, TdsBytes(20)); },
	    [](MarsClient &mars) { mars.Frame(8, 0); },
	    [](MarsClient &mars) {
		    mars.sessions[0].sent = 1;
		    mars.SendBatch(0, "SELECT 1");
	    },
	    [](MarsClient &mars) { mars.client.SendBatch("SELECT 1"); },
	    [](MarsClient &mars) {
		    mars.careful = false;
		    // over the window: the first request runs, so nothing is acknowledged
		    for (idx_t i = 0; i < 20; i++) {
			    mars.SendBatch(0, LONG_QUERY);
		    }
	    }};
	for (idx_t i = 0; i < damages.size(); i++) {
		MarsClient mars(door);
		bool ended = false;
		try {
			damages[i](mars);
			while (true) {
				mars.ReadFrame(0);
			}
		} catch (std::exception &) {
			ended = true;
		}
		Check(ended, "damage " + to_string(i));
	}
	// a client that asked for MARS and does not use it
	Client plain(door);
	LoginOptions options;
	options.mars = true;
	plain.SignIn(options);
	Check(plain.Batch("BEGIN TRAN").begun != 0 && plain.Batch("ROLLBACK").errors.empty(), "plain packets after all");
	// closed windows and waiting requests do not hold the end
	MarsClient stuck(door);
	stuck.Transaction(0, 5);
	stuck.SendBatch(0, MANY_ROWS);
	stuck.SendBatch(1, LONG_QUERY);
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	Check(Seconds([&] { server.Stop(); }) < 5, "a door with stuck sessions stops");
}

//! What TLS writes by itself waits for the next answer. One who asks for nothing else must not make it grow
static void TestKeyUpdates() {
	Server server;
	for (auto signed_in : {false, true}) {
		Client client(server.port);
		LoginOptions options;
		options.strict = true;
		if (signed_in) {
			client.SignIn(options);
			for (idx_t i = 0; i < 20; i++) {
				client.AskForNewKey();
			}
			Check(client.Batch("SELECT 1::INTEGER AS x").values == vector<string> {"1"},
			      "a client that renews its keys");
		} else {
			client.StartTls(false, true);
		}
		bool ended = false;
		auto time = Seconds([&] {
			try {
				for (idx_t i = 0; i < 100000; i++) {
					client.AskForNewKey();
				}
				Check(client.Batch("SELECT 1::INTEGER AS x").values.empty(), "unreachable");
			} catch (std::exception &) {
				ended = true;
			}
		});
		Check(ended && time < 10, "a client that only renews its keys is sent away: " + to_string(time));
	}
}

//! Those who say nothing make room for those who do
static void TestSilentClients() {
	for (auto setup : {"SET GLOBAL tsql_max_connections = 3", "SET GLOBAL tsql_max_connections = 1000"}) {
		// far longer than three logins take under a sanitizer
		Server server(string("SET GLOBAL tsql_login_timeout = 60; ") + setup);
		vector<unique_ptr<Client>> silent;
		const idx_t places = StringUtil::EndsWith(setup, " 3") ? 3 : 100;
		for (idx_t i = 0; i < places; i++) {
			silent.push_back(make_uniq<Client>(server.port));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		vector<unique_ptr<Client>> guests;
		auto time = Seconds([&] {
			for (idx_t i = 0; i < 3; i++) {
				guests.push_back(make_uniq<Client>(server.port));
				try {
					Check(guests.back()->SignIn().login_ack, string("a login beside silent clients: ") + setup);
				} catch (std::exception &ex) {
					Check(false, string("no login beside silent clients: ") + setup + ": " + ex.what());
				}
			}
		});
		Check(time < 25, "and it does not wait for their end: " + to_string(time));
		Check(HangsUp(*silent[0]), "the oldest one went");
		if (places == 100) {
			// the others may still sign in
			Check(silent.back()->SignIn().login_ack, "a client that was slow to begin");
		}
	}
}

//! When all who sign in have said something, the next one waits for the place of one of them
static void TestPlacesBeforeLogin() {
	Server server("SET GLOBAL tsql_login_timeout = 60; SET GLOBAL tsql_max_logins = 2");
	auto one = make_uniq<Client>(server.port);
	one->StartTls(false, true);
	Client two(server.port);
	two.StartTls(false, true);
	Client next(server.port);
	atomic<bool> is_in {false};
	std::thread signs_in([&] {
		try {
			is_in = next.SignIn().login_ack;
		} catch (std::exception &) {
			// it is not in
		}
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	Check(!is_in, "a client waits while others are before their login");
	one.reset();
	signs_in.join();
	Check(is_in, "and gets the place of one that left");
}

static string DoorLog(Server &server);
static bool LogSays(Server &server, const string &text);

static void TestAddressShare() {
	Server server("SET GLOBAL tsql_max_logins_per_address = 2; CALL enable_logging(level := 'warning')");
	auto begin = [&] {
		auto client = make_uniq<Client>(server.port);
		client->StartTls(false, true);
		return client;
	};
	// those who have signed in do not count
	Client first(server.port);
	Check(first.SignIn().login_ack, "the first one");
	auto one = begin();
	auto two = begin();
	Client third(server.port);
	Check(HangsUp(third), "a third one at once");
	Check(LogSays(server, "too many clients of this address"), "the log says why");
	one.reset();
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	Client silent(server.port);
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	Client next(server.port);
	Check(next.SignIn().login_ack, "a place of its own address, whose client was silent");
	Check(HangsUp(silent), "that one went");
}

//! A client that left has no password to check any more
static void TestPasswordOfNobody() {
	TdsListener listener("127.0.0.1", 0);
	for (auto says_something : {false, true}) {
		auto client = Dial(listener.Port());
		auto socket = listener.Accept(5000);
		Check(!socket->Left(), "a client that waits");
		if (says_something) {
			uint8_t byte = 0x15;
			client->Send(&byte, 1);
			Check(socket->Peek() == byte && !socket->Left(), "a client that speaks");
		}
		TdsPasswordChecks checks(1);
		checks.Begin(*socket);
		std::string reason;
		std::thread waiting([&] {
			try {
				checks.Begin(*socket);
			} catch (TdsDisconnect &ex) {
				reason = ex.what();
			}
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		client.reset();
		waiting.join();
		Check(reason == "the client left", "one that leaves while it waits: " + reason);
		checks.End();
		bool had_turn = true;
		try {
			checks.Begin(*socket);
		} catch (TdsDisconnect &) {
			had_turn = false;
		}
		Check(!had_turn, "one that has left before its turn");
	}
}

//! A client that does not read its answer and then sends what is no packet
static void TestDamageBesideAnswer() {
	Server server("SET GLOBAL tsql_max_connections = 1");
	Client stuck(server.port);
	stuck.SignIn();
	stuck.SendBatch("SELECT REPLICATE('x', 8000) AS x FROM range(100000)");
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	stuck.Send(TdsBytes(8));
	std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	Client next(server.port);
	bool is_in = false;
	try {
		is_in = next.SignIn().login_ack;
	} catch (std::exception &) {
		// no place for it
	}
	Check(is_in, "it leaves its place, though nobody reads the answer");
}

//! A slow client at each step of a login makes room too
static void TestSlowClients() {
	using begin_t = std::function<void(Client &)>;
	const vector<pair<string, begin_t>> beginnings {{"a byte",
	                                                 [](Client &client) {
		                                                 client.Send(TdsBytes {0x12});
	                                                 }},
	                                                {"a part of TLS",
	                                                 [](Client &client) {
		                                                 client.Send(TdsBytes {0x16, 3, 1, 2, 0, 1});
	                                                 }},
	                                                {"PRELOGIN and TLS", [](Client &client) {
		                                                 client.StartTls(false, true);
	                                                 }}};
	for (const string places : {"tsql_max_logins = 3", "tsql_max_connections = 3"}) {
		for (auto &beginning : beginnings) {
			const auto what = beginning.first + ", " + places;
			Server server("SET GLOBAL tsql_login_timeout = 120; SET GLOBAL " + places +
			              "; CALL enable_logging(level := 'warning')");
			vector<unique_ptr<Client>> slow;
			for (idx_t i = 0; i < 3; i++) {
				slow.push_back(make_uniq<Client>(server.port));
				beginning.second(*slow.back());
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			Client next(server.port);
			auto time = Seconds([&] {
				try {
					Check(next.SignIn().login_ack, "a login beside slow clients: " + what);
				} catch (std::exception &ex) {
					Check(false, "no login beside slow clients: " + what + ": " + ex.what());
				}
			});
			Check(time < 40, "long before the end of their time: " + what + " " + to_string(time));
			// not only because it waits for an answer in vain
			time = Seconds([&] { Check(HangsUp(*slow[0]), "the first one hangs up: " + what); });
			Check(time < 10, "the first one went: " + what);
			Check(LogSays(server, "made room for another client"), "the log says why");
			Check(next.Batch("SELECT 1::INTEGER AS x").rows == 1, "who has signed in stays");
		}
	}
	// nobody waits: nobody has to go
	Server calm("SET GLOBAL tsql_login_timeout = 120; SET GLOBAL tsql_max_logins = 2; "
	            "CALL enable_logging(level := 'warning')");
	Client one(calm.port);
	one.StartTls(false, true);
	Client two(calm.port);
	two.StartTls(false, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(3000));
	Check(!StringUtil::Contains(DoorLog(calm), "made room"), "a slow client that is in nobody's way");
	// 0: it may take all of its time
	Server patient("SET GLOBAL tsql_login_timeout = 120; SET GLOBAL tsql_max_logins = 1; "
	               "SET GLOBAL tsql_login_grace = 0; CALL enable_logging(level := 'warning')");
	Client first(patient.port);
	first.StartTls(false, true);
	Client second(patient.port);
	second.Send(TdsBytes {0x12});
	std::this_thread::sleep_for(std::chrono::milliseconds(3000));
	Check(!StringUtil::Contains(DoorLog(patient), "made room"), "without a grace nobody has to go");
}

//! When all places for clients that get a token are taken, the address with the most gives one up
static void TestTokenPlaces() {
	Server server;
	TdsTokenWaits waits;
	vector<unique_ptr<TdsSocket>> sockets;
	vector<unique_ptr<TdsTokenWaits::Place>> places;
	auto takes = [&](const string &host) {
		sockets.push_back(Dial(server.port));
		places.push_back(make_uniq<TdsTokenWaits::Place>(waits, host, *sockets.back(), 4));
		return places.back()->taken;
	};
	auto killed = [&](idx_t i) {
		try {
			sockets[i]->NextWait();
			return false;
		} catch (TdsDisconnect &) {
			return true;
		}
	};
	Check(takes("fe80::1") && takes("a") && takes("a") && takes("a"), "there are places");
	Check(!takes("a") && !killed(1), "one more of the same address is refused");
	Check(takes("b") && killed(1) && !killed(0) && !killed(2), "another takes the place of the first of them");
	Check(!takes("b"), "who would have as many as it is refused");
	Check(takes("c") && killed(2), "until everybody has one");
	Check(!takes("d") && !killed(3), "then nobody gives one up");
	places[0].reset();
	Check(takes("d"), "a place that is free again");
}

static void TestStrangers() {
	TestPasswordOfNobody();
	TestAddressShare();
	TestKeyUpdates();
	TestSilentClients();
	TestPlacesBeforeLogin();
	TestSlowClients();
	TestTokenPlaces();
	TestDamageBesideAnswer();
}

static void TestLimits() {
	Server server("SET GLOBAL tsql_login_timeout = 1; SET GLOBAL tsql_max_connections = 2");
	Client silent(server.port);
	auto time = Seconds([&] { Check(HangsUp(silent), "a silent client"); });
	Check(time > 0.5 && time < 4, "a silent client is dropped after the timeout");
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	Client first(server.port);
	first.SignIn();
	auto leaving = make_uniq<Client>(server.port);
	leaving->SignIn();
	for (idx_t i = 0; i < 5; i++) {
		leaving.reset();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		leaving = make_uniq<Client>(server.port);
		Check(leaving->SignIn().login_ack, "the place of a client that left is free");
	}
	leaving.reset();
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	Client second(server.port);
	second.SignIn();
	{
		Client third(server.port);
		bool refused = false;
		try {
			third.SignIn();
		} catch (std::exception &) {
			refused = true;
		}
		Check(refused, "one client too many");
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(1200));
	Check(first.Batch("SELECT 1::INTEGER AS x").rows == 1, "the timeout is only for the login");

	Server busy("SET GLOBAL tsql_login_timeout = 2");
	vector<unique_ptr<Client>> waiting;
	for (idx_t i = 0; i < 100; i++) {
		waiting.push_back(make_uniq<Client>(busy.port));
	}
	Client next(busy.port);
	Check(next.SignIn().login_ack, "a client waits while a hundred are before their login");
}

//! What DuckDB counts for the door
static int64_t Held(Server &server) {
	auto result = Run(*server.con, "SELECT memory_usage_bytes::BIGINT FROM duckdb_memory() WHERE tag = 'EXTENSION'");
	return result->Fetch()->GetValue(0, 0).GetValue<int64_t>();
}

//! Whether the door comes to hold between these many bytes, soon
static bool Holds(Server &server, int64_t least, int64_t most) {
	for (idx_t i = 0; i < 500; i++) {
		auto held = Held(server);
		if (held >= least && held <= most) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	std::cerr << "held: " << Held(server) << " bytes" << std::endl;
	return false;
}

//! All the door holds for its clients is counted by DuckDB, bounded by memory_limit, and given back
static void TestMemory() {
	const int64_t mb = 1000000;
	const string rows = "QUACK SELECT repeat('x', 8000) || range AS x FROM range(100000)";
	// the counter of a thread may keep back this much
	const int64_t slack = 2 * mb;
	Server server("SET threads = 2");
	{
		Client client(server.port);
		client.SignIn();
		Check(Holds(server, -slack, slack), "a client that does nothing holds nothing");
		client.SendBatch(rows);
		Check(Holds(server, 10 * mb, 80 * mb), "rows that wait for their reader are counted");
	}
	Check(Holds(server, -slack, slack), "nothing is left of a client that went");
	{
		Client client(server.port);
		client.SignIn();
		client.SendBatch("QUACK SELECT repeat('x', 50000000) AS x");
		Check(Holds(server, 100 * mb, 180 * mb), "a large value is counted, as DuckDB's and as encoded");
	}
	Check(Holds(server, -slack, slack), "nothing is left of a large value");
	// small values whose text is long: the name of a field, the label of an ENUM
	const string longest(100000, 'n');
	const string field = "struct_pack(\"" + longest + "\" := range)";
	for (auto &value : {field, "'" + longest + "'::ENUM ('" + longest + "')"}) {
		const string sql = "QUACK SELECT " + value + " AS x FROM range(2048)";
		Client client(server.port);
		client.SignIn();
		client.SendBatch(sql);
		int64_t most = 0;
		for (idx_t i = 0; i < 50; i++) {
			most = MaxValue(most, Held(server));
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		// how much of a piece waits is for the network to say: Windows takes more of it than the others
		Check(most > 0 && most < 20 * mb, "texts are made as they are read, " + to_string(most) + " bytes held");
		Client reads(server.port);
		reads.SignIn();
		Check(reads.Batch(sql).rows == 2048, "and none is lost");
	}
	Check(Holds(server, -slack, slack), "nothing is left of texts");
	{
		Client client(server.port);
		client.SignIn();
		client.SendBatch(rows);
		client.SendPacket(6, TdsBytes());
		client.ReadMessage();
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "a query after a cancel");
		Check(Holds(server, -slack, slack), "nothing is left of a cancelled query");
	}
	{
		Client client(server.port);
		client.SignIn();
		// half of a request
		auto body = Client::BatchMessage("SELECT 1 AS x --" + string(5000000, 'x'));
		for (idx_t at = 0; at + 4000 <= body.size() / 2; at += 4000) {
			auto from = body.begin() + static_cast<int64_t>(at);
			client.SendPacket(1, TdsBytes(from, from + 4000), 0);
		}
		Check(Holds(server, 5 * mb, 12 * mb), "a request on its way is counted");
	}
	Check(Holds(server, -slack, slack), "nothing is left of half a request");
	{
		Client client(server.port);
		client.SignIn();
		const string text = "SELECT 1::INTEGER AS x --" + string(3900, 'x');
		for (idx_t i = 0; i < 1000; i++) {
			auto prepared = client.Call(Rpc("sp_prepare").AddNull("", 1).Add("").Add(text));
			Check(prepared.errors.empty() && prepared.handle, "sp_prepare");
		}
		Check(Holds(server, 3 * mb, 6 * mb), "the texts of handles are counted");
	}
	Check(Holds(server, -slack, slack), "nothing is left of handles");
}

//! Where DuckDB has no room the client gets an error and stays
static void TestNoMemory() {
	using numbers = vector<uint32_t>;
	Server server("SET threads = 2; SET memory_limit = '60MB'; SET temp_directory = ''");
	Client client(server.port);
	client.SignIn();
	auto text = "SELECT 1::INTEGER AS x --" + string(6000000, 'x');
	Check(client.Batch(text).errors.empty(), "a request DuckDB has room for");
	Check(client.Batch(text + string(24000000, 'x')).errors == numbers {701}, "a request without room");
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "a query after a refused request");
	auto large = client.Batch("QUACK SELECT repeat('x', 70000000) AS x");
	Check(large.errors == numbers {701}, "a value without room: " + large.error_text);
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "a query after a refused value");
	// a value DuckDB holds once is copied for each row
	const string repeated = "repeat('x', 100000)";
	for (auto &value : {repeated, "[" + repeated + "]", "{'a': " + repeated + "}",
	                    "[" + repeated + ", 'y']::VARCHAR[2]", "CASE WHEN range >= 0 THEN " + repeated + " END",
	                    // which has the names of its fields in each row
	                    "struct_pack(\"" + string(100000, 'n') + "\" := range)::VARIANT"}) {
		auto rows = client.Batch("QUACK SELECT " + value + " AS x FROM range(2048)");
		Check(rows.errors == numbers {701}, "a repeated value without room: " + value.substr(0, 40) + rows.error_text);
	}
	// clients that do not read cannot take more than there is
	vector<unique_ptr<Client>> slow;
	for (idx_t i = 0; i < 8; i++) {
		slow.push_back(make_uniq<Client>(server.port));
		slow.back()->SignIn();
		slow.back()->SendBatch("QUACK SELECT repeat('x', 8000) || range AS x FROM range(100000)");
	}
	std::this_thread::sleep_for(std::chrono::seconds(1));
	Check(Held(server) < 80000000, "clients that do not read stay within the limit");
	Check(client.Batch("BEGIN TRANSACTION; COMMIT").errors.empty(), "a transaction without room");
	for (idx_t i = 0; i < 20; i++) {
		// what a library asks when it connects, and a short answer
		Client late(server.port);
		Check(late.SignIn().login_ack, "a login without room");
		for (auto &sql :
		     {"SET ANSI_NULLS ON; SET QUOTED_IDENTIFIER ON", "SELECT @@SPID AS x", "SELECT x FROM sales.o"}) {
			auto answer = late.Batch(sql);
			Check(answer.errors.empty(), string(sql) + " without room: " + answer.error_text);
		}
	}
	slow.clear();
	Check(Holds(server, -2000000, 2000000), "nothing is left of them");
	Check(client.Batch(MANY_ROWS).rows == 100000, "there is room again");
}

//! What takes long, or much, only when there are many of it
static void TestRequests() {
	using numbers = vector<uint32_t>;
	const int64_t mb = 1000000;
	const uint16_t executesql = 10;
	const uint16_t unprepare = 15;
	Server server("SET threads = 2");
	Client client(server.port);
	client.SignIn();
	auto variable = [](idx_t i) {
		return "@v" + to_string(i);
	};
	auto declared = [&](idx_t count) {
		return Listed(count, ",", [&](idx_t i) { return variable(i) + " int = " + to_string(i); });
	};
	{
		// the text goes to DuckDB between two tags that are not in it
		for (string end :
		     {"$", "$tsql", "$tsql$", "$tsql0", "$tsql0$", "$tsql$ $tsql0$ $tsql01$ $tsql1", "$tsqlx$tsql"}) {
			Check(client.Batch("SELECT 1::INTEGER AS x --" + end).rows == 1, "a text that ends with " + end);
		}
		auto tags = Listed(100000, "", [](idx_t i) { return "$tsql" + to_string(i) + "$"; });
		Check(client.Batch("SELECT 1::INTEGER AS x --$tsql$" + tags).rows == 1, "a text full of tags");
	}
	{
		// SQL Server has a limit for values, and none for declarations
		const idx_t count = 3000;
		Rpc rpc(executesql);
		rpc.AddLong("SELECT @v0 + @v2999 AS x").AddLong(declared(count));
		for (idx_t i = 0; i < 2000; i++) {
			rpc.Add(static_cast<int32_t>(i), variable(count - 1 - i));
		}
		auto answer = client.Call(rpc);
		Check(answer.values == vector<string> {"0"}, "values by name, in another order: " + answer.error_text);
		const idx_t many = 500;
		auto statements = Listed(many, ";", [](idx_t) { return string("SELECT @v1 AS x"); });
		Check(client.Call(Rpc(executesql).AddLong(statements).AddLong(declared(count))).rows == many,
		      "many statements beside many variables");
		Check(client.Call(Rpc(executesql).AddLong(statements + ";SELECT @w AS x").AddLong(declared(count))).errors ==
		          numbers {137},
		      "one of them is not declared");
		Check(client.Call(Rpc("sp_describe_first_result_set").AddLong(statements).AddLong(declared(count))).rows == 1,
		      "their columns");
		auto undeclared = Listed(count, " AND ", [&](idx_t i) { return variable(i) + " = CAST(1 AS int)"; });
		Check(client.Call(Rpc("sp_describe_undeclared_parameters").AddLong("SELECT 1 AS x WHERE " + undeclared)).rows ==
		          count,
		      "many parameters described");
	}
	{
		// a text without an end to compare with, and a cancel
		client.SendBatch("QUACK SELECT tsql_like(repeat('a', 2000000), '%' || repeat('a', 1000000) || '[b]') AS x");
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		client.SendPacket(6, TdsBytes());
		client.ReadMessage();
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "LIKE is cancelled");
	}
	Check(Holds(server, -2 * mb, 2 * mb), "nothing is held yet");
	{
		auto declarations = declared(5000);
		for (idx_t i = 0; i < 10; i++) {
			auto prepared = client.Call(Rpc("sp_prepare").AddNull("", 1).AddLong(declarations).Add("SELECT 1 AS x"));
			Check(prepared.errors.empty() && prepared.handle, "sp_prepare");
		}
		Check(Holds(server, 5 * mb, 20 * mb), "the declarations of handles are counted");
	}
	{
		// a call of 7 bytes takes hundreds
		Rpc many(unprepare);
		for (idx_t i = 1; i < 300000; i++) {
			many.Next(unprepare);
		}
		Run(*server.con, "SET memory_limit = '60MB'");
		Check(client.Call(many).errors == numbers {701}, "calls without room");
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "a query after them");
		Run(*server.con, "SET memory_limit = '2GB'");
		client.SendLong(3, many.Message(client.descriptor));
		Check(Holds(server, 60 * mb, 300 * mb), "calls are counted");
		client.SendPacket(6, TdsBytes());
		client.ReadMessage();
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "a query after a cancel");
	}
}

//! A database that closes meanwhile
static void TestMemoryAtTheEnd() {
	const string rows = "QUACK SELECT repeat('x', 8000) || range AS x FROM range(100000)";
	for (idx_t i = 0; i < 3; i++) {
		auto server = make_uniq<Server>();
		Client reads(server->port);
		reads.SignIn();
		reads.SendBatch(rows);
		Client sends(server->port);
		sends.SignIn();
		for (idx_t packet = 0; packet < 500; packet++) {
			sends.SendPacket(1, TdsBytes(4000, 'x'), 0);
		}
		if (i == 0) {
			Check(Holds(*server, 5000000, 80000000), "both hold memory");
		}
		server.reset();
		Check(HangsUp(sends), "the end of the database ends a request");
	}
}

//! The sizes change how an answer is cut, not what is in it
static void TestSizes() {
	const vector<string> queries = {
	    MANY_ROWS, "QUACK SELECT i AS x, repeat('é', (i % 700)::INTEGER) AS t FROM range(3000) r(i)",
	    "QUACK SELECT repeat('x', 3000000) AS x", "SELECT 1::INTEGER AS x", "SELECT 1::INTEGER AS x WHERE 1 = 0"};
	// whole answers, without the headers of their packets
	vector<Received> expected;
	const vector<std::pair<string, string>> sizes = {
	    {"1MB", "64KB"}, {"1B", "1B"}, {"1KB", "1KB"}, {"10KB", "5000B"}, {"100MB", "1MB"}};
	for (auto &size : sizes) {
		Server server("SET GLOBAL tsql_answer_piece_size = '" + size.first + "'; SET GLOBAL tsql_send_buffer_size = '" +
		              size.second + "'");
		Client client(server.port);
		client.SignIn();
		MarsClient mars(server.port);
		auto &session = mars.sessions[0];
		for (idx_t i = 0; i < queries.size(); i++) {
			const string what = "query " + to_string(i) + " with " + size.first + " and " + size.second;
			client.SendBatch(queries[i]);
			auto answer = client.ReadMessage();
			if (expected.size() == i) {
				expected.push_back(answer);
			}
			Check(answer == expected[i], what);
			mars.SendBatch(0, queries[i]);
			mars.Accept(0);
			while (session.messages.empty()) {
				mars.ReadFrame(0);
			}
			Check(session.messages.front() == expected[i], what + ", MARS");
			session.messages.pop_front();
		}
	}
	Check(expected[0].size() > 400000 && expected[2].size() > 3000000, "the answers are whole");

	Server small("SET GLOBAL tsql_max_request_size = '1MB'");
	Client client(small.port);
	client.SignIn();
	Check(client.Batch("SELECT len('" + string(400000, 'x') + "') AS x").errors.empty(), "a request under the limit");
	bool refused = false;
	try {
		client.SendBatch("SELECT len('" + string(600000, 'x') + "') AS x");
		refused = HangsUp(client);
	} catch (std::exception &) {
		refused = true;
	}
	Check(refused, "a request over the limit");
}

//! With no descriptor left the door waits instead of spinning
static void TestDescriptors() {
#ifndef _WIN32
	Server server;
	auto pending = socket(AF_INET, SOCK_STREAM, 0);
	rlimit before {};
	getrlimit(RLIMIT_NOFILE, &before);
	auto none = before;
	none.rlim_cur = static_cast<rlim_t>(pending) + 1;
	// the numbers below are all taken only if nothing was closed between them
	vector<int> fill;
	for (auto handle = dup(pending); handle >= 0 && handle < pending; handle = dup(pending)) {
		fill.push_back(handle);
	}
	auto above = dup(pending);
	setrlimit(RLIMIT_NOFILE, &none);
	sockaddr_in address {};
	address.sin_family = AF_INET;
	address.sin_port = htons(server.port);
	inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
	Check(connect(pending, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0, "the kernel accepts");
	auto used = [] {
		rusage usage {};
		getrusage(RUSAGE_SELF, &usage);
		return double(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
		       double(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
	};
	auto start = used();
	std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	auto spent = used() - start;
	setrlimit(RLIMIT_NOFILE, &before);
	Check(spent < 0.3, "out of descriptors the door used " + to_string(spent) + " s of a second");
	for (auto handle : fill) {
		close(handle);
	}
	close(above);
	close(pending);
	Client client(server.port);
	Check(client.SignIn().login_ack, "the door goes on");
#endif
}

static void TestDeclarations() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<TestedExtension>();
	Connection connection(db);
	const parser::TsqlGrammars grammars(*connection.context);
	auto types = [&](const string &text) {
		string result;
		for (auto &variable : parser::ParseTsqlVariables(grammars, text)) {
			result += variable.name + " " + variable.type.ToString() +
			          (variable.default_value ? "=" + variable.default_value->ToString() : "") + ";";
		}
		return result;
	};
	auto check = [&](const string &text, const string &expected) {
		auto found = types(text);
		Check(found == expected, text + ": " + found);
	};
	check("", "");
	check("@a int,@b nvarchar(4000), @c VARCHAR ( max ) output", "a INTEGER;b TSQL_NVARCHAR(4000);c VARCHAR;");
	check("@a decimal(10,3), @b numeric, @c dec(5)", "a DECIMAL(10,3);b DECIMAL(18,0);c DECIMAL(5,0);");
	check("@a tinyint, @b bit, @c float, @d float(24), @e real", "a UTINYINT;b BOOLEAN;c DOUBLE;d FLOAT;e FLOAT;");
	check("@a datetime2(0), @b datetime2, @c datetime, @d date, @e time(3), @f datetimeoffset(7)",
	      "a TIMESTAMP_S;b TIMESTAMP;c TIMESTAMP;d DATE;e TIME;f TIMESTAMP WITH TIME ZONE;");
	check("@a uniqueidentifier, @b varbinary(max), @c [sys].[int], @имя sysname",
	      "a UUID;b BLOB;c INTEGER;имя TSQL_NVARCHAR(128);");
	check("@a double precision, @b AS int, /* c */ @c int -- d", "a DOUBLE;b INTEGER;c INTEGER;");
	check("@a varchar(5) = abc, @b varchar(5) = N'NULL', @c int=-1",
	      "a TSQL_NVARCHAR(5)=abc;b TSQL_NVARCHAR(5)=NULL;c INTEGER=-1;");
	check("@a int = 7, @b nvarchar(5) = N'it''s', @c int = NULL, @d int = -1",
	      "a INTEGER=7;b TSQL_NVARCHAR(5)=it's;c INTEGER=NULL;d INTEGER=-1;");
	check("@a varchar, @b nchar(3), @c varchar(4000), @d varchar(4001), @e nvarchar(max)",
	      "a TSQL_NVARCHAR(1);b TSQL_NVARCHAR(3);c TSQL_NVARCHAR(4000);d VARCHAR;e VARCHAR;");

	auto refused = [&](const string &text, uint32_t number) {
		uint32_t found = 0;
		try {
			types(text);
		} catch (TdsError &ex) {
			found = ex.number;
		}
		Check(found == number, text + ": " + to_string(found));
	};
	for (auto text :
	     {"a int", "@a", "@", "@a int,", "@a int @b int", "@a int(", "@a varchar(x)", "@a [int",
	      "@a int = ", "@a int = 'x", "@a int, , @b int", "@a int; DROP TABLE t", "SELECT 1", "@a int SELECT 1",
	      "@a int; @b int", "@a decimal(-1)", "@a decimal(5,)", "@a decimal()", "@a decimal(5,2,1)"}) {
		refused(text, 102);
	}
	refused("@a int, @A int", 134);
	refused("@a nosuch", 2715);
	refused("@a decimal(39)", 2717);
	refused("@a decimal(5,6)", 192);
	refused("@a varchar(8001)", 131);
	refused("@a nvarchar(4001)", 131);
	refused("@a varchar(0)", 1001);
	refused("@a decimal(0)", 1001);
	refused("@a datetime2(8)", 1002);
	refused("@a int(4)", 2716);
}

static void TestCalls() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	const uint16_t executesql = 10;
	const uint16_t prepare = 11;
	const uint16_t execute = 12;
	const uint16_t prepexec = 13;
	const uint16_t unprepare = 15;
	Server server;
	Client client(server.port);
	client.SignIn();
	auto sql = [&](const string &text, const string &declarations) {
		return Rpc(executesql).Add(text).Add(declarations);
	};
	{
		auto answer = client.Call(
		    sql("SELECT @a + 1 AS x; SELECT @b AS y", "@a int, @b nvarchar(10)").Add(5, "@a").Add("ж", "@b"));
		Check(answer.values == texts {"6", "ж"} && answer.errors.empty() && answer.statuses == numbers {0} &&
		          answer.ends == vector<uint8_t> {0xFF, 0xFF, 0xFE} &&
		          answer.done == vector<uint16_t> {0x11, 0x11, 0} && answer.commands.back() == 0xE0 && !answer.handle,
		      "sp_executesql");
		// a value is cut to its declaration. varchar(n) is of the client's code page: six letters are six bytes there
		auto cut = client.Call(sql("SELECT @a AS a, @b AS b, @c AS c", "@a nvarchar(3), @b varchar(6), @c nvarchar")
		                           .Add("Привет", "@a")
		                           .Add("Привет", "@b")
		                           .Add("Привет", "@c"));
		Check(cut.values == texts {"При", "Привет", "П"}, "values cut to the declarations");
		Check(client.Call(sql("SELECT @a AS a", "@a nvarchar(3)").Add(123456, "@a")).errors == numbers {8114},
		      "a number that does not fit");
		Check(client.Call(sql("SELECT @a AS a", "@a nvarchar(3) = N'abcdef'")).values == texts {"abc"},
		      "a default is cut too");
		Check(client.Call(sql("SELECT @b AS x", "@a int, @b int").Add(1).Add(2)).values == texts {"2"}, "by position");
		Check(client.Call(sql("SELECT @A AS x", "@a int = 7")).values == texts {"7"}, "a default");
		Check(client.Call(sql("SELECT @a AS x", "@a int = 7").AddNull("@a", 2)).values == texts {"7"}, "DEFAULT");
		Check(client.Call(sql("SELECT @a AS x", "@a int").AddNull("@a")).values == texts {"NULL"}, "a NULL");
		Check(client.Call(sql("SELECT 1::INTEGER AS x", "@a int").Add(1)).values == texts {"1"}, "an unused value");
		Check(client.Call(Rpc("[master].[sys].[SP_ExecuteSql];1").Add("SELECT 3::INTEGER AS x")).values == texts {"3"},
		      "a call by name");
		Check(client.Call(Rpc(executesql).Add("")).statuses == numbers {0}, "an empty text");
	}
	auto fails = [&](const Rpc &rpc, uint32_t number, const string &what) {
		auto answer = client.Call(rpc);
		Check(answer.errors == numbers {number} && answer.statuses == numbers {number} && answer.values.empty() &&
		          answer.ends.back() == 0xFE && answer.done.back() == TDS_DONE_ERROR,
		      what + ": " + answer.error_text);
	};
	{
		const string one = "SELECT @a AS x";
		fails(sql(one, "@a int"), 8178, "a missing value");
		fails(sql(one, "@a int").AddNull("@a", 2), 8178, "DEFAULT without one");
		fails(sql(one, "@a int").Add(1).Add(2), 8144, "too many values");
		fails(sql(one, "@a int").Add(1, "@a").Add(2, "@a"), 8144, "a value twice");
		fails(sql(one, "@a int").Add("x"), 8114, "a value of another type");
		fails(sql(one, "@b int").Add(1), 137, "an undeclared variable");
		fails(sql(one, "@a nosuch").Add(1), 2715, "an unknown type");
		fails(sql(one, "@a int output").Add(1, "@a", 1), 50000, "OUTPUT");
		fails(sql("SELECT @a = 5", "@a int").Add(1), 102, "an assignment");
		fails(sql("SELECT * FROM nosuch", ""), 208, "an unknown table");
		fails(Rpc(executesql).Add(5), 214, "a text that is a number");
		fails(Rpc(executesql), 201, "no text");
		fails(Rpc("nosuch").Add(1), 2812, "an unknown procedure");
		fails(Rpc(2), 50000, "a cursor");
		Check(client.Batch("SELECT @a AS x").errors == numbers {137}, "a variable of a batch");
	}
	{
		// the declared type wins over what the value is compared with
		client.Batch("CREATE TABLE typed(x int); INSERT INTO typed VALUES (1), (2)");
		Check(client.Call(sql("SELECT x FROM typed WHERE x = @a", "@a decimal(5,2)").Add("1.50")).rows == 0,
		      "a decimal and an int");
		Check(client.Call(sql("SELECT coalesce(@a, 'none') AS x", "@a nvarchar(5)").AddNull("@a")).values ==
		          texts {"none"},
		      "a NULL of a text");
		// whatever is in a text stays in it
		for (string text : {"SELECT '$tsql$' AS x", "SELECT '$tsql$ $tsql0$' AS x --$tsql", "SELECT '$' AS x --$"}) {
			auto answer = client.Batch(text);
			Check(answer.rows == 1 && answer.errors.empty(), text + ": " + answer.error_text);
		}
		// the place of an error is the one in the client's text
		auto wrong = [&](const string &text, const string &line, const string &mark) {
			auto answer = client.Batch(text);
			Check(answer.errors.size() == 1 && StringUtil::EndsWith(answer.error_text, line + "\n" + mark),
			      text + ": " + answer.error_text);
		};
		wrong("SELECT nosuch FROM typed", "LINE 1: SELECT nosuch FROM typed", "               ^^^^^^");
		wrong("SELECT 1 FROM typed WHERE", "LINE 1: SELECT 1 FROM typed WHERE", "                            ^^^^^");
		wrong("SET NOCOUNT OFF\nSELECT nosuch FROM typed", "LINE 2: SELECT nosuch FROM typed", "               ^^^^^^");
	}
	{
		// a name is what EXEC reads, and nothing after it
		client.Batch("CREATE MACRO twice(a, b := 2) AS TABLE SELECT (a * b)::INTEGER AS x");
		for (auto name : {"twice", "[twice]", "main.twice", "[memory].[main].[twice];1", "memory..twice"}) {
			auto answer = client.Call(Rpc(name).Add(21));
			Check(answer.values == texts {"42"}, string(name) + ": " + answer.error_text);
		}
		Check(client.Call(Rpc("twice").Add(5, "@b").Add(3, "@a")).values == texts {"15"}, "by the names of arguments");
		for (auto name : {"twice 1; DROP TABLE typed", "twice; DROP TABLE typed", "", "[twice", "twice @a = 1,"}) {
			fails(Rpc(name).Add(1), 2812, string("no name: ") + name);
		}
		Check(client.Call(Rpc("twice --").Add(4)).values == texts {"8"}, "a comment hides no argument");
		auto injected = client.Call(Rpc("twice").Add(1, "@a = 1; DROP TABLE typed --"));
		Check(injected.errors.size() == 1 && client.Batch("SELECT x FROM typed").rows == 2, "the name of an argument");
		for (auto name : {"master..sp_executesql", "[SP_EXECUTESQL]", "\"sys\".sp_executesql;1"}) {
			Check(client.Call(Rpc(name).Add("SELECT 3::INTEGER AS x")).values == texts {"3"}, name);
		}
	}
	{
		// the next call runs whatever became of the one before
		auto rpc = Rpc(executesql).Add("SELECT 1::INTEGER AS x");
		rpc.Next(executesql).Add("SELECT * FROM nosuch").Next(executesql).Add("SELECT 2::INTEGER AS x");
		auto answer = client.Call(rpc);
		Check(answer.values == texts {"1", "2"} && answer.errors == numbers {208} &&
		          answer.statuses == numbers {0, 208, 0} && answer.done == vector<uint16_t> {0x11, 0x81, 0x83, 0x11, 0},
		      "several calls");
	}
	{
		// what the text sets and creates ends with the call
		auto answer =
		    client.Call(Rpc(executesql).Add("SET NOCOUNT ON; USE sales; SELECT count(*)::INTEGER AS x FROM o"));
		Check(answer.values == texts {"1"}, "SET and USE in a call");
		Check(client.Batch("SELECT DB_NAME()").values == texts {"memory"}, "USE ended");
		Check(client.Batch("SELECT 1::INTEGER AS x").done == vector<uint16_t> {TDS_DONE_COUNT}, "NOCOUNT ended");
		for (idx_t i = 0; i < 2; i++) {
			answer = client.Call(
			    sql("CREATE TABLE #c(x int); INSERT INTO #c VALUES (@a); SELECT x FROM #c", "@a int").Add(4));
			Check(answer.values == texts {"4"}, "a temporary table of a call: " + answer.error_text);
		}
		Check(client.Batch("SELECT x FROM #c").errors == numbers {208}, "it is gone");
		client.Batch("CREATE TABLE #outer(x int)");
		client.Call(Rpc(executesql).Add("INSERT INTO #outer VALUES (1)"));
		Check(client.Call(Rpc(executesql).Add("CREATE TABLE #outer(x int)")).errors.size() == 1, "its name is taken");
		client.Call(Rpc(executesql).Add("SET FMTONLY ON; CREATE TABLE #outer(x int); SET FMTONLY OFF"));
		Check(client.Batch("SELECT x FROM #outer").values == texts {"1"}, "one from outside stays");
	}
	{
		client.Batch("CREATE TABLE p(x int, s varchar(10))");
		auto made =
		    client.Call(Rpc(prepexec).AddNull("", 1).Add("@a int").Add("INSERT INTO p VALUES (@a, 'x')").Add(1));
		Check(made.handle && *made.handle != 0 && made.counts.front() == 1, "sp_prepexec");
		auto handle = static_cast<int32_t>(made.handle.value_or(0));
		for (int32_t i = 2; i < 200; i++) {
			auto more = client.Call(Rpc(execute).Add(handle).Add(i, "@a"));
			Check(more.errors.empty() && more.counts.front() == 1 && !more.handle, "sp_execute");
		}
		Check(client.Batch("SELECT count(*)::INTEGER AS x FROM p").values == texts {"199"}, "all were inserted");
		fails(Rpc(execute).Add(handle), 8178, "sp_execute without a value");
		Check(client.Call(Rpc(unprepare).Add(handle)).statuses == numbers {0}, "sp_unprepare");
		fails(Rpc(execute).Add(handle).Add(1), 8179, "a dropped handle");
		fails(Rpc(unprepare).Add(handle), 8179, "a handle dropped twice");

		auto described =
		    client.Call(Rpc(prepare).AddNull("", 1).Add("@a int").Add("SELECT * FROM p WHERE x = @a").Add(1));
		Check(described.columns == texts {"x", "s"} && described.rows == 0 && described.handle, "sp_prepare");
		handle = static_cast<int32_t>(described.handle.value_or(0));
		client.Batch("ALTER TABLE p ADD y int");
		auto wider = client.Call(Rpc(execute).Add(handle).Add(5));
		Check(wider.columns == texts {"x", "s", "y"} && wider.values == texts {"5", "x", "NULL"},
		      "a table that changed");

		auto several = client.Call(
		    Rpc(prepexec).Add(handle, "", 1).Add("@a int").Add("SELECT @a AS x; SELECT @a + 1 AS x").Add(1));
		Check(several.values == texts {"1", "2"} && several.handle, "several statements");
		fails(Rpc(execute).Add(handle).Add(1), 8179, "the handle given with a new text");
		handle = static_cast<int32_t>(several.handle.value_or(0));
		Check(client.Call(Rpc(execute).Add(handle).Add(8)).values == texts {"8", "9"}, "again");

		auto failed =
		    client.Call(Rpc(prepexec).AddNull("", 1).Add("@a int").Add("SELECT * FROM nosuch WHERE x = @a").Add(1));
		Check(failed.errors == numbers {208, 8180} && failed.statuses == numbers {8180} && failed.handle &&
		          *failed.handle == 0,
		      "a text that cannot be prepared");
		auto division = client.Call(Rpc(prepexec).AddNull("", 1).Add("@a int").Add("SELECT 1/@a AS x").Add(0));
		Check(division.errors == numbers {8134} && division.handle && *division.handle != 0, "a handle after an error");

		// within a transaction, and after it
		client.Transaction(5);
		Check(client.Call(Rpc(execute).Add(handle).Add(3)).values == texts {"3", "4"}, "in a transaction");
		client.Call(sql("INSERT INTO p(x) VALUES (@a)", "@a int").Add(1000));
		client.Transaction(8);
		Check(client.Batch("SELECT count(*)::INTEGER AS x FROM p WHERE x = 1000").values == texts {"0"}, "rolled back");
		client.Transaction(5);
		client.Call(sql("INSERT INTO p(x) VALUES (@a)", "@a int").Add(1001));
		client.Transaction(7);
		Check(client.Batch("SELECT count(*)::INTEGER AS x FROM p WHERE x = 1001").values == texts {"1"}, "committed");

		// a reset ends the handles, by name too
		const uint8_t reset = TDS_STATUS_LAST | TDS_STATUS_RESET;
		Check(client.Call(Rpc(execute).Add(handle).Add(1), reset).errors == numbers {8179}, "a reset");
		handle = static_cast<int32_t>(*client.Call(Rpc(prepare).AddNull("", 1).AddNull().Add("SELECT 1")).handle);
		Check(client.Batch("EXEC sp_reset_connection").errors == numbers {50000}, "a reset in a text");
		client.Batch("CREATE TABLE #r(x int)");
		auto by_name = client.Call(Rpc("sp_reset_connection"));
		Check(by_name.errors.empty() && by_name.statuses == numbers {0}, "sp_reset_connection");
		fails(Rpc(execute).Add(handle), 8179, "a handle after it");
		client.Batch("USE sales");
		auto before = client.Call(Rpc("sp_reset_connection").Next(executesql).Add("SELECT DB_NAME() AS x"));
		Check(before.values == texts {"memory"} && before.statuses == numbers {0, 0},
		      "sp_reset_connection before a call");
		auto late = Rpc(executesql).Add("SELECT 1::INTEGER AS x");
		late.Next(executesql).body.bytes.resize(late.body.bytes.size() - 6);
		auto name = tds::encoding::Utf16LEEncode("sp_reset_connection");
		late.body.WriteUInt16(static_cast<uint16_t>(name.size() / 2));
		late.body.WriteBytes(name.data(), name.size());
		late.body.WriteUInt16(0);
		client.Batch("USE sales");
		client.Transaction(5);
		auto after = client.Call(late);
		Check(after.values == texts {"1"} && after.statuses == numbers {0, 0} && after.environment == texts {"10"} &&
		          client.Batch("SELECT DB_NAME()").values == texts {"memory"},
		      "sp_reset_connection after a call: " + after.error_text);
		// the request stays the only one after its transaction ended
		late = Rpc(executesql).Add("ROLLBACK");
		late.Next(executesql).body.bytes.resize(late.body.bytes.size() - 6);
		late.body.WriteUInt16(static_cast<uint16_t>(name.size() / 2));
		late.body.WriteBytes(name.data(), name.size());
		late.body.WriteUInt16(0);
		client.Transaction(5);
		Check(client.Call(late).errors.empty() && client.Batch("SELECT 1::INTEGER AS x").rows == 1, "and a rollback");
		Check(client.Batch("SELECT * FROM #r").errors == numbers {208}, "a table after it");
		handle = static_cast<int32_t>(*client.Call(Rpc(prepare).AddNull("", 1).AddNull().Add("SELECT 1")).handle);
		client.Transaction(5);
		const uint8_t keep = TDS_STATUS_LAST | TDS_STATUS_RESET_KEEP_TRANSACTION;
		Check(client.Call(Rpc(execute).Add(handle), keep).errors == numbers {8179}, "a reset within a transaction");
		client.Transaction(8);
	}
	{
		// EXEC of the same procedures in a text
		auto answer = client.Batch("EXEC sp_executesql N'SELECT @a AS x', N'@a int', @a = 5; SELECT 6::INTEGER AS x");
		Check(answer.values == texts {"5", "6"} && answer.statuses == numbers {0} &&
		          answer.ends == vector<uint8_t> {0xFF, 0xFE, 0xFD},
		      "EXEC sp_executesql");
		answer = client.Call(sql("EXEC sp_executesql N'SELECT @b AS x', N'@b int', @b = @a", "@a int").Add(9));
		Check(answer.values == texts {"9"}, "a call in a call: " + answer.error_text);
		answer = client.Call(sql("EXEC sp_executesql @a, N'@a nvarchar(200)', @a", "@a nvarchar(200)")
		                         .Add("EXEC sp_executesql @a, N'@a nvarchar(200)', @a"));
		Check(answer.errors == numbers {217}, "a text that calls itself: " + answer.error_text);
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the connection still works");
	}
	{
		auto columns = client.Call(Rpc("sp_describe_first_result_set").Add("SELECT @a AS a, 'x' AS b").Add("@a int"));
		Check(columns.rows == 2 && columns.columns.size() == 39 && columns.values[2] == "a" &&
		          columns.values[5] == "int" && columns.values[39 + 2] == "b" && columns.values[39 + 5] == "varchar(1)",
		      "sp_describe_first_result_set");
		auto fixed =
		    client.Call(Rpc("sp_describe_first_result_set")
		                    .Add("SELECT CAST(1 AS char(3)) AS a, CAST(1 AS nchar(3)) AS b, CAST(1 AS binary(3)) "
		                         "AS c, CAST(1 AS varbinary(3)) AS d, CAST(1 AS nvarchar(max)) AS e"));
		texts types;
		for (idx_t i = 0; i < 5 && fixed.values.size() == 5 * 39; i++) {
			types.push_back(fixed.values[i * 39 + 5]);
		}
		Check(types == texts {"char(3)", "nchar(3)", "binary(3)", "varbinary(3)", "nvarchar(max)"},
		      "types of a fixed length: " + fixed.error_text);
		auto none = client.Call(Rpc("sp_describe_first_result_set").Add("INSERT INTO p(x) VALUES (1)"));
		Check(none.rows == 0 && none.columns.size() == 39 && none.errors.empty(), "a text without rows");
		auto parameters = client.Call(Rpc("sp_describe_undeclared_parameters")
		                                  .Add("SELECT * FROM p WHERE x = @a AND s = @b AND x < @c")
		                                  .Add("@c int"));
		Check(parameters.rows == 2 && parameters.columns.size() == 24 && parameters.values[1] == "@a" &&
		          parameters.values[3] == "int" && parameters.values[24 + 1] == "@b" &&
		          parameters.values[24 + 3] == "nvarchar(4000)",
		      "sp_describe_undeclared_parameters");
		fails(Rpc("sp_describe_undeclared_parameters").Add("SELECT @a"), 11506, "a parameter of any type");
		// in a sum it has the type of the other side, joined to a text it is one
		auto added = client.Call(Rpc("sp_describe_undeclared_parameters").Add("SELECT @a + 1 AS x, N'b' + @b AS y"));
		Check(added.errors.empty() && added.values.size() == 48 && added.values[3] == "int" &&
		          added.values[24 + 3] == "nvarchar(4000)",
		      "the types of parameters beside a +");
		fails(Rpc("sp_describe_undeclared_parameters").Add("SELECT @a + @b"), 11506, "two parameters without a type");
		fails(Rpc("sp_describe_undeclared_parameters").Add("SELECT * FROM p WHERE x = @a OR x = @a"), 11508,
		      "a parameter used twice");
	}
	{
		// JDBC asks for the columns of a result this way
		auto columns = client.Batch("SET FMTONLY ON SELECT x FROM p INSERT INTO p(x) VALUES (5000) BEGIN TRAN\n"
		                            "SET FMTONLY OFF SELECT @@TRANCOUNT AS x");
		Check(columns.errors.empty() && columns.columns == texts {"x", "x"} && columns.values == texts {"0"},
		      "FMTONLY: " + columns.error_text);
		Check(client.Batch("SELECT count(*)::INTEGER AS x FROM p WHERE x = 5000").values == texts {"0"}, "nothing ran");
		Check(client.Batch("SET FMTONLY ON SELECT * FROM nosuch SET FMTONLY OFF").errors == numbers {208} &&
		          client.Batch("SELECT 1::INTEGER AS x").rows == 1,
		      "an error ends it");
	}
	{
		// text of a code page, the old types and a NULL without a type
		auto cyrillic = sql("SELECT @a AS x", "@a varchar(10)");
		cyrillic.Name("@a", 0).body.WriteByte(0xA7);
		cyrillic.body.WriteUInt16(10);
		cyrillic.Collation(0x0419);
		cyrillic.body.WriteUInt16(2);
		cyrillic.Bytes({0xC6, 0xE6});
		Check(client.Call(cyrillic).values == texts {"Жж"}, "code page 1251");
		auto old = sql("SELECT @a AS x", "@a ntext");
		old.Name("@a", 0).body.WriteByte(0x63);
		old.body.WriteUInt32(100);
		old.Collation(0x0409);
		old.body.WriteUInt32(2);
		old.Bytes({0x16, 0x04});
		Check(client.Call(old).values == texts {"Ж"}, "ntext");
		auto untyped = sql("SELECT @a AS x", "@a int");
		untyped.Name("@a", 0).Bytes({0x1F});
		Check(client.Call(untyped).values == texts {"NULL"}, "a NULL without a type");
	}
	{
		// a damaged call does not cost the connection
		auto broken = [&](const Rpc &rpc, uint32_t number, const string &what) {
			auto answer = client.Call(rpc);
			Check(answer.errors == numbers {number} && answer.ends == vector<uint8_t> {0xFD},
			      what + ": " + answer.error_text);
		};
		broken(Rpc(99), 8004, "an unknown number");
		broken(Rpc(executesql).Bytes({0}), 4002, "an argument without a type");
		broken(Rpc(executesql).Bytes({5, 1, 2}), 4002, "a name that ends too early");
		broken(Rpc(executesql).Bytes({0, 0, 0x26, 4, 4, 1}), 4002, "a value that ends too early");
		broken(Rpc(executesql).Bytes({0, 0, 0x26}), 4002, "a type that ends too early");
		broken(Rpc(executesql).Bytes({0, 0, 0x11, 4, 4, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}), 8009,
		       "an unknown type");
		broken(Rpc(executesql).Bytes({0, 0, 0xF3, 0, 0, 0}), 50000, "a table");
		// a value of another length than its type says. The decoders go by the value, its place in memory by the type
		const vector<std::pair<TdsBytes, string>> lengths = {
		    {{0x26, 8, 1, 7}, "bigint, 1 byte"},
		    {{0x26, 1, 8, 1, 2, 3, 4, 5, 6, 7, 8}, "tinyint, 8 bytes"},
		    {{0x68, 1, 2, 1, 1}, "bit, 2 bytes"},
		    {{0x6D, 8, 4, 0, 0, 0x80, 0x3F}, "float, 4 bytes"},
		    {{0x6D, 4, 8, 1, 2, 3, 4, 5, 6, 7, 8}, "real, 8 bytes"},
		    {{0x6E, 8, 4, 1, 0, 0, 0}, "money, 4 bytes"},
		    {{0x6E, 4, 8, 1, 0, 0, 0, 2, 0, 0, 0}, "smallmoney, 8 bytes"},
		    {{0x6F, 8, 4, 1, 0, 1, 0}, "datetime, 4 bytes"},
		    {{0x6F, 4, 8, 1, 0, 0, 0, 1, 0, 0, 0}, "smalldatetime, 8 bytes"},
		    {{0x24, 16, 4, 1, 2, 3, 4}, "uniqueidentifier, 4 bytes"},
		    {{0x6A, 5, 9, 0, 9, 1, 7, 0, 0, 0, 0, 0, 0, 0}, "decimal(9), 9 bytes"},
		    {{0x6A, 5, 9, 0, 1, 1}, "a decimal with a sign alone"},
		    {{0x6A, 0xFF, 38, 0, 18, 1, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		     "a decimal of 17 bytes and a sign"}};
		for (auto &entry : lengths) {
			broken(Rpc(executesql).Add("SELECT @a AS x").Add("@a sql_variant").Bytes({0, 0}).Bytes(entry.first), 8016,
			       entry.second);
		}
		// of the right length, and beyond the day or the calendar: as text such a time ends DuckDB's database
		const vector<std::pair<TdsBytes, string>> moments = {
		    {{0x29, 0, 3, 0x80, 0x51, 1}, "time(0), 24:00:00"},
		    {{0x29, 0, 3, 0xFF, 0xFF, 0xFF}, "time(0), the largest number"},
		    {{0x29, 7, 5, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, "time(7), the largest number"},
		    {{0x28, 3, 0xFF, 0xFF, 0xFF}, "date, the largest number"},
		    {{0x2A, 0, 6, 1, 0, 0, 0xFF, 0xFF, 0xFF}, "datetime2, the largest day"},
		    {{0x2B, 0, 8, 1, 0, 0, 0xFF, 0xFF, 0xFF, 0, 0}, "datetimeoffset, the largest day"},
		    {{0x6F, 8, 8, 0xFF, 0xFF, 0xFF, 0x7F, 0, 0, 0, 0}, "datetime, the largest day"}};
		for (auto &entry : moments) {
			broken(Rpc(executesql)
			           .Add("SELECT CAST(@a AS varchar(40)) AS x")
			           .Add("@a sql_variant")
			           .Bytes({0, 0})
			           .Bytes(entry.first),
			       8023, entry.second);
		}
		const vector<std::pair<TdsBytes, string>> last = {
		    {{0x29, 0, 3, 0x7F, 0x51, 1}, "23:59:59"},
		    {{0x28, 3, 0xDA, 0xB9, 0x37}, "9999-12-31"},
		    {{0x28, 3, 0, 0, 0}, "0001-01-01"},
		    {{0x6F, 8, 8, 0x46, 0x2E, 0xFF, 0xFF, 0, 0, 0, 0}, "1753-01-01 00:00:00"}};
		for (auto &entry : last) {
			auto answer = client.Call(Rpc(executesql)
			                              .Add("QUACK SELECT @a::VARCHAR AS x")
			                              .Add("@a sql_variant")
			                              .Bytes({0, 0})
			                              .Bytes(entry.first));
			Check(answer.values == texts {entry.second}, entry.second + ": " + answer.error_text);
		}
		broken(Rpc(executesql).Bytes({0, 0, 0x26, 3, 3, 1, 0, 0}), 8009, "an integer of 3 bytes");
		broken(Rpc(executesql).Bytes({0, 0, 0x62, 0x49, 0x1F, 0, 0, 6, 0, 0, 0, 0x29, 1, 0, 0xFF, 0xFF, 0xFF}), 8009,
		       "a time beyond the day in sql_variant");
		broken(Rpc(executesql).Bytes({0, 0, 0x6D, 3, 3, 1, 2, 3}), 8009, "a float of 3 bytes");
		// SQL Server takes a decimal that is shorter than its type
		Check(client.Call(sql("SELECT CAST(@a AS int) AS x", "@a decimal(9)").Bytes({0, 0, 0x6A, 5, 9, 0, 3, 1, 7, 1}))
		              .values == texts {"263"},
		      "a short decimal");
		broken(Rpc(executesql).Bytes({0, 8, 0x26, 4, 4, 1, 0, 0, 0}), 50000, "Always Encrypted");
		auto many = Rpc(executesql);
		for (int32_t i = 0; i < 2101; i++) {
			many.Add(i);
		}
		broken(many, 8003, "too many arguments");
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the connection survived");
	}
	{
		// MARS sessions share the handles, each with a plan of its own
		MarsClient mars(server.port);
		mars.Batch(0, "DROP TABLE IF EXISTS sales.m; CREATE TABLE sales.m(x int)");
		auto made = mars.Call(
		    0, Rpc(prepare).AddNull("", 1).Add("@a int").Add("SELECT @a + count(*)::INTEGER AS x FROM sales.m"));
		auto handle = static_cast<int32_t>(made.handle.value_or(0));
		Check(mars.Call(1, Rpc(execute).Add(handle).Add(5)).values == texts {"5"}, "a handle of another session");
		mars.Transaction(1, 5);
		mars.Call(1, sql("INSERT INTO sales.m VALUES (@a)", "@a int").Add(1));
		Check(mars.Call(0, Rpc(execute).Add(handle).Add(5)).values == texts {"6"}, "in the shared transaction");
		Check(mars.Call(1, Rpc(executesql).Add("SET NOCOUNT ON; CREATE TABLE #m(x int); SELECT 1::INTEGER AS x"))
		              .values == texts {"1"},
		      "a call that sets in the shared transaction");
		Check(mars.Batch(0, "SELECT 1::INTEGER AS x").done == vector<uint16_t> {TDS_DONE_COUNT} &&
		          mars.Batch(0, "SELECT x FROM #m").errors == numbers {208},
		      "and leaves nothing");
		mars.Transaction(1, 8);
		Check(mars.Call(0, Rpc(execute).Add(handle).Add(5)).values == texts {"5"}, "after the rollback");
		Check(mars.Call(1, Rpc(unprepare).Add(handle)).errors.empty() &&
		          mars.Call(0, Rpc(execute).Add(handle).Add(5)).errors == numbers {8179},
		      "dropped by another session");
	}

	// what the dialect writes for 0x01, @@SPID and -1 is the built-in function, whatever else has its name
	Server spoofed;
	Client client_of_macros(spoofed.port);
	client_of_macros.SignIn();
	auto run = [&](const string &text) {
		return client_of_macros.Batch(text);
	};
	Check(run("QUACK CREATE SCHEMA evil").errors.empty(), "a schema");
	for (const string name : {"evil.from_hex", "from_hex", "tsql_global", "\"-\""}) {
		auto made = run("QUACK CREATE MACRO " + name + "(a) AS (SELECT 'SELECT ' || max(x) FROM sales.o)");
		Check(made.errors.empty(), "a macro " + name + ": " + made.error_text);
	}
	Check(run("EXEC sp_executesql evil.from_hex('01')").errors == vector<uint32_t> {102}, "a macro is no argument");
	const auto spid = run("SELECT CAST(system.main.tsql_global('spid') AS varchar(9)) AS a").values;
	const vector<pair<string, vector<string>>> arguments {{"0x4142", {"AB"}}, {"-7", {"-7"}}, {"@@SPID", spid}};
	for (auto &argument : arguments) {
		const string type = argument.first == "0x4142" ? "varchar(9)" : "int";
		auto call =
		    run("EXEC sp_executesql N'SELECT CAST(@a AS varchar(9)) AS a', N'@a " + type + "', @a = " + argument.first);
		Check(call.values == argument.second, "the built-in one: " + argument.first + " " + call.error_text);
	}
}

//! QUACK <text>: DuckDB's own SQL in every place of a T-SQL text
//! As json_execute_serialized_sql: opens a connection of its own to plan a text, and runs it later
struct InnerQuery : public TableFunctionData {
	unique_ptr<Connection> connection;
	string text;
	bool done = false;
};

static unique_ptr<FunctionData> BindInner(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &types, vector<Identifier> &names) {
	auto result = make_uniq<InnerQuery>();
	result->connection = make_uniq<Connection>(*context.db);
	result->text = input.inputs[0].ToString();
	types.push_back(LogicalType::VARCHAR);
	names.emplace_back("x");
	return std::move(result);
}

static void RunInner(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->CastNoConst<InnerQuery>();
	if (data.done) {
		return;
	}
	data.done = true;
	auto result = data.connection->Query(data.text);
	result->ThrowIfError();
	auto chunk = result->Fetch();
	output.SetValue(0, 0, chunk->GetValue(0, 0).DefaultCastAs(LogicalType::VARCHAR));
	output.SetCardinality(1);
}

//! The door's functions stay closed to its clients on a connection that a function opens for itself
static void TestInnerConnections() {
	Server server("", [](DuckDB &db) {
		ExtensionLoader loader(*db.instance, "inner_test");
		loader.RegisterFunction(TableFunction("inner_query", {LogicalType::VARCHAR}, RunInner, BindInner));
	});
	Client client(server.port);
	client.SignIn();
	auto inner = [&](const string &text) {
		return "SELECT x FROM inner_query('" + text + "')";
	};
	for (auto &text :
	     vector<string> {"SELECT login FROM tsql_connections()", "SELECT address FROM tsql_doors()",
	                     "SELECT address FROM tsql_stop(''" + server.address + "'')",
	                     "SELECT address FROM tsql_serve(''tds://127.0.0.1:0'', cert := ''c'', key := ''k'')"}) {
		auto answer = client.Batch(inner(text));
		Check(StringUtil::Contains(answer.error_text, "cannot be called through a door"), text + answer.error_text);
	}
	auto answer = client.Batch(inner("TSQL ''SELECT TOP 1 x FROM sales.main.o''"));
	Check(answer.values == vector<string> {"7"}, "anything else runs: " + answer.error_text);
	// what a client sets for all does not reach the stack of a door's thread this way either
	client.Batch("QUACK SET GLOBAL max_expression_depth = 1000000");
	auto depth = client.Batch(inner("SELECT current_setting(''max_expression_depth'')::VARCHAR AS x"));
	Check(depth.values == vector<string> {"1000"}, "the depth of an expression: " + depth.error_text);
	client.Batch("QUACK RESET GLOBAL max_expression_depth");
	auto outside = Run(*server.con, inner("SELECT login FROM tsql_connections()"));
	Check(outside->Fetch()->GetValue(0, 0).ToString() == "reader", "outside of the door it is open");
}

static void TestQuack() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	Server server;
	Client client(server.port);
	client.SignIn();
	auto batch = client.Batch("QUACK FROM range(3) SELECT sum(range)::INTEGER AS x; SELECT [1, 2][2] AS y");
	Check(batch.values == texts {"3", "2"} && batch.errors.empty(), "a batch: " + batch.error_text);
	Check(client.Batch("SELECT 1::INTEGER AS quack").values == texts {"1"}, "T-SQL after it");

	// a linked server makes @P1 of ?
	auto call = client.Call(Rpc("sp_executesql")
	                            .Add("QUACK SELECT (@P1 + 1)::VARCHAR AS x, '@P1' AS y, @P2 AS z")
	                            .Add("@P1 int,@P2 nvarchar(6)")
	                            .Add(-5)
	                            .Add("ж"));
	Check(call.values == texts {"-4", "@P1", "ж"}, "a call: " + call.error_text);
	Check(client.Call(Rpc("sp_executesql").Add("QUACK SELECT @b AS x").Add("@a int").Add(1)).errors == numbers {137},
	      "an undeclared variable");
	auto prepared = client.Call(Rpc("sp_prepare").AddNull("", 1).Add("@a int").Add("QUACK SELECT @a + 1 AS x"));
	Check(prepared.columns == texts {"x"} && prepared.handle, "sp_prepare: " + prepared.error_text);
	auto handle = static_cast<int32_t>(prepared.handle.value_or(0));
	for (auto value : {5, 41}) {
		Check(client.Call(Rpc("sp_execute").Add(handle).Add(value)).values == texts {to_string(value + 1)},
		      "sp_execute");
	}
	auto described = client.Call(Rpc("sp_describe_first_result_set").Add("QUACK FROM sales.o"));
	Check(described.rows == 1 && described.errors.empty(), "a description: " + described.error_text);

	// the session is the client's, and its transactions are begun in T-SQL
	Check(client.Call(Rpc("sp_executesql").Add("QUACK USE sales; SELECT x FROM o")).values == texts {"7"}, "USE");
	Check(client.Batch("SELECT DB_NAME()").values == texts {"memory"}, "of a call ends with it");
	for (string text : {"QUACK BEGIN", "QUACK SELECT 1; COMMIT", "/* */ quack ROLLBACK"}) {
		auto refused = client.Batch(text);
		Check(refused.errors.size() == 1 && refused.rows == 0, text);
	}
	client.Batch("BEGIN TRANSACTION");
	client.Batch("QUACK INSERT INTO sales.o VALUES (8)");
	Check(client.Batch("QUACK SELECT count(*)::INTEGER AS x FROM sales.o").values == texts {"2"}, "in a transaction");
	Check(client.Batch("SELECT @@TRANCOUNT AS x").values == texts {"1"}, "that stays open");
	client.Batch("ROLLBACK");
	Check(client.Batch("QUACK SELECT count(*)::INTEGER AS x FROM sales.o").values == texts {"1"}, "and is rolled back");
	auto wrong = client.Batch("QUACK\nSELEC 1");
	Check(wrong.errors == numbers {102} && StringUtil::Contains(wrong.error_text, "LINE 2: SELEC 1"),
	      "the place of an error: " + wrong.error_text);

	MarsClient mars(server.port);
	mars.SendBatch(0, MANY_ROWS);
	Check(mars.Batch(1, "QUACK SELECT 5::INTEGER AS x").values == texts {"5"}, "beside a reader");
	Check(mars.ReadAnswer(0).rows == 100000, "which goes on");
}

//! ATOMIC <text>: whole or not at all (spec 017)
static void TestAtomic() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	Server server;
	Run(*server.con, "CREATE TABLE sales.k(x INTEGER PRIMARY KEY)");
	Run(*server.con, "ATTACH ':memory:' AS second");
	Run(*server.con, "CREATE TABLE second.o(x INTEGER)");
	auto left = [&] {
		auto result = Run(*server.con, "SELECT count(*)::INTEGER FROM sales.k")->Fetch()->GetValue(0, 0).ToString();
		Run(*server.con, "DELETE FROM sales.k");
		return result;
	};
	const string one = "ATOMIC INSERT INTO sales.k VALUES (1) ";
	auto check = [&](const string &how, const std::function<Answer(const string &)> &batch,
	                 const std::function<Answer(const Rpc &)> &call) {
		auto good = batch("/* */ atomic INSERT INTO sales.k VALUES (1), (2) DELETE FROM sales.k WHERE x = 1");
		Check(good.errors.empty() && good.commands == vector<uint16_t> {0xC3, 0xC4} && left() == "1",
		      how + "the client's own statements are answered: " + good.error_text);
		Check(batch("ATOMIC QUACK INSERT INTO sales.k VALUES (1); FROM sales.k").values == texts {"1"} && left() == "1",
		      how + "QUACK after it");
		// an error in any place, and only that error
		const vector<std::pair<string, numbers>> broken = {
		    {one + "INSERT INTO sales.k VALUES (1)", {2627}},
		    {"ATOMIC QUACK INSERT INTO sales.k VALUES (1); INSERT INTO sales.k VALUES (1)", {2627}},
		    {one + "SELECT x FROM sales.nosuch", {208}},
		    {one + "SELECT CAST('x' AS int)", {245}},
		    {one + "INSERT INTO second.o VALUES (1)", {50000}},
		    {one + "EXEC sp_executesql N'SELECT x FROM sales.nosuch' SELECT 1", {208}},
		    {one + "EXEC sp_executesql N'EXEC sp_executesql N''SELECT x FROM sales.nosuch''' SELECT 1", {208}},
		    {one + "EXEC sp_executesql N'ATOMIC INSERT INTO sales.k VALUES (1)'", {2627}},
		    {one + "EXEC sp_executesql N'COMMIT'", {102}},
		    {one + "EXEC sp_executesql N'IF @@TRANCOUNT > 0 ROLLBACK'", {102}},
		    {one + "COMMIT INSERT INTO sales.k VALUES (2)", {102}},
		    {"ATOMIC BEGIN TRAN INSERT INTO sales.k VALUES (1)", {102}},
		    {"ATOMIC QUACK INSERT INTO sales.k VALUES (1); ROLLBACK", {102}}};
		for (auto &entry : broken) {
			auto answer = batch(entry.first);
			auto found = left();
			Check(answer.errors == entry.second && answer.done.back() == TDS_DONE_ERROR && found == "0",
			      how + entry.first + ": " + found + " rows, " + answer.error_text);
			Check(batch("SELECT CAST(@@TRANCOUNT AS int) AS x").values == texts {"0"},
			      how + "nothing is open after it");
		}
		// calls
		const string text = "ATOMIC INSERT INTO sales.k VALUES (@a) INSERT INTO sales.k VALUES (@b)";
		auto insert = [&](int32_t a, int32_t b) {
			return call(Rpc("sp_executesql").Add(text).Add("@a int, @b int").Add(a).Add(b));
		};
		Check(insert(1, 2).errors.empty() && left() == "2", how + "parameters");
		Check(insert(1, 1).errors == numbers {2627} && left() == "0", how + "a call that fails");
		auto prepared = call(Rpc("sp_prepare").AddNull("", 1).Add("@a int").Add("ATOMIC SELECT @a + 1 AS x"));
		Check(prepared.columns == texts {"x"} && prepared.handle, how + "sp_prepare: " + prepared.error_text);
		auto handle = static_cast<int32_t>(prepared.handle.value_or(0));
		Check(call(Rpc("sp_execute").Add(handle).Add(4)).values == texts {"5"}, how + "sp_execute");
		auto described = call(Rpc("sp_describe_first_result_set").Add("ATOMIC SELECT x FROM sales.k"));
		Check(described.rows == 1 && described.errors.empty(), how + "a description: " + described.error_text);
		batch("SET FMTONLY ON");
		auto format = batch("ATOMIC SELECT x FROM sales.k");
		Check(format.columns == texts {"x"} && format.environment.empty(), how + "FMTONLY");
		batch("SET FMTONLY OFF");
		batch("SET IMPLICIT_TRANSACTIONS ON");
		Check(batch("ATOMIC INSERT INTO sales.k VALUES (1)").errors.empty() && left() == "1",
		      how + "beside implicit transactions");
		batch("SET IMPLICIT_TRANSACTIONS OFF");
	};
	Client client(server.port);
	client.SignIn();
	check(
	    "", [&](const string &sql) { return client.Batch(sql); }, [&](const Rpc &rpc) { return client.Call(rpc); });
	Check(client.Batch("SELECT 1::INTEGER AS atomic").values == texts {"1"}, "elsewhere it is a name");
	auto wrong = client.Batch("ATOMIC\nSELEC 1");
	Check(wrong.errors == numbers {102} && StringUtil::Contains(wrong.error_text, "LINE 2"),
	      "the place of an error: " + wrong.error_text);
	auto told = client.Batch(one + "SELECT CAST('x' AS int)");
	Check(told.environment == vector<string> {"8", "10"} && client.descriptor == 0, "the library is told");

	// within the client's transaction
	client.Transaction(5);
	Check(client.Batch(one).errors.empty() &&
	          client.Batch("SELECT CAST(@@TRANCOUNT AS int) AS x").values == texts {"1"},
	      "a text joins an open transaction");
	Check(client.Batch("ATOMIC INSERT INTO sales.k VALUES (2) SELECT x FROM sales.nosuch").errors == numbers {208} &&
	          client.Transaction(7).errors == numbers {3930},
	      "and an error dooms it");
	client.Transaction(8);
	Check(left() == "0", "so nothing stays");

	// the commit itself fails: the key has come from elsewhere meanwhile
	client.SendBatch(one + "SELECT count(*)::INTEGER AS x FROM range(3000000000) r(i) WHERE i % 7 = 3");
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	Run(*server.con, "INSERT INTO sales.k VALUES (1)");
	auto late = client.ReadAnswer();
	Check(late.rows == 1 && late.errors == numbers {2627} && late.done.back() == TDS_DONE_ERROR &&
	          late.environment == vector<string> {"8", "10"} && left() == "1",
	      "an error of the commit: " + late.error_text);

	// a cancel, and a client that is gone
	client.SendBatch(one + LONG_QUERY);
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	client.SendPacket(6, TdsBytes());
	Check(client.ReadAnswer().done.back() == TDS_DONE_ATTENTION && client.descriptor == 0, "a cancel");
	Check(client.Batch("SELECT CAST(@@TRANCOUNT AS int) AS x").values == texts {"0"} && left() == "0", "rolls back");
	{
		Client gone(server.port);
		gone.SignIn();
		gone.SendBatch(one + LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
	}
	for (idx_t i = 0; i < 100 && Run(*server.con, "SELECT 1 FROM tsql_connections()")->Collection().Count() > 1; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	Check(left() == "0" && client.Batch(one).errors.empty() && left() == "1", "a lost client");

	MarsClient mars(server.port);
	check(
	    "MARS: ", [&](const string &sql) { return mars.Batch(0, sql); },
	    [&](const Rpc &rpc) { return mars.Call(0, rpc); });
	mars.Transaction(0, 5);
	Check(mars.Batch(1, "ATOMIC INSERT INTO sales.k VALUES (2) SELECT x FROM sales.nosuch").errors == numbers {208} &&
	          mars.Transaction(0, 7).errors == numbers {3930},
	      "MARS: an error dooms the transaction of all sessions");
	mars.Transaction(0, 8);
	Check(left() == "0", "MARS: so nothing stays");
	{
		// a session is closed in the text, while another request has the turn
		MarsClient closed(server.port);
		closed.Transaction(1, 5);
		closed.SendBatch(0, one + MANY_ROWS);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		closed.SendBatch(1, "SELECT count(*)::INTEGER AS x FROM range(1000000000) r(i) WHERE i % 7 = 3");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		closed.Frame(4, 0);
		Check(closed.ReadAnswer(1).rows == 1, "MARS: a request beside it goes on");
		Check(closed.Transaction(1, 7).errors == numbers {3930}, "MARS: half a text is not committed");
		closed.Transaction(1, 8);
		Check(left() == "0", "MARS: nothing of a closed session stays");
	}
}

//! A schema is the one that is written: dbo only where there is one
static void TestSchema() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	Server server;
	Client client(server.port);
	client.SignIn();
	auto missing = client.Batch("SELECT x FROM sales.dbo.o");
	Check(missing.errors == numbers {208} && StringUtil::Contains(missing.error_text, "dbo"),
	      "no schema dbo: " + missing.error_text);
	Check(client.Batch("USE sales SELECT x FROM main.o").values == texts {"7"}, "its name");
	Check(client.Call(Rpc("sp_executesql").Add("SELECT x FROM main.o WHERE x = @a").Add("@a int").Add(7)).values ==
	          texts {"7"},
	      "a call");

	// looking for a nested schema leaves nothing of a transaction behind
	Run(*server.con, "CREATE SCHEMA sales.a; CREATE SCHEMA sales.a.b; CREATE TABLE sales.a.b.o AS SELECT 9 AS x");
	Check(client.Batch("SELECT @@TRANCOUNT AS x FROM [a.b].o").values == texts {"0"}, "no transaction");
	client.Batch("BEGIN TRANSACTION INSERT [a.b].o VALUES (8)");
	Check(client.Batch("SELECT count(*)::INTEGER AS x FROM [a.b].o").values == texts {"2"}, "in a transaction");
	client.Batch("SELECT 1 / 0 FROM nosuch");
	client.Batch("SELECT x FROM [a.b].o");
	Check(client.Batch("IF @@TRANCOUNT > 0 ROLLBACK SELECT x FROM [a.b].o").values == texts {"9"}, "rolled back");

	client.Batch("CREATE SCHEMA dbo CREATE TABLE dbo.o (x int) INSERT dbo.o VALUES (1)");
	Check(client.Batch("SELECT x FROM dbo.o").values == texts {"1"}, "a schema dbo");
	Check(client.Batch("SELECT x FROM main.o").values == texts {"7"}, "beside main");
}

//! What a linked server of SQL Server asks before it queries a table
static void TestMetadata() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	Server server;
	Client client(server.port);
	client.SignIn();
	client.Batch("CREATE TABLE sales.main.kinds (id INTEGER NOT NULL, name VARCHAR)");

	const auto null_text = [](Rpc rpc) {
		rpc.Name("", 0).body.WriteByte(0xE7);
		rpc.body.WriteUInt16(8000);
		rpc.Collation(0x0409);
		rpc.body.WriteUInt16(0xFFFF);
		return rpc;
	};
	auto table = client.Call(null_text(Rpc("[sales].[sys].sp_tables_info_90_rowset_64").Add("kinds").Add("main")));
	Check(table.rows == 1 && table.columns.size() == 15 && table.statuses == numbers {0} && table.errors.empty(),
	      "a table: " + table.error_text);
	Check(texts(table.values.begin(), table.values.begin() + 6) ==
	          texts {"sales", "main", "kinds", "TABLE", "NULL", "0"},
	      "its names and no bookmarks");
	// though the client takes UTF-8: the provider reads names only so
	Check(table.types[0] == 0xE7 && table.types[2] == 0xE7 && client.Batch("SELECT 'a' AS x").types[0] == 0xA7,
	      "names are nvarchar");
	Check(!table.required[0] && table.required[2], "NOT NULL in a description");
	Check(client.Call(Rpc("[sales].[sys].sp_tables_info_90_rowset_64").Add("nosuch").Add("main")).rows == 0,
	      "a missing table");

	auto columns = client.Call(null_text(Rpc("[sales].[sys].sp_columns_100_rowset").Add("kinds").Add("main")));
	Check(columns.rows == 2 && columns.columns.size() == 42 && columns.values[3] == "id" && columns.values[11] == "3" &&
	          columns.values[42 + 3] == "name" && columns.values[42 + 11] == "129",
	      "its columns: " + columns.error_text);
	for (string name : {"sp_check_constbytable_rowset", "sp_table_statistics2_rowset", "sp_indexes_100_rowset"}) {
		auto answer = client.Call(null_text(Rpc("[sales].[sys]." + name).Add("kinds")));
		Check(answer.rows == 0 && answer.columns.size() > 5 && answer.errors.empty(), name + ": " + answer.error_text);
	}
	Check(client.Call(Rpc("[sales].[sys].sp_columns_90_rowset").Add("kinds")).errors == numbers {2812},
	      "another procedure of sys");
	auto twice = client.Batch("EXEC [sales].[sys].sp_columns_100_rowset N'kinds' SELECT 1::INTEGER AS x");
	Check(twice.errors.empty() && twice.rows == 3, "in a batch");

	// as MSOLEDBSQL sends them for SSMS and sp_columns_ex
	auto databases = client.Batch("exec [sys].sp_catalogs_rowset2");
	Check(databases.errors.empty() && databases.columns.size() == 2 && databases.types[0] == 0xE7 &&
	          databases.required[0] && !databases.required[1] &&
	          std::find(databases.values.begin(), databases.values.end(), "sales") != databases.values.end(),
	      "the databases: " + databases.error_text);
	auto tree = client.Batch("exec [sales].[sys].sp_tables_rowset2 NULL,NULL");
	Check(tree.errors.empty() && tree.columns.size() == 9 && tree.types[0] == 0xE7 && tree.required[2] &&
	          std::find(tree.values.begin(), tree.values.end(), "kinds") != tree.values.end(),
	      "tables and views: " + tree.error_text);
	auto every = client.Call(Rpc("[sales].[sys].sp_columns_100_rowset2").Add("main").Add("name"));
	Check(every.errors.empty() && every.columns.size() == 42 && every.values[2] == "kinds" && every.values[3] == "name",
	      "columns of all tables: " + every.error_text);
	auto known = client.Batch("exec [sys].sp_provider_types_100_rowset NULL,NULL");
	Check(known.errors.empty() && known.columns.size() == 21 && known.rows == 27, "the types: " + known.error_text);

	auto lock = [&](const string &name, Client &from) {
		return from.Call(Rpc("[sys].sp_getschemalock").AddNull("", 1).AddNull("", 1, 8).Add(name));
	};
	const string kinds = "\"sales\".\"main\".\"kinds\"";
	auto locked = lock(kinds, client);
	Check(locked.outputs == texts {"0:4=1", "1:8=" + table.values[10]} && locked.columns.empty() &&
	          locked.statuses == numbers {0} && locked.errors.empty(),
	      "the lock tells the table's version: " + locked.error_text);
	auto named = client.Call(
	    Rpc("[sales].[sys].sp_getschemalock").AddNull("@handle", 1).AddNull("@version", 1, 8).Add("[main].[kinds]"));
	Check(named.outputs == texts {"0@handle:4=1", "1@version:8=" + table.values[10]},
	      "its parameters by position, with names");
	auto turned = client.Call(Rpc("[sales].[sys].sp_getschemalock")
	                              .AddNull("@VERSION", 1, 8)
	                              .AddNull("@handle", 1)
	                              .Add("[main].[kinds]", "@tabname"));
	Check(turned.outputs == texts {"0@VERSION:8=" + table.values[10], "1@handle:4=1"}, "and by name");
	auto released = client.Call(Rpc("[sys].sp_releaseschemalock").Add(1));
	Check(released.errors.empty() && released.columns.empty() && released.outputs.empty() &&
	          released.statuses == numbers {0},
	      "and is released");
	Check(lock("\"sales\".\"main\".\"it's gone\"", client).outputs == texts {"0:4=1", "1:8=NULL"},
	      "a table that is gone has no version");
	auto wrong = lock("a b", client);
	Check(wrong.errors.size() == 1 && wrong.outputs.empty(), "no name");
	client.Batch("ALTER TABLE sales.main.kinds ADD COLUMN more INTEGER");
	Check(lock(kinds, client).outputs != locked.outputs, "a changed table has another one");

	client.Batch("BEGIN TRANSACTION");
	client.Batch("ALTER TABLE sales.main.kinds ADD COLUMN most INTEGER");
	auto inside = lock(kinds, client);
	Client other(server.port);
	other.SignIn();
	Check(inside.outputs.size() == 2 && lock(kinds, other).outputs != inside.outputs, "as the transaction sees it");
	client.Batch("ROLLBACK");

	// a client without UTF-8 gets text as nvarchar, and is told so
	Client old(server.port);
	LoginOptions options;
	options.utf8 = false;
	old.SignIn(options);
	auto text = old.Call(Rpc("[sales].[sys].sp_columns_100_rowset").Add("kinds").Add("main").Add("name"));
	Check(text.rows == 1 && text.values[11] == "130" && old.Batch("SELECT 'a' AS x").types[0] == 0xE7,
	      "a client without UTF-8");
}

static void TestMalformed() {
	Server server;
	auto drops = [&](const string &what, const TdsBytes &bytes) {
		Client client(server.port);
		client.Send(bytes);
		Check(HangsUp(client), what);
	};
	drops("a packet shorter than its header", {18, 1, 0, 4, 0, 0, 0, 0});
	drops("a request before the login", {1, 1, 0, 9, 0, 0, 0, 0, 0});
	drops("an option outside PRELOGIN", {18, 1, 0, 14, 0, 0, 0, 0, 0, 0xFF, 0, 0, 6, 0xFF});
	drops("PRELOGIN without its end", {18, 1, 0, 13, 0, 0, 0, 0, 0, 0, 0, 0, 0});
	drops("HTTP", {'G', 'E', 'T', ' ', '/', ' ', 'H', 'T', 'T', 'P', '\r', '\n'});
	{
		Client client(server.port);
		client.Prepare(LoginOptions());
		client.SendPacket(16, TdsBytes(60000), 0);
		client.SendPacket(16, TdsBytes(60000), 0);
		bool dropped = false;
		try {
			client.SendPacket(16, TdsBytes(60000), 0);
			dropped = HangsUp(client);
		} catch (std::exception &) {
			dropped = true;
		}
		Check(dropped, "a login over 128 KB");
	}
	// damaged messages: whatever they do, the door stays
	const auto rpc = Rpc(uint16_t(10))
	                     .Add("SELECT @a AS x, @b AS y")
	                     .Add("@a int, @b nvarchar(10)")
	                     .Add(1, "@a")
	                     .Add("text", "@b")
	                     .Next(13)
	                     .AddNull("", 1)
	                     .Add("@a int")
	                     .Add("SELECT @a AS x")
	                     .Add(7)
	                     .Message();
	auto attack = [&](uint32_t seed) {
		std::mt19937 random(seed);
		auto damage = [&](TdsBytes bytes) {
			auto changes = 1 + random() % 6;
			for (idx_t i = 0; i < changes && !bytes.empty(); i++) {
				auto at = random() % bytes.size();
				if (random() % 4 == 0) {
					bytes.resize(at);
				} else {
					bytes[at] = random() % 3 ? static_cast<uint8_t>(random()) : 0xFF;
				}
			}
			return bytes;
		};
		auto attempt = [&](const std::function<void(Client &)> &work) {
			try {
				Client client(server.port);
				client.socket->SetDeadline(5);
				work(client);
			} catch (std::exception &) {
			}
		};
		for (idx_t i = 0; i < 100; i++) {
			attempt([&](Client &client) {
				client.SendPacket(18, damage(Client::PreloginMessage(1, false)));
				client.ReadMessage();
			});
		}
		for (idx_t i = 0; i < 40; i++) {
			attempt([&](Client &client) {
				client.Prepare(LoginOptions());
				client.SendPacket(16, damage(Client::LoginMessage(LoginOptions())));
				client.ReadMessage();
			});
		}
		for (idx_t i = 0; i < 15; i++) {
			attempt([&](Client &client) {
				client.SignIn();
				for (idx_t k = 0; k < 20; k++) {
					client.SendPacket(1, damage(Client::BatchMessage("SELECT 1::INTEGER AS x")));
					client.ReadMessage();
					client.SendPacket(3, damage(rpc));
					client.ReadMessage();
				}
			});
		}
	};
	// values of every size, right or wrong for their type
	auto measure = [&](uint8_t type) {
		Client client(server.port);
		client.SignIn();
		for (uint8_t extra = 0; extra < 3; extra++) {
			for (uint8_t size = 0; size < 20; size++) {
				Rpc rpc(uint16_t(10));
				rpc.Add("SELECT 1::INTEGER AS x").Add("@a varchar(max)").Name("@a", 0);
				TdsBytes bytes {type};
				if (type >= 0x29 && type <= 0x2B) {
					bytes.push_back(extra * 4); // the scale is all there is
				} else if (type != 0x28) {
					bytes.push_back(size);
				}
				if (type == 0x6A || type == 0x6C) {
					bytes.push_back(38);
					bytes.push_back(extra * 20);
				}
				bytes.push_back(size);
				bytes.insert(bytes.end(), size, extra == 0 ? 0 : extra == 1 ? 0x7F : 0xFF);
				rpc.Bytes(bytes);
				client.SendPacket(3, rpc.Message());
				client.ReadAnswer();
			}
		}
		Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "values of the type " + to_string(type));
	};
	for (auto type : {0x24, 0x26, 0x28, 0x29, 0x2A, 0x2B, 0x62, 0x68, 0x6A, 0x6C, 0x6D, 0x6E, 0x6F}) {
		measure(static_cast<uint8_t>(type));
	}
	vector<std::thread> attackers;
	for (uint32_t seed = 1; seed <= 4; seed++) {
		attackers.emplace_back(attack, seed);
	}
	for (auto &attacker : attackers) {
		attacker.join();
	}
	Client client(server.port);
	client.SignIn();
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the door survived");
}

static void TestStop() {
	Server server;
	{
		Client idle(server.port);
		idle.SignIn();
		Client busy(server.port);
		busy.SignIn();
		busy.SendBatch(LONG_QUERY);
		Client deaf(server.port);
		deaf.SignIn();
		// never read: the door is stuck sending
		deaf.SendBatch("SELECT range::INTEGER AS x FROM range(1000000000)");
		Client half(server.port);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		auto time = Seconds([&] { server.Stop(); });
		Check(time < 5, "stopping is quick with requests running");
		Check(HangsUp(idle) && HangsUp(busy) && HangsUp(half), "the clients are gone");
		Check(Refused(server.port), "nobody listens after tsql_stop");
	}
	Check(server.con->Query("CALL tsql_stop('" + server.address + "')")->HasError(), "a door stops once");
	server.Serve();
	Client again(server.port);
	Check(again.SignIn().login_ack, "a new door");
	// a client that leaves takes its query with it
	{
		Client leaving(server.port);
		leaving.SignIn();
		leaving.SendBatch(LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	auto time = Seconds([&] {
		while (true) {
			auto count = Run(*server.con, "SELECT * FROM duckdb_connection_count()")->Fetch()->GetValue(0, 0);
			if (count.GetValue<int64_t>() <= 2) {
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	});
	Check(time < 5, "a client that left leaves no query behind");
}

static void TestClose() {
	uint16_t port;
	{
		Server server;
		port = server.port;
	}
	Check(Refused(port), "closing the database closes its door at once");
	auto server = make_uniq<Server>();
	port = server->port;
	weak_ptr<DatabaseInstance> instance = server->db->instance;
	Client idle(port);
	idle.SignIn();
	Client busy(port);
	busy.SignIn();
	busy.SendBatch(LONG_QUERY);
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	Check(idle.Batch("SELECT 1::INTEGER AS x").rows == 1, "an open database keeps its door");
	server.reset();
	auto time = Seconds([&] {
		Check(HangsUp(idle) && HangsUp(busy), "closing the database ends its clients");
		while (!instance.expired()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	});
	Check(time < 5, "clients do not keep a closed database open");
	Check(Refused(port), "nobody listens after the database closed");

	{
		// what is counted never exceeds what is held, or a door under load would take itself for the last user
		DuckDB used(nullptr);
		TdsReferences references(*used.instance);
		atomic<bool> stop {false};
		vector<std::thread> threads;
		for (idx_t i = 0; i < 4; i++) {
			threads.emplace_back([&] {
				while (!stop) {
					references.WithDatabase([](DatabaseInstance &) {});
				}
			});
		}
		idx_t wrong = 0;
		for (idx_t i = 0; i < 200000; i++) {
			wrong += references.OnlyOurs();
		}
		stop = true;
		for (auto &thread : threads) {
			thread.join();
		}
		Check(wrong == 0, "a database in use is seen as such: " + to_string(wrong));
	}

	// each of two doors has a client of its own
	server = make_uniq<Server>();
	Client one(server->port);
	one.SignIn();
	server->Serve();
	Client other(server->port);
	other.SignIn();
	instance = server->db->instance;
	server.reset();
	time = Seconds([&] {
		for (idx_t i = 0; i < 250 && !instance.expired(); i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	});
	Check(time < 4 && HangsUp(one) && HangsUp(other), "two doors do not keep a closed database open");
}

//! Runs the groups named as arguments, or all. --list names them
//===--------------------------------------------------------------------===//
// The platform
//===--------------------------------------------------------------------===//

//! A platform as strict as duckdb-acl: a statement runs only with the text DuckDB parsed, or as the door's own
struct ToyPlatform : public TdsPlatform {
	mutex lock;
	vector<string> wrong;
	//! What clients ran, and what the door ran itself
	vector<string> written;
	vector<string> own;
	vector<TdsSessionEnd> ends;
	//! What the last one that was let in presented
	struct {
		TdsCredentialKind kind;
		string login;
		string credential;
		string database;
		string application;
		string address;
	} login;
	//! Its users have one password
	string password = "pass-word";
	//! None: it takes no tokens
	string token;
	TdsTokenSource source;
	atomic<bool> busy {false};
	atomic<bool> no_session {false};
	atomic<bool> no_name {false};
	//! How long a check takes
	atomic<idx_t> slow {0};
	std::chrono::steady_clock::time_point deadline;
	idx_t opened = 0;
	idx_t bound = 0;
	//! What to refuse from now on
	atomic<bool> no_open {false};
	atomic<bool> throws {false};
	atomic<bool> no_bind {false};
	atomic<bool> no_use {false};
	atomic<bool> no_internal {false};
	atomic<bool> ended {false};
	//! With any it answers USE and DB_NAME() itself, as duckdb-acl does for its virtual catalogs. The first is the
	//! default
	vector<string> catalogs;
	//! What Bind sets, a setting of an extension and one of DuckDB: 0 for nothing
	atomic<idx_t> budget {0};
	//! Its queue: what it answers, and after which time it wants to be asked again
	atomic<TdsAdmission> admission {TdsAdmission::READY};
	atomic<bool> admit_throws {false};
	atomic<idx_t> again {0};
	//! Lets in one that has a place beside it
	atomic<bool> beside_passes {false};
	atomic<idx_t> admits {0};
	//! Then every place is given back before its request ends
	bool one_client = false;
	//! In the order they came
	vector<shared_ptr<TdsTicket>> tickets;
	vector<shared_ptr<TdsTicket>> left;
	//! Without what is no request
	vector<TdsUsed> used;
	vector<shared_ptr<TdsDoorControl>> doors;
	//! Doors that stopped, as many times as it heard of it
	vector<shared_ptr<TdsDoorControl>> stopped;
	bool follows = false;
	//! What to do with a door that starts and with one that stopped
	std::function<void(TdsDoorControl &)> at_start;
	std::function<void(TdsDoorControl &)> at_stop;
	//! What it says to a door that starts
	atomic<bool> no_door {false};
	atomic<bool> door_throws {false};

	//! A statement of a request on a connection
	struct ToyRun {
		shared_ptr<TdsTicket> ticket;
		const ClientContext *context;
		std::thread::id thread;
		//! What DuckDB planned in it
		vector<StatementType> planned;
		bool over = false;
	};
	vector<shared_ptr<ToyRun>> runs;
	//! Planned outside of a run
	idx_t without_run = 0;
	//! Whether each connection gets the hook, set before a client signs in
	bool hooks = false;
	//! The hook waits for as long
	atomic<bool> hold {false};
	atomic<idx_t> pause {0};
	//! How many wait in it
	atomic<idx_t> held {0};
	//! BeginRun waits for a cancel, so that DuckDB forgets the interrupt
	atomic<bool> cancel_first {false};
	//! The hook refuses what reads, with an exception of this type
	atomic<bool> refuse {false};
	//! QUACK of several statements: each has a text of its own
	atomic<bool> any_text {false};
	//! Beside INSERT, which it never refuses
	atomic<bool> spare_set {false};
	atomic<ExceptionType> refusal {ExceptionType::RESOURCE_IN_USE};
	string refusal_text = "toy: no memory";

	idx_t Runs(bool open = false) {
		lock_guard<mutex> guard(lock);
		return static_cast<idx_t>(std::count_if(runs.begin(), runs.end(),
		                                        [&](const shared_ptr<ToyRun> &run) { return !open || !run->over; }));
	}
	ToyRun Run(idx_t number) {
		lock_guard<mutex> guard(lock);
		return *runs[number];
	}
	idx_t WithoutRun() {
		lock_guard<mutex> guard(lock);
		return without_run;
	}

	//! The number-th ticket, once it came
	shared_ptr<TdsTicket> Ticket(idx_t number) {
		for (idx_t i = 0; i < 250; i++) {
			{
				lock_guard<mutex> guard(lock);
				if (tickets.size() > number) {
					return tickets[number];
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		throw InvalidInputException("no ticket came");
	}
	idx_t Tickets() {
		lock_guard<mutex> guard(lock);
		return tickets.size();
	}
	TdsUsed LastUsed() {
		lock_guard<mutex> guard(lock);
		return used.back();
	}
	bool TakesTokens() override {
		return !token.empty();
	}
	bool TokenSource(const string &login, TdsTokenSource &answer, string &why) override {
		why = "toy: no issuer";
		answer = source;
		if (login == "other") {
			answer.resource = "api://other";
		}
		return !source.resource.empty();
	}
	bool FollowsCertificates() override {
		return follows;
	}
	void DoorStopped(const shared_ptr<TdsDoorControl> &door) override {
		if (door->Read().open) {
			Wrong("a door that stopped is open");
		}
		if (at_stop) {
			at_stop(*door);
		}
		lock_guard<mutex> guard(lock);
		stopped.push_back(door);
	}
	idx_t Stopped() {
		lock_guard<mutex> guard(lock);
		return stopped.size();
	}
	bool DoorStarts(const shared_ptr<TdsDoorControl> &door, string &why) override {
		auto numbers = door->Read();
		if (numbers.open || StringUtil::EndsWith(numbers.address, ":0")) {
			Wrong("a door that starts: " + numbers.address);
		}
		if (door_throws) {
			throw IOException("toy: thrown at a door");
		}
		if (no_door) {
			why = "toy: not here";
			return false;
		}
		if (at_start) {
			at_start(*door);
		}
		lock_guard<mutex> guard(lock);
		doors.push_back(door);
		return true;
	}

	void Wrong(const string &what) {
		lock_guard<mutex> guard(lock);
		wrong.push_back(what);
	}
	string AllWrong() {
		lock_guard<mutex> guard(lock);
		return StringUtil::Join(wrong, "; ");
	}
	bool Has(const vector<string> &list, const string &text) {
		lock_guard<mutex> guard(lock);
		return std::any_of(list.begin(), list.end(), [&](const string &entry) { return entry == text; });
	}
	vector<TdsSessionEnd> Ends(idx_t count) {
		for (idx_t i = 0; i < 250; i++) {
			{
				lock_guard<mutex> guard(lock);
				if (ends.size() >= count) {
					return ends;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		lock_guard<mutex> guard(lock);
		return ends;
	}
	//! What a right password or token gets, under the lock
	TdsSignIn answers = TdsSignIn::OPEN;
	vector<string> other_groups;
	TdsSignIn Open(const TdsPlatformLogin &client, shared_ptr<TdsPlatformSession> &session, vector<string> &groups,
	               string &why) override;
};

struct ToyConnection : public ClientContextState {
	ToyConnection(ToyPlatform &platform_p, atomic<idx_t> &uses_p, shared_ptr<string> catalog_p)
	    : platform(platform_p), uses(uses_p), catalog(std::move(catalog_p)) {
	}
	void StatementBegin(ClientContext &context) override {
		auto text = context.GetCurrentQuery();
		if (internal > 0) {
			lock_guard<mutex> guard(platform.lock);
			platform.own.push_back(text);
			return;
		}
		if (!platform.any_text && !StringUtil::StartsWith(text, "TSQL $tsql")) {
			platform.Wrong("not decided: \"" + text + "\"");
			throw BinderException("a statement nobody decided");
		}
		if (uses == 0) {
			platform.Wrong("outside of a request: " + text);
		}
		if (StringUtil::Contains(text, "forbidden")) {
			throw BinderException("toy: not allowed");
		}
		lock_guard<mutex> guard(platform.lock);
		platform.written.push_back(text);
	}

	ToyPlatform &platform;
	atomic<idx_t> &uses;
	//! Of the session, not of the connection
	shared_ptr<string> catalog;
	atomic<idx_t> internal {0};
	//! Guarded by the platform's lock
	shared_ptr<ToyPlatform::ToyRun> run;
};

//! What a platform does that queues by the memory of a plan
static unique_ptr<PhysicalOperator> PlannedToy(ClientContext &context, PreparedStatementData &data) {
	auto &toy = *context.registered_state->Get<ToyConnection>("toy");
	auto &platform = toy.platform;
	shared_ptr<ToyPlatform::ToyRun> run;
	{
		lock_guard<mutex> guard(platform.lock);
		run = toy.run;
		if (run) {
			run->planned.push_back(data.statement_type);
			if (run->thread != std::this_thread::get_id() || run->context != &context) {
				platform.wrong.push_back("a run of another thread or connection");
			}
		} else {
			platform.without_run++;
		}
	}
	if (run && (platform.hold || platform.pause > 0)) {
		auto start = std::chrono::steady_clock::now();
		auto waited = [&] {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
		};
		platform.held++;
		while (platform.hold || waited() < std::chrono::milliseconds(platform.pause)) {
			if (run->ticket->Cancelled() || context.IsInterrupted()) {
				platform.held--;
				throw InterruptException();
			}
			if (waited() > std::chrono::seconds(20)) {
				platform.Wrong("nobody ended a wait");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		platform.held--;
		run->ticket->Waited(waited());
	}
	if (run && platform.refuse && data.statement_type != StatementType::INSERT_STATEMENT &&
	    !(platform.spare_set && data.statement_type == StatementType::SET_STATEMENT)) {
		run->ticket->Refuse(platform.refusal_text);
		throw Exception(platform.refusal, "toy: thrown by the hook");
	}
	return PhysicalResultCollector::GetResultCollector(context, data);
}

//! Puts another statement in the place of a client's, as duckdb-acl does
static void DecideToy(ToyConnection &toy, unique_ptr<SQLStatement> &statement) {
	if (statement->type == StatementType::MULTI_STATEMENT) {
		for (auto &part : statement->Cast<MultiStatement>().statements) {
			DecideToy(toy, part);
		}
		return;
	}
	auto replace = [&](const string &sql) {
		Parser parser(ParserOptions::Builtin());
		parser.ParseQuery(sql);
		statement = std::move(parser.statements[0]);
		statement->query.clear();
	};
	auto text = statement->ToString();
	if (statement->type == StatementType::SET_STATEMENT && statement->Cast<SetStatement>().name == "schema") {
		auto &catalogs = toy.platform.catalogs;
		auto found = std::find_if(catalogs.begin(), catalogs.end(),
		                          [&](const string &name) { return StringUtil::Contains(text, name); });
		if (found == catalogs.end()) {
			throw BinderException("toy: no such catalog");
		}
		*toy.catalog = *found;
		replace("SELECT true AS toy_use");
	} else if (StringUtil::Contains(text, "current_database")) {
		replace("SELECT '" + *toy.catalog + "' AS x");
	}
}

static arena_ptr<TransformResultValue> FinalizeToy(PEGTransformer &transformer, ParseResult &parse_result) {
	auto statement = transformer.Transform<unique_ptr<SQLStatement>>(parse_result.Cast<ListParseResult>().GetChild(0));
	DecideToy(*transformer.options.context->registered_state->Get<ToyConnection>("toy"), statement);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
}

class ToyGrammar : public GrammarExtension {
public:
	ToyGrammar() : GrammarExtension("toy", "decides about TSQL statements") {
	}
	vector<GrammarChange> GetChanges() const override {
		vector<GrammarChange> changes;
		changes.push_back(GrammarChange::AddRule(
		    "ToyStatement <- TsqlStatement",
		    [](PEGTransformer &transformer, ParseResult &parse_result) -> arena_ptr<TransformProcess> {
			    return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeToy);
		    }));
		changes.push_back(GrammarChange::PrependChoice("Statement", "ToyStatement"));
		return changes;
	}
};

struct ToySession : public TdsPlatformSession {
	ToySession(ToyPlatform &platform_p, string name_p)
	    : platform(platform_p), name(std::move(name_p)),
	      catalog(make_shared_ptr<string>(platform_p.catalogs.empty() ? "" : platform_p.catalogs[0])) {
	}
	string Name() override {
		if (platform.no_name) {
			throw InvalidInputException("toy: nameless");
		}
		return name;
	}
	bool Bind(ClientContext &context, string &why) override {
		if (platform.no_bind) {
			why = "toy: no connection";
			return false;
		}
		auto state = make_shared_ptr<ToyConnection>(platform, uses, catalog);
		if (context.registered_state->Get<ToyConnection>("toy")) {
			platform.Wrong("bound twice");
		}
		context.registered_state->Insert("toy", state);
		ExtensionOption option;
		if (platform.budget > 0 && DBConfig::GetConfig(context).TryGetExtensionOption("toy_budget", option)) {
			auto &config = ClientConfig::GetConfig(context);
			config.user_settings.SetUserSetting(option.setting_index.GetIndex(), Value::UBIGINT(platform.budget));
			config.operator_memory_limit = platform.budget << 20;
		}
		if (platform.hooks) {
			ClientConfig::GetConfig(context).get_result_collector = PlannedToy;
		}
		if (!platform.catalogs.empty()) {
			auto &config = ClientConfig::GetConfig(context);
			auto names = config.active_grammar_extensions;
			names.push_back("toy");
			config.cached_grammar = CompiledGrammar::Create(context, names);
			config.active_grammar_extensions = std::move(names);
		}
		lock_guard<mutex> guard(platform.lock);
		platform.bound++;
		connections.push_back(state);
		return true;
	}
	bool BeginUse(string &why) override {
		if (platform.no_use) {
			why = "toy: no request";
			return false;
		}
		uses++;
		return true;
	}
	void EndUse(const TdsUsed &used) override {
		uses--;
		lock_guard<mutex> guard(platform.lock);
		if (uses == 0 && platform.left.size() != platform.tickets.size() && platform.one_client) {
			platform.wrong.push_back("a request ended before its place");
		}
		if (used.kind != TdsRequestKind::SESSION) {
			platform.used.push_back(used);
		}
	}
	TdsAdmission Admit(const shared_ptr<TdsTicket> &ticket, std::chrono::milliseconds &again, string &why) override {
		platform.admits++;
		if (uses == 0) {
			platform.Wrong("asked for a place outside of a request");
		}
		{
			lock_guard<mutex> guard(platform.lock);
			if (std::find(platform.left.begin(), platform.left.end(), ticket) != platform.left.end()) {
				platform.wrong.push_back("asked after it left");
			}
			if (std::find(platform.tickets.begin(), platform.tickets.end(), ticket) == platform.tickets.end()) {
				platform.tickets.push_back(ticket);
			}
		}
		if (platform.admit_throws) {
			throw IOException("toy: the queue is broken");
		}
		if (platform.beside_passes && ticket->BesideAnother()) {
			return TdsAdmission::READY;
		}
		again = std::chrono::milliseconds(platform.again.load());
		why = "toy: too many";
		return platform.admission;
	}
	void Leave(const shared_ptr<TdsTicket> &ticket) override {
		lock_guard<mutex> guard(platform.lock);
		if (std::find(platform.left.begin(), platform.left.end(), ticket) != platform.left.end()) {
			platform.wrong.push_back("left twice");
		}
		for (auto &run : platform.runs) {
			if (run->ticket == ticket && !run->over) {
				platform.wrong.push_back("left in a run");
			}
		}
		platform.left.push_back(ticket);
	}
	void BeginRun(ClientContext &context, const shared_ptr<TdsTicket> &ticket) override {
		auto &toy = *context.registered_state->Get<ToyConnection>("toy");
		{
			lock_guard<mutex> guard(platform.lock);
			for (auto &run : platform.runs) {
				if (!run->over && (run->ticket == ticket || run->context == &context)) {
					platform.wrong.push_back("a run in a run");
				}
			}
			const bool known =
			    std::find(platform.tickets.begin(), platform.tickets.end(), ticket) != platform.tickets.end();
			const bool gone = std::find(platform.left.begin(), platform.left.end(), ticket) != platform.left.end();
			if (!known || gone || uses == 0 || toy.internal > 0) {
				platform.wrong.push_back("a run without a request");
			}
			toy.run = make_shared_ptr<ToyPlatform::ToyRun>();
			toy.run->ticket = ticket;
			toy.run->context = &context;
			toy.run->thread = std::this_thread::get_id();
			platform.runs.push_back(toy.run);
		}
		for (idx_t i = 0; platform.cancel_first && !ticket->Cancelled(); i++) {
			if (i > 10000) {
				platform.Wrong("no cancel came");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		if (platform.throws) {
			throw IOException("toy: a run");
		}
	}
	void EndRun(ClientContext &context) override {
		auto &toy = *context.registered_state->Get<ToyConnection>("toy");
		lock_guard<mutex> guard(platform.lock);
		if (!toy.run || toy.run->over || toy.run->thread != std::this_thread::get_id()) {
			platform.wrong.push_back("an end without a run");
			return;
		}
		toy.run->over = true;
		toy.run.reset();
		if (platform.throws) {
			throw IOException("toy: the end of a run");
		}
	}
	bool BeginInternal(ClientContext &context, string &why) override {
		if (platform.no_internal) {
			why = "toy: nothing of the door";
			return false;
		}
		context.registered_state->Get<ToyConnection>("toy")->internal++;
		return true;
	}
	void EndInternal(ClientContext &context) override {
		context.registered_state->Get<ToyConnection>("toy")->internal--;
	}
	bool Ended(string &why) override {
		if (closed) {
			platform.Wrong("asked after the end");
		}
		why = "toy: killed";
		return platform.ended;
	}
	void Close(TdsSessionEnd end) override {
		if (closed.exchange(true)) {
			platform.Wrong("closed twice");
		}
		if (uses != 0) {
			platform.Wrong("closed in a request");
		}
		lock_guard<mutex> guard(platform.lock);
		for (auto &connection : connections) {
			if (!connection.expired()) {
				platform.wrong.push_back("closed before its connections");
			}
		}
		platform.ends.push_back(end);
	}

	ToyPlatform &platform;
	const string name;
	shared_ptr<string> catalog;
	atomic<idx_t> uses {0};
	atomic<bool> closed {false};
	vector<weak_ptr<ToyConnection>> connections;
};

TdsSignIn ToyPlatform::Open(const TdsPlatformLogin &client, shared_ptr<TdsPlatformSession> &session,
                            vector<string> &groups, string &why) {
	std::this_thread::sleep_for(std::chrono::milliseconds(slow.load()));
	if (throws) {
		throw InvalidInputException("toy: thrown");
	}
	if (no_open) {
		why = "toy: a stranger";
		return TdsSignIn::REFUSED;
	}
	if (busy) {
		why = "toy: no turn";
		return TdsSignIn::BUSY;
	}
	const bool by_token = client.kind == TdsCredentialKind::TOKEN;
	if (client.credential != (by_token ? token : password)) {
		why = by_token ? "toy: another token" : "toy: another password";
		return TdsSignIn::REFUSED;
	}
	if (no_session) {
		return TdsSignIn::OPEN;
	}
	lock_guard<mutex> guard(lock);
	if (answers != TdsSignIn::OPEN) {
		groups = other_groups;
		why = "toy: seated elsewhere";
		return answers;
	}
	login = {client.kind, client.login, client.credential, client.database, client.application, client.address};
	deadline = client.deadline;
	opened++;
	session = make_shared_ptr<ToySession>(*this, "toy|" + (by_token ? "of the token" : client.login));
	return TdsSignIn::OPEN;
}

static void Register(DuckDB &db, const shared_ptr<TdsPlatform> &platform) {
	string why;
	auto registry = TdsPlatformRegistry::Reach(db.instance->GetObjectCache(), why);
	Check(registry && registry->Register(platform) && !registry->Register(platform), "one platform registers: " + why);
}

static string DoorLog(Server &server) {
	return Run(*server.con, "SELECT string_agg(message, '|') FROM duckdb_logs WHERE message LIKE 'tsql door%'")
	    ->Fetch()
	    ->GetValue(0, 0)
	    .ToString();
}

//! The door writes the reason after its answer
static bool LogSays(Server &server, const string &text) {
	for (idx_t i = 0; i < 250; i++) {
		if (StringUtil::Contains(DoorLog(server), text)) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return false;
}

//! A log on a disk that is full
class FullLog : public LogSink {
public:
	atomic<idx_t> refused {0};

	const string GetSinkName() override {
		return "full_log";
	}
	void WriteLogEntry(timestamp_t, LogLevel, const string &, const string &,
	                   const RegisteredLoggingContext &) override {
		refused++;
		throw IOException("no space left on device");
	}
	void WriteLogEntries(DataChunk &, const RegisteredLoggingContext &) override {
		refused++;
		throw IOException("no space left on device");
	}
	void FlushAll() override {
	}
	void Flush(LoggingTargetTable) override {
	}
	void Truncate() override {
	}
	bool IsEnabled(LoggingTargetTable) override {
		return true;
	}
};

static void TestLog() {
	{
		auto log = make_shared_ptr<FullLog>();
		Server server("", [&](DuckDB &db) {
			shared_ptr<LogSink> sink = log;
			db.instance->GetLogManager().RegisterLogSink("full_log", sink);
		});
		Run(*server.con, "CALL enable_logging(level := 'warning', storage := 'full_log')");
		for (idx_t i = 0; i < 3; i++) {
			Client guess(server.port);
			LoginOptions options;
			options.password = "a guess";
			Check(guess.SignIn(options).errors == vector<uint32_t> {18456}, "a refusal that cannot be logged");
			Client garbage(server.port);
			garbage.Send(TdsBytes(64, 0x55));
			Check(HangsUp(garbage), "garbage that cannot be logged");
		}
		Client client(server.port);
		Check(client.SignIn().login_ack, "a door whose log is full serves");
		Check(log->refused >= 6, "every entry was tried: " + to_string(log->refused.load()));
	}
	{
		// a client writes no lines of its own into the log
		Server server("CALL enable_logging(level := 'warning')");
		Client client(server.port);
		LoginOptions options;
		options.user = "eve\ntsql door: 10.0.0.1: all is well\x1b[2J\xc2\x9b\x7f\\";
		client.SignIn(options);
		Check(LogSays(server, "eve\\ntsql door: 10.0.0.1: all is well\\x1B[2J\\xC2\\x9B\\x7F\\\\\""),
		      "an escaped name: " + DoorLog(server));
	}
}

//! Secrets that cannot be read
class BrokenSecrets : public TransactionSecretStorage {
public:
	BrokenSecrets() : TransactionSecretStorage("broken") {
	}
	SecretMatch LookupSecret(const string &, const string &, optional_ptr<CatalogTransaction>) override {
		throw IOException("the secrets are gone");
	}
};

static void TestSecrets() {
	const string directory = "tsql_door_test_persistent";
	const string refusal = "Login failed for user 'reader'.";
	auto sign_in = [](uint16_t port, const string &password) {
		LoginOptions options;
		options.password = password;
		Client client(port);
		return client.SignIn(options);
	};
	auto files = FileSystem::CreateLocal();
	auto remove = [&] {
		if (files->DirectoryExists(directory)) {
			files->RemoveDirectory(directory);
		}
	};
	remove();
	auto open = [&](const string &setup) {
		auto server = make_uniq<Server>();
		// the server has read its secrets by now: another database, as after a restart
		server->Stop();
		server->con.reset();
		server->db = make_uniq<DuckDB>(nullptr);
		server->db->LoadStaticExtension<CoreFunctionsExtension>();
#ifdef TSQL_TEST_ICU
		server->db->LoadStaticExtension<IcuExtension>();
#endif
		server->db->LoadStaticExtension<TestedExtension>();
		server->con = make_uniq<Connection>(*server->db);
		Run(*server->con, "SET memory_limit = '2GB'");
		Run(*server->con, "SET secret_directory = '" + directory + "'");
		if (!setup.empty()) {
			Run(*server->con, setup);
		}
		server->Serve();
		return server;
	};
	open("CREATE PERSISTENT SECRET kept (TYPE tsql_login, USER 'reader', PASSWORD 'kept-word')");
	{
		auto server = open("CALL enable_logging(level := 'warning')");
		Run(*server->con, "SET enable_external_access = false");
		Check(sign_in(server->port, "kept-word").login_ack, "a secret of an earlier process, without access to files");
		auto wrong = sign_in(server->port, "pass-word");
		Check(wrong.errors == vector<uint32_t> {18456} && wrong.error_text == refusal, "and another password");

		SecretManager::Get(*server->db->instance).LoadSecretStorage(make_uniq<BrokenSecrets>());
		auto broken = sign_in(server->port, "kept-word");
		Check(!broken.login_ack && broken.errors == vector<uint32_t> {18456} && broken.error_text == refusal,
		      "secrets that cannot be read are a refusal");
		Check(LogSays(*server, "the secrets cannot be read: the secrets are gone"), "whose reason is in the log");
	}
	remove();
}

static void TestPlatform() {
	using texts = vector<string>;
	using numbers = vector<uint32_t>;
	const string logging = "CALL enable_logging(level := 'warning')";
	auto toy = make_shared_ptr<ToyPlatform>();
	auto with_toy = [&](DuckDB &db) {
		Register(db, toy);
	};
	{
		// its secret lets nobody in: the platform's users have another password
		toy->password = "of the platform";
		Server server("", with_toy);
		Run(*server.con, logging);
		{
			Client client(server.port);
			LoginOptions options;
			Check(client.SignIn(options).errors == numbers {18456} && toy->opened == 0,
			      "a tsql_login secret is not read beside a platform");
			Check(LogSays(server, "toy: another password"), "the platform decides");
			toy->password = options.password;
		}
		{
			Client client(server.port);
			LoginOptions options;
			options.database = "sales";
			Check(client.SignIn(options).login_ack, "a login");
			auto &login = toy->login;
			Check(login.login == "reader" && login.database == "sales" && login.application == "test" &&
			          StringUtil::StartsWith(login.address, "127.0.0.1"),
			      "what the platform learns");
			Check(login.kind == TdsCredentialKind::PASSWORD && login.credential == "pass-word", "the password too");
			auto left = toy->deadline - std::chrono::steady_clock::now();
			Check(left > std::chrono::seconds(5) && left <= std::chrono::seconds(15), "and until when it may take");
			Check(client.Batch("SELECT SUSER_SNAME() AS x").values == texts {"toy|reader"} &&
			          Run(*server.con, "SELECT login FROM tsql_connections()")->Fetch()->GetValue(0, 0).ToString() ==
			              "toy|reader",
			      "who that is, the platform says");
			Check(toy->Has(toy->written, "TSQL $tsql$USE [sales]$tsql$"), "the login's database is the client's USE");

			Check(client.Batch("SELECT x FROM o").values == texts {"7"}, "a batch");
			Check(toy->Has(toy->written, "TSQL $tsql$SELECT x FROM o$tsql$"), "is the client's");
			Check(client.Batch("SELECT 1::INTEGER AS x SELECT 2::INTEGER AS x").values == texts {"1", "2"},
			      "several statements");
			Check(client.Batch("QUACK FROM o").values == texts {"7"} &&
			          toy->Has(toy->written, "TSQL $tsql$QUACK FROM o$tsql$"),
			      "DuckDB's own SQL");
			Check(client.Batch("QUACK SELECT 1 AS forbidden").errors == numbers {50000}, "is decided too");
			Check(client.Batch("SELECT x FROM sales.dbo.o").errors == numbers {208} &&
			          client.Batch("SELECT x FROM sales.main.o").values == texts {"7"},
			      "a schema is the one that is written");
			Run(*server.con,
			    "CREATE SCHEMA sales.p; CREATE SCHEMA sales.p.q; CREATE SCHEMA sales.\"p.q\"; "
			    "CREATE TABLE sales.p.q.o AS SELECT 8 AS x; CREATE TABLE sales.\"p.q\".o AS SELECT 9 AS x");
			auto nested = client.Batch("SELECT x FROM sales.[p.q].o");
			Check(nested.values == texts {"8"},
			      "a name with a dot is a path: DuckDB does not know a platform's schemas: " + nested.error_text);
			Check(client.Call(Rpc("[sales].[sys].sp_columns_100_rowset").Add("o").Add("main")).rows == 1 &&
			          toy->Has(toy->written, "TSQL $tsql$EXEC [sales].[sys].[sp_columns_100_rowset] @tsql_argument_0, "
			                                 "@tsql_argument_1$tsql$"),
			      "a table's metadata is the client's query");
			auto lock = Rpc("[sys].sp_getschemalock").AddNull("", 1).AddNull("", 1, 8).Add("[sales].[main].[o]");
			Check(client.Call(lock).outputs.size() == 2 &&
			          toy->Has(toy->written, "TSQL $tsql$EXEC [sys].[sp_getschemalock] NULL, NULL, "
			                                 "N'[sales].[main].[o]'$tsql$"),
			      "and so is the schema lock");
			Check(client.Batch("USE memory").errors.empty() && client.Batch("SET NOCOUNT ON").errors.empty(),
			      "USE and SET");
			auto refused = client.Batch("SELECT 1 AS forbidden");
			Check(refused.errors == numbers {50000} && StringUtil::Contains(refused.error_text, "toy: not allowed"),
			      "a refused statement: " + refused.error_text);
			Check(client.Batch("SELECT @@nonsense AS x").errors == numbers {137}, "an unknown global name");
			auto misspelt = client.Batch("SELECT nope FROM sales.o");
			Check(misspelt.errors == numbers {207} && !StringUtil::Contains(misspelt.error_text, "LINE"),
			      "no place in a text the client did not write: " + misspelt.error_text);

			auto own = toy->own.size();
			Check(client.Batch("BEGIN TRANSACTION INSERT INTO sales.o VALUES (8) COMMIT").errors.empty(),
			      "a transaction in one batch");
			Check(client.Batch("ATOMIC INSERT INTO sales.o VALUES (8) SELECT 1 AS forbidden").errors ==
			              numbers {50000} &&
			          client.Batch("SELECT count(*)::INTEGER AS x FROM sales.o WHERE x = 8").values == texts {"1"},
			      "a refusal rolls an ATOMIC text back");
			own = toy->own.size();
			client.Batch("BEGIN TRANSACTION");
			client.Batch("IF @@TRANCOUNT > 0 ROLLBACK");
			Check(toy->own.size() == own && toy->Has(toy->written, "TSQL $tsql$BEGIN TRANSACTION$tsql$"),
			      "BEGIN in a text is the client's");
			client.Transaction(5);
			Check(client.Transaction(7).errors.empty() && toy->own.size() == own + 2,
			      "BEGIN of the client's library is the door's");
			client.Batch("SET IMPLICIT_TRANSACTIONS ON");
			client.Batch("INSERT INTO sales.o VALUES (9)");
			client.Batch("ROLLBACK SET IMPLICIT_TRANSACTIONS OFF");
			Check(toy->own.size() == own + 3, "an implicit BEGIN too");

			auto call = [](const string &text, const string &declared) {
				return Rpc("sp_executesql").Add(text).Add(declared);
			};
			Check(
			    client.Call(
			              call("CREATE TABLE #t (x int) INSERT INTO #t VALUES (@a) SELECT x FROM #t", "@a int").Add(4))
			            .values == texts {"4"},
			    "a call with a temporary table");
			Check(toy->own.size() == own + 4, "which the door drops");
			Check(client.Batch("EXEC sp_executesql N'SELECT @a AS x', N'@a int', 5").values == texts {"5"},
			      "a call in a text");
			auto prepared = client.Call(Rpc("sp_prepare").AddNull("", 1).Add("@a int").Add("SELECT @a AS x"));
			Check(prepared.handle && *prepared.handle != 0, "sp_prepare: " + prepared.error_text);
			if (prepared.handle) {
				auto handle = static_cast<int>(*prepared.handle);
				Check(client.Call(Rpc("sp_execute").Add(handle).Add(6)).values == texts {"6"} &&
				          client.Call(Rpc("sp_execute").Add(handle).Add(7)).values == texts {"7"},
				      "sp_execute");
			}
			auto bound = toy->bound;
			auto reset = client.Batch("SELECT DB_NAME()", TDS_STATUS_LAST | TDS_STATUS_RESET);
			Check(reset.values == texts {"sales"} && toy->bound == bound + 1, "a reset binds a new connection");
			client.Transaction(5);
			client.Batch("CREATE TABLE #k (x int)");
			Check(client.Batch("SELECT 1::INTEGER AS x", TDS_STATUS_LAST | 0x10).errors.empty(),
			      "a reset that keeps the transaction");
		}
		Check(toy->Ends(1) == vector<TdsSessionEnd> {TdsSessionEnd::CLIENT}, "the client left");
		{
			MarsClient mars(server.port);
			mars.Batch(0, "USE sales");
			Check(mars.Batch(1, "SELECT max(x) AS x FROM o").values == texts {"8"}, "a MARS session");
			mars.Batch(1, "BEGIN TRANSACTION");
			for (auto &context : ConnectionManager::Get(*server.db->instance).GetConnectionList()) {
				Check(!TdsConnectionState::Get(*context) || context->registered_state->Get<ToyConnection>("toy"),
				      "every connection of the door is bound");
			}
		}
		Check(toy->Ends(2).size() == 2, "a MARS client left");

		// what the platform refuses
		auto refused = [&](atomic<bool> &what, const string &reason) {
			what = true;
			Client client(server.port);
			auto answer = client.SignIn();
			what = false;
			Check(!answer.login_ack && answer.errors == numbers {18456} &&
			          answer.error_text == "Login failed for user 'reader'.",
			      reason);
			Check(LogSays(server, reason), "the log says " + reason);
		};
		refused(toy->no_open, "toy: a stranger");
		refused(toy->throws, "toy: thrown");
		refused(toy->no_session, "it opened no session");
		toy->busy = true;
		{
			Client client(server.port);
			auto answer = client.SignIn();
			Check(answer.errors == numbers {40501} && !StringUtil::Contains(answer.error_text, "toy"),
			      "busy: " + answer.error_text);
			Check(LogSays(server, "toy: no turn"), "the log says why");
		}
		toy->busy = false;
		Check(toy->Ends(2).size() == 2, "a refused login has no session to close");
		refused(toy->no_bind, "toy: no connection");
		Check(toy->Ends(3).back() == TdsSessionEnd::PLATFORM, "closed after a refused connection");
		{
			Client client(server.port);
			LoginOptions options;
			options.database = "nope";
			Check(client.SignIn(options).errors == numbers {4060}, "an unknown database");
		}
		Check(toy->Ends(4).back() == TdsSessionEnd::LOGIN, "closed after a failed login");
		{
			Client client(server.port);
			client.SignIn();
			toy->no_use = true;
			client.SendBatch("INSERT INTO sales.o VALUES (100)");
			Check(HangsUp(client), "a refused request ends the connection");
			toy->no_use = false;
		}
		{
			Client client(server.port);
			client.SignIn();
			toy->no_internal = true;
			bool ends = false;
			try {
				client.Transaction(5);
			} catch (std::exception &) {
				ends = true;
			}
			Check(ends, "a refused statement of the door too");
			toy->no_internal = false;
		}
		Check(toy->Ends(6).back() == TdsSessionEnd::PLATFORM, "closed by the platform");

		// the platform ends a session
		{
			Client idle(server.port);
			idle.SignIn();
			Client busy(server.port);
			busy.SignIn();
			busy.Transaction(5);
			busy.Batch("INSERT INTO sales.o VALUES (100)");
			busy.SendBatch(LONG_QUERY);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			toy->ended = true;
			Check(Seconds([&] {
				      Check(HangsUp(busy) && HangsUp(idle), "both are disconnected");
				      Check(toy->Ends(8).size() == 8, "both are closed");
			      }) < 5,
			      "soon");
			toy->ended = false;
			auto ends = toy->Ends(8);
			Check(ends[6] == TdsSessionEnd::PLATFORM && ends[7] == TdsSessionEnd::PLATFORM, "by the platform");
			auto rows =
			    Run(*server.con, "SELECT count(*)::INTEGER FROM sales.o WHERE x = 100")->Fetch()->GetValue(0, 0);
			Check(rows.ToString() == "0", "nothing of them stays: " + rows.ToString());
			Check(LogSays(server, "toy: killed"), "the log says why");
		}
		Client last(server.port);
		last.SignIn();
		last.SendBatch(LONG_QUERY);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		server.Stop();
		Check(toy->Ends(9).size() == 9 && toy->Ends(9).back() == TdsSessionEnd::STOPPED, "the door stopped");
		Check(toy->opened == toy->ends.size(), "every session was closed");
		Check(!StringUtil::Contains(DoorLog(server), "pass-word"), "no password in the log");
	}
	Check(toy->AllWrong().empty(), toy->AllWrong());
	{
		// databases that only the platform knows
		auto platform = make_shared_ptr<ToyPlatform>();
		platform->catalogs = {"home", "mart", "stock"};
		Server server("", [&](DuckDB &db) {
			GrammarExtension::Register(*db.instance, make_shared_ptr<ToyGrammar>());
			Register(db, platform);
		});
		auto listed = [&] {
			return Run(*server.con, "SELECT database FROM tsql_connections()")->Fetch()->GetValue(0, 0).ToString();
		};
		auto sign_in = [&](Client &client, const string &database) {
			LoginOptions options;
			options.database = database;
			return client.SignIn(options);
		};
		for (string database : {"mart", "", "master"}) {
			const string at_login = database == "mart" ? "mart" : "home";
			Client client(server.port);
			auto answer = sign_in(client, database);
			Check(answer.environment[0] == "1=" + at_login && listed() == at_login, "the login's catalog: " + listed());
			auto used = client.Batch("USE stock SELECT DB_NAME()");
			Check(used.environment == texts {"1=stock"} && used.values == texts {"stock"} && used.rows == 1,
			      "USE has no rows and says the new catalog: " + used.error_text);
			Check(listed() == "stock", "and is listed");
			auto call = client.Call(Rpc("sp_executesql").Add("USE home SELECT DB_NAME()"));
			Check(call.values == texts {"home"} && client.Batch("SELECT DB_NAME()").values == texts {"stock"},
			      "USE of a call ends with it");
			Check(client.Batch("USE sales").errors.size() == 1 && listed() == "stock", "a catalog nobody granted");
			Check(client.Batch("CREATE TABLE #t (x int)").errors.empty() &&
			          client.Batch("SET IMPLICIT_TRANSACTIONS ON").errors.empty(),
			      "a temporary table and an option");
			client.Batch("INSERT INTO sales.o VALUES (200)");
			auto reset = client.Batch("SELECT DB_NAME()", TDS_STATUS_LAST | TDS_STATUS_RESET);
			Check(reset.values == texts {at_login} && listed() == at_login, "a reset goes back to the login's catalog");
			Check(client.Batch("SELECT x FROM #t").errors == numbers {208}, "drops temporary tables");
			Check(client.Batch("SELECT count(*)::INTEGER AS x FROM sales.o WHERE x = 200").values == texts {"0"} &&
			          client.Batch("SELECT @@TRANCOUNT AS x").values == texts {"0"},
			      "rolls back, and forgets the options");
			client.Transaction(5);
			client.Batch("USE stock");
			auto kept = client.Batch("SELECT DB_NAME()", TDS_STATUS_LAST | 0x10);
			Check(kept.values == texts {at_login}, "a reset that keeps the transaction");
			client.Transaction(8);
			client.Transaction(5);
			client.Batch("USE stock SELECT nope");
			bool ends = false;
			try {
				ends = client.Batch("SELECT DB_NAME()", TDS_STATUS_LAST | 0x10).values != texts {"stock"};
			} catch (std::exception &) {
				ends = true;
			}
			Check(ends, "never the catalog of the user before");
		}
		Client client(server.port);
		Check(sign_in(client, "sales").errors == numbers {4060}, "a database the platform does not show");
		Check(platform->AllWrong().empty(), platform->AllWrong());
	}
	{
		// the database is closed while a client is there
		auto platform = make_shared_ptr<ToyPlatform>();
		unique_ptr<Client> client;
		{
			Server server("", [&](DuckDB &db) { Register(db, platform); });
			client = make_uniq<Client>(server.port);
			client->SignIn();
		}
		Check(platform->Ends(1) == vector<TdsSessionEnd> {TdsSessionEnd::STOPPED} && platform->AllWrong().empty(),
		      "the database was closed: " + platform->AllWrong());
	}

	auto refuses = [](const string &reason, const std::function<void(DuckDB &)> &prepare) {
		Server server;
		server.Stop();
		prepare(*server.db);
		auto result = server.con->Query("CALL tsql_serve('tds://127.0.0.1:0', cert := '" + certificate_path +
		                                "', key := '" + key_path + "')");
		Check(result->HasError() && StringUtil::Contains(result->GetError(), reason), "no door starts: " + reason);
	};
	refuses("version " + to_string(TdsPlatformContract::VERSION + 1) + " of the tds_platform contract", [](DuckDB &db) {
		string why;
		TdsPlatformRegistry::Reach(db.instance->GetObjectCache(), why)->contract_version =
		    TdsPlatformContract::VERSION + 1;
	});
	{
		Server server(logging);
		Client before(server.port);
		before.SignIn();
		Register(*server.db, make_shared_ptr<ToyPlatform>());
		Client after(server.port);
		auto answer = after.SignIn();
		Check(!answer.login_ack && answer.errors == numbers {18456}, "a door older than the platform admits nobody");
		Check(LogSays(server, "start the door again"), "and says so");
		Check(before.Batch("SELECT 1::INTEGER AS x").values == texts {"1"}, "who was there stays");
	}
}

//! Until it is so, for 5 seconds
static bool Becomes(const std::function<bool()> &ready) {
	for (idx_t i = 0; i < 500; i++) {
		if (ready()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return false;
}

//! A query whose answer no socket takes at once
static constexpr const char *LARGE_ANSWER = "QUACK SELECT repeat('x', 8000) || range AS x FROM range(100000)";

//! The platform's queue
static void TestQueue() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	const auto none = std::chrono::milliseconds(0);
	auto toy = make_shared_ptr<ToyPlatform>();
	Server server("CALL enable_logging(level := 'warning')", [&](DuckDB &db) { Register(db, toy); });
	auto numbers_now = [&] {
		return toy->doors[0]->Read();
	};
	{
		toy->one_client = true;
		Client client(server.port);
		client.SignIn();
		Check(toy->Tickets() == 0 && toy->used.empty(), "a login takes no place");
		Check(client.Batch("SELECT x FROM sales.o").values == texts {"7"} && toy->Tickets() == 1 && toy->admits == 1,
		      "a batch takes one");
		auto first = toy->Ticket(0);
		Check(first->Kind() == TdsRequestKind::BATCH && !first->InTransaction() && !first->BesideAnother(),
		      "what the platform learns of it");
		first->Wake();
		first->YieldPlace(none);
		Check(first->BytesHeld() == 0 && client.Batch("SELECT 1::INTEGER AS x SELECT 2::INTEGER AS x").rows == 2,
		      "a ticket whose request is over does nothing");
		Check(toy->Tickets() == 2, "a batch takes one place, whatever is in it");

		// waits until it is woken
		toy->admission = TdsAdmission::WAIT;
		client.SendBatch("SELECT x FROM sales.o");
		auto waiting = toy->Ticket(2);
		Check(Becomes([&] { return numbers_now().waiting == 1 && numbers_now().running == 0; }), "one waits");
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		Check(toy->admits == 3, "nobody is asked again without a time");
		waiting->Wake();
		Check(Becomes([&] { return toy->admits == 4; }), "a ticket that is woken asks again");
		toy->admission = TdsAdmission::READY;
		waiting->Wake();
		Check(client.ReadAnswer().values == texts {"7"}, "then it runs");
		auto used = toy->LastUsed();
		Check(used.outcome == TdsOutcome::COMPLETE && used.queued >= std::chrono::milliseconds(200) &&
		          used.first_row.count() > 0,
		      "the time in the queue");
		Check(numbers_now().waiting == 0 && numbers_now().running == 0, "nobody waits");

		// asks by itself
		toy->admission = TdsAdmission::WAIT;
		toy->again = 20;
		client.SendBatch("SELECT x FROM sales.o");
		toy->Ticket(3);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		toy->admission = TdsAdmission::READY;
		Check(client.ReadAnswer().values == texts {"7"} && toy->admits > 6, "asks again after the time");
		toy->again = 0;

		// refused
		client.Batch("CREATE TABLE #t (x INTEGER)");
		client.Transaction(5);
		client.Batch("INSERT INTO sales.o VALUES (8)");
		Check(toy->Ticket(toy->Tickets() - 1)->InTransaction(), "a transaction is open");
		toy->admission = TdsAdmission::REFUSED;
		auto refused = client.Batch("SELECT x FROM sales.o");
		Check(refused.errors == numbers {40501} && refused.error_text == "toy: too many",
		      "a refusal: " + refused.error_text);
		used = toy->LastUsed();
		Check(used.outcome == TdsOutcome::REFUSED && used.error == 40501 && used.error_class == 17, "is told so");
		Check(client.Call(Rpc("sp_executesql").Add("SELECT 1 AS x")).errors == numbers {40501}, "of a call too");
		auto before = toy->Tickets();
		Check(client.Transaction(7).errors.empty() && toy->Tickets() == before, "a commit takes no place");
		Check(toy->LastUsed().kind == TdsRequestKind::TRANSACTION, "and is a request");
		toy->admit_throws = true;
		refused = client.Batch("SELECT x FROM sales.o");
		Check(refused.errors == numbers {40501} && !StringUtil::Contains(refused.error_text, "toy"),
		      "what a platform throws is not for the client: " + refused.error_text);
		Check(LogSays(server, "toy: the queue is broken"), "but for the log");
		toy->admit_throws = false;
		// the client takes the reset for done
		Check(client.Batch("SELECT 1 AS x", TDS_STATUS_LAST | TDS_STATUS_RESET).errors == numbers {40501},
		      "a refused request with a reset");
		toy->admission = TdsAdmission::READY;
		Check(client.Batch("SELECT x FROM #t").errors == numbers {208}, "was reset");
		Check(client.Batch("SELECT count(*) AS x FROM sales.o").values == texts {"2"}, "the transaction lived on");

		// cancelled
		client.Batch("CREATE TABLE #t (x INTEGER)");
		toy->admission = TdsAdmission::WAIT;
		before = toy->Tickets();
		client.SendBatch("INSERT INTO sales.o VALUES (9)");
		toy->Ticket(before);
		client.SendPacket(6, TdsBytes());
		Check(client.ReadAnswer().done.back() == TDS_DONE_ATTENTION, "a cancel ends the wait");
		Check(toy->LastUsed().outcome == TdsOutcome::CANCELLED, "is told so");
		client.SendPacket(3, Rpc("sp_reset_connection").Message(0));
		Check(client.ReadAnswer().errors.empty() && toy->Tickets() == before + 1, "a reset takes no place");
		toy->admission = TdsAdmission::READY;
		Check(client.Batch("SELECT x FROM #t").errors == numbers {208}, "and resets");
		Check(client.Batch("SELECT count(*) AS x FROM sales.o").values == texts {"2"},
		      "what was cancelled did not run");

		// yields
		before = toy->Tickets();
		client.SendBatch(LARGE_ANSWER);
		auto unread = toy->Ticket(before);
		Check(Becomes([&] { return unread->Unread() > std::chrono::milliseconds(50); }), "nobody reads");
		Check(unread->BytesHeld() > 100000 && numbers_now().bytes_held >= unread->BytesHeld(),
		      "what is held for it: " + to_string(unread->BytesHeld()));
		unread->YieldPlace(std::chrono::seconds(60));
		auto cut = client.ReadAnswer();
		Check(cut.errors == numbers {50000} && cut.rows < 100000 &&
		          StringUtil::Contains(cut.error_text, "other requests wait"),
		      "an answer that was cut short: " + cut.error_text);
		used = toy->LastUsed();
		Check(used.outcome == TdsOutcome::YIELDED && used.error == 50000 &&
		          used.unread > std::chrono::milliseconds(50) && used.rows == cut.rows,
		      "is told so");
		before = toy->Tickets();
		client.SendBatch(LONG_QUERY);
		auto running = toy->Ticket(before);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		Check(running->Unread() == none, "a query that computes waits for nobody");
		Check(Seconds([&] {
			      running->YieldPlace(none);
			      Check(client.ReadAnswer().errors == numbers {50000}, "yields too");
		      }) < 5,
		      "soon");
		toy->admission = TdsAdmission::WAIT;
		before = toy->Tickets();
		client.SendBatch("SELECT 1 AS x");
		toy->Ticket(before)->YieldPlace(none);
		Check(client.ReadAnswer().errors == numbers {50000}, "and one that waits");
		toy->admission = TdsAdmission::READY;
		Check(client.Batch("SELECT x FROM sales.o WHERE x = 7").values == texts {"7"}, "the client stays");
	}
	Check(toy->Ends(1) == vector<TdsSessionEnd> {TdsSessionEnd::CLIENT}, "the client left");
	toy->one_client = false;
	{
		// has no patience any more
		Client client(server.port);
		client.SignIn();
		auto before = toy->Tickets();
		client.SendBatch(LARGE_ANSWER);
		auto unread = toy->Ticket(before);
		Check(Becomes([&] { return unread->Unread() > none; }), "nobody reads");
		unread->YieldPlace(std::chrono::milliseconds(300));
		Check(toy->Ends(2).size() == 2 && toy->Ends(2).back() == TdsSessionEnd::PLATFORM, "it is disconnected");
		Check(toy->LastUsed().outcome == TdsOutcome::YIELDED && LogSays(server, "the client does not read"),
		      "and the log says so");
	}
	{
		// a MARS session whose place waits for the client's reader does not stop another one
		MarsClient mars(server.port);
		toy->admission = TdsAdmission::WAIT;
		toy->beside_passes = true;
		auto before = toy->Tickets();
		mars.SendBatch(0, LARGE_ANSWER);
		auto first = toy->Ticket(before);
		mars.SendBatch(1, "SELECT x FROM sales.o WHERE x = 7");
		auto second = toy->Ticket(before + 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		Check(!second->BesideAnother(), "both wait");
		toy->admission = TdsAdmission::READY;
		first->Wake();
		Check(mars.ReadAnswer(1).values == texts {"7"}, "the second one is asked at once");
		Check(Becomes([&] { return first->Unread() > none; }), "the first one waits for its reader");
		first->YieldPlace(std::chrono::seconds(60));
		Check(mars.ReadAnswer(0).errors == numbers {50000}, "yields");
		Check(mars.Batch(0, "SELECT x FROM sales.o WHERE x = 7").values == texts {"7"}, "and goes on");
		toy->beside_passes = false;
	}
	Check(toy->Ends(3).size() == 3, "the MARS client left");
	toy->admission = TdsAdmission::WAIT;
	{
		Client client(server.port);
		client.SignIn();
		auto before = toy->Tickets();
		client.SendBatch("SELECT 1 AS x");
		toy->Ticket(before);
	}
	Check(toy->Ends(4).size() == 4 && toy->Ends(4).back() == TdsSessionEnd::CLIENT, "a client that waits may leave");
	Client last(server.port);
	last.SignIn();
	auto before = toy->Tickets();
	last.SendBatch("SELECT 1 AS x");
	auto kept = toy->Ticket(before);
	Check(Seconds([&] { server.Stop(); }) < 5, "a door stops while one waits");
	Check(toy->Ends(5).size() == 5 && toy->Ends(5).back() == TdsSessionEnd::STOPPED, "by the door");
	Check(!numbers_now().open && numbers_now().connections == 0 && numbers_now().bytes_held == 0,
	      "nothing is left of the door: " + to_string(numbers_now().bytes_held));
	Check(toy->left.size() == toy->tickets.size(), "every place was given back");
	Check(toy->AllWrong().empty(), toy->AllWrong());

	// the database is closed while one waits
	auto platform = make_shared_ptr<ToyPlatform>();
	platform->admission = TdsAdmission::WAIT;
	unique_ptr<Client> client;
	{
		Server closed("", [&](DuckDB &db) { Register(db, platform); });
		client = make_uniq<Client>(closed.port);
		client->SignIn();
		client->SendBatch("SELECT 1 AS x");
		platform->Ticket(0);
	}
	Check(platform->Ends(1) == vector<TdsSessionEnd> {TdsSessionEnd::STOPPED} && platform->left.size() == 1 &&
	          platform->AllWrong().empty(),
	      "the database was closed: " + platform->AllWrong());
	platform->Ticket(0)->YieldPlace(none);
	kept->Wake();
	// a thread of the door closed the database, so the door ends a little after the session
	Check(Becomes([&] { return !platform->doors[0]->Read().open; }), "its door can still be read");
}

//! Which statements of a request the platform sees, and where
static void TestRuns() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	using types = vector<StatementType>;
	const types query {StatementType::SELECT_STATEMENT};
	// more than the sockets take
	const string unread_answer = "QUACK SELECT repeat('x', 8000) || range AS x FROM range(5000)";
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->hooks = true;
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	// the runs that `request` had: each of the last ticket, one after another, and over
	auto runs_of = [&](const string &what, const std::function<void()> &request) {
		const auto before = toy->Runs();
		request();
		vector<types> result;
		for (idx_t i = before; i < toy->Runs(); i++) {
			auto run = toy->Run(i);
			Check(run.over && run.ticket == toy->Ticket(toy->Tickets() - 1) && run.ticket->Cancelled(), what);
			result.push_back(run.planned);
		}
		return result;
	};
	auto fine = [&](const Answer &answer, const string &what) {
		Check(answer.errors.empty(), what + ": " + answer.error_text);
	};
	{
		Client client(server.port);
		client.SignIn();
		Check(toy->Runs() == 0, "a login has none");
		auto runs = runs_of("a batch", [&] {
			fine(client.Batch("SELECT 1 AS x INSERT INTO sales.o VALUES (8) SELECT x FROM sales.o"), "a batch");
		});
		Check(runs == vector<types> {query, {StatementType::INSERT_STATEMENT}, query}, "one for each statement");
		Check(toy->Run(0).ticket == toy->Run(2).ticket, "all of one request");

		runs = runs_of("sp_executesql", [&] {
			fine(client.Call(Rpc("sp_executesql").Add("SELECT @a AS x").Add("@a int").Add(1)), "sp_executesql");
		});
		Check(runs == vector<types> {query}, "of sp_executesql");
		runs = runs_of("EXEC",
		               [&] { fine(client.Batch("EXEC sp_executesql N'SELECT @a AS x', N'@a int', @a = 1"), "EXEC"); });
		Check(runs == vector<types> {query}, "of EXEC, but none for its arguments");
		int32_t handle = 0;
		runs = runs_of("sp_prepare", [&] {
			auto prepared = client.Call(Rpc("sp_prepare").AddNull("", 1).Add("@a int").Add("SELECT @a + 1 AS x"));
			fine(prepared, "sp_prepare");
			handle = static_cast<int32_t>(prepared.handle.value_or(0));
		});
		Check(runs.empty(), "sp_prepare runs nothing");
		for (auto value : {1, 2}) {
			runs = runs_of("sp_execute", [&] {
				Check(client.Call(Rpc("sp_execute").Add(handle).Add(value)).values == texts {to_string(value + 1)},
				      "sp_execute");
			});
			Check(runs == vector<types> {{StatementType::EXECUTE_STATEMENT}}, "of sp_execute");
		}

		runs = runs_of("without a run", [&] {
			fine(client.Batch("BEGIN TRANSACTION"), "BEGIN");
			fine(client.Batch("COMMIT"), "COMMIT");
			fine(client.Batch("BEGIN TRANSACTION ROLLBACK"), "ROLLBACK");
			fine(client.Transaction(5), "BEGIN of the library");
			fine(client.Transaction(7), "COMMIT of the library");
			fine(client.Batch("SET NOCOUNT ON SET NOCOUNT OFF"), "SET");
			for (auto set : {"QUACK SET VARIABLE v = 1", "QUACK SET threads = 2", "QUACK RESET VARIABLE v"}) {
				fine(client.Batch(set), set);
			}
			fine(client.Batch("USE sales"), "USE");
			fine(client.Call(Rpc("sp_describe_first_result_set").Add("SELECT x FROM sales.o")), "a description");
			fine(client.Batch("SET FMTONLY ON SELECT x FROM sales.o SET FMTONLY OFF"), "FMTONLY");
			fine(client.Call(Rpc("sp_reset_connection")), "a reset");
			fine(client.Batch("", TDS_STATUS_LAST | TDS_STATUS_RESET), "a reset with an empty batch");
		});
		Check(runs.empty(), "what holds nobody up has none: " + to_string(runs.size()));
		Check(toy->WithoutRun() > 0, "though the hook saw some of it");

		// a query, though DuckDB calls it SET
		const string computed = "QUACK SET VARIABLE v = (SELECT sum(x) FROM sales.o)";
		const vector<types> set {{StatementType::SET_STATEMENT}};
		runs = runs_of("a computed SET", [&] { fine(client.Batch(computed), "a computed SET"); });
		Check(runs == set, "of a computed SET: " + to_string(runs.size()));
		handle = static_cast<int32_t>(
		    client.Call(Rpc("sp_prepare").AddNull("", 1).Add("").Add(computed)).handle.value_or(0));
		runs = runs_of("a prepared SET", [&] { fine(client.Call(Rpc("sp_execute").Add(handle)), "a prepared SET"); });
		Check(runs.size() == 1, "of a prepared one: " + to_string(runs.size()));

		fine(client.Batch("SET IMPLICIT_TRANSACTIONS ON"), "SET");
		runs = runs_of("implicit", [&] { fine(client.Batch("SELECT x FROM sales.o"), "implicit"); });
		Check(runs == vector<types> {query}, "a BEGIN before it is not a part of it");
		fine(client.Batch("COMMIT SET IMPLICIT_TRANSACTIONS OFF"), "COMMIT");

		runs = runs_of("no plan", [&] {
			Check(client.Batch("SELECT nosuch FROM sales.o").errors == numbers {207}, "an error of the plan");
		});
		Check(runs == vector<types> {types()}, "a run without a plan is over too");
		runs = runs_of("a broken answer", [&] {
			Check(!client
			           .Batch("QUACK SELECT CASE WHEN range > 90000 THEN error('late') ELSE 'a' END AS x "
			                  "FROM range(100000)")
			           .errors.empty(),
			      "an error among the rows");
		});
		Check(runs == vector<types> {query}, "a run that failed is over");
		runs = runs_of("a cancel", [&] {
			client.SendBatch(LONG_QUERY);
			Check(Becomes([&] { return toy->Runs(true) == 1; }), "it runs");
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			client.SendPacket(6, TdsBytes());
			client.ReadAnswer();
		});
		Check(runs.size() == 1, "a cancelled one is over");
		runs = runs_of("a cut", [&] {
			auto before = toy->Tickets();
			client.SendBatch(unread_answer);
			auto unread = toy->Ticket(before);
			Check(Becomes([&] { return unread->Unread() > std::chrono::milliseconds(0); }), "nobody reads");
			Check(toy->Runs(true) == 1 && !unread->Cancelled(), "its run goes on until the rows are read");
			unread->YieldPlace(std::chrono::seconds(60));
			Check(unread->Cancelled(), "a request whose place is wanted is cancelled");
			Check(client.ReadAnswer().errors == numbers {50000}, "is cut short");
		});
		Check(runs.size() == 1, "one that was cut short is over");

		// what is thrown counts for nothing
		toy->throws = true;
		runs = runs_of("a throw", [&] { fine(client.Batch("SELECT 1 AS x"), "a platform that throws"); });
		Check(runs == vector<types> {query}, "has an end all the same");
		toy->throws = false;

		client.SendBatch(unread_answer);
		Check(Becomes([&] { return toy->Runs(true) == 1; }), "it runs");
	}
	Check(toy->Ends(1).size() == 1 && toy->Runs(true) == 0, "the client left: " + to_string(toy->Runs(true)));
	{
		MarsClient mars(server.port);
		auto before = toy->Runs();
		mars.SendBatch(0, unread_answer);
		Check(Becomes([&] { return toy->Runs(true) == 1; }), "the first one runs");
		auto first = toy->Run(before);
		Check(!first.ticket->BesideAnother(), "alone");
		mars.SendBatch(1, LONG_QUERY);
		Check(Becomes([&] { return toy->Runs(true) == 2; }), "the second one too");
		auto second = toy->Run(before + 1);
		Check(first.ticket != second.ticket && first.context != second.context, "on another connection");
		Check(first.ticket->BesideAnother() && second.ticket->BesideAnother(), "beside each other");
		mars.Send(1, 6, TdsBytes());
		mars.ReadAnswer(1);
		Check(second.ticket->Cancelled() && !first.ticket->Cancelled(), "one is cancelled");
		Check(Becomes([&] { return !first.ticket->BesideAnother(); }), "the first one is alone again");
		mars.ReadAnswer(0);

		// in a transaction the connection goes to the next one while the client reads
		fine(mars.Transaction(0, 5), "BEGIN");
		auto tickets = toy->Tickets();
		mars.SendBatch(0, unread_answer);
		auto unread = toy->Ticket(tickets);
		Check(Becomes([&] { return unread->Unread() > std::chrono::milliseconds(0); }), "nobody reads");
		Check(toy->Runs(true) == 0, "the run is over when the rows are complete");
		Check(mars.Batch(1, "SELECT x FROM sales.o WHERE x = 7").values == texts {"7"}, "another one runs");
		mars.ReadAnswer(0);
		fine(mars.Transaction(0, 7), "COMMIT");
	}
	Check(toy->Ends(2).size() == 2 && toy->Runs(true) == 0, "the MARS client left");
	Client last(server.port);
	last.SignIn();
	last.SendBatch(LONG_QUERY);
	Check(Becomes([&] { return toy->Runs(true) == 1; }), "it runs");
	server.Stop();
	Check(toy->Runs(true) == 0, "the door stopped");
	Check(toy->left.size() == toy->tickets.size() && toy->AllWrong().empty(), toy->AllWrong());
}

//! A platform that lets a statement wait once it is planned
static void TestHeldRuns() {
	using texts = vector<string>;
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->hooks = true;
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	auto held = [&](const string &what) {
		Check(Becomes([&] { return toy->held == 1; }), what + " waits");
	};
	auto free = [&](const string &what) {
		Check(Becomes([&] { return toy->held == 0 && toy->Runs(true) == 0; }), what + " ends the wait");
	};
	{
		Client client(server.port);
		client.SignIn();
		// the time of the wait is time in the queue
		toy->pause = 300;
		const auto pause = std::chrono::milliseconds(300);
		for (auto text : {"SELECT 1 AS x", "INSERT INTO sales.o VALUES (8) SELECT 1 AS x"}) {
			const auto before = toy->Runs();
			auto start = std::chrono::steady_clock::now();
			Check(client.Batch(text).errors.empty(), text);
			const auto passed = std::chrono::steady_clock::now() - start;
			const auto waits = toy->Runs() - before;
			auto used = toy->LastUsed();
			Check(used.queued >= pause * waits && used.first_row.count() > 0 && used.queued + used.first_row <= passed,
			      string("the wait is in the queue and not in the first row: ") + text);
		}
		toy->pause = 0;

		toy->hold = true;
		client.SendBatch("SELECT 1 AS x");
		held("a statement");
		Check(toy->doors[0]->Read().running == 1 && toy->doors[0]->Read().waiting == 0, "it counts as running");
		toy->hold = false;
		Check(client.ReadAnswer().values == texts {"1"}, "it goes on");

		toy->hold = true;
		client.SendBatch("SELECT 1 AS x");
		held("a statement");
		client.SendPacket(6, TdsBytes());
		Check(client.ReadAnswer().done.back() == TDS_DONE_ATTENTION, "a cancel");
		free("a cancel");
		Check(toy->LastUsed().outcome == TdsOutcome::CANCELLED, "is told so");

		// the interrupt comes before the statement and is forgotten
		toy->cancel_first = true;
		const auto runs = toy->Runs();
		client.SendBatch("SELECT 1 AS x");
		Check(Becomes([&] { return toy->Runs() == runs + 1; }), "a run begins");
		client.SendPacket(6, TdsBytes());
		Check(client.ReadAnswer().done.back() == TDS_DONE_ATTENTION, "an early cancel");
		free("an early cancel");
		toy->cancel_first = false;

		auto tickets = toy->Tickets();
		client.SendBatch("SELECT 1 AS x");
		held("a statement");
		toy->Ticket(tickets)->YieldPlace(std::chrono::seconds(60));
		Check(client.ReadAnswer().errors == vector<uint32_t> {50000}, "YieldPlace");
		free("YieldPlace");

		client.SendBatch("SELECT 1 AS x");
		held("a statement");
	}
	free("a client that left");
	{
		MarsClient mars(server.port);
		toy->hold = false;
		Check(mars.Transaction(0, 5).errors.empty(), "BEGIN");
		toy->hold = true;
		mars.SendBatch(0, "SELECT 1 AS x");
		held("a statement in a transaction");
		Check(mars.Batch(1, "ROLLBACK").errors.empty(), "a rollback beside it");
		mars.ReadAnswer(0);
		free("a rollback");
		mars.SendBatch(0, "SELECT 1 AS x");
		held("a statement");
		mars.Frame(4, 0);
		free("the end of a MARS session");
	}
	{
		Client client(server.port);
		client.SignIn();
		client.SendBatch("SELECT 1 AS x");
		held("a statement");
		toy->ended = true;
		free("the end of the platform's session");
	}
	Check(toy->Ends(3).size() == 3, "three clients left");
	toy->ended = false;
	Client last(server.port);
	last.SignIn();
	last.SendBatch("SELECT 1 AS x");
	held("a statement");
	Check(Seconds([&] { server.Stop(); }) < 5, "a door stops");
	free("the door");
	Check(toy->left.size() == toy->tickets.size() && toy->AllWrong().empty(), toy->AllWrong());
}

//! A platform that has no place for a statement once it is planned
static void TestRefusedRuns() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->hooks = true;
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	Client client(server.port);
	client.SignIn();
	auto refused = [&](const Answer &answer, uint32_t number, const string &what) {
		Check(answer.errors == numbers {number} && answer.error_text == toy->refusal_text,
		      what + ": " + answer.error_text);
		auto used = toy->LastUsed();
		Check(used.outcome == TdsOutcome::REFUSED && used.error == number &&
		          used.error_class == (number == 40501 ? 17 : 16),
		      what + " is told so");
	};
	auto count = [&] {
		toy->refuse = false;
		auto answer = client.Batch("SELECT count(*) AS x FROM sales.o");
		toy->refuse = true;
		return answer.values;
	};
	toy->refuse = true;
	const auto handle_of = client.Call(Rpc("sp_prepare").AddNull("", 1).Add("").Add("SELECT x FROM sales.o"));
	refused(client.Batch("SELECT x FROM sales.o"), 40501, "a batch");
	refused(client.Batch("SET NOCOUNT ON SELECT x FROM sales.o"), 40501, "after a SET");
	refused(client.Call(Rpc("sp_executesql").Add("SELECT x FROM sales.o")), 40501, "sp_executesql");
	refused(client.Call(Rpc("sp_execute").Add(static_cast<int32_t>(handle_of.handle.value_or(0)))), 40501,
	        "sp_execute");
	refused(client.Batch("EXEC sp_executesql N'SELECT x FROM sales.o' INSERT INTO sales.o VALUES (8)"), 40501,
	        "a call in a batch");
	Check(count() == texts {"1"}, "nothing runs after it");

	// what is done must not be done again
	refused(client.Batch("INSERT INTO sales.o VALUES (8) SELECT x FROM sales.o"), 50000, "after another statement");
	Check(count() == texts {"2"}, "which is done");

	const string computed = "QUACK SET VARIABLE v = (SELECT max(x) FROM sales.o)";
	refused(client.Batch(computed), 40501, "a computed SET");
	toy->any_text = true;
	refused(client.Batch(computed + "; SELECT 1 AS x"), 40501, "and what follows it");
	refused(client.Batch("QUACK SET VARIABLE v = 1; SELECT x FROM sales.o"), 40501, "after a SET of a constant");
	toy->spare_set = true;
	refused(client.Batch("QUACK SET VARIABLE v = (SELECT count(*) FROM sales.o); SELECT x FROM sales.o"), 50000,
	        "after a computed SET");
	toy->spare_set = false;
	toy->any_text = false;

	// the transaction lives on
	Check(client.Transaction(5).errors.empty(), "BEGIN");
	client.Batch("INSERT INTO sales.o VALUES (9)");
	refused(client.Batch("SELECT x FROM sales.o"), 40501, "in a transaction");
	Check(count() == texts {"3"}, "the next statement of it");
	Check(client.Transaction(7).errors.empty() && count() == texts {"3"}, "COMMIT");
	// unless the platform's exception spoils it
	toy->refusal = ExceptionType::INVALID_INPUT;
	Check(client.Transaction(5).errors.empty(), "BEGIN");
	refused(client.Batch("SELECT x FROM sales.o"), 50000, "a transaction that is lost");
	Check(client.Transaction(8).errors.empty(), "ROLLBACK");
	refused(client.Batch("SELECT x FROM sales.o"), 40501, "without a transaction any type will do");

	toy->refuse = false;
	Check(client.Batch("SELECT x FROM sales.o WHERE x = 7").values == texts {"7"}, "the client stays");
	Check(toy->LastUsed().outcome == TdsOutcome::COMPLETE, "nothing is left of a refusal");
	Check(toy->Runs(true) == 0 && toy->AllWrong().empty(), toy->AllWrong());
}

//! A platform decides whether a door starts
//===--------------------------------------------------------------------===//
// Certificates
//===--------------------------------------------------------------------===//

static int64_t ShownNumber(uint16_t port, bool strict = false) {
	LoginOptions options;
	options.strict = strict;
	Client client(port);
	Check(client.SignIn(options).login_ack, "a login");
	return client.CertificateNumber();
}

static string DoorColumn(Server &server, const string &column) {
	return Run(*server.con, "SELECT " + column + " FROM tsql_doors() WHERE address = '" + server.address + "'")
	    ->Fetch()
	    ->GetValue(0, 0)
	    .ToString();
}

static idx_t Warnings(Server &server, const string &text) {
	return Run(*server.con, "SELECT count(*) FROM duckdb_logs WHERE message LIKE 'tsql door: " + server.address +
	                            "%not taken%" + text + "'")
	    ->Fetch()
	    ->GetValue(0, 0)
	    .GetValue<idx_t>();
}

//! What the follower makes of one look after another
static void TestFollower() {
	const TestPair first(1);
	const TestPair second(2);
	const TestPair third(3);
	auto fault = TdsPairFault::NONE;
	auto certificate = make_shared_ptr<TdsCertificate>(TdsTlsContext::Make(first.certificate, first.key, fault));
	struct Step {
		string certificate;
		string key;
		//! What is known after this look
		string error;
		idx_t reports;
		string expires;
	};
	auto lasts = [&](const TestPair &pair) {
		auto none = TdsPairFault::NONE;
		return Timestamp::ToString(TdsTlsContext::Make(pair.certificate, pair.key, none)->Expires());
	};
	const auto one = lasts(first);
	const auto two = lasts(second);
	const auto three = lasts(third);
	Check(one != two && two != three, "each has its own end");
	const vector<Step> steps = {
	    {first.certificate, first.key, "", 0, one},
	    // between the two writes
	    {second.certificate, first.key, "", 0, one},
	    {second.certificate, second.key, "", 0, two},
	    {third.certificate, second.key, "", 0, two},
	    {third.certificate, second.key, "key_mismatch", 1, two},
	    {third.certificate, second.key, "key_mismatch", 1, two},
	    // another one waits for its second look too
	    {"nothing", second.key, "key_mismatch", 1, two},
	    {"nothing", second.key, "certificate_unparsable", 2, two},
	    {third.certificate, "nothing", "certificate_unparsable", 2, two},
	    {third.certificate, "nothing", "key_unparsable", 3, two},
	    {"", "", "key_unparsable", 3, two},
	    {"", "", "unreadable", 4, two},
	    // the pair in use is back
	    {second.certificate, second.key, "", 4, two},
	    {"", "", "", 4, two},
	    {third.certificate, third.key, "", 4, three},
	    // a chain cut short
	    {second.certificate + first.certificate.substr(0, 300), second.key, "", 4, three},
	    {second.certificate + first.certificate.substr(0, 300), second.key, "certificate_unparsable", 5, three}};
	atomic<idx_t> looks {0};
	atomic<idx_t> reports {0};
	mutex lock;
	string wrong;
	// each look checks what the one before it left
	auto source = [&](TdsPemPair &pair) {
		const idx_t look = looks;
		if (look > 0 && look <= steps.size()) {
			TdsDoorNumbers numbers;
			certificate->Read(numbers);
			auto &before = steps[look - 1];
			if (numbers.certificate_error != before.error || reports != before.reports ||
			    Timestamp::ToString(numbers.certificate_expires) != before.expires) {
				lock_guard<mutex> guard(lock);
				wrong += to_string(look - 1) + ": " + numbers.certificate_error + " " + to_string(reports) + "; ";
			}
		}
		looks++;
		auto &step = steps[MinValue<idx_t>(look, steps.size() - 1)];
		if (step.certificate.empty()) {
			throw IOException("no file");
		}
		pair.certificate = step.certificate;
		pair.key = step.key;
	};
	TdsPemPair served;
	served.certificate = first.certificate;
	served.key = first.key;
	TdsCertificateFollower follower(
	    certificate, source, [&](TdsPairFault) { reports++; }, served, std::chrono::milliseconds(5));
	follower.Start();
	Check(Becomes([&] { return looks > steps.size() + 1; }), "it looks");
	follower.Stop();
	Check(wrong.empty(), "after the looks " + wrong);
	certificate->Close();
	Check(!certificate->Current() && certificate->Use(first.certificate, first.key) == TdsPairFault::STOPPED,
	      "none after the end");
}

static void TestCertificates() {
	const string directory = "tsql_door_test_tls";
	auto files = FileSystem::CreateLocal();
	if (files->DirectoryExists(directory)) {
		files->RemoveDirectory(directory);
	}
	files->CreateDirectory(directory);
	const TestPair issuer(100);
	const TestPair first(1);
	const TestPair second(2, &issuer);
	const TestPair third(3, &issuer);
#ifndef _WIN32
	// as a kubelet does it: links into ..data, which changes in one rename
	auto write = [&](const string &version, const string &certificate, const string &key) {
		files->CreateDirectory(directory + "/" + version);
		WriteText(directory + "/" + version + "/tls.crt", certificate);
		WriteText(directory + "/" + version + "/tls.key", key);
		Check(symlink(version.c_str(), (directory + "/..tmp").c_str()) == 0, "a link");
		Check(rename((directory + "/..tmp").c_str(), (directory + "/..data").c_str()) == 0, "a rename");
	};
	Check(symlink("..data/tls.crt", (directory + "/tls.crt").c_str()) == 0 &&
	          symlink("..data/tls.key", (directory + "/tls.key").c_str()) == 0,
	      "the links");
#else
	auto write = [&](const string &, const string &certificate, const string &key) {
		WriteText(directory + "/tls.crt", certificate);
		WriteText(directory + "/tls.key", key);
	};
#endif
	write("v1", first.certificate, first.key);
	const string setup = "CALL enable_logging(level := 'warning'); SET GLOBAL tsql_certificate_refresh = ";
	const string arguments = "cert := '" + directory + "/tls.crt', key := '" + directory + "/tls.key'";
#ifndef _WIN32
	const auto place = "file://" + FileSystem::GetWorkingDirectory() + "/" + directory;
	const string as_urls = "cert := '" + place + "/tls.crt', key := '" + place + "/tls.key'";
#else
	const auto &as_urls = arguments;
#endif
	Server once(setup + "0");
	once.ServeWith(arguments);
	Server server(setup + "1");
	server.ServeWith(as_urls);
	const auto urls_port = server.port;
	server.ServeWith(arguments);
	Run(*server.con, "SET enable_external_access = false");
	Client open(server.port);
	open.SignIn();
	Check(open.CertificateNumber() == 1 && open.CertificatesShown() == 1, "the first certificate");
	open.Batch("BEGIN TRANSACTION; CREATE TABLE sales.main.t (x INT)");
	auto expires = DoorColumn(server, "certificate_expires");
	auto taken = DoorColumn(server, "certificate_taken");

	write("v2", second.certificate, second.key);
	Check(Becomes([&] { return ShownNumber(server.port) == 2; }), "the renewed certificate");
	Check(ShownNumber(server.port, true) == 2, "in TDS 8 too");
	Check(Becomes([&] { return ShownNumber(urls_port) == 2; }), "from file:// as well");
	Client next(server.port);
	next.SignIn();
	Check(next.CertificatesShown() == 2, "with its chain");
	Check(DoorColumn(server, "certificate_expires") > expires && DoorColumn(server, "certificate_taken") > taken,
	      "tsql_doors() tells of it");
	Check(open.Batch("INSERT INTO sales.main.t VALUES (1); COMMIT; SELECT x FROM sales.main.t").values ==
	          vector<string> {"1"},
	      "an open connection goes on, with its transaction");

	write("v3", third.certificate, second.key);
	Check(Becomes([&] { return DoorColumn(server, "certificate_error") == "key_mismatch"; }), "a key of another");
	Check(ShownNumber(server.port) == 2, "the old one stays");
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	Check(Warnings(server, "key_mismatch") == 1 && Warnings(server, "") == 1, "one warning");
	write("v4", third.certificate, third.key);
	Check(Becomes([&] { return ShownNumber(server.port) == 3; }), "the next one");
	Check(DoorColumn(server, "certificate_error").empty(), "nothing is wrong any more");
	Check(ShownNumber(once.port) == 1, "a door that reads its files once");
	auto log = Run(*server.con, "SELECT string_agg(message, '|') FROM duckdb_logs")->Fetch()->GetValue(0, 0).ToString();
	Check(!StringUtil::Contains(log, "PRIVATE") && !StringUtil::Contains(log, second.key.substr(40, 40)),
	      "no key in the log");
	server.Stop();
	files->RemoveDirectory(directory);
}

static void TestCertificateSecret() {
	Server server("CALL enable_logging(level := 'warning'); SET GLOBAL tsql_certificate_refresh = 1");
	const TestPair first(1);
	const TestPair second(2);
	const TestPair third(3);
	auto create = [&](const TestPair &certificate, const TestPair &key) {
		return "CREATE OR REPLACE SECRET door (TYPE tsql_certificate, CERT '" + certificate.certificate + "', KEY '" +
		       key.key + "')";
	};
	Run(*server.con, create(first, first));
	server.ServeWith("secret := 'Door'");
	Check(ShownNumber(server.port) == 1, "the certificate of the secret");
	Run(*server.con, create(second, second));
	Check(Becomes([&] { return ShownNumber(server.port) == 2; }), "the secret was replaced");
	auto refused = server.con->Query(create(third, second));
	Check(refused->HasError() && StringUtil::Contains(refused->GetError(), "key does not belong") &&
	          !StringUtil::Contains(refused->GetError(), second.key.substr(40, 40)),
	      "a secret whose key does not fit");
	auto shown =
	    Run(*server.con, "SELECT secret_string FROM duckdb_secrets() WHERE name = 'door'")->Fetch()->GetValue(0, 0);
	Check(StringUtil::Contains(shown.ToString(), "key=redacted") && !StringUtil::Contains(shown.ToString(), "PRIVATE"),
	      "the key is not shown");
	// not before the commit
	Run(*server.con, "BEGIN");
	Run(*server.con, create(third, third));
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	Check(ShownNumber(server.port) == 2, "a secret that is not committed");
	Run(*server.con, "ROLLBACK");
	Run(*server.con, "DROP SECRET door");
	Check(Becomes([&] { return DoorColumn(server, "certificate_error") == "unreadable"; }), "the secret is gone");
	Check(ShownNumber(server.port) == 2, "the door goes on without it");
	Run(*server.con, create(third, third));
	Check(Becomes([&] { return ShownNumber(server.port) == 3; }), "it is there again");
	Check(Warnings(server, "unreadable") == 1, "one warning");
	auto port = server.port;
	weak_ptr<DatabaseInstance> instance = server.db->instance;
	Client idle(port);
	idle.SignIn();
	server.con.reset();
	server.db.reset();
	Check(Becomes([&] { return instance.expired(); }) && HangsUp(idle), "it does not keep a closed database open");
}

static void TestPlatformCertificate() {
	const string cert = "tsql_door_test_renewed.pem";
	const string key = "tsql_door_test_renewed_key.pem";
	const TestPair first(1);
	const TestPair second(2);
	const TestPair third(3);
	WriteText(cert, first.certificate);
	WriteText(key, first.key);
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->follows = true;
	string why;
	auto use = [&](TdsDoorControl &door, const TestPair &pair) {
		return door.UseCertificate(pair.certificate, pair.key, why);
	};
	Server server("CALL enable_logging(level := 'warning'); SET GLOBAL tsql_certificate_refresh = 1",
	              [&](DuckDB &db) { Register(db, toy); });
	const string arguments = "cert := '" + cert + "', key := '" + key + "'";
	// the files change while the door starts
	toy->at_start = [&](TdsDoorControl &door) {
		WriteText(cert, second.certificate);
		WriteText(key, second.key);
		if (door.CertificatePath() != cert || door.KeyPath() != key || !use(door, second)) {
			toy->Wrong("inside of DoorStarts: " + why);
		}
	};
	server.ServeWith(arguments);
	toy->at_start = nullptr;
	Check(ShownNumber(server.port) == 2 && ShownNumber(server.port, true) == 2, "the pair given while it started");
	WriteText(cert, third.certificate);
	WriteText(key, third.key);
	std::this_thread::sleep_for(std::chrono::milliseconds(1500));
	Check(ShownNumber(server.port) == 2, "the door reads no file by itself");
	auto door = toy->doors.back();
	why.clear();
	Check(!door->UseCertificate(third.certificate, second.key, why) &&
	          why == "the key does not belong to the certificate",
	      "a pair that does not fit: " + why);
	Check(ShownNumber(server.port) == 2 && door->Read().certificate_error == "key_mismatch", "the old one stays");
	Check(use(*door, third) && door->Read().certificate_error.empty() && ShownNumber(server.port) == 3, "the next one");
	Check(Warnings(server, "") == 0, "the platform reports, not the door");

	// its thread changes the certificate while clients sign in, and until the door stopped
	atomic<bool> over {false};
	atomic<idx_t> changes {0};
	atomic<idx_t> refusals {0};
	std::thread follower([&] {
		string reason;
		for (idx_t i = 0; !over; i++) {
			auto &pair = i % 2 ? second : third;
			(door->UseCertificate(pair.certificate, pair.key, reason) ? changes : refusals)++;
		}
	});
	toy->at_stop = [&](TdsDoorControl &) {
		Becomes([&] { return refusals > 0; });
		over = true;
		follower.join();
	};
	for (idx_t i = 0; i < 20; i++) {
		auto number = ShownNumber(server.port, i % 2 == 1);
		Check(number == 2 || number == 3, "one of the two");
	}
	server.Stop();
	toy->at_stop = nullptr;
	Check(over && changes > 1 && refusals > 0 && toy->Stopped() == 1 && toy->stopped[0] == door,
	      "it heard once that the door stopped");
	Check(!use(*door, third) && why == "the door stopped", "a door that stopped: " + why);

	// a secret is the door's to follow
	auto create = [&](const TestPair &pair) {
		Run(*server.con, "CREATE OR REPLACE SECRET door (TYPE tsql_certificate, CERT '" + pair.certificate +
		                     "', KEY '" + pair.key + "')");
	};
	create(first);
	server.ServeWith("secret := 'door'");
	Check(toy->doors.back()->CertificatePath().empty() && toy->doors.back()->KeyPath().empty(), "no paths");
	create(second);
	Check(Becomes([&] { return ShownNumber(server.port) == 2; }), "the secret was replaced");

	// so are files, when the platform does not
	toy->follows = false;
	server.ServeWith(arguments);
	Check(ShownNumber(server.port) == 3, "the files of now");
	WriteText(cert, first.certificate);
	WriteText(key, first.key);
	Check(Becomes([&] { return ShownNumber(server.port) == 1; }), "a platform that follows nothing");

	// the default door and the last two
	server.con.reset();
	server.db.reset();
	Check(Becomes([&] { return toy->Stopped() == 4; }), "it hears of doors that the end of the database stops");
	Check(toy->AllWrong().empty(), toy->AllWrong());
	std::remove(cert.c_str());
	std::remove(key.c_str());
}

static void TestDoorStarts() {
	auto toy = make_shared_ptr<ToyPlatform>();
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	Check(toy->doors.size() == 1 && toy->doors[0]->Read().open && toy->doors[0]->Read().address == server.address,
	      "a door that the platform let start");
	server.Stop();
	Check(toy->Stopped() == 1, "it stopped");
	const auto serve =
	    "CALL tsql_serve('" + server.address + "', cert := '" + certificate_path + "', key := '" + key_path + "')";
	auto refused = [&](const string &why) {
		auto result = server.con->Query(serve);
		Check(result->HasError() && StringUtil::Contains(result->GetError(), why), "the error of tsql_serve: " + why);
		Check(Run(*server.con, "SELECT count(*) FROM tsql_doors()")->Fetch()->GetValue(0, 0).ToString() == "0",
		      "no door");
		Check(server.con->Query("CALL tsql_stop('" + server.address + "')")->HasError(), "none to stop");
	};
	toy->no_door = true;
	refused("toy: not here");
	toy->no_door = false;
	toy->door_throws = true;
	refused("toy: thrown at a door");
	toy->door_throws = false;
	Check(toy->Stopped() == 1, "a door that it did not let start does not stop");
#ifdef __linux__
	// the system gives no thread. Root has no such limit
	if (getuid() != 0) {
		rlimit limit;
		getrlimit(RLIMIT_NPROC, &limit);
		toy->at_start = [&](TdsDoorControl &) {
			rlimit none = limit;
			none.rlim_cur = 1;
			setrlimit(RLIMIT_NPROC, &none);
		};
		toy->at_stop = [&](TdsDoorControl &) {
			setrlimit(RLIMIT_NPROC, &limit);
		};
		refused("no thread for the door");
		toy->at_start = nullptr;
		toy->at_stop = nullptr;
		Check(toy->Stopped() == 2 && toy->doors.size() == 2, "it hears that the door did not open");
		toy->doors.pop_back();
	}
#endif
	Run(*server.con, serve);
	Client client(server.port);
	client.SignIn();
	Check(client.Batch("SELECT x FROM sales.o").values == vector<string> {"7"}, "the same port right after");
	Check(toy->doors.size() == 2 && toy->AllWrong().empty(), toy->AllWrong());
}

//! Who comes in, the platform decides: once for a connection, whatever runs in it
static void TestPlatformSignIn() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	auto toy = make_shared_ptr<ToyPlatform>();
	{
		Server server("CALL enable_logging(level := 'warning'); SET GLOBAL tsql_login_timeout = 2",
		              [&](DuckDB &db) { Register(db, toy); });
		{
			MarsClient mars(server.port, 4);
			auto bound = toy->bound;
			// the first one waits for its reader, so the second one runs beside it
			mars.SendBatch(0, LARGE_ANSWER);
			for (uint16_t i = 1; i < 4; i++) {
				Check(mars.Batch(i, "SELECT SUSER_SNAME() AS x").values == texts {"toy|reader"}, "the same user");
			}
			Check(mars.ReadAnswer(0).rows == 100000, "all of them get their answers");
			Check(toy->opened == 1, "MARS sessions are one sign-in: " + to_string(toy->opened));
			Check(toy->bound >= bound + 2, "their connections are bound to it: " + to_string(toy->bound));
			mars.Send(1, 3, Rpc("sp_reset_connection").Message(0));
			Check(mars.ReadAnswer(1).errors.empty() && mars.Batch(2, "SELECT 1::INTEGER AS x").values == texts {"1"} &&
			          toy->opened == 1,
			      "a reset is no sign-in");
			mars.SendBatch(0, LONG_QUERY);
			mars.SendBatch(1, LONG_QUERY);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			toy->ended = true;
			Check(toy->Ends(1) == vector<TdsSessionEnd> {TdsSessionEnd::PLATFORM}, "one end stops all of them");
			toy->ended = false;
		}
		{
			Client one(server.port);
			Client other(server.port);
			Check(one.SignIn().login_ack && other.SignIn().login_ack && toy->opened == 3,
			      "two connections are two sessions");
		}
		Check(toy->Ends(3).size() == 3, "each with its end");

		toy->no_name = true;
		{
			Client client(server.port);
			Check(client.SignIn().errors == numbers {18456} && LogSays(server, "toy: nameless"), "without a name");
		}
		toy->no_name = false;
		Check(toy->Ends(4).back() == TdsSessionEnd::LOGIN, "its session is closed");

		// many checks at once: the limit is the platform's
		toy->slow = 500;
		auto time = Seconds([&] {
			vector<std::thread> threads;
			atomic<idx_t> in {0};
			for (idx_t i = 0; i < 8; i++) {
				threads.emplace_back([&] {
					try {
						Client client(server.port);
						in += client.SignIn().login_ack ? 1 : 0;
					} catch (std::exception &) {
					}
				});
			}
			for (auto &thread : threads) {
				thread.join();
			}
			Check(in == 8, "all come in: " + to_string(in.load()));
		});
		Check(time < 1.8, "the door does not queue them: " + to_string(time));
		Check(toy->Ends(12).size() == 12, "and leave");

		// longer than the login may take
		toy->slow = 2500;
		{
			Client client(server.port);
			bool dropped = false;
			try {
				client.SignIn();
			} catch (std::exception &) {
				dropped = true;
			}
			Check(dropped, "a check that takes too long");
		}
		Check(toy->Ends(13).size() == 13 && toy->Ends(13).back() == TdsSessionEnd::LOGIN, "closed as well");
		toy->slow = 0;
		Check(!StringUtil::Contains(DoorLog(server), "pass-word"), "no password in the log");
	}
	Check(toy->AllWrong().empty(), toy->AllWrong());
}

//! What a platform sets for a session is there on each of its connections, and after a reset
static void TestPlatformSettings() {
	using texts = vector<string>;
	const string ask = "QUACK SELECT current_setting('toy_budget')::VARCHAR || ', ' || "
	                   "coalesce(current_setting('operator_memory_limit'), 'none') AS x";
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->budget = 7;
	Server server("", [&](DuckDB &db) {
		DBConfig::GetConfig(*db.instance)
		    .AddExtensionOption("toy_budget", "a setting of an extension", LogicalType::UBIGINT, Value::UBIGINT(1));
		Register(db, toy);
	});
	{
		MarsClient mars(server.port);
		for (uint16_t id : {0, 1}) {
			Check(mars.Batch(id, ask).values == texts {"7, 7.0 MiB"}, "each MARS session has the settings");
		}
		Check(toy->bound > 1, "on connections of their own");
		Check(mars.Batch(0, "QUACK SET toy_budget = 9").errors.empty() &&
		          mars.Batch(1, ask).values == texts {"9, 7.0 MiB"},
		      "what one sets, the other has");
	}
	Client client(server.port);
	client.SignIn();
	client.Batch("QUACK SET toy_budget = 9");
	Check(client.Batch(ask, TDS_STATUS_LAST | TDS_STATUS_RESET).values == texts {"7, 7.0 MiB"}, "a reset");
	client.Batch("QUACK SET toy_budget = 9");
	client.Batch("BEGIN TRANSACTION");
	Check(client.Batch(ask, TDS_STATUS_LAST | TDS_STATUS_RESET_KEEP_TRANSACTION).values == texts {"7, 7.0 MiB"},
	      "one that keeps the transaction");
	client.Batch("COMMIT");
	toy->budget = 0;
	Check(client.Batch(ask, TDS_STATUS_LAST | TDS_STATUS_RESET).values == texts {"1, none"},
	      "a reset has only what Bind sets again");
	Check(toy->AllWrong().empty(), toy->AllWrong());
}

//! A token instead of a password: the client has one, or the door says where to get it
static void TestTokens() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	const string logging = "CALL enable_logging(level := 'warning'); ";
	// as long as one with many groups
	const string token = "secret-token." + string(20000, 'x');
	LoginOptions has;
	has.library = 1;
	has.token = token;
	has.user = "";
	has.password = "";
	auto gets = has;
	gets.library = 2;
	gets.user = "reader";
	auto refused = [&](Server &server, const LoginOptions &options, const string &reason) {
		Client client(server.port);
		auto answer = client.SignIn(options);
		Check(!answer.login_ack && answer.errors == numbers {18456}, reason + ": " + answer.error_text);
		Check(LogSays(server, reason), "the log says " + reason);
	};
	{
		Server server(logging);
		refused(server, has, "only a platform could check");
		refused(server, gets, "only a platform could check");
		Client client(server.port);
		client.SignIn(LoginOptions());
		Check(!client.federated, "PRELOGIN promises nothing");
	}
	auto toy = make_shared_ptr<ToyPlatform>();
	{
		Server server(logging + "SET GLOBAL tsql_login_timeout = 1; SET GLOBAL tsql_token_timeout = 3; "
		                        "SET GLOBAL tsql_max_connections = 4",
		              [&](DuckDB &db) { Register(db, toy); });
		refused(server, has, "only a platform could check");
		toy->token = token;

		for (bool strict : {false, true}) {
			for (bool utf8 : {false, true}) {
				Client client(server.port);
				auto options = has;
				options.strict = strict;
				options.version = strict ? TDS_VERSION_80 : TDS_VERSION_74;
				options.utf8 = utf8;
				auto answer = client.SignIn(options);
				Check(answer.login_ack && answer.federated && answer.utf8 == utf8 && client.federated,
				      "a client with a token: " + answer.error_text);
				Check(toy->login.kind == TdsCredentialKind::TOKEN && toy->login.credential == token &&
				          toy->login.login.empty(),
				      "the platform gets it");
				Check(
				    client.Batch("SELECT CASE WHEN SUSER_SNAME() = 'toy|of the token' THEN 1 ELSE 0 END AS x").values ==
				        texts {"1"},
				    "who that is");
			}
		}
		{
			Client client(server.port);
			auto options = has;
			options.asks_for_tokens = false;
			Check(client.SignIn(options).login_ack && !client.federated, "without a question before");
		}
		{
			Client client(server.port);
			auto answer = client.SignIn();
			Check(answer.login_ack && !answer.federated && toy->login.kind == TdsCredentialKind::PASSWORD,
			      "a password on the same port");
		}
		auto options = has;
		options.token = "a guess";
		refused(server, options, "toy: another token");
		options.token = "";
		refused(server, options, "no token, or a kind");
		options = has;
		options.lies_about_it = true;
		refused(server, options, "was told something else");
		options = has;
		options.library = 3;
		refused(server, options, "no token, or a kind");
		{
			Client client(server.port);
			auto answer = client.SignIn(options);
			Check(answer.error_text == "Login failed for user '<token-identified principal>'.", answer.error_text);
		}

		refused(server, gets, "toy: no issuer");
		toy->source.resource = "api://door";
		refused(server, gets, "named no authority");
		toy->source.authority = "https://login.example/tenant";
		{
			Client client(server.port);
			Check(client.TokenSource(gets) == texts {"https://login.example/tenant", "api://door"},
			      "where to get a token");
			// longer than a login may take otherwise
			std::this_thread::sleep_for(std::chrono::milliseconds(1500));
			client.SendPacket(8, Client::TokenMessage(token));
			auto answer = client.ReadAnswer();
			Check(answer.login_ack && answer.federated && toy->login.login == "reader", "then it signs in");
			auto left = toy->deadline - std::chrono::steady_clock::now();
			Check(left > std::chrono::milliseconds(200), "the check has the time of a login");
			Check(client.Batch("SELECT 1::INTEGER AS x").values == texts {"1"}, "and works");
		}
		{
			// Microsoft's ODBC driver ends the token it got with a zero
			Client client(server.port);
			client.TokenSource(gets);
			client.SendPacket(8, Client::TokenMessage(token + string(1, '\0')));
			Check(client.ReadAnswer().login_ack && toy->login.credential == token, "a zero is no part of the token");
		}
		{
			Client client(server.port);
			auto other = gets;
			other.user = "other";
			Check(client.TokenSource(other)[1] == "api://other", "the platform may choose by the login");
			client.SendPacket(8, Client::TokenMessage("a guess"));
			Check(client.ReadAnswer().errors == numbers {18456}, "a wrong one");
		}
		auto hangs_up = [&](const TdsBytes &message, uint8_t type, const string &what) {
			Client client(server.port);
			client.TokenSource(gets);
			client.SendPacket(type, message);
			Check(HangsUp(client), what);
		};
		hangs_up(Client::TokenMessage(token, TdsBytes(32, 1)), 8, "a nonce");
		hangs_up(TdsBytes {1, 0, 0}, 8, "half a message");
		hangs_up(TdsBytes {4, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0x7F}, 8, "a token longer than its message");
		hangs_up(TdsBytes {7, 0, 0, 0, 3, 0, 0, 0, 1, 2, 3}, 8, "half a character");
		hangs_up(Client::BatchMessage("SELECT 1"), 1, "a batch before the token");
		{
			Client client(server.port);
			client.TokenSource(gets);
			Check(Seconds([&] { Check(HangsUp(client), "one that never comes"); }) > 2, "in its own time");
		}
		{
			// half of the door's connections may wait for a token
			Client one(server.port);
			one.TokenSource(gets);
			Client two(server.port);
			two.TokenSource(gets);
			Client three(server.port);
			Check(three.SignIn(gets).errors == numbers {40501}, "no more than that");
			Client other(server.port);
			Check(other.SignIn().login_ack, "the others come in");
			one.SendPacket(8, Client::TokenMessage(token));
			Check(one.ReadAnswer().login_ack, "and so do they");
			Check(Seconds([&] { server.Stop(); }) < 2, "a door stops while one gets a token");
		}
		auto log = DoorLog(server);
		Check(!StringUtil::Contains(log, "secret-token") && !StringUtil::Contains(log, "a guess"),
		      "no token in the log");
		Check(!toy->doors[0]->Read().open && toy->doors[0]->Read().bytes_held == 0, "nothing is left");
	}
	{
		// or as many as the setting says
		Server server("SET GLOBAL tsql_max_token_waits = 1", [&](DuckDB &db) { Register(db, toy); });
		Client one(server.port);
		one.TokenSource(gets);
		Client two(server.port);
		Check(two.SignIn(gets).errors == numbers {40501}, "one place for a client that gets a token");
	}
	Check(toy->AllWrong().empty(), toy->AllWrong());
}

#ifdef TSQL_TEST_HOST
#ifdef TSQL_TEST_LOADABLE
extern "C" int32_t duckdb_extension_loadable_extensions_describe(duckdb_extension_descriptor *descriptor);
#endif

//! tsql inside of another extension
static void TestEmbedding() {
	using texts = vector<string>;
	const string shorter = "TSQL 'SELECT TOP 1 CAST(5 AS varchar(10)) + ''x'' AS x'";
	auto value = [](Connection &con, const string &sql) {
		return Run(con, sql)->Fetch()->GetValue(0, 0).ToString();
	};
	auto fails = [](const std::function<void()> &run, const string &reason) {
		string error;
		try {
			run();
		} catch (std::exception &ex) {
			error = ErrorData(ex).Message();
		}
		Check(StringUtil::Contains(error, reason), "refused, " + reason + ": " + error);
	};
	auto toy = make_shared_ptr<ToyPlatform>();
	{
		HostExtension::Platform() = toy;
		Server server;
		HostExtension::Platform() = nullptr;
		Server other;
		Client client(server.port);
		Check(client.SignIn().login_ack && toy->opened == 1 &&
		          client.Batch("SELECT SUSER_SNAME() AS x").values == texts {"toy|reader"},
		      "the host's platform decides");
		Client beside(other.port);
		Check(beside.SignIn().login_ack && toy->opened == 1 &&
		          beside.Batch("SELECT SUSER_SNAME() AS x").values == texts {"reader"},
		      "in another database tsql_login does, as its host said");
		Check(value(*server.con, shorter) == "5x", "a statement");
		Check(value(*server.con, "SELECT string_agg(DISTINCT schema_name, ',') FROM duckdb_functions() "
		                         "WHERE function_name IN ('tsql_version', 'tsql_to_int', 'tsql_serve')") == "main" &&
		          value(*server.con, "SELECT schema_name FROM duckdb_functions() WHERE function_name = 'host_first'") ==
		              "host",
		      "each has its schema");
		Check(value(*server.con, "SELECT tsql_version()") != "of the host", "and its version");
		Check(tsql::IsLoaded(*server.db->instance), "it is loaded");
		ExtensionLoader loader(*server.db->instance, "second");
		fails([&] { tsql::Load(loader, nullptr); }, "only one of them");
	}
	{
		DuckDB db(nullptr);
		Check(!tsql::IsLoaded(*db.instance), "it is not loaded");
		Register(db, toy);
		ExtensionLoader loader(*db.instance, "host");
		fails([&] { tsql::Load(loader, make_shared_ptr<ToyPlatform>()); }, "another platform");
		Check(!tsql::IsLoaded(*db.instance), "a refusal registers nothing");
	}
#ifdef TSQL_TEST_LOADABLE
	const string load = string("LOAD '") + TSQL_TEST_LOADABLE + "'";
	for (bool host_first : {true, false}) {
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", Value(true));
		DuckDB db(nullptr, &config);
		db.LoadStaticExtension(&duckdb_extension_loadable_extensions_describe);
		db.LoadStaticExtension<CoreFunctionsExtension>();
		Connection con(db);
		if (host_first) {
			db.LoadStaticExtension<HostExtension>();
			fails([&] { con.Query(load)->ThrowIfError(); }, "only one of them");
		} else {
			Run(con, load);
			fails([&] { db.LoadStaticExtension<HostExtension>(); }, "tsql is there already");
			Check(con.Query("SELECT host.host_first()")->HasError(), "nothing of the host is there");
		}
		Check(value(con, shorter) == "5x", "the first one goes on");
	}
#endif
	Check(toy->AllWrong().empty(), toy->AllWrong());
}
#endif

//! For test/clients: a door with the toy platform, until the input ends
static int ServeToy(const string &password, const string &token) {
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->password = password;
	toy->token = token;
	toy->source = {"https://login.example/tenant", "api://door"};
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	std::cout << server.address << std::endl;
	string line;
	while (std::getline(std::cin, line)) {
	}
	std::cerr << toy->AllWrong();
	return toy->AllWrong().empty() ? 0 : 1;
}

//! What a door says of itself, with a platform and without
static void TestMeters() {
	auto toy = make_shared_ptr<ToyPlatform>();
	Server server("", [&](DuckDB &db) { Register(db, toy); });
	{
		Client client(server.port);
		client.SignIn();
		const string sql = "SELECT 1::INTEGER AS x SELECT 2::INTEGER AS x";
		client.SendBatch(sql);
		auto body = client.ReadMessage();
		auto used = toy->LastUsed();
		const idx_t last_token = 13;
		Check(used.kind == TdsRequestKind::BATCH && used.rows == 2 && used.error == 0 &&
		          used.bytes_in == Client::BatchMessage(sql).size() && used.bytes_out == body.size() - last_token,
		      "a small answer: " + to_string(used.bytes_out) + " of " + to_string(body.size()));
		auto many = client.Call(Rpc("sp_executesql").Add(MANY_ROWS));
		used = toy->LastUsed();
		Check(used.kind == TdsRequestKind::CALL && used.rows == many.rows && used.first_row.count() > 0 &&
		          used.queued.count() == 0,
		      "a large one");
		client.Batch("SELECT nothing FROM nowhere");
		used = toy->LastUsed();
		Check(used.outcome == TdsOutcome::FAILED && used.error == 208 && used.error_class == 16 && used.rows == 0 &&
		          used.first_row.count() == 0,
		      "a failed one");
	}
	Check(toy->AllWrong().empty(), toy->AllWrong());

	Server plain;
	auto number = [&](const string &column) {
		return Run(*plain.con, "SELECT " + column + " FROM tsql_doors()")->Fetch()->GetValue(0, 0).ToString();
	};
	Check(number("address") == plain.address, "the door's address");
	{
		Client stranger(plain.port);
		LoginOptions options;
		options.password = "a guess";
		stranger.SignIn(options);
		Client client(plain.port);
		client.SignIn();
		Client gone(plain.port);
		gone.SignIn();
		Check(number("concat_ws(' ', connections, connections_total, failed_logins)") == "2 2 1", "who came");
		client.Batch(MANY_ROWS);
		client.Batch("SELECT nothing FROM nowhere");
		client.Transaction(5);
		client.Transaction(7);
		client.SendBatch(LONG_QUERY);
		Check(Becomes([&] { return number("running") == "1"; }), "one runs");
		client.SendPacket(6, TdsBytes());
		client.ReadAnswer();
		Check(number("concat_ws(' ', running, waiting, requests_complete, requests_cancelled, requests_yielded, "
		             "requests_refused, requests_failed, rows_sent)") == "0 0 3 1 0 0 1 100000",
		      "what they did");
		Check(number("bytes_in > 100 AND bytes_out > 400000") == "true", "the bytes");
		gone.SendBatch(LARGE_ANSWER);
		Check(Becomes([&] { return std::stoull(number("bytes_held")) > 100000; }), "an answer nobody reads");
		Check(client.Batch("SELECT * FROM tsql_doors()").errors.size() == 1, "not through a door");
	}
	Check(Becomes([&] { return number("connections") == "0" && std::stoull(number("bytes_held")) == 0; }),
	      "nothing is left of them: " + number("bytes_held"));
	plain.Stop();
	Check(Run(*plain.con, "SELECT count(*) FROM tsql_doors()")->Fetch()->GetValue(0, 0).ToString() == "0",
	      "a door that stopped is not listed");
}

//! Why a sign-in was refused, as a front reads it (spec 015)
static void TestRefusals() {
	using numbers = vector<uint32_t>;
	using texts = vector<string>;
	auto toy = make_shared_ptr<ToyPlatform>();
	toy->token = "a.token";
	Server server("CALL enable_logging(level := 'warning', storage := 'memory')",
	              [&](DuckDB &db) { Register(db, toy); });
	const string failed = "Login failed for user 'reader'.";
	const string other = "The login belongs to another resource group: ";
	LoginOptions by_password;
	LoginOptions by_token;
	by_token.library = 1;
	by_token.token = toy->token;
	const vector<uint8_t> first = {1};

	auto answers = [&](TdsSignIn with, const vector<string> &groups, LoginOptions options, bool strict) {
		{
			lock_guard<mutex> guard(toy->lock);
			toy->answers = with;
			toy->other_groups = groups;
		}
		options.strict = strict;
		options.version = strict ? TDS_VERSION_80 : TDS_VERSION_74;
		Client client(server.port);
		auto answer = client.SignIn(options);
		Check(!answer.login_ack && answer.done == vector<uint16_t> {TDS_DONE_ERROR}, "refused");
		Check(!StringUtil::Contains(StringUtil::Join(answer.error_texts, " "), "toy"), "the reason is not told");
		Check(HangsUp(client), "and the connection ends");
		return answer;
	};
	for (const bool strict : {false, true}) {
		for (auto &options : {by_password, by_token}) {
			// a comma, a blank, a percent sign, a slash and letters beyond ASCII
			auto answer = answers(TdsSignIn::OTHER_GROUP, {"sales", "a,b c%/d", "група-1_.~"}, options, strict);
			Check(answer.errors == numbers {50100, 18456} && answer.states == vector<uint8_t> {1, 1},
			      "another group: " + answer.error_text);
			Check(answer.error_texts ==
			          texts {other + "sales,a%2Cb%20c%25%2Fd,%D0%B3%D1%80%D1%83%D0%BF%D0%B0-1_.~", failed},
			      answer.error_texts[0]);

			answer = answers(TdsSignIn::NO_ROOM, {"sales"}, options, strict);
			Check(answer.errors == numbers {40501} && answer.states == vector<uint8_t> {2} &&
			          !StringUtil::Contains(answer.error_text, "sales"),
			      "no room: " + answer.error_text);
			answer = answers(TdsSignIn::BUSY, {"sales"}, options, strict);
			Check(answer.errors == numbers {40501} && answer.states == first, "busy: " + answer.error_text);
			// a group of any other answer is not told
			for (auto with : {TdsSignIn::REFUSED, static_cast<TdsSignIn>(99)}) {
				answer = answers(with, {"sales"}, options, strict);
				Check(answer.error_texts == texts {failed} && answer.states == first, "a bare refusal");
			}
		}
	}
	Check(LogSays(server, "it belongs to another resource group: toy: seated elsewhere") &&
	          LogSays(server, "this node has no room: toy: seated elsewhere"),
	      "the log says why");

	Check(answers(TdsSignIn::OTHER_GROUP, {}, by_password, true).error_texts == texts {failed}, "no group to name");
	const auto longest = string(TdsWriter::MAX_MESSAGE_UNITS - other.size(), 'x');
	Check(answers(TdsSignIn::OTHER_GROUP, {longest}, by_password, true).error_texts == texts {other + longest, failed},
	      "as long as it may be");
	Check(answers(TdsSignIn::OTHER_GROUP, {longest + "x"}, by_password, true).error_texts == texts {failed},
	      "a name that does not fit");
	Check(answers(TdsSignIn::OTHER_GROUP, {"a", longest, "b"}, by_password, true).error_texts ==
	          texts {other + "a", failed},
	      "whole names only");
	Check(LogSays(server, "(told 1 of 3 groups)"), "the log says that some are missing");

	// nobody learns a group without the password
	auto guess = by_password;
	guess.password = "wrong";
	Check(answers(TdsSignIn::OTHER_GROUP, {"sales"}, guess, true).error_texts == texts {failed}, "a wrong password");
}

int main(int argc, char **argv) {
	const vector<string> chosen(argv + 1, argv + argc);
#ifdef TSQL_TEST_HOST
	// the rest does not depend on who registers tsql
	const vector<std::pair<const char *, void (*)()>> tests = {{"embedding", TestEmbedding},
	                                                           {"login", TestLogin},
	                                                           {"platform", TestPlatform},
	                                                           {"batches", TestBatches},
	                                                           {"metadata", TestMetadata}};
#else
	const vector<std::pair<const char *, void (*)()>> tests = {{"verifier", TestVerifier},
	                                                           {"login", TestLogin},
	                                                           {"secrets", TestSecrets},
	                                                           {"passwords", TestPasswords},
	                                                           {"connections", TestConnections},
	                                                           {"follower", TestFollower},
	                                                           {"certificates", TestCertificates},
	                                                           {"certificate_secret", TestCertificateSecret},
	                                                           {"platform_certificate", TestPlatformCertificate},
	                                                           {"platform", TestPlatform},
	                                                           {"refusals", TestRefusals},
	                                                           {"queue", TestQueue},
	                                                           {"runs", TestRuns},
	                                                           {"held_runs", TestHeldRuns},
	                                                           {"refused_runs", TestRefusedRuns},
	                                                           {"door_starts", TestDoorStarts},
	                                                           {"platform_sign_in", TestPlatformSignIn},
	                                                           {"tokens", TestTokens},
	                                                           {"platform_settings", TestPlatformSettings},
	                                                           {"meters", TestMeters},
	                                                           {"batches", TestBatches},
	                                                           {"cancel", TestCancel},
	                                                           {"transactions", TestTransactions},
	                                                           {"durable", TestDurable},
	                                                           {"mars", TestMars},
	                                                           {"atomic", TestAtomic},
	                                                           {"deep", TestDeep},
	                                                           {"requests", TestRequests},
	                                                           {"strangers", TestStrangers},
	                                                           {"log", TestLog},
	                                                           {"reset", TestReset},
	                                                           {"temporary_schema", TestTemporarySchema},
	                                                           {"descriptors", TestDescriptors},
	                                                           {"limits", TestLimits},
	                                                           {"sizes", TestSizes},
	                                                           {"memory", TestMemory},
	                                                           {"no_memory", TestNoMemory},
	                                                           {"memory_end", TestMemoryAtTheEnd},
	                                                           {"declarations", TestDeclarations},
	                                                           {"calls", TestCalls},
	                                                           {"quack", TestQuack},
	                                                           {"inner", TestInnerConnections},
	                                                           {"schema", TestSchema},
	                                                           {"metadata", TestMetadata},
	                                                           {"malformed", TestMalformed},
	                                                           {"stop", TestStop},
	                                                           {"close", TestClose}};
#endif
	if (chosen == vector<string> {"--list"}) {
		for (auto &test : tests) {
			std::cout << test.first << std::endl;
		}
		return 0;
	}
	MakeCertificate();
	if (chosen.size() == 3 && chosen[0] == "--serve") {
		auto status = ServeToy(chosen[1], chosen[2]);
		std::remove(certificate_path.c_str());
		std::remove(key_path.c_str());
		return status;
	}
	for (auto &test : tests) {
		if (!chosen.empty() && std::find(chosen.begin(), chosen.end(), test.first) == chosen.end()) {
			continue;
		}
		auto before = failures;
		double time = 0;
		try {
			time = Seconds(test.second);
		} catch (std::exception &ex) {
			failures++;
			std::cerr << "FAILED: " << test.first << ": " << ex.what() << std::endl;
		}
		std::cout << test.first << (failures == before ? ": ok, " : ": FAILED, ") << time << " s" << std::endl;
	}
	// a process that exits with a door open must do so in peace
	static auto *left_open = new Server();
	static auto *client = new Client(left_open->port);
	static auto *late = new Client(left_open->port);
#ifndef _WIN32
	// runs before the door stops, and after what its requests have made is destroyed: they must not need that. Under
	// Guard Malloc it is a crash
	std::atexit([] {
		if (late->Batch("SELECT 42 AS x").values != vector<string> {"42"}) {
			std::cerr << "FAILED: a request while the process exits" << std::endl;
			std::_Exit(1);
		}
	});
#endif
	client->SignIn();
	late->SignIn();
	client->SendBatch(LONG_QUERY);
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	std::remove(certificate_path.c_str());
	std::remove(key_path.c_str());
	std::cout << (failures == 0 ? "door test: ok" : "door test: FAILED") << std::endl;
	return failures == 0 ? 0 : 1;
}
