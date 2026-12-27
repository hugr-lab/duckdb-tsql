#pragma once

#include "tds_certificate.hpp"
#include "tds_memory.hpp"
#include "tds_platform.hpp"
#include "tds_socket.hpp"

#include <condition_variable>

namespace duckdb {
namespace tsql {
namespace door {

class TdsWorker;

//! What a door counts. Its requests hold it, so it may outlive the door and the database
class TdsDoorMeters : public TdsDoorControl {
public:
	TdsDoorMeters(shared_ptr<TdsMemory> database, shared_ptr<TdsCertificate> certificate);

	//! Set before anyone else sees this
	string address;
	//! As tsql_serve got them, empty with a secret
	string certificate_path;
	string key_path;
	//! Everything the door holds
	const shared_ptr<TdsMemory> memory;
	const shared_ptr<TdsCertificate> certificate;

	atomic<bool> open {false};
	atomic<uint64_t> connections {0};
	atomic<uint64_t> running {0};
	atomic<uint64_t> waiting {0};
	atomic<uint64_t> connections_total {0};
	atomic<uint64_t> failed_logins {0};
	//! By TdsOutcome
	atomic<uint64_t> outcomes[5] {{0}, {0}, {0}, {0}, {0}};
	atomic<uint64_t> out_of_memory {0};
	atomic<uint64_t> rows {0};
	atomic<uint64_t> bytes_in {0};
	atomic<uint64_t> bytes_out {0};

public:
	TdsDoorNumbers Read() const override;
	const string &CertificatePath() const override {
		return certificate_path;
	}
	const string &KeyPath() const override {
		return key_path;
	}
	bool UseCertificate(const string &certificate, const string &key, string &why) override;
};

//! One request: what it did, and its place in the platform's queue
class TdsRequestTicket : public TdsTicket {
public:
	//! `memory`: what is held for its MARS session
	TdsRequestTicket(shared_ptr<TdsDoorMeters> door, shared_ptr<TdsMemory> memory, TdsRequestKind kind, idx_t bytes_in);

public:
	TdsRequestKind Kind() const override {
		return used.kind;
	}
	bool InTransaction() const override {
		return in_transaction;
	}
	bool BesideAnother() const override {
		return beside;
	}
	bool Cancelled() const override {
		return over || yielded;
	}
	void Waited(std::chrono::microseconds time) override;
	void Refuse(const string &why) override;
	void Wake() override;
	void YieldPlace(std::chrono::milliseconds patience) override;
	idx_t BytesHeld() const override;
	std::chrono::milliseconds Unread() const override;

public:
	//! A request begins and ends for the door's numbers. What is no request is not counted
	void Start();
	void End();
	void CountRows(idx_t rows);
	void CountSent(idx_t bytes);
	void CountError(uint32_t number, uint8_t severity);
	//! Rows wait for the client in this one too
	void HoldsRowsIn(shared_ptr<TdsMemory> memory);

	//! From any thread: nobody waits for the answer
	void Cancel() {
		over = true;
	}
	//! From Join to Part the platform's calls reach the worker
	void Join(TdsWorker &worker);
	void Part();
	//! In the platform's queue, and out of it
	void EnterQueue();
	void LeaveQueue();
	//! Forgets the calls of Wake until now
	void Listen();
	//! Until the next Wake, or for that long if it is not 0
	void Wait(std::chrono::milliseconds time);
	bool Yielded() const {
		return yielded;
	}
	//! The place is wanted, and the client does not read
	bool Overdue() const;

	//! Of the thread that runs the request
	TdsUsed used;
	//! The platform refused a planned statement, for this reason. It ends the request
	bool refused = false;
	string refusal;
	//! A statement of it is done, other than SET: the request must not be run again
	bool worked = false;
	//! The request was cut short by YieldPlace, and the client knows
	bool cut = false;
	bool told = false;
	//! Of the thread that sends the answer
	TdsReading reading;
	//! Whether it has a place. Guarded by the session's lock
	bool placed = false;
	atomic<bool> in_transaction {false};
	//! Whether another one of the session has. Set under the same lock
	atomic<bool> beside {false};

private:
	const shared_ptr<TdsDoorMeters> door;
	const shared_ptr<TdsMemory> memory;
	const int64_t started;
	//! 0 outside of the queue
	int64_t queued_since = 0;

	atomic<bool> over {false};
	atomic<bool> yielded {false};
	//! Steady-clock microseconds, set before `yielded`
	atomic<int64_t> yielded_at {0};
	atomic<int64_t> patience {0};

	//! Guards the worker's life as the platform sees it. Taken before the locks of the worker
	mutable mutex worker_lock;
	optional_ptr<TdsWorker> worker;
	shared_ptr<TdsMemory> rows_memory;

	//! Taken last
	mutex wake_lock;
	std::condition_variable changed;
	bool woken = false;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
