#pragma once

#include "tds_socket.hpp"
#include "tds_wire.hpp"

#include <openssl/ssl.h>

namespace duckdb {
namespace tsql {
namespace door {

//! The certificate and key of a door, for both ways TLS starts
class TdsTlsContext {
public:
	//! PEM texts; the certificate may be a chain. Throws InvalidInputException
	TdsTlsContext(const string &certificate, const string &key);

public:
	using context_ptr = unique_ptr<SSL_CTX, void (*)(SSL_CTX *)>;

	//! TDS 7.x: TLS 1.2 inside PRELOGIN packets
	context_ptr inside_prelogin;
	//! TDS 8: TLS first, with ALPN
	context_ptr first;
};

//! A client's bytes over TLS. One thread reads while another writes
class TdsChannel {
public:
	explicit TdsChannel(unique_ptr<TdsSocket> socket);

public:
	TdsSocket &Socket() {
		return *socket;
	}
	//! TDS 8 starts with a TLS record instead of PRELOGIN
	bool StartsWithTls();
	void AcceptTls(TdsTlsContext &context, bool inside_prelogin);
	//! Exactly `size` bytes
	void Read(data_ptr_t buffer, idx_t size);
	//! At once: what TLS makes of it waits in memory meanwhile
	void Write(const TdsBytes &bytes);

private:
	void ReadRaw(data_ptr_t buffer, idx_t size);
	void SendHandshake(const TdsBytes &bytes, bool inside_prelogin);
	void ReceiveHandshake(bool inside_prelogin);
	//! What TLS wants to send
	TdsBytes TakeEncrypted();

private:
	unique_ptr<TdsSocket> socket;
	unique_ptr<SSL, void (*)(SSL *)> tls;
	//! Owned by `tls`
	BIO *incoming = nullptr;
	BIO *outgoing = nullptr;
	//! Guards `tls`
	mutex tls_lock;
	//! Held from encrypting to sending: TLS records leave in the order they were made
	mutex write_lock;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
