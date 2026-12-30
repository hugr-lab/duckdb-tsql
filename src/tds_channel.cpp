#include "tds_channel.hpp"

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>

#include <cstring>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr char ALPN_NAME[] = "tds/8.0";
constexpr unsigned ALPN_LENGTH = sizeof(ALPN_NAME) - 1;
//! A TLS record inside PRELOGIN goes in packets of the default size
constexpr idx_t HANDSHAKE_PAYLOAD = 4096 - TDS_PACKET_HEADER;

int SelectAlpn(SSL *, const unsigned char **out, unsigned char *out_length, const unsigned char *in, unsigned in_length,
               void *) {
	for (unsigned i = 0; i < in_length; i += in[i] + 1) {
		if (in[i] == ALPN_LENGTH && i + 1 + ALPN_LENGTH <= in_length && !memcmp(in + i + 1, ALPN_NAME, ALPN_LENGTH)) {
			*out = in + i + 1;
			*out_length = ALPN_LENGTH;
			return SSL_TLSEXT_ERR_OK;
		}
	}
	return SSL_TLSEXT_ERR_ALERT_FATAL;
}

//! An encrypted key: without this OpenSSL would ask for the password on the terminal
int NoPassword(char *, int, int, void *) {
	return 0;
}

unique_ptr<BIO, int (*)(BIO *)> OpenText(const string &text) {
	return unique_ptr<BIO, int (*)(BIO *)>(BIO_new_mem_buf(text.data(), NumericCast<int>(text.size())), BIO_free);
}

//! Null with a fault
TdsTlsContext::context_ptr MakeContext(const string &certificate, const string &key, TdsPairFault &fault) {
	TdsTlsContext::context_ptr context(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
	TdsTlsContext::context_ptr nothing(nullptr, SSL_CTX_free);
	if (!context) {
		fault = TdsPairFault::REFUSED;
		return nothing;
	}
	auto handle = context.get();
	SSL_CTX_set_min_proto_version(handle, TLS1_2_VERSION);
	SSL_CTX_set_options(handle, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
	SSL_CTX_set_num_tickets(handle, 0);
	SSL_CTX_set_session_cache_mode(handle, SSL_SESS_CACHE_OFF);

	auto certificates = OpenText(certificate);
	idx_t count = 0;
	bool whole = true;
	while (whole) {
		unique_ptr<X509, void (*)(X509 *)> entry(PEM_read_bio_X509(certificates.get(), nullptr, NoPassword, nullptr),
		                                         X509_free);
		if (!entry) {
			// after the last one there is no beginning of another. Anything else is a chain cut short
			whole = ERR_GET_REASON(ERR_peek_last_error()) == PEM_R_NO_START_LINE;
			break;
		}
		auto added = count == 0 ? SSL_CTX_use_certificate(handle, entry.get())
		                        : SSL_CTX_add1_chain_cert(handle, entry.get()); // NOLINT: OpenSSL's macro casts
		whole = added == 1;
		count++;
	}
	ERR_clear_error();
	if (count == 0 || !whole) {
		fault = TdsPairFault::CERTIFICATE;
		return nothing;
	}
	auto key_text = OpenText(key);
	unique_ptr<EVP_PKEY, void (*)(EVP_PKEY *)> private_key(
	    PEM_read_bio_PrivateKey(key_text.get(), nullptr, NoPassword, nullptr), EVP_PKEY_free);
	bool fits =
	    private_key && SSL_CTX_use_PrivateKey(handle, private_key.get()) == 1 && SSL_CTX_check_private_key(handle) == 1;
	ERR_clear_error();
	if (!fits) {
		fault = private_key ? TdsPairFault::MISMATCH : TdsPairFault::KEY;
		return nothing;
	}
	return context;
}

timestamp_t ExpiryOf(SSL_CTX *context) {
	tm time;
	auto certificate = SSL_CTX_get0_certificate(context);
	if (!certificate || ASN1_TIME_to_tm(X509_get0_notAfter(certificate), &time) != 1) {
		return timestamp_t::infinity();
	}
	return Timestamp::FromDatetime(Date::FromDate(time.tm_year + 1900, time.tm_mon + 1, time.tm_mday),
	                               Time::FromTime(time.tm_hour, time.tm_min, time.tm_sec));
}

} // namespace

const char *TdsFaultWord(TdsPairFault fault) {
	switch (fault) {
	case TdsPairFault::NONE:
		return "";
	case TdsPairFault::UNREADABLE:
		return "unreadable";
	case TdsPairFault::CERTIFICATE:
		return "certificate_unparsable";
	case TdsPairFault::KEY:
		return "key_unparsable";
	case TdsPairFault::MISMATCH:
		return "key_mismatch";
	default:
		return "refused_by_door";
	}
}

const char *TdsFaultText(TdsPairFault fault) {
	switch (fault) {
	case TdsPairFault::UNREADABLE:
		return "cert or key cannot be read";
	case TdsPairFault::CERTIFICATE:
		return "cert is not a certificate in PEM format";
	case TdsPairFault::KEY:
		return "key is not a private key in PEM format, or it has a password";
	case TdsPairFault::MISMATCH:
		return "the key does not belong to the certificate";
	case TdsPairFault::STOPPED:
		return "the door stopped";
	default:
		return "TLS does not start";
	}
}

TdsTlsContext::TdsTlsContext(context_ptr inside_prelogin_p, context_ptr first_p)
    : inside_prelogin(std::move(inside_prelogin_p)), first(std::move(first_p)), expires(ExpiryOf(first.get())) {
	SSL_CTX_set_max_proto_version(inside_prelogin.get(), TLS1_2_VERSION);
	SSL_CTX_set_alpn_select_cb(first.get(), SelectAlpn, nullptr);
}

shared_ptr<TdsTlsContext> TdsTlsContext::Make(const string &certificate, const string &key, TdsPairFault &fault) {
	fault = TdsPairFault::NONE;
	try {
		auto inside_prelogin = MakeContext(certificate, key, fault);
		if (!inside_prelogin) {
			return nullptr;
		}
		auto first = MakeContext(certificate, key, fault);
		if (first) {
			return make_shared_ptr<TdsTlsContext>(std::move(inside_prelogin), std::move(first));
		}
	} catch (std::exception &) {
		fault = TdsPairFault::REFUSED;
	}
	return nullptr;
}

TdsChannel::TdsChannel(unique_ptr<TdsSocket> socket_p, const shared_ptr<TdsMemory> &memory)
    : socket(std::move(socket_p)), incoming(memory), outgoing(memory), tls(nullptr, SSL_free) {
}

bool TdsChannel::StartsWithTls() {
	constexpr uint8_t TLS_HANDSHAKE = 0x16;
	return socket->Peek() == TLS_HANDSHAKE;
}

void TdsChannel::ReadRaw(data_ptr_t buffer, idx_t size) {
	while (size > 0) {
		auto count = socket->Receive(buffer, size);
		buffer += count;
		size -= count;
	}
}

//===--------------------------------------------------------------------===//
// TLS
//===--------------------------------------------------------------------===//

int TdsChannel::WriteOutgoing(BIO *bio, const char *bytes, int size) {
	auto &channel = *static_cast<TdsChannel *>(BIO_get_data(bio));
	try {
		channel.outgoing.Append(const_data_ptr_cast(bytes), UnsafeNumericCast<idx_t>(size));
	} catch (std::exception &) {
		return -1; // nothing may be thrown through OpenSSL
	}
	return size;
}

int TdsChannel::ReadIncoming(BIO *bio, char *bytes, int size) {
	auto &channel = *static_cast<TdsChannel *>(BIO_get_data(bio));
	BIO_clear_retry_flags(bio); // NOLINT: OpenSSL's macro casts
	const auto left = channel.incoming.Size() - channel.incoming_position;
	if (left == 0) {
		BIO_set_retry_read(bio); // NOLINT: OpenSSL's macro casts
		return -1;
	}
	const auto count = MinValue<idx_t>(left, UnsafeNumericCast<idx_t>(size));
	memcpy(bytes, channel.incoming.Data() + channel.incoming_position, count);
	channel.incoming_position += count;
	if (count == left) {
		// a client that does nothing costs nothing here
		channel.incoming.Free();
		channel.incoming_position = 0;
	}
	return UnsafeNumericCast<int>(count);
}

long TdsChannel::Control(BIO *, int command, long, void *) { // NOLINT: OpenSSL's type
	return command == BIO_CTRL_FLUSH ? 1 : 0;
}

BIO_METHOD *TdsChannel::BufferMethod() {
	// never destroyed: at the process's exit static objects go first and a door that is still open stops after them.
	// Its threads write through this one until then
	static BIO_METHOD *const METHOD = [] {
		auto method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "tsql door");
		if (method) {
			BIO_meth_set_write(method, WriteOutgoing);
			BIO_meth_set_read(method, ReadIncoming);
			BIO_meth_set_ctrl(method, Control);
		}
		return method;
	}();
	return METHOD;
}

void TdsChannel::SendHandshake(const TdsBuffer &bytes, bool inside_prelogin) {
	if (!inside_prelogin) {
		socket->Send(bytes.Data(), bytes.Size());
		return;
	}
	for (idx_t at = 0; at < bytes.Size(); at += HANDSHAKE_PAYLOAD) {
		auto count = MinValue<idx_t>(HANDSHAKE_PAYLOAD, bytes.Size() - at);
		auto length = count + TDS_PACKET_HEADER;
		TdsWriter packet;
		packet.WriteByte(static_cast<uint8_t>(TdsPacketType::PRELOGIN));
		packet.WriteByte(at + count == bytes.Size() ? TDS_STATUS_LAST : 0);
		packet.WriteByte(UnsafeNumericCast<uint8_t>(length >> 8));
		packet.WriteByte(UnsafeNumericCast<uint8_t>(length & 0xFF));
		packet.WriteUInt32(0);
		packet.WriteBytes(bytes.Data() + at, count);
		socket->Send(packet.bytes.data(), packet.bytes.size());
	}
}

void TdsChannel::ReceiveHandshake(bool inside_prelogin) {
	TdsBytes bytes;
	if (inside_prelogin) {
		uint8_t header[TDS_PACKET_HEADER];
		ReadRaw(header, sizeof(header));
		idx_t length = idx_t(header[2]) << 8 | header[3];
		if (header[0] != static_cast<uint8_t>(TdsPacketType::PRELOGIN) || length <= TDS_PACKET_HEADER) {
			throw TdsDisconnect("the TLS handshake is not inside PRELOGIN");
		}
		bytes.resize(length - TDS_PACKET_HEADER);
		ReadRaw(bytes.data(), bytes.size());
	} else {
		bytes.resize(4096);
		bytes.resize(socket->Receive(bytes.data(), bytes.size()));
	}
	incoming.Append(bytes.data(), bytes.size());
}

void TdsChannel::AcceptTls(TdsTlsContext &context, bool inside_prelogin) {
	tls.reset(SSL_new(inside_prelogin ? context.inside_prelogin.get() : context.first.get()));
	auto method = BufferMethod();
	auto bio = tls && method ? BIO_new(method) : nullptr;
	if (!bio) {
		throw TdsDisconnect("no memory for TLS");
	}
	BIO_set_data(bio, this);
	BIO_set_init(bio, 1);
	SSL_set_bio(tls.get(), bio, bio);
	// between two requests OpenSSL needs no buffers either
	SSL_set_mode(tls.get(), SSL_MODE_RELEASE_BUFFERS); // NOLINT: OpenSSL's macro casts
	SSL_set_accept_state(tls.get());
	while (true) {
		ERR_clear_error();
		auto result = SSL_do_handshake(tls.get());
		auto error = SSL_get_error(tls.get(), result);
		string reason = "the client gave up";
		if (auto code = ERR_peek_error()) {
			auto text = ERR_reason_error_string(code);
			reason = text ? text : "unknown";
		}
		if (outgoing.Size() > 0) {
			SendHandshake(outgoing, inside_prelogin);
			outgoing.Free();
		}
		if (result == 1) {
			break;
		}
		if (error != SSL_ERROR_WANT_READ) {
			throw TdsDisconnect("TLS: " + reason);
		}
		ReceiveHandshake(inside_prelogin);
	}
	if (!inside_prelogin) {
		const unsigned char *protocol = nullptr;
		unsigned length = 0;
		SSL_get0_alpn_selected(tls.get(), &protocol, &length);
		if (length != ALPN_LENGTH) {
			throw TdsDisconnect("TLS without ALPN tds/8.0");
		}
	}
}

void TdsChannel::Read(data_ptr_t buffer, idx_t size) {
	if (!tls) {
		ReadRaw(buffer, size);
		return;
	}
	uint8_t raw[16384];
	while (size > 0) {
		int count;
		int error = SSL_ERROR_NONE;
		{
			lock_guard<mutex> guard(tls_lock);
			ERR_clear_error();
			count = SSL_read(tls.get(), buffer, UnsafeNumericCast<int>(MinValue<idx_t>(size, 1ULL << 30)));
			if (count <= 0) {
				error = SSL_get_error(tls.get(), count);
			}
			// what TLS answered by itself goes with the next answer. A client that never waits for one would let it
			// grow
			if (outgoing.Size() > HANDSHAKE_PAYLOAD) {
				throw TdsDisconnect("the client asks TLS for too much");
			}
		}
		if (count > 0) {
			buffer += count;
			size -= UnsafeNumericCast<idx_t>(count);
			continue;
		}
		if (error == SSL_ERROR_ZERO_RETURN) {
			throw TdsDisconnect("the client left");
		}
		if (error != SSL_ERROR_WANT_READ) {
			throw TdsDisconnect("the TLS stream is damaged");
		}
		auto received = socket->Receive(raw, sizeof(raw));
		lock_guard<mutex> guard(tls_lock);
		// TLS stops inside a record: what it has read goes, or the buffer would grow with the request
		incoming.Drop(incoming_position);
		incoming_position = 0;
		incoming.Append(raw, received);
	}
}

void TdsChannel::Write(const_data_ptr_t bytes, idx_t size, idx_t packet, optional_ptr<TdsReading> reading) {
	if (size == 0) {
		return;
	}
	std::unique_lock<mutex> writing(write_lock, std::try_to_lock);
	if (!writing.owns_lock()) {
		// another MARS session waits for the same client
		TdsReading::Wait waiting(reading);
		writing.lock();
	}
	if (!tls) {
		socket->Send(bytes, size, reading);
		return;
	}
	std::unique_lock<mutex> guard(tls_lock);
	const idx_t records = (size / packet + 1) * (packet / SSL3_RT_MAX_PLAIN_LENGTH + 1);
	outgoing.Grow(outgoing.Size() + size + records * (SSL3_RT_HEADER_LENGTH + SSL3_RT_MAX_ENCRYPTED_OVERHEAD));
	ERR_clear_error();
	for (idx_t at = 0; at < size; at += packet) {
		if (SSL_write(tls.get(), bytes + at, NumericCast<int>(MinValue<idx_t>(packet, size - at))) <= 0) {
			throw TdsDisconnect("the TLS stream is damaged");
		}
	}
	TdsBuffer encrypted(std::move(outgoing));
	guard.unlock();
	socket->Send(encrypted.Data(), encrypted.Size(), reading);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
