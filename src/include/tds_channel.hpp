#pragma once

#include "tds_memory.hpp"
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
	TdsChannel(unique_ptr<TdsSocket> socket, const shared_ptr<TdsMemory> &memory);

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
	void Write(const_data_ptr_t bytes, idx_t size, optional_ptr<TdsReading> reading = nullptr);

private:
	void ReadRaw(data_ptr_t buffer, idx_t size);
	void SendHandshake(const TdsBuffer &bytes, bool inside_prelogin);
	void ReceiveHandshake(bool inside_prelogin);
	//! OpenSSL reads and writes our buffers, without copies of its own
	static BIO_METHOD *BufferMethod();
	static int WriteOutgoing(BIO *bio, const char *bytes, int size);
	static int ReadIncoming(BIO *bio, char *bytes, int size);
	static long Control(BIO *bio, int command, long number, void *pointer); // NOLINT: OpenSSL's type

private:
	unique_ptr<TdsSocket> socket;
	//! Encrypted bytes: from the client from `incoming_position` on, and for it
	TdsBuffer incoming;
	idx_t incoming_position = 0;
	TdsBuffer outgoing;
	unique_ptr<SSL, void (*)(SSL *)> tls;
	//! Guards `tls` and its buffers
	mutex tls_lock;
	//! Held from encrypting to sending: TLS records leave in the order they were made
	mutex write_lock;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
