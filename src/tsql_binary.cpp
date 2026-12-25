#include "tsql_types.hpp"

#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/combine_types_rule.hpp"
#include "duckdb/function/type_constructor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "tds/encoding/utf16.hpp"

#include <algorithm>

namespace duckdb {
namespace tsql {

namespace {

constexpr const char *VARBINARY_NAME = "TSQL_VARBINARY";
constexpr const char *BINARY_NAME = "TSQL_BINARY";
constexpr int32_t MAX_LENGTH = 8000;

LogicalType BinaryBase(bool fixed) {
	return LogicalType(LogicalTypeId::BLOB).WithAlias(fixed ? BINARY_NAME : VARBINARY_NAME);
}

LogicalType BindBinary(BindLogicalTypeInput &input, bool fixed) {
	auto name = fixed ? BINARY_NAME : VARBINARY_NAME;
	if (input.modifiers.size() != 1 || input.modifiers[0].GetValue().IsNull()) {
		throw BinderException("%s takes one length: %s(n)", name, name);
	}
	auto &length = input.modifiers[0].GetValue();
	TsqlBinaryInfo info;
	info.fixed = fixed;
	if (!fixed && length.type().id() == LogicalTypeId::VARCHAR && StringUtil::CIEquals(length.ToString(), "max")) {
		return TsqlBinary(info);
	}
	if (!length.type().IsIntegral()) {
		throw BinderException("%s(n): n must be an integer%s", name, fixed ? "" : " or 'max'");
	}
	auto n = length.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
	if (n < 1 || n > MAX_LENGTH) {
		throw BinderException("%s(n): n must be between 1 and %d", name, MAX_LENGTH);
	}
	info.length = UnsafeNumericCast<int32_t>(n);
	return TsqlBinary(info);
}

LogicalType BindVarbinary(BindLogicalTypeInput &input) {
	return BindBinary(input, false);
}

LogicalType BindFixedBinary(BindLogicalTypeInput &input) {
	return BindBinary(input, true);
}

//===--------------------------------------------------------------------===//
// Casts: the bytes SQL Server has for a value, cut or filled to n
//===--------------------------------------------------------------------===//

struct BinaryCastData : public BoundCastData {
	explicit BinaryCastData(const TsqlBinaryInfo &info_p) : info(info_p) {
	}
	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<BinaryCastData>(info);
	}
	TsqlBinaryInfo info;
};

string TextBytes(string_t value) {
	return value.GetString();
}

//! An nvarchar is UTF-16
string UnicodeBytes(string_t value) {
	auto units = tds::encoding::Utf16LEEncode(value.GetString());
	return string(const_char_ptr_cast(units.data()), units.size());
}

//! The high byte first
template <class T>
string NumberBytes(T value) {
	string result(sizeof(T), '\0');
	auto bits = static_cast<uint64_t>(value);
	for (idx_t i = 0; i < sizeof(T); i++) {
		result[sizeof(T) - 1 - i] = static_cast<char>((bits >> (8 * i)) & 0xFF);
	}
	return result;
}

string BitBytes(bool value) {
	return string(1, value ? '\x01' : '\x00');
}

//! The first three groups are numbers with the low byte first
string GuidBytes(hugeint_t value) {
	data_t bytes[16];
	BaseUUID::ToBlob(value, bytes);
	string result(const_char_ptr_cast(bytes), sizeof(bytes));
	std::reverse(result.begin(), result.begin() + 4);
	std::reverse(result.begin() + 4, result.begin() + 6);
	std::reverse(result.begin() + 6, result.begin() + 8);
	return result;
}

template <class T, string (*BYTES)(T), bool IS_NUMBER>
bool BinaryCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &info = parameters.cast_data->Cast<BinaryCastData>().info;
	const auto length = NumericCast<idx_t>(info.length);
	auto values = source.Values<T>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto bytes = BYTES(entry.GetValue());
		if (length > 0 && bytes.size() > length) {
			// a number keeps its low bytes, a text its first
			bytes = IS_NUMBER ? bytes.substr(bytes.size() - length) : bytes.substr(0, length);
		} else if (info.fixed && bytes.size() < length) {
			bytes.insert(IS_NUMBER ? 0 : bytes.size(), length - bytes.size(), '\0');
		}
		writer.WriteValue(string_t(bytes));
	}
	return true;
}

BoundCastInfo BindBinaryCast(BindCastInput &, const LogicalType &source, const LogicalType &target) {
	TsqlBinaryInfo info;
	TryGetTsqlBinary(target, info);
	cast_function_t function;
	TsqlTextInfo text;
	switch (source.id()) {
	case LogicalTypeId::BLOB:
		function = BinaryCast<string_t, TextBytes, false>;
		break;
	case LogicalTypeId::VARCHAR:
		function = TryGetTsqlText(source, text) && text.unicode ? BinaryCast<string_t, UnicodeBytes, false>
		                                                        : BinaryCast<string_t, TextBytes, false>;
		break;
	case LogicalTypeId::BOOLEAN:
		function = BinaryCast<bool, BitBytes, true>;
		break;
	case LogicalTypeId::UTINYINT:
		function = BinaryCast<uint8_t, NumberBytes<uint8_t>, true>;
		break;
	case LogicalTypeId::SMALLINT:
		function = BinaryCast<int16_t, NumberBytes<int16_t>, true>;
		break;
	case LogicalTypeId::INTEGER:
		function = BinaryCast<int32_t, NumberBytes<int32_t>, true>;
		break;
	case LogicalTypeId::BIGINT:
		function = BinaryCast<int64_t, NumberBytes<int64_t>, true>;
		break;
	case LogicalTypeId::UUID:
		function = BinaryCast<hugeint_t, GuidBytes, false>;
		break;
	default:
		throw InternalException("tsql: no cast of %s to %s", source.ToString(), target.ToString());
	}
	return BoundCastInfo(function, make_uniq<BinaryCastData>(info));
}

//===--------------------------------------------------------------------===//
// The common type
//===--------------------------------------------------------------------===//

bool MatchesBinary(const LogicalType &left, const LogicalType &right) {
	TsqlBinaryInfo info;
	return TryGetTsqlBinary(left, info) || TryGetTsqlBinary(right, info);
}

//! The longer of two lengths, or BLOB with anything else
bool CombineBinary(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                   LogicalType &result) {
	TsqlBinaryInfo left_info;
	TsqlBinaryInfo right_info;
	const bool left_is = TryGetTsqlBinary(left, left_info);
	const bool right_is = TryGetTsqlBinary(right, right_info);
	if (left.id() == LogicalTypeId::SQLNULL || right.id() == LogicalTypeId::SQLNULL) {
		result = left_is ? left : right;
		return true;
	}
	if (left_is && right_is) {
		TsqlBinaryInfo info;
		const bool is_max = left_info.length == 0 || right_info.length == 0;
		info.length = is_max ? 0 : MaxValue(left_info.length, right_info.length);
		info.fixed = left_info.fixed && right_info.fixed && left_info.length == right_info.length;
		result = TsqlBinary(info);
		return true;
	}
	return resolver.Operation(left_is ? LogicalType(LogicalType::BLOB) : left,
	                          right_is ? LogicalType(LogicalType::BLOB) : right, result);
}

} // namespace

LogicalType TsqlBinary(const TsqlBinaryInfo &binary) {
	auto info = make_uniq<ExtensionTypeInfo>();
	info->modifiers.emplace_back(binary.length == 0 ? Value("max") : Value::INTEGER(binary.length));
	return BinaryBase(binary.fixed).WithExtensionInfo(std::move(info));
}

bool TryGetTsqlBinary(const LogicalType &type, TsqlBinaryInfo &result) {
	if (type.id() != LogicalTypeId::BLOB || !type.HasAlias()) {
		return false;
	}
	auto name = type.GetAlias();
	if (name != VARBINARY_NAME && name != BINARY_NAME) {
		return false;
	}
	result = TsqlBinaryInfo();
	result.fixed = name == BINARY_NAME;
	if (type.HasExtensionInfo()) {
		auto &modifiers = type.GetExtensionInfo()->modifiers;
		if (!modifiers.empty() && modifiers[0].value.type().IsIntegral() && !modifiers[0].value.IsNull()) {
			result.length = modifiers[0].value.GetValue<int32_t>();
		}
	}
	return true;
}

void RegisterTsqlBinary(ExtensionLoader &loader) {
	auto varbinary = BinaryBase(false);
	auto binary = BinaryBase(true);
	loader.RegisterType(VARBINARY_NAME, varbinary, BindVarbinary);
	loader.RegisterType(BINARY_NAME, binary, BindFixedBinary);
	for (auto &type : {varbinary, binary}) {
		loader.RegisterCastFunction(type, LogicalType::BLOB, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
		loader.RegisterCastFunction(LogicalType::BLOB, type, BindBinaryCast, 0);
		for (auto &source : {varbinary, binary}) {
			loader.RegisterCastFunction(source, type, BindBinaryCast, 0);
		}
		for (auto &source : TsqlTextTypes()) {
			loader.RegisterCastFunction(source, type, BindBinaryCast);
		}
		for (auto &source : {LogicalType::BOOLEAN, LogicalType::UTINYINT, LogicalType::SMALLINT, LogicalType::INTEGER,
		                     LogicalType::BIGINT, LogicalType::UUID}) {
			loader.RegisterCastFunction(source, type, BindBinaryCast);
		}
	}
	loader.RegisterCombineTypesRule({MatchesBinary, CombineBinary});
}

} // namespace tsql
} // namespace duckdb
