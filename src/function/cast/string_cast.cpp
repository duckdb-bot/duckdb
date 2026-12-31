#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/map_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/pair.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/cast/bound_cast_data.hpp"
#include "duckdb/common/types/bignum.hpp"

namespace duckdb {

template <class T>
static bool StringEnumCastLoop(const VectorIterator<string_t> &source_data, VectorScatterWriter<T> &result_data,
                               const LogicalType &result_type, idx_t count, VectorTryCastData &vector_cast_data) {
	for (idx_t i = 0; i < count; i++) {
		auto source_entry = source_data[i];
		if (!source_entry.IsValid()) {
			result_data.SetInvalid(i);
			continue;
		}
		auto &source_val = source_entry.GetValue();
		auto pos = EnumType::GetPos(result_type, source_val);
		if (pos == -1) {
			result_data[i] = HandleVectorCastError::OperationLazy<T>(result_data, i, vector_cast_data, [&]() {
				return CastExceptionText<string_t>(source_val, result_type);
			});
		} else {
			result_data[i] = UnsafeNumericCast<T>(pos);
		}
	}
	return vector_cast_data.all_converted;
}

template <class T>
static bool StringEnumCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto result_vector_type =
	    source.GetVectorType() == VectorType::CONSTANT_VECTOR ? VectorType::CONSTANT_VECTOR : VectorType::FLAT_VECTOR;

	auto source_data = source.Values<string_t>();
	auto result_data = FlatVector::ScatterWriter<T>(result);

	VectorTryCastData vector_cast_data(result, parameters);
	auto cast_result = StringEnumCastLoop(source_data, result_data, result.GetType(), count, vector_cast_data);
	result.SetVectorType(result_vector_type);
	return cast_result;
}

static BoundCastInfo VectorStringCastNumericSwitch(BindCastInput &input, const LogicalType &source,
                                                   const LogicalType &target) {
	// now switch on the result type
	switch (target.id()) {
	case LogicalTypeId::ENUM: {
		switch (target.InternalType()) {
		case PhysicalType::UINT8:
			return StringEnumCast<uint8_t>;
		case PhysicalType::UINT16:
			return StringEnumCast<uint16_t>;
		case PhysicalType::UINT32:
			return StringEnumCast<uint32_t>;
		default:
			throw InternalException("ENUM can only have unsigned integers (except UINT64) as physical types");
		}
	}
	case LogicalTypeId::BOOLEAN:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, bool, duckdb::TryCast>);
	case LogicalTypeId::TINYINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, int8_t, duckdb::TryCast>);
	case LogicalTypeId::SMALLINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, int16_t, duckdb::TryCast>);
	case LogicalTypeId::INTEGER:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, int32_t, duckdb::TryCast>);
	case LogicalTypeId::BIGINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, int64_t, duckdb::TryCast>);
	case LogicalTypeId::UTINYINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, uint8_t, duckdb::TryCast>);
	case LogicalTypeId::USMALLINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, uint16_t, duckdb::TryCast>);
	case LogicalTypeId::UINTEGER:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, uint32_t, duckdb::TryCast>);
	case LogicalTypeId::UBIGINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, uint64_t, duckdb::TryCast>);
	case LogicalTypeId::HUGEINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, hugeint_t, duckdb::TryCast>);
	case LogicalTypeId::UHUGEINT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, uhugeint_t, duckdb::TryCast>);
	case LogicalTypeId::FLOAT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, float, duckdb::TryCast>);
	case LogicalTypeId::DOUBLE:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, double, duckdb::TryCast>);
	case LogicalTypeId::INTERVAL:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, interval_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::DECIMAL:
		return DefaultCasts::WideDecimalCast(BoundCastInfo(&VectorCastHelpers::ToDecimalCast<string_t>), source,
		                                     target);
	default:
		return DefaultCasts::TryVectorNullCast;
	}
}

//! How a NULL that a child cast made of a text is judged after the cast failed somewhere in its batch
enum class ChildFailureCheck {
	//! The value is cast again alone. A cast can succeed with a NULL, and that is no failure
	SINGLE_CAST,
	//! Every such NULL counts as a failure
	ANY_NULL
};

//! Whether the child cast fails for one value of the source. The value is cast without nullify_parent, which fails
//! the same and keeps a nested child from asking again at each of its levels. A volatile cast is not asked again,
//! because it can answer differently. The cast runs with a local state of its own, because the result of the batch
//! can still refer to the state that the batch was cast with. That state is made with the client context of the
//! batch state
static bool ChildCastFails(CastParameters &parameters, idx_t child_idx, Vector &source, const LogicalType &type,
                           idx_t source_idx, ChildFailureCheck check) {
	auto &child_cast = parameters.cast->GetChildCast(child_idx);
	if (check == ChildFailureCheck::ANY_NULL || child_cast.GetStability() == FunctionStability::VOLATILE) {
		return true;
	}
	// declared in front of the result, which can refer to it
	unique_ptr<CastLocalState> single_state;
	if (child_cast.RequiresLocalState()) {
		auto context = parameters.cast_state ? parameters.cast_state->context : nullptr;
		single_state = CastLocalState::Initialize(child_cast, context);
	}
	SelectionVector sel(1);
	sel.set_index(0, source_idx);
	Vector single_source(source, sel, 1);
	Vector single_result(type, 1);
	CastParameters single_parameters(child_cast, parameters.strict, parameters.error_message, single_state.get());
	single_parameters.query_location = parameters.query_location;
	return !child_cast.Cast(single_source, single_result, 1, single_parameters);
}

//===--------------------------------------------------------------------===//
// string -> list casting
//===--------------------------------------------------------------------===//
bool VectorStringToList::StringToNestedTypeCastLoop(const string_t *source_data, ValidityMask &source_mask,
                                                    Vector &result, ValidityMask &result_mask, idx_t count,
                                                    CastParameters &parameters, const SelectionVector *sel) {
	idx_t total_list_size = 0;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			continue;
		}
		total_list_size += VectorStringToList::CountPartsList(source_data[idx]);
	}

	Vector varchar_vector(LogicalType::VARCHAR, total_list_size);

	ListVector::Reserve(result, total_list_size);

	auto list_data = FlatVector::GetDataMutable<list_entry_t>(result);
	auto child_data = FlatVector::GetDataMutable<string_t>(varchar_vector);

	VectorTryCastData vector_cast_data(result, parameters);
	idx_t total = 0;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			result_mask.SetInvalid(i);
			continue;
		}

		list_data[i].offset = total;
		if (!VectorStringToList::SplitStringList(source_data[idx], child_data, total, varchar_vector)) {
			auto error = StringUtil::Format("Type VARCHAR with value '%s' can't be cast to the destination type %s",
			                                source_data[idx].GetString(), result.GetType().ToString());
			HandleVectorCastError::Operation<string_t>(error, result_mask, i, vector_cast_data);
		}
		list_data[i].length = total - list_data[i].offset; // length is the amount of parts coming from this string
	}
	D_ASSERT(total_list_size == total);

	auto &result_child = ListVector::GetChildMutable(result);
	bool elements_converted = parameters.CastChild(ListBoundCastData::ELEMENT_CAST, varchar_vector, result_child,
	                                               total_list_size, parameters.nullify_parent);
	// set the list size after the child cast, since the cast may have replaced the child buffer
	ListVector::SetListSize(result, total_list_size);
	if (!elements_converted && parameters.nullify_parent) {
		auto result_child_validity = result_child.Validity();
		auto varchar_vector_validity = varchar_vector.Validity();
		// Something went wrong in the conversion, we need to nullify the parent. When no element fails again on its
		// own, the cast did not fail the same way twice, and every NULL that the text does not have marks its row
		for (auto check : {ChildFailureCheck::SINGLE_CAST, ChildFailureCheck::ANY_NULL}) {
			bool marked = false;
			for (idx_t i = 0; i < count; i++) {
				idx_t idx = i;
				if (sel) {
					idx = sel->get_index(i);
				}
				if (!source_mask.RowIsValid(idx)) {
					continue;
				}
				// a row that the split set to NULL is asked as well, the element that failed can be one of its own
				for (idx_t j = list_data[i].offset; j < list_data[i].offset + list_data[i].length; j++) {
					if (!result_child_validity.IsValid(j) && varchar_vector_validity.IsValid(j) &&
					    ChildCastFails(parameters, ListBoundCastData::ELEMENT_CAST, varchar_vector,
					                   result_child.GetType(), j, check)) {
						result_mask.SetInvalid(i);
						marked = true;
						break;
					}
				}
			}
			if (marked) {
				break;
			}
		}
	}
	return elements_converted && vector_cast_data.all_converted;
}

static LogicalType InitVarcharStructType(const LogicalType &target) {
	child_list_t<LogicalType> child_types;
	for (auto &child : StructType::GetChildTypes(target)) {
		child_types.push_back(make_pair(child.first, LogicalType::VARCHAR));
	}

	return LogicalType::STRUCT(child_types);
}

//===--------------------------------------------------------------------===//
// string -> struct casting
//===--------------------------------------------------------------------===//
bool VectorStringToStruct::StringToNestedTypeCastLoop(const string_t *source_data, ValidityMask &source_mask,
                                                      Vector &result, ValidityMask &result_mask, idx_t count,
                                                      CastParameters &parameters, const SelectionVector *sel) {
	auto varchar_struct_type = InitVarcharStructType(result.GetType());
	Vector varchar_vector(varchar_struct_type, count);
	auto &child_vectors = StructVector::GetEntries(varchar_vector);
	auto &result_children = StructVector::GetEntries(result);
	auto is_unnamed = result.GetType().id() == LogicalTypeId::TUPLE;

	string_map_t<idx_t> child_names;
	vector<reference<ValidityMask>> child_masks;
	for (idx_t child_idx = 0; child_idx < result_children.size(); child_idx++) {
		if (!is_unnamed) {
			child_names.insert({StructType::GetChildName(result.GetType(), child_idx).GetIdentifierName(), child_idx});
		}
		child_masks.emplace_back(FlatVector::ValidityMutable(child_vectors[child_idx]));
		child_masks[child_idx].get().SetAllInvalid(count);
	}

	VectorTryCastData vector_cast_data(result, parameters);
	bool has_null_row = false;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			result_mask.SetInvalid(i);
			has_null_row = true;
			continue;
		}
		if (!VectorStringToStruct::SplitStruct(source_data[idx], child_vectors, i, child_names, child_masks)) {
			auto error = StringUtil::Format("Type VARCHAR with value '%s' can't be cast to the destination type %s",
			                                source_data[idx].GetString(), result.GetType().ToString());
			for (auto &child_mask : child_masks) {
				child_mask.get().SetInvalid(i); // some values may have already been found and set valid
			}
			HandleVectorCastError::Operation<string_t>(error, result_mask, i, vector_cast_data);
			has_null_row = true;
		}
	}

	D_ASSERT(parameters.cast->ChildCastCount() == result_children.size());

	vector<idx_t> failed_children;
	for (idx_t child_idx = 0; child_idx < result_children.size(); child_idx++) {
		auto &child_varchar_vector = child_vectors[child_idx];
		auto &result_child_vector = result_children[child_idx];
		if (!parameters.CastChild(child_idx, child_varchar_vector, result_child_vector, count,
		                          parameters.nullify_parent)) {
			vector_cast_data.all_converted = false;
			failed_children.push_back(child_idx);
		}
	}
	if (!failed_children.empty() && parameters.nullify_parent) {
		// Something went wrong in the conversion of a member, we need to nullify the parent
		// the rows are marked after the search, which skips a row that is already NULL
		vector<bool> failed_rows(count, false);
		for (auto child_idx : failed_children) {
			auto result_child_validity = result_children[child_idx].Validity();
			auto varchar_child_validity = child_vectors[child_idx].Validity();
			// when no value of the member fails again on its own, every NULL that the text does not have marks its row
			for (auto check : {ChildFailureCheck::SINGLE_CAST, ChildFailureCheck::ANY_NULL}) {
				bool marked = false;
				for (idx_t i = 0; i < count; i++) {
					if (!result_mask.RowIsValid(i)) {
						continue;
					}
					if (!result_child_validity.IsValid(i) && varchar_child_validity.IsValid(i) &&
					    ChildCastFails(parameters, child_idx, child_vectors[child_idx],
					                   result_children[child_idx].GetType(), i, check)) {
						failed_rows[i] = true;
						marked = true;
					}
				}
				if (marked) {
					break;
				}
			}
		}
		for (idx_t i = 0; i < count; i++) {
			if (failed_rows[i]) {
				// the members of the row are set to NULL below
				result_mask.SetInvalid(i);
				has_null_row = true;
			}
		}
	}
	if (has_null_row) {
		// a child cast can produce a value for a NULL input (a UNION with a NULL member)
		for (auto &result_child_vector : result_children) {
			result_child_vector.Flatten();
		}
		for (idx_t i = 0; i < count; i++) {
			if (!result_mask.RowIsValid(i)) {
				FlatVector::SetNull(result, i, true);
			}
		}
	}
	return vector_cast_data.all_converted;
}

//===--------------------------------------------------------------------===//
// string -> map casting
//===--------------------------------------------------------------------===//
bool VectorStringToMap::StringToNestedTypeCastLoop(const string_t *source_data, ValidityMask &source_mask,
                                                   Vector &result, ValidityMask &result_mask, idx_t count,
                                                   CastParameters &parameters, const SelectionVector *sel) {
	idx_t total_elements = 0;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			continue;
		}
		total_elements += (VectorStringToMap::CountPartsMap(source_data[idx]) + 1) / 2;
	}

	Vector varchar_key_vector(LogicalType::VARCHAR, total_elements);
	Vector varchar_val_vector(LogicalType::VARCHAR, total_elements);
	auto child_key_data = FlatVector::GetDataMutable<string_t>(varchar_key_vector);
	auto child_val_data = FlatVector::GetDataMutable<string_t>(varchar_val_vector);

	ListVector::Reserve(result, total_elements);
	auto list_data = FlatVector::GetDataMutable<list_entry_t>(result);

	VectorTryCastData vector_cast_data(result, parameters);
	idx_t total = 0;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			result_mask.SetInvalid(i);
			continue;
		}

		list_data[i].offset = total;
		if (!VectorStringToMap::SplitStringMap(source_data[idx], child_key_data, child_val_data, total,
		                                       varchar_key_vector, varchar_val_vector)) {
			auto error = StringUtil::Format("Type VARCHAR with value '%s' can't be cast to the destination type %s",
			                                source_data[idx].GetString(), result.GetType().ToString());
			FlatVector::SetNull(result, i, true);
			HandleVectorCastError::Operation<string_t>(error, result_mask, i, vector_cast_data);
		}
		list_data[i].length = total - list_data[i].offset;
	}
	D_ASSERT(total <= total_elements);

	auto &result_key_child = MapVector::GetKeys(result);
	auto &result_val_child = MapVector::GetValues(result);
	if (!parameters.CastChild(MapBoundCastData::KEY_CAST, varchar_key_vector, result_key_child, total,
	                          parameters.nullify_parent)) {
		vector_cast_data.all_converted = false;
	}
	bool values_converted = parameters.CastChild(MapBoundCastData::VALUE_CAST, varchar_val_vector, result_val_child,
	                                             total, parameters.nullify_parent);
	if (!values_converted) {
		vector_cast_data.all_converted = false;
	}
	// set the list size after the child casts, since the casts may have replaced the child buffers
	ListVector::SetListSize(result, total);
	if (!values_converted && parameters.nullify_parent) {
		// Something went wrong in the conversion of a value, we need to nullify the parent
		auto result_val_validity = result_val_child.Validity();
		auto varchar_val_validity = varchar_val_vector.Validity();
		// when no value fails again on its own, every NULL that the text does not have marks its row
		for (auto check : {ChildFailureCheck::SINGLE_CAST, ChildFailureCheck::ANY_NULL}) {
			bool marked = false;
			for (idx_t row_idx = 0; row_idx < count; row_idx++) {
				idx_t source_idx = row_idx;
				if (sel) {
					source_idx = sel->get_index(row_idx);
				}
				if (!source_mask.RowIsValid(source_idx)) {
					continue;
				}
				// a row that the split set to NULL is asked as well, the value that failed can be one of its own
				auto list = list_data[row_idx];
				for (idx_t idx = list.offset; idx < list.offset + list.length; idx++) {
					if (!result_val_validity.IsValid(idx) && varchar_val_validity.IsValid(idx) &&
					    ChildCastFails(parameters, MapBoundCastData::VALUE_CAST, varchar_val_vector,
					                   result_val_child.GetType(), idx, check)) {
						result_mask.SetInvalid(row_idx);
						marked = true;
						break;
					}
				}
			}
			if (marked) {
				break;
			}
		}
	}

	if (!vector_cast_data.all_converted || parameters.error_message) {
		// maps with a NULL key - from a failed key cast, or keys of type NULL - fail to convert
		// the key cast does not necessarily produce a flat vector (e.g. when casting to NULL keys)
		auto key_validity = result_key_child.Validity();
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			if (!result_mask.RowIsValid(row_idx)) {
				continue;
			}
			auto list = list_data[row_idx];
			for (idx_t list_idx = 0; list_idx < list.length; list_idx++) {
				auto idx = list.offset + list_idx;
				if (!key_validity.IsValid(idx)) {
					HandleVectorCastError::Operation<string_t>("Map keys can not be NULL.", result_mask, row_idx,
					                                           vector_cast_data);
					break;
				}
			}
		}
	}
	if (!parameters.error_message) {
		MapVector::MapConversionVerify(result, count);
		return vector_cast_data.all_converted;
	}
	// TRY_CAST: nullify maps with duplicate keys instead of throwing
	SelectionVector row_sel(1);
	for (idx_t row_idx = 0; row_idx < count; row_idx++) {
		if (!result_mask.RowIsValid(row_idx)) {
			continue;
		}
		row_sel.set_index(0, row_idx);
		if (MapVector::CheckMapValidity(result, 1, row_sel) != MapInvalidReason::VALID) {
			HandleVectorCastError::Operation<string_t>("Map keys must be unique.", result_mask, row_idx,
			                                           vector_cast_data);
		}
	}
	return vector_cast_data.all_converted;
}

//===--------------------------------------------------------------------===//
// string -> array casting
//===--------------------------------------------------------------------===//
bool VectorStringToArray::StringToNestedTypeCastLoop(const string_t *source_data, ValidityMask &source_mask,
                                                     Vector &result, ValidityMask &result_mask, idx_t count,
                                                     CastParameters &parameters, const SelectionVector *sel) {
	idx_t array_size = ArrayType::GetSize(result.GetType());
	bool all_lengths_match = true;

	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}
		if (!source_mask.RowIsValid(idx)) {
			continue;
		}
		auto str_array_size = VectorStringToList::CountPartsList(source_data[idx]);
		if (array_size != str_array_size) {
			if (all_lengths_match) {
				all_lengths_match = false;
				auto msg = StringUtil::Format("Type VARCHAR with value '%s' can't be cast to the destination type %s"
				                              ", the size of the array must match the destination type",
				                              source_data[idx].GetString(), result.GetType().ToString());
				if (parameters.strict) {
					throw ConversionException(msg);
				}
				HandleCastError::AssignError(msg, parameters);
			}
			result_mask.SetInvalid(i);
		}
	}

	auto child_count = array_size * count;
	Vector varchar_vector(LogicalType::VARCHAR, child_count);
	auto child_data = FlatVector::GetDataMutable<string_t>(varchar_vector);

	VectorTryCastData vector_cast_data(result, parameters);
	idx_t total = 0;
	for (idx_t i = 0; i < count; i++) {
		idx_t idx = i;
		if (sel) {
			idx = sel->get_index(i);
		}

		if (!source_mask.RowIsValid(idx) || !result_mask.RowIsValid(i)) {
			// The source is null, or there was a size-mismatch above, so dont try to split the string
			result_mask.SetInvalid(i);

			// Null the entire array
			for (idx_t j = 0; j < array_size; j++) {
				FlatVector::SetNull(varchar_vector, i * array_size + j, true);
			}

			total += array_size;
			continue;
		}

		if (!VectorStringToList::SplitStringList(source_data[idx], child_data, total, varchar_vector)) {
			auto error = StringUtil::Format("Type VARCHAR with value '%s' can't be cast to the destination type %s",
			                                source_data[idx].GetString(), result.GetType().ToString());
			HandleVectorCastError::Operation<string_t>(error, result_mask, i, vector_cast_data);
		}
	}
	D_ASSERT(total == child_count);

	auto &result_child = ArrayVector::GetChildMutable(result);
	bool cast_result = parameters.CastChild(ArrayBoundCastData::ELEMENT_CAST, varchar_vector, result_child, child_count,
	                                        parameters.nullify_parent);
	if (!cast_result && parameters.nullify_parent) {
		// Something went wrong in the conversion of an element, we need to nullify the parent
		auto result_child_validity = result_child.Validity();
		auto varchar_vector_validity = varchar_vector.Validity();
		// when no element fails again on its own, every NULL that the text does not have marks its row
		for (auto check : {ChildFailureCheck::SINGLE_CAST, ChildFailureCheck::ANY_NULL}) {
			bool marked = false;
			for (idx_t i = 0; i < count; i++) {
				// a row that the split set to NULL is asked as well, the element that failed can be one of its own.
				// A row without a text or of another size has no element texts
				for (idx_t j = i * array_size; j < (i + 1) * array_size; j++) {
					if (!result_child_validity.IsValid(j) && varchar_vector_validity.IsValid(j) &&
					    ChildCastFails(parameters, ArrayBoundCastData::ELEMENT_CAST, varchar_vector,
					                   result_child.GetType(), j, check)) {
						result_mask.SetInvalid(i);
						marked = true;
						break;
					}
				}
			}
			if (marked) {
				break;
			}
		}
	}

	return all_lengths_match && cast_result && vector_cast_data.all_converted;
}

template <class T>
static bool StringToNestedTypeCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	D_ASSERT(source.GetType().id() == LogicalTypeId::VARCHAR);

	switch (source.GetVectorType()) {
	case VectorType::CONSTANT_VECTOR: {
		auto source_data = ConstantVector::GetData<string_t>(source);
		auto &source_mask = ConstantVector::Validity(source);
		auto &result_mask = FlatVector::ValidityMutable(result);
		auto ret = T::StringToNestedTypeCastLoop(source_data, source_mask, result, result_mask, 1, parameters, nullptr);
		// a child may be neither flat nor constant - a VARIANT child is shredded - and setting the type
		// directly would propagate into a buffer that cannot represent it
		result.FlattenAndSetConstant();
		return ret;
	}
	default: {
		UnifiedVectorFormat unified_source;

		source.ToUnifiedFormat(unified_source);
		auto source_sel = unified_source.sel;
		auto source_data = UnifiedVectorFormat::GetData<string_t>(unified_source);
		auto &source_mask = unified_source.validity;
		auto &result_mask = FlatVector::ValidityMutable(result);

		return T::StringToNestedTypeCastLoop(source_data, source_mask, result, result_mask, count, parameters,
		                                     source_sel);
	}
	}
}

BoundCastInfo DefaultCasts::StringCastSwitch(BindCastInput &input, const LogicalType &source,
                                             const LogicalType &target) {
	switch (target.id()) {
	case LogicalTypeId::DATE:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, date_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIME:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, dtime_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIME_NS:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, dtime_ns_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIME_TZ:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, dtime_tz_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIMESTAMP:
		return BoundCastInfo(&VectorCastHelpers::TryCastErrorLoop<string_t, timestamp_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIMESTAMP_TZ:
		return BoundCastInfo(
		    &VectorCastHelpers::TryCastErrorLoop<string_t, timestamp_tz_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return BoundCastInfo(
		    &VectorCastHelpers::TryCastErrorLoop<string_t, timestamp_tz_ns_t, duckdb::TryCastErrorMessage>);
	case LogicalTypeId::TIMESTAMP_NS:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, timestamp_ns_t, duckdb::TryCast>);
	case LogicalTypeId::TIMESTAMP_SEC:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, timestamp_sec_t, duckdb::TryCast>);
	case LogicalTypeId::TIMESTAMP_MS:
		return BoundCastInfo(&VectorCastHelpers::TryCastStrictLoop<string_t, timestamp_ms_t, duckdb::TryCast>);
	case LogicalTypeId::BLOB:
		return BoundCastInfo(&VectorCastHelpers::TryCastStringLoop<string_t, string_t, duckdb::TryCastToBlob>);
	case LogicalTypeId::BIT:
		return BoundCastInfo(&VectorCastHelpers::TryCastStringLoop<string_t, string_t, duckdb::TryCastToBit>);
	case LogicalTypeId::UUID:
		return BoundCastInfo(&VectorCastHelpers::TryCastStringLoop<string_t, hugeint_t, duckdb::TryCastToUUID>);
	case LogicalTypeId::GEOMETRY:
		return BoundCastInfo(&VectorCastHelpers::TryCastStringLoop<string_t, string_t, duckdb::TryCastToGeometry>);
	case LogicalTypeId::GEOGRAPHY:
		return BoundCastInfo(&VectorCastHelpers::TryCastStringLoop<string_t, string_t, duckdb::TryCastToGeography>);
	case LogicalTypeId::SQLNULL:
		return &DefaultCasts::TryVectorNullCast;
	case LogicalTypeId::VARCHAR:
		return &DefaultCasts::ReinterpretCast;
	case LogicalTypeId::LIST:
		// the second argument allows for a secondary casting function to be passed in the CastParameters
		return ListBoundCastData::BindListToListCast(input, LogicalType::LIST(LogicalType::VARCHAR), target,
		                                             &StringToNestedTypeCast<VectorStringToList>);
	case LogicalTypeId::ARRAY:
		// the second argument allows for a secondary casting function to be passed in the CastParameters
		return ArrayBoundCastData::BindArrayToArrayCast(input, LogicalType::ARRAY(LogicalType::VARCHAR, optional_idx()),
		                                                target, &StringToNestedTypeCast<VectorStringToArray>);
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
		return StructBoundCastData::BindStructToStructCast(input, InitVarcharStructType(target), target,
		                                                   &StringToNestedTypeCast<VectorStringToStruct>);
	case LogicalTypeId::MAP:
		return MapBoundCastData::BindMapToMapCast(input, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR),
		                                          target, &StringToNestedTypeCast<VectorStringToMap>);
	case LogicalTypeId::BIGNUM:
		return BoundCastInfo(&Bignum::VarcharToBignumCast);
	default:
		return VectorStringCastNumericSwitch(input, source, target);
	}
}

} // namespace duckdb
