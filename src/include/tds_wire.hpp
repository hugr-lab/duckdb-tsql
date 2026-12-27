#pragma once

#include "duckdb.hpp"

#include "mssql_memory_hook.hpp"

#include <stdexcept>

namespace duckdb {
namespace tsql {
namespace door {

//! What mssql-extension's encoders write into. The memory is the hook's it is made with, or the heap's without one
using TdsBytes = mssql::HookedBuffer;

//! The connection is over. The text is for the log, never for the client
class TdsDisconnect : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

//! An error the client gets, with SQL Server's number: clients branch on it. The connection goes on
class TdsError : public std::runtime_error {
public:
	TdsError(uint32_t number_p, const string &text) : std::runtime_error(text), number(number_p) {
	}

	static constexpr uint32_t NO_MEMORY = 701;
	static constexpr const char *NO_MEMORY_TEXT = "There is insufficient system memory to run this query.";

	//! The platform has no place for a request: Azure's number for a busy service, after which libraries try again
	static constexpr uint32_t BUSY = 40501;
	static constexpr const char *BUSY_TEXT = "The service is currently busy. Retry the request later.";

	//! The state of a BUSY at a sign-in when this node is full, and another one may not be. Otherwise it is 1
	static constexpr uint8_t NO_ROOM_STATE = 2;

	//! The client belongs to another resource group. No number of SQL Server's, and none that a library tries again
	//! after. What follows the last blank of its text are the groups
	static constexpr uint32_t OTHER_GROUP = 50100;
	static constexpr const char *OTHER_GROUP_TEXT = "The login belongs to another resource group: ";

	//! The severity: 15 for an error of the text, 17 for the lack of a resource
	uint8_t Severity() const {
		if (number == NO_MEMORY || number == BUSY) {
			return 17;
		}
		return number >= 100 && number < 200 ? 15 : 16;
	}

	const uint32_t number;
};

enum class TdsPacketType : uint8_t {
	SQL_BATCH = 1,
	RPC = 3,
	RESPONSE = 4,
	ATTENTION = 6,
	BULK_LOAD = 7,
	FEDERATED_TOKEN = 8,
	TRANSACTION_MANAGER = 14,
	LOGIN7 = 16,
	PRELOGIN = 18
};

constexpr idx_t TDS_PACKET_HEADER = 8;
constexpr uint8_t TDS_STATUS_LAST = 0x01;
constexpr uint8_t TDS_STATUS_IGNORE = 0x02;
constexpr uint8_t TDS_STATUS_RESET = 0x08;
constexpr uint8_t TDS_STATUS_RESET_KEEP_TRANSACTION = 0x10;

constexpr uint16_t TDS_DONE_MORE = 0x01;
constexpr uint16_t TDS_DONE_ERROR = 0x02;
//! What a DONE ends: a statement of a batch, a statement inside a call, a call
enum class TdsDone : uint8_t { BATCH = 0xFD, PROCEDURE = 0xFE, IN_PROCEDURE = 0xFF };

//! Another call of the same request follows
constexpr uint16_t TDS_DONE_CALLS = 0x80;
constexpr uint16_t TDS_DONE_COUNT = 0x10;
constexpr uint16_t TDS_DONE_ATTENTION = 0x20;

constexpr uint32_t TDS_VERSION_74 = 0x74000004;
constexpr uint32_t TDS_VERSION_80 = 0x08000000;

//! Reads a client's message. Every access is checked: before the login the bytes come from anyone
class TdsReader {
public:
	explicit TdsReader(const TdsBytes &bytes, idx_t position = 0);
	TdsReader(const_data_ptr_t data, idx_t size);

public:
	uint8_t ReadByte();
	uint16_t ReadUInt16();
	uint32_t ReadUInt32();
	void Skip(idx_t count);
	void Seek(idx_t position);
	//! `count` bytes in place
	const_data_ptr_t ReadBytes(idx_t count);
	//! The bytes not read yet
	const_data_ptr_t Rest() const {
		return data + position;
	}
	//! UTF-16LE to UTF-8
	string ReadText(idx_t units);
	idx_t Remaining() const {
		return size - position;
	}

private:
	void Require(idx_t count) const;

private:
	const_data_ptr_t data;
	idx_t size;
	idx_t position;
};

//! Writes the tokens of an answer
class TdsWriter {
public:
	TdsWriter() = default;
	//! `memory` has to outlive this
	explicit TdsWriter(mssql::MemoryHook &memory) : bytes(&memory) {
	}

public:
	//! The longest text of a message that fits its token, in UTF-16 units. More is cut
	static constexpr idx_t MAX_MESSAGE_UNITS = 4000;

	TdsBytes bytes;

public:
	void WriteByte(uint8_t value);
	void WriteUInt16(uint16_t value);
	void WriteUInt32(uint32_t value);
	void WriteUInt64(uint64_t value);
	void WriteBytes(const_data_ptr_t data, idx_t size);
	void WriteBytes(const TdsBytes &data);
	//! Text with a one-byte length, in UTF-16 units
	void WriteShortText(const string &text);

	void WriteEnvironmentChange(uint8_t type, const string &now, const string &before);
	void WriteEnvironmentChange(uint8_t type, const TdsBytes &now, const TdsBytes &before);
	void WriteInfo(uint32_t number, const string &text);
	void WriteError(uint32_t number, uint8_t severity, const string &text, uint8_t state = 1);
	void WriteLoginAck(uint32_t tds_version);
	//! Confirms what the client asked for: a sign-in by token, varchar in UTF-8
	void WriteFeatures(bool federated, bool utf8);
	//! FEDAUTHINFO: where the client gets a token, and for what
	void WriteTokenSource(const string &authority, const string &resource);
	void WriteDone(uint16_t status, uint16_t command = 0, uint64_t rows = 0, TdsDone token = TdsDone::BATCH);
	void WriteReturnStatus(int32_t status);
	//! The handle of a prepared statement, as the call's first output parameter. NULL without one
	void WriteHandle(optional<int32_t> handle);
	//! The value of an OUTPUT parameter: the number of it in the call, its name with the @, its size as an integer type
	void WriteReturnValue(uint16_t position, const string &name, uint8_t size, optional<int64_t> value);

private:
	void WriteToken(uint8_t token, const TdsWriter &body);
	void WriteMessage(uint8_t token, uint32_t number, uint8_t severity, const string &text, uint8_t state = 1);
};

enum class TdsEncryption : uint8_t { OFF = 0, ON = 1, NOT_SUPPORTED = 2, REQUIRED = 3 };

struct TdsPrelogin {
	TdsEncryption encryption = TdsEncryption::NOT_SUPPORTED;
	bool mars = false;
	//! The client may sign in by token
	bool federated = false;

	static TdsPrelogin Parse(const TdsBytes &message);
	static TdsBytes Answer(TdsEncryption encryption, bool mars, bool federated);
};

struct TdsLogin {
	uint32_t version = 0;
	uint32_t packet_size = 0;
	string user;
	string password;
	string application;
	string library;
	string database;
	//! Windows authentication: not supported
	bool integrated = false;
	//! A sign-in by token, and what the client was answered to PRELOGIN's FEDAUTHREQUIRED
	bool federated = false;
	bool federated_echo = false;
	//! The client has no token yet and asks where to get one
	bool needs_token = false;
	string token;
	bool utf8 = false;

	static TdsLogin Parse(const TdsBytes &message);
	//! The token of a FEDAUTH_TOKEN message
	static string ParseToken(const TdsBytes &message);
};

} // namespace door
} // namespace tsql
} // namespace duckdb
