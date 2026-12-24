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
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "tds_login.hpp"
#include "tds_socket.hpp"
#include "tds_wire.hpp"
#include "tsql_extension.hpp"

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
#include <deque>
#include <functional>
#include <iostream>
#include <random>
#include <thread>

#ifdef _WIN32
#include "duckdb/common/windows_undefs.hpp"
#endif

using namespace duckdb;
using namespace duckdb::door;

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
	// a test that waits for ever tells nothing
	result->SetDeadline(30);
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
};

//! What the answer consists of
struct Answer {
	vector<uint32_t> errors;
	string error_text;
	vector<string> environment;
	idx_t rows = 0;
	//! The status, command and row count of every DONE
	vector<uint16_t> done;
	vector<uint16_t> commands;
	vector<uint64_t> counts;
	//! Values of rows of one INTEGER or one text column
	vector<string> values;
	bool login_ack = false;
	bool utf8 = false;
	//! The transaction that began, and the one that ended
	uint64_t begun = 0;
	uint64_t ended = 0;
	idx_t largest_packet = 0;
};

static Answer ParseAnswer(const TdsBytes &body) {
	Answer answer;
	TdsReader reader(body);
	uint8_t column_type = 0;
	while (reader.Remaining() > 0) {
		auto token = reader.ReadByte();
		switch (token) {
		case 0xAA:
		case 0xAB: {
			reader.ReadUInt16();
			auto number = reader.ReadUInt32();
			reader.Skip(2);
			auto text = reader.ReadText(reader.ReadUInt16());
			reader.ReadText(reader.ReadByte());
			reader.ReadText(reader.ReadByte());
			reader.ReadUInt32();
			if (token == 0xAA) {
				answer.errors.push_back(number);
				answer.error_text = text;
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
			Check(reader.ReadByte() == 0x0A && reader.ReadUInt32() == 1, "only UTF8_SUPPORT is acknowledged");
			answer.utf8 = reader.ReadByte() == 1;
			Check(reader.ReadByte() == 0xFF, "FEATUREEXTACK ends");
			break;
		case 0x81: {
			Check(reader.ReadUInt16() == 1, "the test reads one column");
			reader.Skip(6);
			column_type = reader.ReadByte();
			if (column_type == 0x26) {
				reader.ReadByte();
			} else if (column_type == 0xA7 || column_type == 0xE7) {
				reader.Skip(2 + 5);
			} else {
				throw std::runtime_error("the test cannot read type " + to_string(column_type));
			}
			reader.ReadText(reader.ReadByte());
			break;
		}
		case 0xD1: {
			answer.rows++;
			string value;
			if (column_type == 0x26) {
				auto size = reader.ReadByte();
				uint64_t number = 0;
				for (idx_t i = 0; i < size; i++) {
					number |= uint64_t(reader.ReadByte()) << (8 * i);
				}
				value = size == 0 ? "NULL" : to_string(number);
			} else {
				// (max): a length of 8 bytes, chunks, an empty chunk
				auto low = reader.ReadUInt32();
				auto high = reader.ReadUInt32();
				if (low == 0xFFFFFFFF && high == 0xFFFFFFFF) {
					value = "NULL";
				} else {
					while (auto size = reader.ReadUInt32()) {
						for (idx_t i = 0; i < size; i++) {
							value += static_cast<char>(reader.ReadByte());
						}
					}
				}
			}
			if (answer.rows <= 10) {
				answer.values.push_back(value);
			}
			break;
		}
		case 0xFD:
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

class Client {
public:
	explicit Client(uint16_t port) : socket(Dial(port)), context(nullptr, SSL_CTX_free), tls(nullptr, SSL_free) {
	}

	unique_ptr<TdsSocket> socket;
	//! The open transaction, which every request names
	uint64_t descriptor = 0;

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

	TdsBytes ReadMessage(idx_t *largest = nullptr) {
		TdsBytes body;
		while (true) {
			uint8_t header[TDS_PACKET_HEADER];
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
		tail.WriteByte(0x0A);
		tail.WriteUInt32(1);
		tail.WriteByte(1);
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

	static TdsBytes PreloginMessage(uint8_t encryption, bool mars) {
		auto message = TdsPrelogin::Answer(static_cast<TdsEncryption>(encryption), mars);
		return message;
	}

	//! Up to the login message
	void Prepare(const LoginOptions &options) {
		if (options.strict) {
			StartTls(false, options.alpn);
		}
		SendPacket(18, PreloginMessage(options.encryption, options.mars));
		auto answer = TdsPrelogin::Parse(ReadMessage());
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

	static TdsWriter Headers(uint64_t descriptor) {
		TdsWriter body;
		body.WriteUInt32(22);
		body.WriteUInt32(18);
		body.WriteUInt16(2);
		body.WriteUInt64(descriptor);
		body.WriteUInt32(1);
		return body;
	}

	static TdsBytes BatchMessage(const string &sql, uint64_t descriptor = 0) {
		auto body = Headers(descriptor);
		auto text = tds::encoding::Utf16LEEncode(sql);
		body.WriteBytes(text.data(), text.size());
		return body.bytes;
	}

	void SendBatch(const string &sql, uint8_t status = TDS_STATUS_LAST) {
		auto body = BatchMessage(sql, descriptor);
		const idx_t payload = 32000;
		idx_t position = 0;
		for (; body.size() - position > payload; position += payload) {
			auto from = body.begin() + static_cast<int64_t>(position);
			SendPacket(1, TdsBytes(from, from + payload), status & ~TDS_STATUS_LAST);
		}
		SendPacket(1, TdsBytes(body.begin() + static_cast<int64_t>(position), body.end()), status);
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

	void Read(data_ptr_t buffer, idx_t size) {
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
	explicit MarsClient(uint16_t port, idx_t sessions = 2) : client(port) {
		LoginOptions options;
		options.mars = true;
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
		TdsBytes body;
		std::deque<TdsBytes> messages;
	};

	Client client;
	map<uint16_t, Session> sessions;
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
		client.Read(header.data(), header.size());
		TdsReader reader(header);
		Check(reader.ReadByte() == 0x53, "a frame");
		auto flags = reader.ReadByte();
		auto id = reader.ReadUInt16();
		TdsBytes packet(reader.ReadUInt32() - header.size());
		auto sequence = reader.ReadUInt32();
		auto window = reader.ReadUInt32();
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

static void MakeCertificate() {
	auto key = EVP_RSA_gen(2048);
	auto certificate = X509_new();
	X509_set_version(certificate, 2);
	ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
	X509_gmtime_adj(X509_getm_notBefore(certificate), -3600);
	X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
	X509_set_pubkey(certificate, key);
	auto name = X509_get_subject_name(certificate);
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1, -1,
	                           0);
	X509_set_issuer_name(certificate, name);
	X509_sign(certificate, key, EVP_sha256());
	auto out = BIO_new_file(certificate_path.c_str(), "wb");
	PEM_write_bio_X509(out, certificate);
	BIO_free(out);
	out = BIO_new_file(key_path.c_str(), "wb");
	PEM_write_bio_PrivateKey(out, key, nullptr, nullptr, 0, nullptr, nullptr);
	BIO_free(out);
	X509_free(certificate);
	EVP_PKEY_free(key);
}

static unique_ptr<QueryResult> Run(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	Check(!result->HasError(), sql + ": " + (result->HasError() ? result->GetError() : ""));
	return result;
}

struct Server {
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> con;
	string address;
	uint16_t port = 0;

	explicit Server(const string &setup = "") {
		db = make_uniq<DuckDB>(nullptr);
		db->LoadStaticExtension<CoreFunctionsExtension>();
		db->LoadStaticExtension<TsqlExtension>();
		con = make_uniq<Connection>(*db);
		Run(*con, "SET memory_limit = '2GB'");
		Run(*con, "SET secret_directory = 'tsql_door_test_secrets'");
		Run(*con, "CREATE SECRET r (TYPE tsql_login, USER 'reader', PASSWORD 'pass-word')");
		Run(*con, "ATTACH ':memory:' AS sales");
		Run(*con, "CREATE TABLE sales.o AS SELECT 7::INTEGER AS x");
		if (!setup.empty()) {
			Run(*con, setup);
		}
		Serve();
	}
	void Serve() {
		auto result = Run(*con, "CALL tsql_serve('tds://127.0.0.1:0', cert := '" + certificate_path + "', key := '" +
		                            key_path + "')");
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

static void TestVerifier() {
	Server server;
	auto check = [&](const string &user, const string &password) {
		return CheckTsqlLogin(*server.con->context, user, password);
	};
	Check(check("reader", "pass-word"), "the password is right");
	Check(!check("reader", "pass-worD"), "the password is wrong");
	Check(!check("reader", ""), "the password is empty");
	Check(!check("reader2", "pass-word"), "another login under the same scope prefix");
	Check(!check("", ""), "no login");
	auto verifier = MakeTsqlVerifier("секрет");
	Check(verifier != MakeTsqlVerifier("секрет"), "every verifier has its own salt");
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
	Check(sign_in([](LoginOptions &o) { o.packet_size = 100000; }).environment[3] == "4=16383", "the largest packet");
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
	Check(number("SELECT 1/0") == 8134, "8134");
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
	Check(client.Batch("SELECT 1::INTEGER AS x").rows == 1, "the process survived");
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

static void TestMars() {
	Server server;
	using numbers = vector<uint32_t>;
	auto door = server.port;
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
		Check(mars.Batch(0, "BEGIN TRAN SELECT 1/0").errors.back() == 3997, "3997 after an error");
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
		// a closed session is no pending request (3981), but closing it during its query is a cancel (3930)
		for (idx_t i = 0; i < 50; i++) {
			const bool sends_rows = i % 2 == 0;
			mars.Transaction(1, 5);
			mars.SendBatch(0, MANY_ROWS);
			if (sends_rows) {
				mars.ReadFrame(0);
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
				}
			});
		}
	};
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

//! Runs the groups named as arguments, or all
int main(int argc, char **argv) {
	const vector<string> chosen(argv + 1, argv + argc);
	MakeCertificate();
	const vector<std::pair<const char *, void (*)()>> tests = {{"verifier", TestVerifier},
	                                                           {"login", TestLogin},
	                                                           {"batches", TestBatches},
	                                                           {"cancel", TestCancel},
	                                                           {"transactions", TestTransactions},
	                                                           {"durable", TestDurable},
	                                                           {"mars", TestMars},
	                                                           {"deep", TestDeep},
	                                                           {"reset", TestReset},
	                                                           {"descriptors", TestDescriptors},
	                                                           {"limits", TestLimits},
	                                                           {"malformed", TestMalformed},
	                                                           {"stop", TestStop},
	                                                           {"close", TestClose}};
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
	client->SignIn();
	client->SendBatch(LONG_QUERY);
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	std::remove(certificate_path.c_str());
	std::remove(key_path.c_str());
	std::cout << (failures == 0 ? "door test: ok" : "door test: FAILED") << std::endl;
	return failures == 0 ? 0 : 1;
}
