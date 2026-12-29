#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"

namespace duckdb {

BoundConstantExpression::BoundConstantExpression(Value value_p)
    : Expression(ExpressionType::VALUE_CONSTANT, ExpressionClass::BOUND_CONSTANT, value_p.type()),
      value(std::move(value_p)) {
}

BoundConstantExpression::BoundConstantExpression(Value value_p, Identifier alias_p, QueryLocation location)
    : BoundConstantExpression(std::move(value_p)) {
	alias = std::move(alias_p);
	query_location = location;
}

unique_ptr<Expression> BoundConstantExpression::WithValue(Value new_value) const {
	return make_uniq<BoundConstantExpression>(std::move(new_value), alias, query_location);
}

void BoundConstantExpression::SetReturnType(LogicalType type) {
	D_ASSERT(value.type() == type);
	value = value.WithType(type);
	return_type = std::move(type);
}

string BoundConstantExpression::ToString() const {
	return value.ToSQLString();
}

//! Two constants are the same expression if their values have the same representation. VARIANT values compare by
//! meaning - 1::TINYINT and 1::INTEGER are equal - but as constants they are different: variant_typeof tells them
//! apart, and they hash differently. Vectors compare a VARIANT as the STRUCT it is stored as. INTERVALs that are
//! only not distinct after normalization (e.g. INTERVAL 1 MONTH vs INTERVAL 30 DAY) can have different effects in
//! expressions - DATE '2008-05-17' + INTERVAL 1 MONTH is 2008-06-17, but + INTERVAL 30 DAY is 2008-06-16 - so
//! they compare by their raw (months, days, micros) fields, not by normalized equality, including when nested inside
//! STRUCT, LIST, ARRAY, MAP, or UNION values. FLOATs and DOUBLEs compare by their bits, since 0.0 and -0.0 are equal
//! but functions such as atan2 tell them apart.
static bool SameRepresentation(const Value &left, const Value &right);

//! Whether values of the type can be equal although their representations differ
static bool HasEqualRepresentations(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::INTERVAL:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return true;
	default:
		return false;
	}
}

template <class T, class BITS>
static bool SameBits(const Value &left, const Value &right) {
	static_assert(sizeof(T) == sizeof(BITS), "SameBits needs an integer of the size of the value");
	auto left_value = left.GetValueUnsafe<T>();
	auto right_value = right.GetValueUnsafe<T>();
	return Load<BITS>(const_data_ptr_cast(&left_value)) == Load<BITS>(const_data_ptr_cast(&right_value));
}

static bool SameRepresentationChildren(const vector<Value> &left, const vector<Value> &right) {
	if (left.size() != right.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.size(); i++) {
		if (!SameRepresentation(left[i], right[i])) {
			return false;
		}
	}
	return true;
}

static bool SameRepresentation(const Value &left, const Value &right) {
	D_ASSERT(left.type() == right.type());
	if (left.IsNull() || right.IsNull()) {
		return left.IsNull() == right.IsNull();
	}
	const auto &type = left.type();
	if (type.id() == LogicalTypeId::INTERVAL) {
		return left.GetValueUnsafe<interval_t>().SameFields(right.GetValueUnsafe<interval_t>());
	}
	if (type.id() == LogicalTypeId::FLOAT) {
		return SameBits<float, uint32_t>(left, right);
	}
	if (type.id() == LogicalTypeId::DOUBLE) {
		return SameBits<double, uint64_t>(left, right);
	}
	if (!type.IsNested()) {
		return !ValueOperations::DistinctFrom(left, right);
	}
	if (!TypeVisitor::Contains(type, HasEqualRepresentations)) {
		if (!TypeVisitor::Contains(type, LogicalTypeId::VARIANT)) {
			return !ValueOperations::DistinctFrom(left, right);
		}
		Vector left_vector(left, count_t(1));
		Vector right_vector(right, count_t(1));
		return VectorOperations::NotDistinctFrom(left_vector, right_vector, nullptr, 1, nullptr, nullptr) == 1;
	}
	switch (type.InternalType()) {
	case PhysicalType::STRUCT:
		return SameRepresentationChildren(StructValue::GetChildren(left), StructValue::GetChildren(right));
	case PhysicalType::LIST:
		return SameRepresentationChildren(ListValue::GetChildren(left), ListValue::GetChildren(right));
	case PhysicalType::ARRAY:
		return SameRepresentationChildren(ArrayValue::GetChildren(left), ArrayValue::GetChildren(right));
	default:
		return !ValueOperations::DistinctFrom(left, right);
	}
}

bool BoundConstantExpression::Equals(const BaseExpression &other_p) const {
	if (!Expression::Equals(other_p)) {
		return false;
	}
	auto &other = other_p.Cast<BoundConstantExpression>();
	if (value.type() != other.value.type()) {
		return false;
	}
	return SameRepresentation(value, other.value);
}

hash_t BoundConstantExpression::Hash() const {
	hash_t result = Expression::Hash();
	if (value.type().id() == LogicalTypeId::INTERVAL && !value.IsNull()) {
		// Hash by the raw (months, days, micros) fields: Value::Hash normalizes first, which would put intervals
		// that are only equal after normalization in the same bucket and make Equals the deciding factor
		auto interval = value.GetValueUnsafe<interval_t>();
		return CombineHash(duckdb::Hash(interval.months) ^ duckdb::Hash(interval.days) ^ duckdb::Hash(interval.micros),
		                   result);
	}
	return CombineHash(value.Hash(), result);
}

unique_ptr<Expression> BoundConstantExpression::Copy() const {
	auto copy = make_uniq<BoundConstantExpression>(value);
	copy->CopyProperties(*this);
	return std::move(copy);
}

} // namespace duckdb
