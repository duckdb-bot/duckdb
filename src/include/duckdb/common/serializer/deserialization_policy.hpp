//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/serializer/deserialization_policy.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/bitset.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/literal.hpp"

namespace duckdb {

//! Restrictions on the types, literals and table function references a deserializer may reconstruct.
class DeserializationPolicy {
public:
	void Disallow(LogicalTypeId type) {
		disallowed_types.set(static_cast<idx_t>(type));
	}

	void Disallow(LiteralKind kind) {
		disallowed_literals.set(static_cast<idx_t>(kind));
	}

	bool IsAllowed(LogicalTypeId type) const {
		return !disallowed_types.test(static_cast<idx_t>(type));
	}

	bool IsAllowed(LiteralKind kind) const {
		return !disallowed_literals.test(static_cast<idx_t>(kind));
	}

	//! Refuse table function references whose function is not a function call. The parser of an older version
	//! rewrote some calls into other expressions, and a catalog or a WAL can hold them
	void DisallowRewrittenTableFunctions() {
		allow_rewritten_table_functions = false;
	}

	bool AllowsRewrittenTableFunctions() const {
		return allow_rewritten_table_functions;
	}

private:
	using LogicalTypeStorage = std::underlying_type<LogicalTypeId>::type;
	using LiteralKindStorage = std::underlying_type<LiteralKind>::type;

	//! Size each bitset for the full range of its enum's underlying type.
	bitset<static_cast<idx_t>(NumericLimits<LogicalTypeStorage>::Maximum()) + 1> disallowed_types;
	bitset<static_cast<idx_t>(NumericLimits<LiteralKindStorage>::Maximum()) + 1> disallowed_literals;
	bool allow_rewritten_table_functions = true;
};

} // namespace duckdb
