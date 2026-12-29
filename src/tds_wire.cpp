#include "tds_wire.hpp"

#include "tds/encoding/utf16.hpp"

#include <openssl/crypto.h>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr uint8_t TOKEN_ERROR = 0xAA;
constexpr uint8_t TOKEN_INFO = 0xAB;
constexpr uint8_t TOKEN_LOGINACK = 0xAD;
constexpr uint8_t TOKEN_FEATUREEXTACK = 0xAE;
constexpr uint8_t TOKEN_ENVCHANGE = 0xE3;
constexpr uint8_t TOKEN_RETURNSTATUS = 0x79;
constexpr uint8_t TOKEN_RETURNVALUE = 0xAC;
constexpr uint8_t TYPE_INTN = 0x26;

constexpr uint8_t TOKEN_FEDAUTHINFO = 0xEE;
constexpr uint8_t FEATURE_FEDAUTH = 0x02;
constexpr uint8_t FEATURE_UTF8_SUPPORT = 0x0A;
constexpr uint8_t FEATURE_END = 0xFF;

constexpr uint8_t PRELOGIN_VERSION = 0;
constexpr uint8_t PRELOGIN_ENCRYPTION = 1;
constexpr uint8_t PRELOGIN_INSTANCE = 2;
constexpr uint8_t PRELOGIN_THREAD = 3;
constexpr uint8_t PRELOGIN_MARS = 4;
constexpr uint8_t PRELOGIN_FEDAUTHREQUIRED = 6;
constexpr uint8_t PRELOGIN_END = 0xFF;
//! How a client signs in by token: it has one, or it gets one where the server says
constexpr uint8_t LIBRARY_SECURITY_TOKEN = 1;
constexpr uint8_t LIBRARY_MSAL = 2;
constexpr uint8_t INFO_AUTHORITY = 1;
constexpr uint8_t INFO_RESOURCE = 2;

constexpr idx_t MAX_LOGIN_UNITS = 128;

const char *const SERVER_NAME = "duckdb";

//! At most `max_units` of the text, and never half of a surrogate pair
TdsBytes EncodeText(const string &text, idx_t max_units) {
	auto encoded = tds::encoding::Utf16LEEncode(text);
	idx_t units = MinValue<idx_t>(encoded.size() / 2, max_units);
	if (units > 0 && units < encoded.size() / 2 && (encoded[units * 2 - 1] & 0xFC) == 0xD8) {
		units--;
	}
	return TdsBytes(encoded.begin(), encoded.begin() + UnsafeNumericCast<int64_t>(units * 2));
}

} // namespace

//===--------------------------------------------------------------------===//
// Reading
//===--------------------------------------------------------------------===//

TdsReader::TdsReader(const TdsBytes &bytes, idx_t position_p) : data(bytes.data()), size(bytes.size()), position(0) {
	Seek(position_p);
}

TdsReader::TdsReader(const_data_ptr_t data_p, idx_t size_p) : data(data_p), size(size_p), position(0) {
}

void TdsReader::Require(idx_t count) const {
	if (count > size - position) {
		throw TdsDisconnect("a message is shorter than it says");
	}
}

uint8_t TdsReader::ReadByte() {
	Require(1);
	return data[position++];
}

uint16_t TdsReader::ReadUInt16() {
	Require(2);
	auto value = UnsafeNumericCast<uint16_t>(data[position] | data[position + 1] << 8);
	position += 2;
	return value;
}

uint32_t TdsReader::ReadUInt32() {
	uint32_t low = ReadUInt16();
	uint32_t high = ReadUInt16();
	return low | high << 16;
}

void TdsReader::Skip(idx_t count) {
	Require(count);
	position += count;
}

const_data_ptr_t TdsReader::ReadBytes(idx_t count) {
	Require(count);
	auto result = data + position;
	position += count;
	return result;
}

void TdsReader::Seek(idx_t position_p) {
	if (position_p > size) {
		throw TdsDisconnect("an offset outside the message");
	}
	position = position_p;
}

string TdsReader::ReadText(idx_t units) {
	Require(units);
	Require(units * 2);
	auto text = tds::encoding::Utf16LEDecode(data + position, units * 2);
	position += units * 2;
	return text;
}

//===--------------------------------------------------------------------===//
// Writing
//===--------------------------------------------------------------------===//

void TdsWriter::WriteByte(uint8_t value) {
	bytes.push_back(value);
}

void TdsWriter::WriteUInt16(uint16_t value) {
	bytes.push_back(UnsafeNumericCast<uint8_t>(value & 0xFF));
	bytes.push_back(UnsafeNumericCast<uint8_t>(value >> 8));
}

void TdsWriter::WriteUInt32(uint32_t value) {
	WriteUInt16(UnsafeNumericCast<uint16_t>(value & 0xFFFF));
	WriteUInt16(UnsafeNumericCast<uint16_t>(value >> 16));
}

void TdsWriter::WriteUInt64(uint64_t value) {
	WriteUInt32(UnsafeNumericCast<uint32_t>(value & 0xFFFFFFFF));
	WriteUInt32(UnsafeNumericCast<uint32_t>(value >> 32));
}

void TdsWriter::WriteBytes(const_data_ptr_t data, idx_t size) {
	bytes.insert(bytes.end(), data, data + size);
}

void TdsWriter::WriteBytes(const TdsBytes &data) {
	bytes.insert(bytes.end(), data.begin(), data.end());
}

void TdsWriter::WriteShortText(const string &text) {
	auto encoded = EncodeText(text, NumericLimits<uint8_t>::Maximum());
	WriteByte(UnsafeNumericCast<uint8_t>(encoded.size() / 2));
	WriteBytes(encoded);
}

void TdsWriter::WriteToken(uint8_t token, const TdsWriter &body) {
	WriteByte(token);
	WriteUInt16(NumericCast<uint16_t>(body.bytes.size()));
	WriteBytes(body.bytes);
}

void TdsWriter::WriteEnvironmentChange(uint8_t type, const string &now, const string &before) {
	TdsWriter body;
	body.WriteByte(type);
	body.WriteShortText(now);
	body.WriteShortText(before);
	WriteToken(TOKEN_ENVCHANGE, body);
}

void TdsWriter::WriteEnvironmentChange(uint8_t type, const TdsBytes &now, const TdsBytes &before) {
	TdsWriter body;
	body.WriteByte(type);
	body.WriteByte(NumericCast<uint8_t>(now.size()));
	body.WriteBytes(now);
	body.WriteByte(NumericCast<uint8_t>(before.size()));
	body.WriteBytes(before);
	WriteToken(TOKEN_ENVCHANGE, body);
}

void TdsWriter::WriteMessage(uint8_t token, uint32_t number, uint8_t severity, const string &text, uint8_t state) {
	TdsWriter body;
	body.WriteUInt32(number);
	body.WriteByte(state);
	body.WriteByte(severity);
	auto encoded = EncodeText(text, MAX_MESSAGE_UNITS);
	body.WriteUInt16(UnsafeNumericCast<uint16_t>(encoded.size() / 2));
	body.WriteBytes(encoded);
	body.WriteShortText(SERVER_NAME);
	body.WriteShortText(""); // procedure
	body.WriteUInt32(1);     // line
	WriteToken(token, body);
}

void TdsWriter::WriteInfo(uint32_t number, const string &text) {
	WriteMessage(TOKEN_INFO, number, 0, text);
}

void TdsWriter::WriteError(uint32_t number, uint8_t severity, const string &text, uint8_t state) {
	WriteMessage(TOKEN_ERROR, number, severity, text, state);
}

void TdsWriter::WriteLoginAck(uint32_t tds_version) {
	TdsWriter body;
	body.WriteByte(1); // T-SQL
	for (auto shift : {24, 16, 8, 0}) {
		body.WriteByte(UnsafeNumericCast<uint8_t>(tds_version >> shift & 0xFF));
	}
	body.WriteShortText("Microsoft SQL Server");
	// 16.0.1000: the drivers choose their features by it
	for (auto part : {16, 0, 0x03, 0xE8}) {
		body.WriteByte(UnsafeNumericCast<uint8_t>(part));
	}
	WriteToken(TOKEN_LOGINACK, body);
}

void TdsWriter::WriteFeatures(bool federated, bool utf8) {
	if (!federated && !utf8) {
		return;
	}
	WriteByte(TOKEN_FEATUREEXTACK);
	if (federated) {
		WriteByte(FEATURE_FEDAUTH);
		WriteUInt32(0);
	}
	if (utf8) {
		WriteByte(FEATURE_UTF8_SUPPORT);
		WriteUInt32(1);
		WriteByte(1);
	}
	WriteByte(FEATURE_END);
}

void TdsWriter::WriteTokenSource(const string &authority, const string &resource) {
	auto first = tds::encoding::Utf16LEEncode(authority);
	auto second = tds::encoding::Utf16LEEncode(resource);
	const idx_t start = sizeof(uint32_t) + 2 * (1 + 2 * sizeof(uint32_t));
	WriteByte(TOKEN_FEDAUTHINFO);
	WriteUInt32(NumericCast<uint32_t>(start + first.size() + second.size()));
	WriteUInt32(2);
	// the places count from the number of the entries
	WriteByte(INFO_AUTHORITY);
	WriteUInt32(NumericCast<uint32_t>(first.size()));
	WriteUInt32(NumericCast<uint32_t>(start));
	WriteByte(INFO_RESOURCE);
	WriteUInt32(NumericCast<uint32_t>(second.size()));
	WriteUInt32(NumericCast<uint32_t>(start + first.size()));
	WriteBytes(first.data(), first.size());
	WriteBytes(second.data(), second.size());
}

void TdsWriter::WriteDone(uint16_t status, uint16_t command, uint64_t rows, TdsDone token) {
	WriteByte(static_cast<uint8_t>(token));
	WriteUInt16(status);
	WriteUInt16(command);
	WriteUInt64(rows);
}

void TdsWriter::WriteReturnStatus(int32_t status) {
	WriteByte(TOKEN_RETURNSTATUS);
	WriteUInt32(static_cast<uint32_t>(status));
}

void TdsWriter::WriteHandle(optional<int32_t> handle) {
	WriteReturnValue(0, "", sizeof(int32_t), handle ? optional<int64_t>(*handle) : optional<int64_t>());
}

void TdsWriter::WriteReturnValue(uint16_t position, const string &name, uint8_t size, optional<int64_t> value) {
	WriteByte(TOKEN_RETURNVALUE);
	WriteUInt16(position);
	WriteShortText(name);
	WriteByte(1);   // an output parameter
	WriteUInt32(0); // UserType
	WriteUInt16(0); // flags
	WriteByte(TYPE_INTN);
	WriteByte(size);
	WriteByte(value ? size : 0);
	for (uint8_t i = 0; value && i < size; i++) {
		WriteByte(static_cast<uint8_t>(static_cast<uint64_t>(*value) >> (8 * i) & 0xFF));
	}
}

//===--------------------------------------------------------------------===//
// PRELOGIN: a list of (option, big-endian offset, big-endian length), then the values
//===--------------------------------------------------------------------===//

TdsPrelogin TdsPrelogin::Parse(const TdsBytes &message) {
	TdsPrelogin result;
	TdsReader reader(message);
	bool first = true;
	while (true) {
		auto option = reader.ReadByte();
		if (option == PRELOGIN_END) {
			return result;
		}
		if (first && option != PRELOGIN_VERSION) {
			throw TdsDisconnect("PRELOGIN does not start with the version");
		}
		first = false;
		idx_t offset = idx_t(reader.ReadByte()) << 8;
		offset |= reader.ReadByte();
		idx_t length = idx_t(reader.ReadByte()) << 8;
		length |= reader.ReadByte();
		TdsReader value(message, offset);
		if (length > value.Remaining()) {
			throw TdsDisconnect("a PRELOGIN option outside the message");
		}
		if (length == 0) {
			continue;
		}
		if (option == PRELOGIN_ENCRYPTION) {
			// the high bits ask for client certificates
			result.encryption = static_cast<TdsEncryption>(value.ReadByte() & 0x03);
		} else if (option == PRELOGIN_MARS) {
			result.mars = value.ReadByte() == 1;
		} else if (option == PRELOGIN_FEDAUTHREQUIRED) {
			result.federated = value.ReadByte() == 1;
		}
	}
}

TdsBytes TdsPrelogin::Answer(TdsEncryption encryption, bool mars, bool federated) {
	struct Option {
		uint8_t type;
		TdsBytes value;
	};
	vector<Option> options {{PRELOGIN_VERSION, {16, 0, 0x03, 0xE8, 0, 0}},
	                        {PRELOGIN_ENCRYPTION, {static_cast<uint8_t>(encryption)}},
	                        {PRELOGIN_INSTANCE, {0}},
	                        {PRELOGIN_THREAD, {}},
	                        {PRELOGIN_MARS, {static_cast<uint8_t>(mars)}}};
	if (federated) {
		options.push_back({PRELOGIN_FEDAUTHREQUIRED, {1}});
	}
	TdsWriter header;
	TdsWriter values;
	idx_t offset = options.size() * 5 + 1;
	for (auto &option : options) {
		header.WriteByte(option.type);
		header.WriteByte(UnsafeNumericCast<uint8_t>(offset >> 8));
		header.WriteByte(UnsafeNumericCast<uint8_t>(offset & 0xFF));
		header.WriteByte(0);
		header.WriteByte(UnsafeNumericCast<uint8_t>(option.value.size()));
		values.WriteBytes(option.value);
		offset += option.value.size();
	}
	header.WriteByte(PRELOGIN_END);
	header.WriteBytes(values.bytes);
	return std::move(header.bytes);
}

//===--------------------------------------------------------------------===//
// LOGIN7: fixed fields, then (offset, length) pairs into the message
//===--------------------------------------------------------------------===//

namespace {

struct LoginField {
	idx_t offset;
	idx_t units;
};

LoginField ReadLoginField(const TdsBytes &message, idx_t position) {
	TdsReader reader(message, position);
	LoginField field;
	field.offset = reader.ReadUInt16();
	field.units = reader.ReadUInt16();
	if (field.units > MAX_LOGIN_UNITS) {
		throw TdsDisconnect("a LOGIN7 field over 128 characters");
	}
	return field;
}

string ReadLoginText(const TdsBytes &message, idx_t position) {
	auto field = ReadLoginField(message, position);
	if (field.units == 0) {
		return string();
	}
	return TdsReader(message, field.offset).ReadText(field.units);
}

string ReadLoginPassword(const TdsBytes &message) {
	auto field = ReadLoginField(message, 44);
	TdsReader reader(message, field.offset);
	TdsBytes plain;
	plain.reserve(field.units * 2);
	for (idx_t i = 0; i < field.units * 2; i++) {
		auto byte = UnsafeNumericCast<uint8_t>(reader.ReadByte() ^ 0xA5);
		plain.push_back(UnsafeNumericCast<uint8_t>((byte >> 4 | byte << 4) & 0xFF));
	}
	auto password = TdsReader(plain).ReadText(field.units);
	OPENSSL_cleanse(plain.data(), plain.size());
	return password;
}

//! A length in bytes, then UTF-16. Microsoft's ODBC driver, when it got the token itself, sends and counts the zero
//! that ends its text
string ReadToken(TdsReader &reader) {
	auto size = reader.ReadUInt32();
	if (size % 2 != 0) {
		throw TdsDisconnect("a token of half a character");
	}
	auto token = reader.ReadText(size / 2);
	if (!token.empty() && token.back() == '\0') {
		token.pop_back();
	}
	return token;
}

} // namespace

string TdsLogin::ParseToken(const TdsBytes &message) {
	TdsReader reader(message);
	// not in one expression: C++ leaves open which side is read first
	const idx_t length = reader.ReadUInt32();
	if (length != reader.Remaining()) {
		throw TdsDisconnect("FEDAUTH_TOKEN has another length than it says");
	}
	auto token = ReadToken(reader);
	if (reader.Remaining() != 0) {
		throw TdsDisconnect("FEDAUTH_TOKEN with a nonce that the door did not ask for");
	}
	return token;
}

TdsLogin TdsLogin::Parse(const TdsBytes &message) {
	TdsReader reader(message);
	if (reader.ReadUInt32() != message.size()) {
		throw TdsDisconnect("LOGIN7 has another length than it says");
	}
	TdsLogin login;
	login.version = reader.ReadUInt32();
	login.packet_size = reader.ReadUInt32();
	reader.Seek(25);
	login.integrated = (reader.ReadByte() & 0x80) != 0;
	reader.Seek(27);
	bool extended = (reader.ReadByte() & 0x10) != 0;
	login.user = ReadLoginText(message, 40);
	login.application = ReadLoginText(message, 48);
	login.library = ReadLoginText(message, 60);
	login.database = ReadLoginText(message, 68);
	if (extended) {
		reader.Seek(56);
		TdsReader features(message, TdsReader(message, reader.ReadUInt16()).ReadUInt32());
		while (true) {
			auto feature = features.ReadByte();
			if (feature == FEATURE_END) {
				break;
			}
			const auto size = features.ReadUInt32();
			TdsReader data(features.ReadBytes(size), size);
			if (feature == FEATURE_FEDAUTH) {
				const auto options = data.ReadByte();
				login.federated = true;
				login.federated_echo = (options & 1) != 0;
				if (options >> 1 == LIBRARY_SECURITY_TOKEN) {
					login.token = ReadToken(data);
				} else {
					login.needs_token = options >> 1 == LIBRARY_MSAL;
				}
			}
			login.utf8 = login.utf8 || feature == FEATURE_UTF8_SUPPORT;
		}
	}
	login.password = ReadLoginPassword(message);
	return login;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
