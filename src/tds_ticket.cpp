#include "tds_ticket.hpp"

#include "tds_worker.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! What a platform means by the longest of times must not overflow
constexpr std::chrono::milliseconds LONGEST = std::chrono::hours(24);

} // namespace

//===--------------------------------------------------------------------===//
// Door
//===--------------------------------------------------------------------===//

TdsDoorMeters::TdsDoorMeters(shared_ptr<TdsMemory> database, shared_ptr<TdsCertificate> certificate_p)
    : memory(make_shared_ptr<TdsMemory>(std::move(database))), certificate(std::move(certificate_p)) {
}

TdsDoorNumbers TdsDoorMeters::Read() const {
	auto outcome = [&](TdsOutcome which) -> uint64_t {
		return outcomes[static_cast<uint8_t>(which)];
	};
	TdsDoorNumbers result;
	result.address = address;
	result.open = open;
	result.connections = connections;
	result.running = running;
	result.waiting = waiting;
	result.bytes_held = memory->Held();
	result.connections_total = connections_total;
	result.failed_logins = failed_logins;
	result.complete = outcome(TdsOutcome::COMPLETE);
	result.cancelled = outcome(TdsOutcome::CANCELLED);
	result.yielded = outcome(TdsOutcome::YIELDED);
	result.refused = outcome(TdsOutcome::REFUSED);
	result.failed = outcome(TdsOutcome::FAILED);
	result.out_of_memory = out_of_memory;
	result.rows = rows;
	result.bytes_in = bytes_in;
	result.bytes_out = bytes_out;
	certificate->Read(result);
	return result;
}

bool TdsDoorMeters::UseCertificate(const string &pem, const string &key, string &why) {
	const auto fault = certificate->Use(pem, key);
	if (fault == TdsPairFault::NONE) {
		return true;
	}
	if (fault != TdsPairFault::STOPPED) {
		certificate->Note(fault);
	}
	why = TdsFaultText(fault);
	return false;
}

//===--------------------------------------------------------------------===//
// Request
//===--------------------------------------------------------------------===//

TdsRequestTicket::TdsRequestTicket(shared_ptr<TdsDoorMeters> door_p, shared_ptr<TdsMemory> memory_p,
                                   TdsRequestKind kind, idx_t bytes_in)
    : door(std::move(door_p)), memory(std::move(memory_p)), started(TdsReading::Now()) {
	used.kind = kind;
	used.bytes_in = bytes_in;
	// unless it comes to its end
	used.outcome = TdsOutcome::FAILED;
	door->bytes_in += bytes_in;
}

void TdsRequestTicket::Start() {
	if (used.kind != TdsRequestKind::SESSION) {
		door->running++;
	}
}

void TdsRequestTicket::End() {
	if (used.kind != TdsRequestKind::SESSION) {
		door->running--;
		door->outcomes[static_cast<uint8_t>(used.outcome)]++;
	}
}

void TdsRequestTicket::CountRows(idx_t rows) {
	if (used.rows == 0) {
		const auto worked = TdsReading::Now() - started - used.queued.count();
		used.first_row = std::chrono::microseconds(MaxValue<int64_t>(worked, 1));
	}
	used.rows += rows;
	door->rows += rows;
}

void TdsRequestTicket::CountSent(idx_t bytes) {
	used.bytes_out += bytes;
	door->bytes_out += bytes;
}

void TdsRequestTicket::CountError(uint32_t number, uint8_t severity) {
	if (used.error == 0) {
		used.error = number;
		used.error_class = severity;
	}
	if (number == TdsError::NO_MEMORY) {
		door->out_of_memory++;
	}
}

void TdsRequestTicket::HoldsRowsIn(shared_ptr<TdsMemory> memory_p) {
	lock_guard<mutex> guard(worker_lock);
	rows_memory = std::move(memory_p);
}

idx_t TdsRequestTicket::BytesHeld() const {
	lock_guard<mutex> guard(worker_lock);
	if (!worker) {
		return 0;
	}
	return memory->Held() + (rows_memory ? rows_memory->Held() : 0);
}

std::chrono::milliseconds TdsRequestTicket::Unread() const {
	const int64_t since = reading.since;
	return std::chrono::milliseconds(since == 0 ? 0 : MaxValue<int64_t>(TdsReading::Now() - since, 0) / 1000);
}

//===--------------------------------------------------------------------===//
// Queue
//===--------------------------------------------------------------------===//

void TdsRequestTicket::Join(TdsWorker &worker_p) {
	lock_guard<mutex> guard(worker_lock);
	worker = worker_p;
}

void TdsRequestTicket::Part() {
	lock_guard<mutex> guard(worker_lock);
	worker = nullptr;
	over = true;
}

void TdsRequestTicket::Wake() {
	lock_guard<mutex> guard(wake_lock);
	woken = true;
	changed.notify_all();
}

void TdsRequestTicket::Listen() {
	lock_guard<mutex> guard(wake_lock);
	woken = false;
}

void TdsRequestTicket::EnterQueue() {
	if (queued_since == 0) {
		queued_since = TdsReading::Now();
		door->waiting++;
		door->running--;
	}
}

void TdsRequestTicket::LeaveQueue() {
	if (queued_since != 0) {
		used.queued += std::chrono::microseconds(TdsReading::Now() - queued_since);
		queued_since = 0;
		door->running++;
		door->waiting--;
	}
}

void TdsRequestTicket::Waited(std::chrono::microseconds time) {
	used.queued += MaxValue(time, std::chrono::microseconds(0));
}

void TdsRequestTicket::Refuse(const string &why) {
	refused = true;
	refusal = why;
}

void TdsRequestTicket::Wait(std::chrono::milliseconds time) {
	std::unique_lock<mutex> guard(wake_lock);
	if (time.count() > 0) {
		changed.wait_for(guard, MinValue(time, LONGEST), [&] { return woken; });
	} else {
		changed.wait(guard, [&] { return woken; });
	}
}

void TdsRequestTicket::YieldPlace(std::chrono::milliseconds patience_p) {
	lock_guard<mutex> guard(worker_lock);
	if (!worker) {
		return;
	}
	if (!yielded) {
		patience = std::chrono::duration_cast<std::chrono::microseconds>(MinValue(patience_p, LONGEST)).count();
		yielded_at = TdsReading::Now();
		yielded = true;
	}
	// again each time: an interrupt between two queries is forgotten
	worker->Interrupt();
}

bool TdsRequestTicket::Overdue() const {
	const int64_t since = reading.since;
	return yielded && since != 0 && TdsReading::Now() - MaxValue<int64_t>(since, yielded_at) >= patience;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
