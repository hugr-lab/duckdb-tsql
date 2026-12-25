#pragma once

#include "duckdb.hpp"
#include "duckdb/common/atomic.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! A connected TCP socket on Linux, macOS and Windows. One thread reads, another may write, any may Kill
class TdsSocket {
public:
	using handle_t = uintptr_t;

	explicit TdsSocket(handle_t handle);
	~TdsSocket();
	TdsSocket(const TdsSocket &) = delete;
	TdsSocket &operator=(const TdsSocket &) = delete;

public:
	//! Seconds from now until reads give up; 0: never
	void SetDeadline(idx_t seconds);
	//! At least one byte, or TdsDisconnect
	idx_t Receive(data_ptr_t buffer, idx_t size);
	//! The next byte, left where it is
	uint8_t Peek();
	void Send(const_data_ptr_t buffer, idx_t size);
	//! Ends every read and write, now and later
	void Kill();
	//! How many milliseconds to wait for something before asking again. TdsDisconnect after Kill or the deadline
	int NextWait() const;
	string PeerAddress() const;

private:
	void Wait(bool for_write);

private:
	handle_t handle;
	atomic<bool> killed {false};
	//! Steady-clock milliseconds; 0: none
	atomic<int64_t> deadline {0};
};

class TdsListener {
public:
	//! Throws IOException when the address cannot be used. Port 0 takes a free one
	TdsListener(const string &host, uint16_t port);
	~TdsListener();
	TdsListener(const TdsListener &) = delete;
	TdsListener &operator=(const TdsListener &) = delete;

public:
	uint16_t Port() const {
		return port;
	}
	//! The next connection, or nullptr after the time is up
	unique_ptr<TdsSocket> Accept(idx_t milliseconds);

private:
	TdsSocket::handle_t handle;
	uint16_t port;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
