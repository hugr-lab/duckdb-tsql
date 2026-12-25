#include "tsql_types.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/combine_types_rule.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/type_constructor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"

namespace duckdb {
namespace tsql {

namespace {

//===--------------------------------------------------------------------===//
// MSSQL_VARCHAR(n): a VARCHAR that keeps n, the bytes of UTF-8 a T-SQL varchar(n) holds
//===--------------------------------------------------------------------===//

// The name and the modifier are mssql-extension's (codec/target_string_type): the two extensions read each other's
// types
constexpr const char *VARCHAR_NAME = "MSSQL_VARCHAR";
constexpr int32_t MAX_VARCHAR_LENGTH = 8000;

LogicalType VarcharBase() {
	return LogicalType(LogicalTypeId::VARCHAR).WithAlias(VARCHAR_NAME);
}

LogicalType BindVarchar(BindLogicalTypeInput &input) {
	if (input.modifiers.size() != 1 || input.modifiers[0].GetValue().IsNull()) {
		throw BinderException("%s takes one length: %s(n) or %s('MAX')", VARCHAR_NAME, VARCHAR_NAME, VARCHAR_NAME);
	}
	auto length = input.modifiers[0].GetValue();
	auto info = make_uniq<ExtensionTypeInfo>();
	if (length.type().id() == LogicalTypeId::VARCHAR && StringUtil::CIEquals(length.ToString(), "max")) {
		info->modifiers.emplace_back(Value("MAX"));
		return VarcharBase().WithExtensionInfo(std::move(info));
	}
	if (!length.type().IsIntegral()) {
		throw BinderException("%s(n): n must be an integer or 'MAX'", VARCHAR_NAME);
	}
	auto n = length.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
	if (n < 1 || n > MAX_VARCHAR_LENGTH) {
		throw BinderException("%s(n): n must be between 1 and %d, or 'MAX'", VARCHAR_NAME, MAX_VARCHAR_LENGTH);
	}
	info->modifiers.emplace_back(Value::INTEGER(UnsafeNumericCast<int32_t>(n)));
	return VarcharBase().WithExtensionInfo(std::move(info));
}

bool IsTsqlVarchar(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR && type.HasAlias() && type.GetAlias() == VARCHAR_NAME;
}

//===--------------------------------------------------------------------===//
// Casts to MSSQL_VARCHAR(n)
//===--------------------------------------------------------------------===//

//! What CAST(x AS varchar(n)) does with a value longer than n
enum class Overflow : uint8_t {
	CUT,  // text, dates and times
	STAR, // tinyint, smallint, int: the value becomes '*'
	FAIL  // the other types
};

struct VarcharCastData : public BoundCastData {
	VarcharCastData(BoundCastInfo to_text_p, idx_t length_p, Overflow overflow_p)
	    : to_text(std::move(to_text_p)), length(length_p), overflow(overflow_p) {
	}

	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<VarcharCastData>(to_text.Copy(), length, overflow);
	}

	BoundCastInfo to_text;
	idx_t length;
	Overflow overflow;
};

struct VarcharCastState : public FunctionLocalState {
	unique_ptr<FunctionLocalState> to_text;
};

unique_ptr<FunctionLocalState> InitVarcharCast(CastLocalStateParameters &parameters) {
	auto &data = parameters.cast_data->Cast<VarcharCastData>();
	auto result = make_uniq<VarcharCastState>();
	if (data.to_text.HasInitLocalState()) {
		CastLocalStateParameters inner(parameters, data.to_text.GetCastData());
		result->to_text = data.to_text.InitLocalState(inner);
	}
	return std::move(result);
}

//! The longest prefix of whole characters within `length` bytes
idx_t PrefixLength(const string_t &text, idx_t length) {
	auto data = text.GetData();
	while (length > 0 && (static_cast<uint8_t>(data[length]) & 0xC0) == 0x80) {
		length--;
	}
	return length;
}

bool VarcharCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &data = parameters.cast_data->Cast<VarcharCastData>();
	Vector text(LogicalType::VARCHAR, count);
	CastParameters inner(parameters, data.to_text.GetCastData(),
	                     parameters.local_state->Cast<VarcharCastState>().to_text.get());
	bool success = data.to_text.Cast(source, text, count, inner);

	auto values = text.Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto value = entry.GetValue();
		if (value.GetSize() <= data.length) {
			writer.WriteValue(value);
		} else if (data.overflow == Overflow::CUT) {
			writer.WriteValue(string_t(value.GetData(), UnsafeNumericCast<uint32_t>(PrefixLength(value, data.length))));
		} else if (data.overflow == Overflow::STAR) {
			writer.WriteValue(string_t("*", 1));
		} else {
			HandleCastError::AssignError(
			    StringUtil::Format("The value '%s' does not fit varchar(%d)", value.GetString(), data.length),
			    parameters);
			writer.WriteNull();
			success = false;
		}
	}
	return success;
}

BoundCastInfo BindVarcharCast(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	auto length = TsqlVarcharLength(target);
	auto to_text = input.GetCastFunction(source.id() == LogicalTypeId::VARCHAR ? LogicalType::VARCHAR : source,
	                                     LogicalType::VARCHAR);
	if (!length.IsValid()) {
		return to_text;
	}
	Overflow overflow;
	switch (source.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::INTEGER:
		overflow = Overflow::STAR;
		break;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		overflow = Overflow::CUT;
		break;
	default:
		overflow = Overflow::FAIL;
		break;
	}
	return BoundCastInfo(VarcharCast, make_uniq<VarcharCastData>(std::move(to_text), length.GetIndex(), overflow),
	                     InitVarcharCast);
}

//===--------------------------------------------------------------------===//
// The common type: UNION, CASE, COALESCE, comparisons
//===--------------------------------------------------------------------===//

bool MatchesVarchar(const LogicalType &left, const LogicalType &right) {
	return IsTsqlVarchar(left) || IsTsqlVarchar(right);
}

//! The longer of two lengths. Without this rule DuckDB takes one of the two types, and the cast to it loses text
bool CombineVarchar(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                    LogicalType &result) {
	if (left.id() == LogicalTypeId::SQLNULL || right.id() == LogicalTypeId::SQLNULL) {
		result = IsTsqlVarchar(left) ? left : right;
		return true;
	}
	auto left_length = TsqlVarcharLength(left);
	auto right_length = TsqlVarcharLength(right);
	if (left_length.IsValid() && right_length.IsValid()) {
		result = left_length.GetIndex() >= right_length.GetIndex() ? left : right;
		return true;
	}
	// anything else behaves as the text it is
	return resolver.Operation(IsTsqlVarchar(left) ? LogicalType(LogicalType::VARCHAR) : left,
	                          IsTsqlVarchar(right) ? LogicalType(LogicalType::VARCHAR) : right, result);
}

//===--------------------------------------------------------------------===//
// TSQL_NVARCHAR(n [, 'not null']): a VARCHAR that says how the door sends it
//===--------------------------------------------------------------------===//

// not MSSQL_NVARCHAR: that one is mssql-extension's, and two extensions cannot register one name
constexpr const char *NVARCHAR_NAME = "TSQL_NVARCHAR";
constexpr const char *NOT_NULL = "not null";
constexpr int32_t MAX_NVARCHAR_LENGTH = 4000;

LogicalType NvarcharBase() {
	return LogicalType(LogicalTypeId::VARCHAR).WithAlias(NVARCHAR_NAME);
}

bool IsTsqlNvarchar(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR && type.HasAlias() && type.GetAlias() == NVARCHAR_NAME;
}

LogicalType BindNvarchar(BindLogicalTypeInput &input) {
	auto &modifiers = input.modifiers;
	if (modifiers.empty() || modifiers.size() > 2 || modifiers[0].GetValue().IsNull()) {
		throw BinderException("%s takes a length and 'not null': %s(n), %s('max'), %s(n, 'not null')", NVARCHAR_NAME,
		                      NVARCHAR_NAME, NVARCHAR_NAME, NVARCHAR_NAME);
	}
	if (modifiers.size() == 2 && !StringUtil::CIEquals(modifiers[1].GetValue().ToString(), NOT_NULL)) {
		throw BinderException("%s: the second modifier can only be 'not null'", NVARCHAR_NAME);
	}
	const bool not_null = modifiers.size() == 2;
	auto &length = modifiers[0].GetValue();
	if (length.type().id() == LogicalTypeId::VARCHAR && StringUtil::CIEquals(length.ToString(), "max")) {
		return TsqlNvarchar(0, not_null);
	}
	if (!length.type().IsIntegral()) {
		throw BinderException("%s(n): n must be an integer or 'max'", NVARCHAR_NAME);
	}
	auto n = length.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
	if (n < 1 || n > MAX_NVARCHAR_LENGTH) {
		throw BinderException("%s(n): n must be between 1 and %d, or 'max'", NVARCHAR_NAME, MAX_NVARCHAR_LENGTH);
	}
	return TsqlNvarchar(UnsafeNumericCast<int32_t>(n), not_null);
}

bool MatchesNvarchar(const LogicalType &left, const LogicalType &right) {
	return IsTsqlNvarchar(left) || IsTsqlNvarchar(right);
}

//! The longer of two lengths, or VARCHAR with anything else. NULL may come from either side
bool CombineNvarchar(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                     LogicalType &result) {
	TsqlNvarcharInfo left_info;
	TsqlNvarcharInfo right_info;
	const bool left_is = TryGetTsqlNvarchar(left, left_info);
	const bool right_is = TryGetTsqlNvarchar(right, right_info);
	if (left.id() == LogicalTypeId::SQLNULL || right.id() == LogicalTypeId::SQLNULL) {
		result = TsqlNvarchar(left_is ? left_info.length : right_info.length);
		return true;
	}
	if (left_is && right_is) {
		const bool is_max = left_info.length == 0 || right_info.length == 0;
		result = TsqlNvarchar(is_max ? 0 : MaxValue(left_info.length, right_info.length),
		                      left_info.not_null && right_info.not_null);
		return true;
	}
	return resolver.Operation(left_is ? LogicalType(LogicalType::VARCHAR) : left,
	                          right_is ? LogicalType(LogicalType::VARCHAR) : right, result);
}

//===--------------------------------------------------------------------===//
// tsql_length: DATALENGTH, the bytes of a value
//===--------------------------------------------------------------------===//

template <class T>
void TextLengthFunction(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, T>(args.data[0], result, args.size(),
	                                    [](string_t value) { return UnsafeNumericCast<T>(value.GetSize()); });
}

template <int32_t SIZE>
void FixedLengthFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto writer = FlatVector::Writer<int32_t>(result, args.size());
	auto validity = args.data[0].Validity();
	for (idx_t i = 0; i < args.size(); i++) {
		if (validity.IsValid(i)) {
			writer.WriteValue(SIZE);
		} else {
			writer.WriteNull();
		}
	}
}

//! int for varchar(n), bigint for varchar(max), as DATALENGTH
void ResolveTextLength(ResolveScalarFunctionTypesInput &input) {
	if (TsqlVarcharLength(input.GetArguments()[0]->GetReturnType()).IsValid()) {
		input.GetBoundFunction().SetReturnType(LogicalType::INTEGER);
		input.GetBoundFunction().SetFunctionCallback(TextLengthFunction<int32_t>);
	}
}

void RegisterLength(ExtensionLoader &loader) {
	ScalarFunctionSet length("tsql_length");
	ScalarFunction text({LogicalType::VARCHAR}, LogicalType::BIGINT, TextLengthFunction<int64_t>);
	text.SetResolveTypesCallback(ResolveTextLength);
	length.AddFunction(std::move(text));
	length.AddFunction(ScalarFunction({LogicalType::BLOB}, LogicalType::BIGINT, TextLengthFunction<int64_t>));
	auto fixed = [&](const LogicalType &type, scalar_function_t function) {
		length.AddFunction(ScalarFunction({type}, LogicalType::INTEGER, std::move(function)));
	};
	fixed(LogicalType::BOOLEAN, FixedLengthFunction<1>);
	fixed(LogicalType::UTINYINT, FixedLengthFunction<1>);
	fixed(LogicalType::SMALLINT, FixedLengthFunction<2>);
	fixed(LogicalType::INTEGER, FixedLengthFunction<4>);
	fixed(LogicalType::BIGINT, FixedLengthFunction<8>);
	fixed(LogicalType::FLOAT, FixedLengthFunction<4>);
	fixed(LogicalType::DOUBLE, FixedLengthFunction<8>);
	fixed(LogicalType::DATE, FixedLengthFunction<3>);
	fixed(LogicalType::UUID, FixedLengthFunction<16>);
	loader.RegisterFunction(std::move(length));
}

} // namespace

optional_idx TsqlVarcharLength(const LogicalType &type) {
	if (!IsTsqlVarchar(type) || !type.HasExtensionInfo()) {
		return optional_idx();
	}
	auto &modifiers = type.GetExtensionInfo()->modifiers;
	if (modifiers.size() != 1 || modifiers[0].value.IsNull()) {
		return optional_idx();
	}
	// mssql-extension keeps a collation in the modifier: '15,Latin1_General_100_BIN2_UTF8'
	auto text = modifiers[0].value.ToString();
	auto comma = text.find(',');
	if (comma != string::npos && !StringUtil::EndsWith(StringUtil::Upper(text), "_UTF8")) {
		// n counts bytes of another code page
		return optional_idx();
	}
	int32_t length;
	if (!TryCast::Operation<string_t, int32_t>(string_t(text.substr(0, comma)), length) || length < 1) {
		return optional_idx();
	}
	return optional_idx(NumericCast<idx_t>(length));
}

LogicalType TsqlNvarchar(int32_t length, bool not_null) {
	auto info = make_uniq<ExtensionTypeInfo>();
	info->modifiers.emplace_back(length == 0 ? Value("max") : Value::INTEGER(length));
	if (not_null) {
		info->modifiers.emplace_back(Value(NOT_NULL));
	}
	return NvarcharBase().WithExtensionInfo(std::move(info));
}

bool TryGetTsqlNvarchar(const LogicalType &type, TsqlNvarcharInfo &result) {
	if (!IsTsqlNvarchar(type)) {
		return false;
	}
	result = TsqlNvarcharInfo();
	if (type.HasExtensionInfo()) {
		auto &modifiers = type.GetExtensionInfo()->modifiers;
		if (!modifiers.empty() && modifiers[0].value.type().IsIntegral() && !modifiers[0].value.IsNull()) {
			result.length = modifiers[0].value.GetValue<int32_t>();
		}
		result.not_null = modifiers.size() > 1;
	}
	return true;
}

void RegisterTsqlNvarchar(ExtensionLoader &loader) {
	auto type = NvarcharBase();
	loader.RegisterType(NVARCHAR_NAME, type, BindNvarchar);
	loader.RegisterCastFunction(type, LogicalType::VARCHAR, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	loader.RegisterCastFunction(LogicalType::VARCHAR, type, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	loader.RegisterCastFunction(type, type, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	loader.RegisterCombineTypesRule({MatchesNvarchar, CombineNvarchar});
}

LogicalType TsqlSqlVariant() {
	return LogicalType::VARIANT().WithAlias(SQL_VARIANT_NAME);
}

void RegisterTsqlSqlVariant(ExtensionLoader &loader) {
	auto type = TsqlSqlVariant();
	loader.RegisterType(SQL_VARIANT_NAME, type);
	loader.RegisterCastFunction(type, LogicalType::VARIANT(), BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	loader.RegisterCastFunction(LogicalType::VARIANT(), type, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
}

bool IsTsqlSqlVariant(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARIANT && type.HasAlias() && type.GetAlias() == SQL_VARIANT_NAME;
}

void RegisterTsqlVarchar(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto type = VarcharBase();

	// mssql-extension registers the same type: whichever loads first owns it
	CreateTypeInfo info(VARCHAR_NAME, type, BindVarchar);
	info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	info.temporary = true;
	info.internal = true;
	Catalog::GetSystemCatalog(db).CreateType(CatalogTransaction::GetSystemTransaction(db), info);

	loader.RegisterCastFunction(type, LogicalType::VARCHAR, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	loader.RegisterCastFunction(LogicalType::VARCHAR, type, BindVarcharCast, 0);
	loader.RegisterCastFunction(type, type, BindVarcharCast, 0);
	for (auto &source :
	     {LogicalTypeId::TINYINT, LogicalTypeId::UTINYINT, LogicalTypeId::SMALLINT, LogicalTypeId::USMALLINT,
	      LogicalTypeId::INTEGER, LogicalTypeId::UINTEGER, LogicalTypeId::BIGINT, LogicalTypeId::UBIGINT,
	      LogicalTypeId::HUGEINT, LogicalTypeId::FLOAT, LogicalTypeId::DOUBLE, LogicalTypeId::DATE, LogicalTypeId::TIME,
	      LogicalTypeId::TIMESTAMP, LogicalTypeId::TIMESTAMP_TZ, LogicalTypeId::UUID, LogicalTypeId::DECIMAL}) {
		loader.RegisterCastFunction(LogicalType(source), type, BindVarcharCast);
	}
	loader.RegisterCombineTypesRule({MatchesVarchar, CombineVarchar});

	RegisterLength(loader);
}

} // namespace tsql
} // namespace duckdb
