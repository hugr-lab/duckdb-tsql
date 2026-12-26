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

bool IsMssqlVarchar(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR && type.HasAlias() && type.GetAlias() == VARCHAR_NAME;
}

//===--------------------------------------------------------------------===//
// Casts to MSSQL_VARCHAR(n), TSQL_VARCHAR(n) and TSQL_NVARCHAR(n)
//===--------------------------------------------------------------------===//

//! What CAST(x AS varchar(n)) does with a value longer than n
enum class Overflow : uint8_t {
	CUT,  // text, dates and times
	STAR, // tinyint, smallint, int: the value becomes '*'
	FAIL  // the other types
};

struct VarcharCastData : public BoundCastData {
	VarcharCastData(BoundCastInfo to_text_p, idx_t length_p, bool unicode_p, bool fixed_p, Overflow overflow_p)
	    : to_text(std::move(to_text_p)), length(length_p), unicode(unicode_p), fixed(fixed_p), overflow(overflow_p) {
	}

	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<VarcharCastData>(to_text.Copy(), length, unicode, fixed, overflow);
	}

	BoundCastInfo to_text;
	idx_t length;
	//! The length counts UTF-16 units, 2 bytes each, and not bytes of UTF-8
	bool unicode;
	//! Blanks to the length
	bool fixed;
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

//! The bytes of the longest prefix of whole characters that `length` has room for
idx_t PrefixLength(const string_t &text, idx_t length, bool unicode) {
	const auto size = text.GetSize();
	if (size <= length) {
		return size; // a byte of UTF-8 is never more than one unit
	}
	auto data = text.GetData();
	if (!unicode) {
		while (length > 0 && (static_cast<uint8_t>(data[length]) & 0xC0) == 0x80) {
			length--;
		}
		return length;
	}
	idx_t units = 0;
	for (idx_t i = 0; i < size; i++) {
		auto byte = static_cast<uint8_t>(data[i]);
		if ((byte & 0xC0) == 0x80) {
			continue;
		}
		units += byte >= 0xF0 ? 2 : 1; // a surrogate pair
		if (units > length) {
			return i;
		}
	}
	return size;
}

//! What is missing to `length`, in blanks
idx_t Missing(const string_t &text, idx_t length, bool unicode) {
	idx_t size = text.GetSize();
	if (unicode) {
		size = 0;
		for (idx_t i = 0; i < text.GetSize(); i++) {
			auto byte = static_cast<uint8_t>(text.GetData()[i]);
			size += (byte & 0xC0) == 0x80 ? 0 : byte >= 0xF0 ? 2 : 1;
		}
	}
	return size < length ? length - size : 0;
}

bool VarcharCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &data = parameters.cast_data->Cast<VarcharCastData>();
	Vector text(LogicalType::VARCHAR, count);
	CastParameters inner(parameters, data.to_text.GetCastData(),
	                     parameters.local_state->Cast<VarcharCastState>().to_text.get());
	bool success = data.to_text.Cast(source, text, count, inner);

	auto values = text.Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	auto write = [&](const string_t &value) {
		const auto missing = data.fixed ? Missing(value, data.length, data.unicode) : 0;
		if (missing == 0) {
			writer.WriteValue(value);
		} else {
			writer.WriteValue(string_t(value.GetString() + string(missing, ' ')));
		}
	};
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto value = entry.GetValue();
		const auto prefix = PrefixLength(value, data.length, data.unicode);
		if (prefix == value.GetSize()) {
			write(value);
		} else if (data.overflow == Overflow::CUT) {
			write(string_t(value.GetData(), UnsafeNumericCast<uint32_t>(prefix)));
		} else if (data.overflow == Overflow::STAR) {
			write(string_t("*", 1));
		} else {
			HandleCastError::AssignError(StringUtil::Format("The value '%s' does not fit %s(%d)", value.GetString(),
			                                                data.unicode ? "nvarchar" : "varchar", data.length),
			                             parameters);
			writer.WriteNull();
			success = false;
		}
	}
	return success;
}

BoundCastInfo BindVarcharCast(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	TsqlTextInfo info;
	TryGetTsqlText(target, info);
	auto length =
	    info.unicode && info.length > 0 ? optional_idx(NumericCast<idx_t>(info.length)) : TsqlVarcharLength(target);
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
		overflow = info.unicode ? Overflow::FAIL : Overflow::STAR;
		break;
	case LogicalTypeId::VARCHAR:
		overflow = source == TsqlWholeText() ? Overflow::FAIL : Overflow::CUT;
		break;
	case LogicalTypeId::VARIANT:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
		overflow = Overflow::CUT;
		break;
	default:
		overflow = Overflow::FAIL;
		break;
	}
	return BoundCastInfo(
	    VarcharCast,
	    make_uniq<VarcharCastData>(std::move(to_text), length.GetIndex(), info.unicode, info.fixed, overflow),
	    InitVarcharCast);
}

//===--------------------------------------------------------------------===//
// The common type: UNION, CASE, COALESCE, comparisons
//===--------------------------------------------------------------------===//

bool MatchesVarchar(const LogicalType &left, const LogicalType &right) {
	return IsMssqlVarchar(left) || IsMssqlVarchar(right);
}

//! The longer of two lengths. Without this rule DuckDB takes one of the two types, and the cast to it loses text
bool CombineVarchar(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                    LogicalType &result) {
	if (left.id() == LogicalTypeId::SQLNULL || right.id() == LogicalTypeId::SQLNULL) {
		result = IsMssqlVarchar(left) ? left : right;
		return true;
	}
	auto left_length = TsqlVarcharLength(left);
	auto right_length = TsqlVarcharLength(right);
	if (left_length.IsValid() && right_length.IsValid()) {
		result = left_length.GetIndex() >= right_length.GetIndex() ? left : right;
		return true;
	}
	// anything else behaves as the text it is
	return resolver.Operation(IsMssqlVarchar(left) ? LogicalType(LogicalType::VARCHAR) : left,
	                          IsMssqlVarchar(right) ? LogicalType(LogicalType::VARCHAR) : right, result);
}

//===--------------------------------------------------------------------===//
// TSQL_VARCHAR(n [, 'not null']) and TSQL_NVARCHAR(n [, 'not null']): text of a stated length, sent as it says
//===--------------------------------------------------------------------===//

// not MSSQL_...: those are mssql-extension's, may hold another code page, and two extensions cannot register one name
constexpr const char *TSQL_VARCHAR_NAME = "TSQL_VARCHAR";
constexpr const char *TSQL_NVARCHAR_NAME = "TSQL_NVARCHAR";
constexpr const char *TSQL_CHAR_NAME = "TSQL_CHAR";
constexpr const char *TSQL_NCHAR_NAME = "TSQL_NCHAR";
constexpr const char *NOT_NULL = "not null";
constexpr int32_t MAX_NVARCHAR_LENGTH = 4000;

const char *TextName(bool unicode, bool fixed) {
	if (fixed) {
		return unicode ? TSQL_NCHAR_NAME : TSQL_CHAR_NAME;
	}
	return unicode ? TSQL_NVARCHAR_NAME : TSQL_VARCHAR_NAME;
}

LogicalType TextBase(bool unicode, bool fixed = false) {
	return LogicalType(LogicalTypeId::VARCHAR).WithAlias(TextName(unicode, fixed));
}

LogicalType BindText(BindLogicalTypeInput &input, bool unicode, bool fixed = false) {
	auto name = TextName(unicode, fixed);
	auto &modifiers = input.modifiers;
	if (modifiers.empty() || modifiers.size() > 2 || modifiers[0].GetValue().IsNull()) {
		throw BinderException("%s takes a length and 'not null': %s(n), %s('max'), %s(n, 'not null')", name, name, name,
		                      name);
	}
	if (modifiers.size() == 2 && !StringUtil::CIEquals(modifiers[1].GetValue().ToString(), NOT_NULL)) {
		throw BinderException("%s: the second modifier can only be 'not null'", name);
	}
	TsqlTextInfo info;
	info.unicode = unicode;
	info.fixed = fixed;
	info.not_null = modifiers.size() == 2;
	auto &length = modifiers[0].GetValue();
	if (!fixed && length.type().id() == LogicalTypeId::VARCHAR && StringUtil::CIEquals(length.ToString(), "max")) {
		return TsqlText(info);
	}
	if (!length.type().IsIntegral()) {
		throw BinderException("%s(n): n must be an integer or 'max'", name);
	}
	auto n = length.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
	auto longest = unicode ? MAX_NVARCHAR_LENGTH : MAX_VARCHAR_LENGTH;
	if (n < 1 || n > longest) {
		throw BinderException("%s(n): n must be between 1 and %d, or 'max'", name, longest);
	}
	info.length = UnsafeNumericCast<int32_t>(n);
	return TsqlText(info);
}

LogicalType BindTsqlVarchar(BindLogicalTypeInput &input) {
	return BindText(input, false);
}

LogicalType BindTsqlNvarchar(BindLogicalTypeInput &input) {
	return BindText(input, true);
}

LogicalType BindTsqlChar(BindLogicalTypeInput &input) {
	return BindText(input, false, true);
}

LogicalType BindTsqlNchar(BindLogicalTypeInput &input) {
	return BindText(input, true, true);
}

bool MatchesText(const LogicalType &left, const LogicalType &right) {
	TsqlTextInfo info;
	return TryGetTsqlText(left, info) || TryGetTsqlText(right, info);
}

//! The longer of two lengths, nvarchar if one of them is, or VARCHAR with anything else. NULL may come from either side
bool CombineText(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                 LogicalType &result) {
	TsqlTextInfo left_info;
	TsqlTextInfo right_info;
	const bool left_is = TryGetTsqlText(left, left_info);
	const bool right_is = TryGetTsqlText(right, right_info);
	if (left.id() == LogicalTypeId::SQLNULL || right.id() == LogicalTypeId::SQLNULL) {
		auto info = left_is ? left_info : right_info;
		info.not_null = false;
		result = TsqlText(info);
		return true;
	}
	if (left_is && right_is) {
		TsqlTextInfo info;
		info.unicode = left_info.unicode || right_info.unicode;
		info.not_null = left_info.not_null && right_info.not_null;
		// n bytes of UTF-8 are at most n units
		const bool is_max = left_info.length == 0 || right_info.length == 0;
		info.length = is_max ? 0 : MaxValue(left_info.length, right_info.length);
		if (info.unicode && info.length > MAX_NVARCHAR_LENGTH) {
			info.length = 0;
		}
		result = TsqlText(info);
		return true;
	}
	return resolver.Operation(left_is ? LogicalType(LogicalType::VARCHAR) : left,
	                          right_is ? LogicalType(LogicalType::VARCHAR) : right, result);
}

//! bit is 1 and 0 as text, where DuckDB's boolean is true and false
bool BitToText(Vector &source, Vector &result, idx_t count, CastParameters &) {
	auto values = source.Values<bool>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (entry.IsValid()) {
			writer.WriteValue(string_t(entry.GetValue() ? "1" : "0", 1));
		} else {
			writer.WriteNull();
		}
	}
	return true;
}

//! The casts to a type that cuts, from everything that has a text
void RegisterCutting(ExtensionLoader &loader, const LogicalType &type) {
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
	TsqlTextInfo info;
	if (TryGetTsqlText(type, info)) {
		return info.unicode || info.length == 0 ? optional_idx() : optional_idx(NumericCast<idx_t>(info.length));
	}
	if (!IsMssqlVarchar(type) || !type.HasExtensionInfo()) {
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

LogicalType TsqlText(const TsqlTextInfo &text) {
	auto info = make_uniq<ExtensionTypeInfo>();
	info->modifiers.emplace_back(text.length == 0 ? Value("max") : Value::INTEGER(text.length));
	if (text.not_null) {
		info->modifiers.emplace_back(Value(NOT_NULL));
	}
	return TextBase(text.unicode, text.fixed).WithExtensionInfo(std::move(info));
}

idx_t TsqlTextPrefix(const string &value, const TsqlTextInfo &text) {
	return text.length == 0 ? value.size()
	                        : PrefixLength(string_t(value), NumericCast<idx_t>(text.length), text.unicode);
}

LogicalType TsqlNvarchar(int32_t length) {
	TsqlTextInfo info;
	info.unicode = true;
	info.length = length;
	return TsqlText(info);
}

bool TryGetTsqlText(const LogicalType &type, TsqlTextInfo &result) {
	if (type.id() != LogicalTypeId::VARCHAR || !type.HasAlias()) {
		return false;
	}
	auto name = type.GetAlias();
	const bool fixed = name == TSQL_CHAR_NAME || name == TSQL_NCHAR_NAME;
	if (!fixed && name != TSQL_VARCHAR_NAME && name != TSQL_NVARCHAR_NAME) {
		return false;
	}
	result = TsqlTextInfo();
	result.fixed = fixed;
	result.unicode = name == TSQL_NVARCHAR_NAME || name == TSQL_NCHAR_NAME;
	if (type.HasExtensionInfo()) {
		auto &modifiers = type.GetExtensionInfo()->modifiers;
		if (!modifiers.empty() && modifiers[0].value.type().IsIntegral() && !modifiers[0].value.IsNull()) {
			result.length = modifiers[0].value.GetValue<int32_t>();
		}
		result.not_null = modifiers.size() > 1;
	}
	return true;
}

vector<LogicalType> TsqlTextTypes() {
	return {LogicalType::VARCHAR,  TextBase(false),      TextBase(true),
	        TextBase(false, true), TextBase(true, true), VarcharBase()};
}

void RegisterTsqlText(ExtensionLoader &loader) {
	auto varchar = TextBase(false);
	auto nvarchar = TextBase(true);
	auto fixed = TextBase(false, true);
	auto fixed_unicode = TextBase(true, true);
	loader.RegisterType(TSQL_VARCHAR_NAME, varchar, BindTsqlVarchar);
	loader.RegisterType(TSQL_NVARCHAR_NAME, nvarchar, BindTsqlNvarchar);
	loader.RegisterType(TSQL_CHAR_NAME, fixed, BindTsqlChar);
	loader.RegisterType(TSQL_NCHAR_NAME, fixed_unicode, BindTsqlNchar);
	for (auto &type : {varchar, nvarchar, fixed, fixed_unicode}) {
		RegisterCutting(loader, type);
		loader.RegisterCastFunction(LogicalType::BOOLEAN, type, BoundCastInfo(BitToText));
		// what has no cast of its own must not be longer than the type says either. DuckDB looks a nested type up by
		// its own kind of ANY, and JSON is a VARCHAR with a name
		const LogicalType any(LogicalType::ANY);
		for (auto &source : {any, LogicalType::LIST(any), LogicalType::ARRAY(any, optional_idx()),
		                     LogicalType::STRUCT({{"any", any}}), LogicalType::TUPLE({any}), LogicalType::MAP(any, any),
		                     LogicalType::UNION({{"any", any}}), LogicalType(LogicalTypeId::ENUM)}) {
			loader.RegisterCastFunction(source, type, BindVarcharCast);
		}
		loader.RegisterCastFunction(LogicalType::JSON(), type, BindVarcharCast, 0);
		loader.RegisterCastFunction(TsqlWholeText(), type, BindVarcharCast, 0);
		loader.RegisterCastFunction(LogicalType::VARIANT(), type, BindVarcharCast);
		loader.RegisterCastFunction(TsqlSqlVariant(), type, BindVarcharCast);
	}
	loader.RegisterCastFunction(TsqlWholeText(), LogicalType::VARCHAR, BoundCastInfo(DefaultCasts::ReinterpretCast), 0);
	// between two types with names DuckDB would keep the text as it is
	auto mssql = VarcharBase();
	auto mssql_nvarchar = LogicalType(LogicalTypeId::VARCHAR).WithAlias("MSSQL_NVARCHAR");
	for (auto &source : {varchar, nvarchar, fixed, fixed_unicode, mssql, mssql_nvarchar}) {
		for (auto &target : {varchar, nvarchar, fixed, fixed_unicode, mssql}) {
			if (source != target) {
				loader.RegisterCastFunction(source, target, BindVarcharCast, 0);
			}
		}
	}
	loader.RegisterCombineTypesRule({MatchesText, CombineText});
}

LogicalType TsqlWholeText() {
	return LogicalType(LogicalTypeId::VARCHAR).WithAlias("TSQL_WHOLE_TEXT");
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

	RegisterCutting(loader, type);
	loader.RegisterCombineTypesRule({MatchesVarchar, CombineVarchar});

	RegisterLength(loader);
}

} // namespace tsql
} // namespace duckdb
