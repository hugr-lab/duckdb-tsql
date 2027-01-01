#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "tds_socket.hpp"
#include "tds_wire.hpp"

#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include "duckdb/common/windows_undefs.hpp"
#endif

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! How long a wait lasts before it looks whether it is still wanted
constexpr int POLL_MILLISECONDS = 1000;

//! The other side's end, also behind bytes that nobody has read. Elsewhere POLLHUP says so
#ifdef POLLRDHUP
constexpr decltype(pollfd::events) POLL_LEFT = POLLRDHUP;
#else
constexpr decltype(pollfd::events) POLL_LEFT = 0;
#endif

#ifdef _WIN32
using native_t = SOCKET;
using length_t = int;
constexpr int SHUTDOWN_BOTH = SD_BOTH;
constexpr int SEND_FLAGS = 0;

void StartSockets() {
	static std::once_flag once;
	std::call_once(once, [] {
		WSADATA data;
		if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
			throw IOException("Winsock does not start");
		}
	});
}
int LastError() {
	return WSAGetLastError();
}
bool TryAgain(int error) {
	return error == WSAEWOULDBLOCK || error == WSAEINTR;
}
//! The client that was about to be accepted left first
bool GoneBefore(int error) {
	return error == WSAECONNRESET || error == WSAECONNABORTED;
}
int Poll(pollfd &descriptor, int milliseconds) {
	return WSAPoll(&descriptor, 1, milliseconds);
}
void CloseNative(native_t handle) {
	closesocket(handle);
}
bool SetNonBlocking(native_t handle) {
	u_long on = 1;
	return ioctlsocket(handle, FIONBIO, &on) == 0;
}
#else
using native_t = int;
using length_t = size_t;
constexpr int SHUTDOWN_BOTH = SHUT_RDWR;
#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

void StartSockets() {
}
int LastError() {
	return errno;
}
bool TryAgain(int error) {
	return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
}
//! The client that was about to be accepted left first
bool GoneBefore(int error) {
	return error == ECONNABORTED || error == EPROTO;
}
int Poll(pollfd &descriptor, int milliseconds) {
	return poll(&descriptor, 1, milliseconds);
}
void CloseNative(native_t handle) {
	close(handle);
}
bool SetNonBlocking(native_t handle) {
	auto flags = fcntl(handle, F_GETFL, 0);
	return flags >= 0 && fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

void SetOption(native_t handle, int level, int option) {
	int on = 1;
	setsockopt(handle, level, option, reinterpret_cast<const char *>(&on), sizeof(on));
}

int64_t NowMilliseconds() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

native_t Native(TdsSocket::handle_t handle) {
	return static_cast<native_t>(handle);
}

} // namespace

//===--------------------------------------------------------------------===//
// Connection
//===--------------------------------------------------------------------===//

TdsSocket::TdsSocket(handle_t handle_p) : handle(handle_p) {
	StartSockets();
	SetOption(Native(handle), IPPROTO_TCP, TCP_NODELAY);
	SetOption(Native(handle), SOL_SOCKET, SO_KEEPALIVE);
#ifdef SO_NOSIGPIPE
	SetOption(Native(handle), SOL_SOCKET, SO_NOSIGPIPE);
#endif
	if (!SetNonBlocking(Native(handle))) {
		CloseNative(Native(handle));
		throw TdsDisconnect("the socket cannot be made non-blocking");
	}
}

TdsSocket::~TdsSocket() {
	CloseNative(Native(handle));
}

void TdsSocket::SetDeadline(idx_t seconds) {
	deadline = seconds == 0 ? 0 : NowMilliseconds() + UnsafeNumericCast<int64_t>(seconds) * 1000;
}

int TdsSocket::NextWait() const {
	if (killed) {
		throw TdsDisconnect("closed by the server");
	}
	int64_t until = deadline;
	if (until == 0) {
		return POLL_MILLISECONDS;
	}
	auto left = until - NowMilliseconds();
	if (left <= 0) {
		throw TdsDisconnect("no login in time");
	}
	return UnsafeNumericCast<int>(MinValue<int64_t>(left, POLL_MILLISECONDS));
}

void TdsSocket::Wait(bool for_write) {
	struct Awaits {
		Awaits(atomic<bool> &flag_p, bool reads_p) : flag(flag_p), reads(reads_p) {
			if (reads) {
				flag = true;
			}
		}
		~Awaits() {
			if (reads) {
				flag = false;
			}
		}
		atomic<bool> &flag;
		const bool reads;
	} awaits(awaits_client, !for_write);
	while (true) {
		auto milliseconds = NextWait();
		pollfd descriptor {};
		descriptor.fd = Native(handle);
		descriptor.events = for_write ? POLLOUT : POLLIN;
		auto ready = Poll(descriptor, milliseconds);
		if (ready > 0) {
			// an error or a hang-up too: the call that follows names it
			return;
		}
		if (ready < 0 && !TryAgain(LastError())) {
			throw TdsDisconnect("waiting for the socket failed");
		}
	}
}

idx_t TdsSocket::Receive(data_ptr_t buffer, idx_t size) {
	while (true) {
		Wait(false);
		auto count = recv(Native(handle), char_ptr_cast(buffer),
		                  UnsafeNumericCast<length_t>(MinValue<idx_t>(size, 1ULL << 20)), 0);
		if (count > 0) {
			return UnsafeNumericCast<idx_t>(count);
		}
		if (count == 0) {
			throw TdsDisconnect("the client left");
		}
		if (!TryAgain(LastError())) {
			throw TdsDisconnect("the connection broke");
		}
	}
}

uint8_t TdsSocket::Peek() {
	while (true) {
		Wait(false);
		char byte;
		auto count = recv(Native(handle), &byte, 1, MSG_PEEK);
		if (count > 0) {
			return static_cast<uint8_t>(byte);
		}
		if (count == 0) {
			throw TdsDisconnect("the client left");
		}
		if (!TryAgain(LastError())) {
			throw TdsDisconnect("the connection broke");
		}
	}
}

bool TdsSocket::HasNews() const {
	pollfd descriptor {};
	descriptor.fd = Native(handle);
	descriptor.events = POLLIN;
	return Poll(descriptor, 0) != 0;
}

bool TdsSocket::Left() const {
	pollfd descriptor {};
	descriptor.fd = Native(handle);
	descriptor.events = POLLIN | POLL_LEFT;
	if (Poll(descriptor, 0) <= 0) {
		return false;
	}
	if (descriptor.revents & (POLLHUP | POLLERR | POLL_LEFT)) {
		return true;
	}
	char byte;
	return recv(Native(handle), &byte, 1, MSG_PEEK) == 0;
}

int64_t TdsReading::Now() {
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

TdsReading::Wait::Wait(optional_ptr<TdsReading> reading_p) : reading(reading_p) {
	if (reading) {
		reading->since = Now();
	}
}

TdsReading::Wait::~Wait() {
	if (reading) {
		reading->waited += Now() - reading->since;
		reading->since = 0;
	}
}

void TdsSocket::Send(const_data_ptr_t buffer, idx_t size, optional_ptr<TdsReading> reading) {
	while (size > 0) {
		if (killed) {
			throw TdsDisconnect("closed by the server");
		}
		auto count = send(Native(handle), const_char_ptr_cast(buffer),
		                  UnsafeNumericCast<length_t>(MinValue<idx_t>(size, 1ULL << 20)), SEND_FLAGS);
		if (count > 0) {
			buffer += count;
			size -= UnsafeNumericCast<idx_t>(count);
			continue;
		}
		if (!TryAgain(LastError())) {
			throw TdsDisconnect("the client left while it was being answered");
		}
		// a client may read as slowly as it likes
		TdsReading::Wait waiting(reading);
		Wait(true);
	}
}

void TdsSocket::Kill() {
	killed = true;
	shutdown(Native(handle), SHUTDOWN_BOTH);
}

string TdsSocket::PeerAddress() const {
	sockaddr_storage address {};
	socklen_t length = sizeof(address);
	char host[NI_MAXHOST];
	if (getpeername(Native(handle), reinterpret_cast<sockaddr *>(&address), &length) != 0 ||
	    getnameinfo(reinterpret_cast<sockaddr *>(&address), length, host, sizeof(host), nullptr, 0, NI_NUMERICHOST) !=
	        0) {
		return "unknown";
	}
	return host;
}

//===--------------------------------------------------------------------===//
// Listener
//===--------------------------------------------------------------------===//

TdsListener::TdsListener(const string &host, uint16_t port_p) : handle(0), port(port_p) {
	StartSockets();
	addrinfo hints {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	addrinfo *found = nullptr;
	if (getaddrinfo(host.c_str(), to_string(port).c_str(), &hints, &found) != 0 || !found) {
		throw IOException("tsql_serve: no such address: %s", host);
	}
	unique_ptr<addrinfo, void (*)(addrinfo *)> addresses(found, [](addrinfo *list) { freeaddrinfo(list); });
	// a name with both kinds of addresses ("localhost") means IPv4, which every client tries
	addrinfo *chosen = found;
	for (auto entry = found; entry; entry = entry->ai_next) {
		if (entry->ai_family == AF_INET) {
			chosen = entry;
			break;
		}
	}
	auto native = socket(chosen->ai_family, chosen->ai_socktype, chosen->ai_protocol);
	if (native == static_cast<native_t>(-1)) {
		throw IOException("tsql_serve: no socket for %s", host);
	}
#ifdef _WIN32
	// on Windows SO_REUSEADDR would let another process take the port away
	SetOption(native, SOL_SOCKET, SO_EXCLUSIVEADDRUSE);
#else
	SetOption(native, SOL_SOCKET, SO_REUSEADDR);
#endif
	sockaddr_storage bound {};
	socklen_t length = sizeof(bound);
	if (::bind(native, chosen->ai_addr, static_cast<socklen_t>(chosen->ai_addrlen)) != 0 ||
	    ::listen(native, SOMAXCONN) != 0 || !SetNonBlocking(native) ||
	    getsockname(native, reinterpret_cast<sockaddr *>(&bound), &length) != 0) {
		CloseNative(native);
		throw IOException("tsql_serve: cannot listen on %s port %d", host, port);
	}
	port = ntohs(bound.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6 *>(&bound)->sin6_port
	                                         : reinterpret_cast<sockaddr_in *>(&bound)->sin_port);
	handle = static_cast<TdsSocket::handle_t>(native);
}

TdsListener::~TdsListener() {
	CloseNative(Native(handle));
}

bool TdsListener::HasNext() const {
	pollfd descriptor {};
	descriptor.fd = Native(handle);
	descriptor.events = POLLIN;
	return Poll(descriptor, 0) > 0;
}

unique_ptr<TdsSocket> TdsListener::Accept(idx_t milliseconds) {
	pollfd descriptor {};
	descriptor.fd = Native(handle);
	descriptor.events = POLLIN;
	auto ready = Poll(descriptor, UnsafeNumericCast<int>(milliseconds));
	if (ready == 0) {
		return nullptr;
	}
	auto accepted = ready < 0 ? static_cast<native_t>(-1) : accept(Native(handle), nullptr, nullptr);
	if (accepted == static_cast<native_t>(-1)) {
		auto error = LastError();
		if (!TryAgain(error) && !GoneBefore(error)) {
			// out of descriptors: the client stays pending, so the next poll would return at once
			std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
		}
		return nullptr;
	}
	return make_uniq<TdsSocket>(static_cast<TdsSocket::handle_t>(accepted));
}

} // namespace door
} // namespace tsql
} // namespace duckdb
