#pragma once

#include "tds_channel.hpp"
#include "tds_platform.hpp"
#include "tds_thread.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"

#include <condition_variable>

namespace duckdb {

class ExtensionLoader;
class FileSystem;

namespace tsql {
namespace door {

//! PEM texts. The key is wiped when they go
struct TdsPemPair {
	TdsPemPair() = default;
	~TdsPemPair();
	TdsPemPair(const TdsPemPair &) = delete;
	TdsPemPair &operator=(const TdsPemPair &) = delete;

	//! May be a chain
	string certificate;
	string key;
};

//! Throws when there is no such file, or one too large for PEM
string ReadPemFile(FileSystem &files, const string &path);

//! CREATE SECRET (TYPE tsql_certificate, CERT, KEY): what a door shows its clients
void RegisterTsqlCertificateSecret(ExtensionLoader &loader);
//! Throws when there is no such secret
void ReadCertificateSecret(DatabaseInstance &instance, CatalogTransaction transaction, const string &name,
                           TdsPemPair &pair);

//! The certificate of a door, which changes while it serves
class TdsCertificate {
public:
	explicit TdsCertificate(shared_ptr<TdsTlsContext> first);

public:
	//! For one handshake, whatever comes meanwhile. Null once the door stopped
	shared_ptr<TdsTlsContext> Current() const;
	//! New connections get the pair, unless it has a fault: then the old one stays. Throws nothing
	TdsPairFault Use(const string &certificate, const string &key);
	//! Why the last renewal was not taken, or NONE
	void Note(TdsPairFault fault);
	//! The door stopped: the key leaves the memory with the last connection
	void Close();
	void Read(TdsDoorNumbers &numbers) const;

private:
	//! Held for no call
	mutable mutex lock;
	shared_ptr<TdsTlsContext> current;
	timestamp_t expires;
	timestamp_t taken;
	TdsPairFault fault = TdsPairFault::NONE;
};

//! Looks from time to time whether the place a certificate came from has another one
class TdsCertificateFollower {
public:
	//! Reads the pair, or throws
	using source_t = std::function<void(TdsPemPair &)>;
	//! A renewal that was not taken, once for each
	using report_t = std::function<void(TdsPairFault)>;

	//! `served`: what the source gave when the door started
	TdsCertificateFollower(shared_ptr<TdsCertificate> certificate, source_t source, report_t report,
	                       const TdsPemPair &served, std::chrono::milliseconds interval);

public:
	//! Throws std::system_error when the system has no thread to give
	void Start();
	//! Waits for the thread
	void Stop();

private:
	void Run();
	void Look();

private:
	const shared_ptr<TdsCertificate> certificate;
	const source_t source;
	const report_t report;
	const std::chrono::milliseconds interval;

	//! Digests of what the source gave: the pair in use, and one with a fault
	string served;
	string suspect;
	TdsPairFault suspicion = TdsPairFault::NONE;
	bool reported = false;

	mutex lock;
	std::condition_variable changed;
	bool stopping = false;
	TdsThread thread;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
