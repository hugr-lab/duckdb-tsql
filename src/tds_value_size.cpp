#include "tds_value_size.hpp"

#include "duckdb/common/types/string_type.hpp"

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! The longest text of a value of a fixed size: an INTERVAL's 68 characters, and quotes
constexpr idx_t LONGEST_FIXED = 72;
//! What stands around an element of a list, and around the name of a STRUCT's field: ", " and "'': , "
constexpr idx_t AROUND_ELEMENT = 2;
//! NULL, or two quotes or brackets
constexpr idx_t AROUND_VALUE = 4;
constexpr idx_t AROUND_NAME = 6;
//! A quote or a backslash within a nested text is written as two characters
constexpr idx_t ESCAPED = 2;
//! \x00
constexpr idx_t BLOB_BYTE = 4;
//! A number of 8 bytes in a geometry has up to 25 digits
constexpr idx_t GEOMETRY_BYTE = 4;
constexpr idx_t BIT_BYTE = 8;

string_t StringAt(const UnifiedVectorFormat &values, idx_t index) {
	return UnifiedVectorFormat::GetData<string_t>(values)[index];
}

} // namespace

TdsValueSize TdsValueSize::OfCopy(const LogicalType &type) {
	TdsValueSize result;
	result.type = type.InternalType();
	switch (result.type) {
	case PhysicalType::VARCHAR:
		result.fixed = sizeof(string_t);
		result.per_byte = 1;
		result.within = string_t::INLINE_LENGTH;
		result.varies = true;
		break;
	case PhysicalType::LIST:
		result.fixed = sizeof(list_entry_t);
		result.children.push_back(OfCopy(ListType::GetChildType(type)));
		result.varies = true;
		break;
	case PhysicalType::ARRAY:
		result.array_size = ArrayType::GetSize(type);
		result.children.push_back(OfCopy(ArrayType::GetChildType(type)));
		result.fixed = result.array_size * result.children[0].fixed;
		result.varies = result.children[0].varies;
		break;
	case PhysicalType::STRUCT:
		for (auto &child : StructType::GetChildTypes(type)) {
			result.children.push_back(OfCopy(child.second));
			result.fixed += result.children.back().fixed;
			result.varies = result.varies || result.children.back().varies;
		}
		break;
	default:
		result.fixed = GetTypeIdSize(result.type);
		break;
	}
	return result;
}

TdsValueSize TdsValueSize::OfText(const LogicalType &type) {
	TdsValueSize result;
	result.type = type.InternalType();
	if (type.id() == LogicalTypeId::VARIANT) {
		result.varies = true;
		result.fixed = AROUND_VALUE;
		result.variant_text = true;
		return result;
	}
	if (type.id() == LogicalTypeId::ENUM) {
		auto &labels = EnumType::GetValuesInsertOrder(type);
		VectorIterator<string_t> values(labels);
		for (idx_t i = 0; i < EnumType::GetSize(type); i++) {
			result.fixed = MaxValue<idx_t>(result.fixed, values[i].GetValue().GetSize());
		}
		result.fixed = result.fixed * ESCAPED + AROUND_VALUE;
		return result;
	}
	switch (result.type) {
	case PhysicalType::VARCHAR:
		result.varies = true;
		result.fixed = AROUND_VALUE;
		result.per_byte = type.id() == LogicalTypeId::VARCHAR    ? ESCAPED
		                  : type.id() == LogicalTypeId::GEOMETRY ? GEOMETRY_BYTE
		                  : type.id() == LogicalTypeId::BIT      ? BIT_BYTE
		                                                         : BLOB_BYTE;
		break;
	case PhysicalType::LIST:
		result.children.push_back(OfText(ListType::GetChildType(type)));
		result.children[0].fixed += AROUND_ELEMENT;
		result.fixed = AROUND_VALUE;
		result.varies = true;
		break;
	case PhysicalType::ARRAY:
		result.array_size = ArrayType::GetSize(type);
		result.children.push_back(OfText(ArrayType::GetChildType(type)));
		result.fixed = AROUND_VALUE + result.array_size * (result.children[0].fixed + AROUND_ELEMENT);
		result.varies = result.children[0].varies;
		break;
	case PhysicalType::STRUCT:
		result.fixed = AROUND_VALUE;
		for (auto &child : StructType::GetChildTypes(type)) {
			result.children.push_back(OfText(child.second));
			result.fixed += child.first.GetIdentifierName().size() * ESCAPED + AROUND_NAME;
			result.fixed += result.children.back().fixed;
			result.varies = result.varies || result.children.back().varies;
		}
		break;
	default:
		// a sign, a point and an exponent, and three digits for a byte, which has 2.4 of them
		result.fixed = type.IsNumeric() ? GetTypeIdSize(result.type) * 3 + 4 : LONGEST_FIXED;
		break;
	}
	return result;
}

idx_t TdsValueSize::Elements(const RecursiveUnifiedVectorFormat &elements, idx_t from, idx_t count) const {
	auto bytes = count * fixed;
	if (varies) {
		for (idx_t i = 0; i < count; i++) {
			bytes += Varying(elements, from + i);
		}
	}
	return bytes;
}

idx_t TdsValueSize::VariantText(const RecursiveUnifiedVectorFormat &values, idx_t row) {
	auto entry = [&](const UnifiedVectorFormat &list) {
		return UnifiedVectorFormat::GetData<list_entry_t>(list)[list.sel->get_index(row)];
	};
	auto &data = UnifiedVariantVector::GetData(values);
	auto bytes = StringAt(data, data.sel->get_index(row)).GetSize() * ESCAPED;
	bytes += entry(UnifiedVariantVector::GetValues(values)).length * LONGEST_FIXED;
	// the names of an object's fields are kept once
	const auto children = entry(UnifiedVariantVector::GetChildren(values));
	const auto keys = entry(UnifiedVariantVector::GetKeys(values));
	auto &key_of_child = UnifiedVariantVector::GetChildrenKeysIndex(values);
	auto &names = UnifiedVariantVector::GetKeysEntry(values);
	for (idx_t i = 0; i < children.length; i++) {
		bytes += AROUND_NAME;
		const auto child = key_of_child.sel->get_index(children.offset + i);
		if (key_of_child.validity.RowIsValid(child)) {
			const auto key = UnifiedVectorFormat::GetData<uint32_t>(key_of_child)[child];
			bytes += StringAt(names, names.sel->get_index(keys.offset + key)).GetSize() * ESCAPED;
		}
	}
	return bytes;
}

idx_t TdsValueSize::Varying(const RecursiveUnifiedVectorFormat &values, idx_t row) const {
	const auto index = values.unified.sel->get_index(row);
	if (!values.unified.validity.RowIsValid(index)) {
		return 0;
	}
	if (variant_text) {
		return VariantText(values, index);
	}
	switch (type) {
	case PhysicalType::VARCHAR: {
		const auto size = StringAt(values.unified, index).GetSize();
		return size > within ? size * per_byte : 0;
	}
	case PhysicalType::LIST: {
		const auto entry = UnifiedVectorFormat::GetData<list_entry_t>(values.unified)[index];
		return children[0].Elements(values.children[0], entry.offset, entry.length);
	}
	case PhysicalType::ARRAY:
		// their fixed part is in that of the array
		return children[0].Elements(values.children[0], index * array_size, array_size) -
		       array_size * children[0].fixed;
	case PhysicalType::STRUCT: {
		idx_t bytes = 0;
		for (idx_t i = 0; i < children.size(); i++) {
			if (children[i].varies) {
				bytes += children[i].Varying(values.children[i], index);
			}
		}
		return bytes;
	}
	default:
		return 0;
	}
}

template <class F>
void TdsValueSize::ForEach(const Vector &values, idx_t count, F &&add) const {
	if (type == PhysicalType::VARCHAR) {
		UnifiedVectorFormat format;
		values.ToUnifiedFormat(format);
		auto strings = UnifiedVectorFormat::GetData<string_t>(format);
		auto bytes_of = [&](idx_t index) {
			const idx_t size = strings[index].GetSize();
			return size > within ? size * per_byte : 0;
		};
		if (!format.validity.CanHaveNull()) {
			for (idx_t row = 0; row < count; row++) {
				add(row, bytes_of(format.sel->get_index(row)));
			}
			return;
		}
		for (idx_t row = 0; row < count; row++) {
			const auto index = format.sel->get_index(row);
			add(row, format.validity.RowIsValid(index) ? bytes_of(index) : 0);
		}
		return;
	}
	if (type == PhysicalType::LIST && !children[0].varies) {
		UnifiedVectorFormat format;
		values.ToUnifiedFormat(format);
		auto entries = UnifiedVectorFormat::GetData<list_entry_t>(format);
		for (idx_t row = 0; row < count; row++) {
			const auto index = format.sel->get_index(row);
			add(row, format.validity.RowIsValid(index) ? entries[index].length * children[0].fixed : 0);
		}
		return;
	}
	RecursiveUnifiedVectorFormat format;
	Vector::RecursiveToUnifiedFormat(values, format);
	optional_idx last;
	idx_t bytes = 0;
	for (idx_t row = 0; row < count; row++) {
		// one long list that a join repeats is counted once
		const auto index = format.unified.sel->get_index(row);
		if (!last.IsValid() || last.GetIndex() != index) {
			bytes = Varying(format, row);
			last = index;
		}
		add(row, bytes);
	}
}

idx_t TdsValueSize::Sum(const Vector &values, idx_t count) const {
	auto bytes = count * fixed;
	if (varies) {
		ForEach(values, count, [&](idx_t, idx_t size) { bytes += size; });
	}
	return bytes;
}

void TdsValueSize::AddTo(vector<idx_t> &rows, const Vector &values) const {
	for (auto &row : rows) {
		row += fixed;
	}
	if (varies) {
		ForEach(values, rows.size(), [&](idx_t row, idx_t size) { rows[row] += size; });
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
