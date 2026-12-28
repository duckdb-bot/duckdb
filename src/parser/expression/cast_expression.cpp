#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/storage/storage_info.hpp"

namespace duckdb {

CastExpression::CastExpression(unique_ptr<TypeExpression> target, unique_ptr<ParsedExpression> child_p, bool try_cast_p)
    : ParsedExpression(ExpressionType::OPERATOR_CAST, ExpressionClass::CAST), cast_type(std::move(target)),
      try_cast(try_cast_p) {
	D_ASSERT(child_p);
	D_ASSERT(cast_type);
	this->child = std::move(child_p);
}

CastExpression::CastExpression(const LogicalType &target, unique_ptr<ParsedExpression> child_p, bool try_cast_p)
    : CastExpression(TypeExpression::FromLogicalType(target), std::move(child_p), try_cast_p) {
}

CastExpression::CastExpression() : ParsedExpression(ExpressionType::OPERATOR_CAST, ExpressionClass::CAST) {
}

void CastExpression::SetTargetType(unique_ptr<TypeExpression> target) {
	D_ASSERT(target);
	cast_type = std::move(target);
}

string CastExpression::ToString() const {
	return ToString<CastExpression, ParsedExpression>(*this);
}

// The target of a stored cast as a type, for the storage versions that store it that way
static LogicalType StoredCastTarget(const TypeExpression &cast_type, bool keep_unbound) {
	if (!keep_unbound) {
		// the error of the bind refuses a commit that would store such a cast
		return UnboundType::TryDefaultBind(cast_type);
	}
	try {
		// these versions cannot store GEOGRAPHY, a release without that type stored the name of a user type here
		return UnboundType::TryDefaultBind(cast_type, LogicalTypeId::GEOGRAPHY);
	} catch (const std::exception &ex) {
		auto error_type = ErrorData(ex).Type();
		if (Exception::InvalidatesDatabase(error_type) || error_type == ExceptionType::INTERNAL ||
		    error_type == ExceptionType::OUT_OF_MEMORY || error_type == ExceptionType::INTERRUPT) {
			// binding allocates, and a failure to allocate is not a failure to bind
			throw;
		}
		// the target fails to default bind, so it stays the unbound type that the file holds
		return LogicalType::UNBOUND(cast_type.Copy());
	}
}

void CastExpression::Serialize(Serializer &serializer) const {
	ParsedExpression::Serialize(serializer);
	serializer.WritePropertyWithDefault<unique_ptr<ParsedExpression>>(200, "child", child);
	if (!serializer.ShouldSerialize(StorageVersion::V2_0_0)) {
		// Older versions store the cast target as a LogicalType. Resolve built-in types rather than writing an
		// unbound type: below v1.5.0 an unbound type degrades to the legacy USER type, whose modifiers are bare
		// values, so a named modifier such as a VARCHAR collation would be lost.
		D_ASSERT(cast_type);
		const auto keep_unbound = serializer.GetOptions().serialize_unbound_cast_targets;
		serializer.WriteProperty<LogicalType>(201, "cast_type", StoredCastTarget(*cast_type, keep_unbound));
	}
	serializer.WritePropertyWithDefault<bool>(202, "try_cast", try_cast);
	if (serializer.ShouldSerialize(StorageVersion::V2_0_0)) {
		serializer.WritePropertyWithDefault<unique_ptr<TypeExpression>>(203, "type_expr", cast_type);
	}
}

unique_ptr<ParsedExpression> CastExpression::Deserialize(Deserializer &deserializer) {
	auto result = duckdb::unique_ptr<CastExpression>(new CastExpression());
	deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(200, "child", result->child);
	auto cast_type = deserializer.ReadPropertyWithExplicitDefault<LogicalType>(201, "cast_type", LogicalType::INVALID);
	deserializer.ReadPropertyWithDefault<bool>(202, "try_cast", result->try_cast);
	auto type_expression =
	    deserializer.ReadPropertyWithExplicitDefault<unique_ptr<ParsedExpression>>(203, "type_expr", nullptr);

	if (type_expression) {
		if (type_expression->GetExpressionClass() != ExpressionClass::TYPE) {
			throw SerializationException("Failed to deserialize CAST expression: the target is not a type expression");
		}
		result->cast_type = unique_ptr_cast<ParsedExpression, TypeExpression>(std::move(type_expression));
	} else {
		// written by a version that stored the target as a LogicalType
		if (cast_type.id() == LogicalTypeId::INVALID) {
			throw SerializationException("Failed to deserialize CAST expression: missing target type");
		}
		result->cast_type = TypeExpression::FromLogicalType(cast_type);
	}
	return std::move(result);
}

} // namespace duckdb
