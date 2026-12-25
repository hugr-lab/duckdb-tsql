#include "tds_channel.hpp"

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

TdsTlsContext::context_ptr MakeContext(const string &certificate, const string &key) {
	TdsTlsContext::context_ptr context(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
	if (!context) {
		throw IOException("tsql_serve: TLS does not start");
	}
	auto handle = context.get();
	SSL_CTX_set_min_proto_version(handle, TLS1_2_VERSION);
	SSL_CTX_set_options(handle, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
	SSL_CTX_set_num_tickets(handle, 0);
	SSL_CTX_set_session_cache_mode(handle, SSL_SESS_CACHE_OFF);

	auto certificates = OpenText(certificate);
	idx_t count = 0;
	while (true) {
		unique_ptr<X509, void (*)(X509 *)> entry(PEM_read_bio_X509(certificates.get(), nullptr, NoPassword, nullptr),
		                                         X509_free);
		if (!entry) {
			break;
		}
		auto added = count == 0 ? SSL_CTX_use_certificate(handle, entry.get())
		                        : SSL_CTX_add1_chain_cert(handle, entry.get()); // NOLINT: OpenSSL's macro casts
		if (added != 1) {
			count = 0;
			break;
		}
		count++;
	}
	if (count == 0) {
		ERR_clear_error();
		throw InvalidInputException("tsql_serve: cert is not a certificate in PEM format");
	}
	auto key_text = OpenText(key);
	unique_ptr<EVP_PKEY, void (*)(EVP_PKEY *)> private_key(
	    PEM_read_bio_PrivateKey(key_text.get(), nullptr, NoPassword, nullptr), EVP_PKEY_free);
	bool fits =
	    private_key && SSL_CTX_use_PrivateKey(handle, private_key.get()) == 1 && SSL_CTX_check_private_key(handle) == 1;
	bool readable = private_key != nullptr;
	ERR_clear_error();
	if (!readable) {
		throw InvalidInputException("tsql_serve: key is not a private key in PEM format, or it has a password");
	}
	if (!fits) {
		throw InvalidInputException("tsql_serve: the key does not belong to the certificate");
	}
	return context;
}

} // namespace

TdsTlsContext::TdsTlsContext(const string &certificate, const string &key)
    : inside_prelogin(MakeContext(certificate, key)), first(MakeContext(certificate, key)) {
	SSL_CTX_set_max_proto_version(inside_prelogin.get(), TLS1_2_VERSION);
	SSL_CTX_set_alpn_select_cb(first.get(), SelectAlpn, nullptr);
}

TdsChannel::TdsChannel(unique_ptr<TdsSocket> socket_p) : socket(std::move(socket_p)), tls(nullptr, SSL_free) {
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

TdsBytes TdsChannel::TakeEncrypted() {
	TdsBytes bytes(BIO_ctrl_pending(outgoing));
	if (!bytes.empty()) {
		BIO_read(outgoing, bytes.data(), NumericCast<int>(bytes.size()));
	}
	return bytes;
}

void TdsChannel::SendHandshake(const TdsBytes &bytes, bool inside_prelogin) {
	if (!inside_prelogin) {
		socket->Send(bytes.data(), bytes.size());
		return;
	}
	for (idx_t at = 0; at < bytes.size(); at += HANDSHAKE_PAYLOAD) {
		auto count = MinValue<idx_t>(HANDSHAKE_PAYLOAD, bytes.size() - at);
		auto length = count + TDS_PACKET_HEADER;
		TdsWriter packet;
		packet.WriteByte(static_cast<uint8_t>(TdsPacketType::PRELOGIN));
		packet.WriteByte(at + count == bytes.size() ? TDS_STATUS_LAST : 0);
		packet.WriteByte(UnsafeNumericCast<uint8_t>(length >> 8));
		packet.WriteByte(UnsafeNumericCast<uint8_t>(length & 0xFF));
		packet.WriteUInt32(0);
		packet.WriteBytes(bytes.data() + at, count);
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
	BIO_write(incoming, bytes.data(), NumericCast<int>(bytes.size()));
}

void TdsChannel::AcceptTls(TdsTlsContext &context, bool inside_prelogin) {
	tls.reset(SSL_new(inside_prelogin ? context.inside_prelogin.get() : context.first.get()));
	incoming = BIO_new(BIO_s_mem());
	outgoing = BIO_new(BIO_s_mem());
	if (!tls || !incoming || !outgoing) {
		throw TdsDisconnect("no memory for TLS");
	}
	SSL_set_bio(tls.get(), incoming, outgoing);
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
		auto answer = TakeEncrypted();
		if (!answer.empty()) {
			SendHandshake(answer, inside_prelogin);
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
		BIO_write(incoming, raw, UnsafeNumericCast<int>(received));
	}
}

void TdsChannel::Write(const TdsBytes &bytes) {
	if (bytes.empty()) {
		return;
	}
	lock_guard<mutex> writing(write_lock);
	if (!tls) {
		socket->Send(bytes.data(), bytes.size());
		return;
	}
	// SSL_write takes an int, and what it encrypts waits in memory
	for (idx_t position = 0; position < bytes.size();) {
		auto count = MinValue<idx_t>(bytes.size() - position, 1ULL << 20);
		TdsBytes encrypted;
		{
			lock_guard<mutex> guard(tls_lock);
			ERR_clear_error();
			if (SSL_write(tls.get(), bytes.data() + position, UnsafeNumericCast<int>(count)) <= 0) {
				throw TdsDisconnect("the TLS stream is damaged");
			}
			encrypted = TakeEncrypted();
		}
		socket->Send(encrypted.data(), encrypted.size());
		position += count;
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
